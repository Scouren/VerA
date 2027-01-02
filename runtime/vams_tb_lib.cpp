// libvamstb: the reference runner over a library (`./model --device=lib:PATH` or
// `--device=osdi:PATH`). The program built by `vera --emit=exe` from a source with a
// testbench runs that testbench as `vera --run` does; with --device it loads a library
// built from the same source (`vera --emit=shared|osdi --testbench-device`) with dlopen
// and drives the library's model instead of its own point form: one runner, three device
// back ends (the interpreter, the compiled point form, a library).
//
// Both adapters see only what a simulator sees: the node form (a residual and a charge per
// node, sparse Jacobians), and either the device contract's functions (vams_model.h) or
// OSDI's callbacks (osdi_0_4.h). What the runner asks of a Device that the node form does
// not give, the adapter computes as a simulator would:
//   * ddt: backward Euler on the charges, against the charges of the last accepted point,
//     as the point form integrates (eval_point: only when dt > 0 and a point has been
//     accepted since the reset);
//   * implicit unknowns (a ddt the node form could not fold into a charge): solved inside
//     the evaluation (y = (q - q_accepted) / dt, evaluated again until y stands still) and
//     eliminated from the Jacobian (Schur complement), so the runner sees the point form's
//     unknowns: the nets, then the branch flows;
//   * $mfactor: the libraries scale every row by it (LRM 6.3.6); the runner's device does
//     not, so the rows are divided by it again.
// What OSDI cannot carry is listed in docs/osdi.md ("What OSDI cannot say").
#include <dlfcn.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#include "osdi_0_4.h"
#include "vams_core.h"
#include "vams_osdi.h"
#include "vams/sim/context.h"
#include "vams/sim/mixed.h"
#include "vams/sim/runner.h"
#include "vams_model.h"
#include "vams_tb_device.h"

namespace vams::tb {
namespace {

std::string text(const char* p, uint32_t n) {
  return p ? std::string(p, n) : std::string();
}

// Bytes a library asks the host for: zero-filled, 16-byte aligned.
struct Blob {
  void* p = nullptr;
  explicit Blob(size_t n) { p = std::calloc((n + 15) / 16 * 16 + 16, 1); }
  ~Blob() { std::free(p); }
  Blob(const Blob&) = delete;
  Blob& operator=(const Blob&) = delete;
};

// Solves A X = B (A n x n, B n x m, row-major, in place: X is left in B). Partial pivoting.
bool solve(std::vector<double>& a, std::vector<double>& b, size_t n, size_t m) {
  for (size_t c = 0; c < n; ++c) {
    size_t p = c;
    for (size_t r = c + 1; r < n; ++r)
      if (std::fabs(a[r * n + c]) > std::fabs(a[p * n + c])) p = r;
    if (a[p * n + c] == 0.0) return false;
    if (p != c) {
      for (size_t k = 0; k < n; ++k) std::swap(a[p * n + k], a[c * n + k]);
      for (size_t k = 0; k < m; ++k) std::swap(b[p * m + k], b[c * m + k]);
    }
    for (size_t r = 0; r < n; ++r) {
      if (r == c || a[r * n + c] == 0.0) continue;
      double f = a[r * n + c] / a[c * n + c];
      for (size_t k = c; k < n; ++k) a[r * n + k] -= f * a[c * n + k];
      for (size_t k = 0; k < m; ++k) b[r * m + k] -= f * b[c * m + k];
    }
  }
  for (size_t r = 0; r < n; ++r)
    for (size_t k = 0; k < m; ++k) b[r * m + k] /= a[r * n + r];
  return true;
}

// What the two adapters share: the program's unknowns and parameters, the integration of
// the charges, the implicit unknowns.
class LibraryDevice : public Device {
 public:
  LibraryDevice(const vams_model* top, const Device& like, double temperature)
      : top_(top),
        unknowns_(like.unknowns().begin(), like.unknowns().end()),
        params_(like.params().begin(), like.params().end()),
        T_(temperature) {
    U_ = static_cast<uint32_t>(unknowns_.size());
    std::vector<ChargeSite> own;
    std::string why;
    chargesOnly_ = like.chargeSites(own, why) &&
                   std::ranges::all_of(own, [](const ChargeSite& s) { return s.kind == ChargeSite::Charge; });
  }
  // The charges by equation, as the library returns them. An idt or a filter has its state inside the library.
  bool chargeSites(std::vector<ChargeSite>& out, std::string& why) const override {
    if (!chargesOnly_)
      return why = "step control (`//! tolerance`) of a library whose model has idt, laplace_* or absdelay", false;
    out.clear();
    for (uint32_t i = 0; i < N_; ++i)
      out.push_back(
          ChargeSite{ChargeSite::Charge, i, i < U_ && unknowns_[i].kind == DeviceUnknown::Flow ? 1e-6 : 1e-12});
    return true;
  }
  bool charges(std::span<double> q, std::span<double> slope) const override {
    std::ranges::copy(chg_, q.begin());
    std::ranges::fill(slope, NAN);
    return false;
  }
  void chargeHistory(std::span<const double> from) override { std::ranges::copy(from, qAcc_.begin()); }
  std::string_view moduleName() const override { return top_->name; }
  std::span<const DeviceUnknown> unknowns() const override { return unknowns_; }
  std::span<const DeviceParam> params() const override { return params_; }
  bool callsLimit() const override { return top_->num_limits != 0; }

  void eval(const DevicePoint& p, DeviceResult& r) override {
    if (p.smallSignal && p.tangents) return smallSignal(p, r);
    const uint32_t N = N_, U = U_;
    const bool stepping = p.dt > 0.0 && hasAccepted_;
    const double h = p.dtInt > 0.0 ? p.dtInt : p.dt;
    std::vector<double> x(N, 0.0);
    std::copy_n(p.x.begin(), std::min<size_t>(p.x.size(), U), x.begin());
    y_.resize(N - U, 0.0);
    for (int pass = 0;; ++pass) {  // the implicit unknowns: y = dq/dt of this step
      std::copy(y_.begin(), y_.end(), x.begin() + U);
      evalNodes(p, x, r);
      if (!r.failure.empty() || N == U || pass == 16) break;
      bool same = true;
      for (uint32_t s = 0; s < N - U; ++s) {
        double y = stepping ? (chg_[U + s] - qAcc_[U + s]) / h : 0.0;
        if (!(y == y_[s] || (std::isnan(y) && std::isnan(y_[s])))) same = false;
        y_[s] = y;
      }
      if (same) break;
    }
    r.residual.assign(U, 0.0);
    for (uint32_t i = 0; i < U; ++i) r.residual[i] = res_[i] + (stepping ? (chg_[i] - qAcc_[i]) / h : 0.0);
    r.jacobian.clear();
    if (!p.tangents) return;
    auto J = [&](uint32_t i, uint32_t j) {
      return jr_[size_t(i) * N + j] + (stepping ? jq_[size_t(i) * N + j] / h : 0.0);
    };
    r.jacobian.assign(size_t(U) * U, 0.0);
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t j = 0; j < U; ++j) r.jacobian[size_t(i) * U + j] = J(i, j);
    if (N == U) return;
    // dy/dx = -J_yy^-1 J_yx; J += J_xy dy/dx
    const uint32_t K = N - U;
    std::vector<double> a(size_t(K) * K), b(size_t(K) * U);
    for (uint32_t s = 0; s < K; ++s) {
      for (uint32_t t = 0; t < K; ++t) a[size_t(s) * K + t] = J(U + s, U + t);
      for (uint32_t j = 0; j < U; ++j) b[size_t(s) * U + j] = -J(U + s, j);
    }
    if (!solve(a, b, K, U)) return;
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t s = 0; s < K; ++s) {
        double c = J(i, U + s);
        if (c == 0.0) continue;
        for (uint32_t j = 0; j < U; ++j) r.jacobian[size_t(i) * U + j] += c * b[size_t(s) * U + j];
      }
  }

  void accept() override {
    qAcc_ = chg_;
    hasAccepted_ = true;
    commit();
  }
  bool holdsWaveforms() const override {
    return top_->num_op_sites != 0 || std::ranges::any_of(chg_, [](double q) { return q != 0.0; });
  }
  bool acceptWaveforms() override {
    if (!hasAccepted_ || !holdsWaveforms() || !commitWaveforms()) return false;
    qAcc_ = chg_;
    return true;
  }
  void reset() override {
    std::fill(qAcc_.begin(), qAcc_.end(), 0.0);
    std::fill(y_.begin(), y_.end(), 0.0);
    hasAccepted_ = false;
    restart();
  }
  void setSimParams(std::span<const SimParam> table) override {
    simParams_.assign(table.begin(), table.end());
    publish();
  }

 protected:
  // An ac analysis around p.x (DevicePoint::smallSignal): by default from the node form, as
  // a simulator has it (OSDI): Y = JR + j omega JQ, the implicit unknowns eliminated (complex
  // Schur complement), no stimulus (the node form has no ac_stim column); mode 2, the static
  // part: omega 0. Every frequency response other than a charge's (absdelay, laplace, zi,
  // idt) is its large-signal partial there.
  virtual void smallSignal(const DevicePoint& p, DeviceResult& r) {
    const uint32_t N = N_, U = U_, W = U + 1;
    std::vector<double> x(N, 0.0);
    std::copy_n(p.x.begin(), std::min<size_t>(p.x.size(), U), x.begin());
    evalNodes(p, x, r);
    const double w = p.smallSignal == 1 ? 2.0 * M_PI * p.freq : 0.0;
    r.residual.assign(U, 0.0);
    for (uint32_t i = 0; i < U; ++i) r.residual[i] = res_[i];
    r.jacobian.assign(size_t(U) * 2 * W, 0.0);
    auto re = [&](uint32_t i, uint32_t j) {
      return jr_[size_t(i) * N + j];
    };
    auto im = [&](uint32_t i, uint32_t j) {
      return w * jq_[size_t(i) * N + j] + (ji_.empty() ? 0.0 : ji_[size_t(i) * N + j]);
    };
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t j = 0; j < U; ++j)
        r.jacobian[size_t(i) * 2 * W + j] = re(i, j), r.jacobian[size_t(i) * 2 * W + W + j] = im(i, j);
    if (N == U) return;
    // Y_xx - Y_xy Y_yy^-1 Y_yx, complex: [A -B; B A] [Xr; Xi] = [Cr; Ci] for Y_yy X = Y_yx.
    const uint32_t K = N - U;
    std::vector<double> a(size_t(4) * K * K), b(size_t(2) * K * U);
    for (uint32_t s = 0; s < K; ++s) {
      for (uint32_t t = 0; t < K; ++t) {
        a[size_t(s) * 2 * K + t] = re(U + s, U + t), a[size_t(s) * 2 * K + K + t] = -im(U + s, U + t);
        a[size_t(K + s) * 2 * K + t] = im(U + s, U + t), a[size_t(K + s) * 2 * K + K + t] = re(U + s, U + t);
      }
      for (uint32_t j = 0; j < U; ++j) b[size_t(s) * U + j] = re(U + s, j), b[size_t(K + s) * U + j] = im(U + s, j);
    }
    if (!solve(a, b, 2 * K, U)) return;
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t s = 0; s < K; ++s) {
        double cr = re(i, U + s), ci = im(i, U + s);
        if (cr == 0.0 && ci == 0.0) continue;
        for (uint32_t j = 0; j < U; ++j) {
          double xr = b[size_t(s) * U + j], xi = b[size_t(K + s) * U + j];
          r.jacobian[size_t(i) * 2 * W + j] -= cr * xr - ci * xi;
          r.jacobian[size_t(i) * 2 * W + W + j] -= cr * xi + ci * xr;
        }
      }
  }

  // One evaluation of the library at x (N_ values): res_, chg_ (N_), jr_, jq_ (dense N_ x
  // N_), $mfactor divided out; and in r what the evaluation said besides its numbers.
  virtual void evalNodes(const DevicePoint& p, const std::vector<double>& x, DeviceResult& r) = 0;
  virtual void commit() = 0;
  // of the operators in the library (VAMS_STATE_COMMIT_WAVEFORMS); false: it cannot
  virtual bool commitWaveforms() { return false; }
  virtual void restart() = 0;
  virtual void publish() = 0;

  void size(uint32_t nodes) {
    N_ = nodes;
    res_.assign(N_, 0.0);
    chg_.assign(N_, 0.0);
    qAcc_.assign(N_, 0.0);
    jr_.assign(size_t(N_) * N_, 0.0);
    jq_.assign(size_t(N_) * N_, 0.0);
  }
  void unscale(double mf) {
    if (mf == 1.0 || mf == 0.0) return;
    for (std::vector<double>* v : {&res_, &chg_, &jr_, &jq_})
      for (double& d : *v) d /= mf;
  }
  // The library's refusal of a card, in the words of the program's own device.
  std::string translate(const std::string& report, const vams_model* m) {
    std::string out;
    size_t at = 0;
    while (at < report.size()) {
      size_t end = report.find('\n', at);
      std::string line = report.substr(at, end == std::string::npos ? std::string::npos : end - at);
      at = end == std::string::npos ? report.size() : end + 1;
      if (line.empty()) continue;
      size_t p = line.find("parameter `"), q = line.find("` = "), range = line.find(" is outside its range");
      if (p != std::string::npos && q != std::string::npos && range != std::string::npos && q > p) {
        std::string name = line.substr(p + 11, q - p - 11);
        double v = std::strtod(line.c_str() + q + 4, nullptr);
        bool found = false;
        for (uint32_t i = 0; i < m->num_params && !found; ++i)
          if (name == m->param_names[i] && m->param_info) out += rangeError(m, params_, i, v), found = true;
        if (found) continue;
      }
      if (line.find("the parameters cannot be evaluated") != std::string::npos) {
        out += std::string("error: the parameters of module `") + m->name + "` cannot be evaluated\n";
        continue;
      }
      out += "error: " + line + "\n";
    }
    return out;
  }
  void described(const CardValues& card) {
    for (uint32_t i = 0; i < params_.size() && i < card.values.size(); ++i) {
      params_[i].value = card.values[i];
      params_[i].given = card.given[i] != 0;
      if (params_[i].type == DeviceParam::String)
        params_[i].text = card.given[i] ? card.texts[i] : params_[i].defaultText;
    }
  }

  const vams_model* top_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<DeviceParam> params_;
  double T_;
  uint32_t U_ = 0, N_ = 0;
  std::vector<double> res_, chg_, qAcc_, jr_, jq_, y_;
  std::vector<double> ji_;  // of a small signal: what stands beside j omega JQ; empty: nothing
  bool hasAccepted_ = false, chargesOnly_ = false;
  std::vector<SimParam> simParams_;
};

// ---- the device contract ---------------------------------------------------------------------
class ContractDevice final : public LibraryDevice {
 public:
  bool abstolOf(std::string_view name, double& out) const override {
    return tb::modelDdtAbstol(m_, name, out) || Device::abstolOf(name, out);
  }
  bool declMeta(std::vector<DeclMeta>& out, std::string&) const override {
    tb::modelDeclMeta(m_, out);
    return true;
  }
  ContractDevice(const vams_model* m, const vams_model* top, const Device& like, double temperature)
      : LibraryDevice(top, like, temperature), m_(m), C_(m->contract) {
    size(m->num_nodes);
    RES_.assign(N_, 0.0), CHG_.assign(N_, 0.0), JR_.assign(m->num_jac_entries, 0.0),
        JQ_.assign(m->num_jac_entries, 0.0);
  }
  ~ContractDevice() override {
    if (inst_) C_->instance_free(inst_->p);
  }

  bool bind(std::span<const ParamSetting> settings, std::string& report) override {
    CardValues card;
    if (!readSettings(m_, params_, settings, card, report)) return false;
    auto next = std::make_unique<Card>(m_->card_size);
    next->texts = card.texts;
    C_->card_init(m_, next->blob.p);
    C_->card_set_host(next->blob.p, VAMS_HOST_DOMAIN_ERRORS, 1.0);  // a runner's evaluation
    C_->card_set_host(next->blob.p, VAMS_HOST_TEMPERATURE, T_);
    for (uint32_t i = 0; i < m_->num_params; ++i) {
      if (!card.given[i]) continue;
      if (params_[i].type == DeviceParam::String)
        C_->card_set_text(next->blob.p, i, next->texts[i].c_str());
      else
        C_->card_set(next->blob.p, i, card.values[i]);
    }
    char buf[8192] = "";
    if (C_->card_prepare(next->blob.p, buf, sizeof buf) != VAMS_CARD_OK) {
      report += translate(buf, m_);
      return false;
    }
    if (!inst_) {
      inst_ = std::make_unique<Blob>(m_->instance_size);
      C_->instance_create(m_, inst_->p);
    }
    C_->instance_set(inst_->p, m_->num_params, card.mfactor);
    C_->instance_set(inst_->p, m_->num_params + 1, T_);
    uint32_t status = ready_ ? C_->instance_rebind(inst_->p, next->blob.p, buf, sizeof buf)
                             : C_->instance_init(inst_->p, next->blob.p, m_->num_terminals, buf, sizeof buf);
    if (status != VAMS_CARD_OK) {
      report += translate(buf, m_);
      ready_ = false;
      return false;
    }
    ready_ = true;
    card_ = std::move(next);
    mf_ = card.mfactor;
    for (uint32_t i = 0; i < m_->num_params; ++i) card.values[i] = C_->card_get(card_->blob.p, i);
    described(card);
    publish();
    return true;
  }

 protected:
  void publish() override {
    if (!ready_) return;
    for (const SimParam& sp : simParams_)
      if (sp.isString)
        C_->set_simparam_text(inst_->p, sp.name.c_str(), sp.text.c_str());
      else
        C_->set_simparam(inst_->p, sp.name.c_str(), sp.value);
  }
  void evalNodes(const DevicePoint& p, const std::vector<double>& x, DeviceResult& r) override {
    const std::string where = std::isnan(p.reportTime) ? std::string(p.reportAt) : timeText(p.reportTime);
    const std::string name(p.analysisName);
    C_->set_where(inst_->p, where.c_str(), name.c_str());
    vams_sim_state sim{};
    sim.t = p.abstime;
    sim.dt = p.dt;
    sim.kind = static_cast<uint8_t>(p.analysis);
    sim.initial_step = p.initialStep;
    sim.final_step = p.finalStep;
    sim.iteration = static_cast<uint32_t>(p.iteration);
    std::fill(RES_.begin(), RES_.end(), 0.0);
    std::fill(CHG_.begin(), CHG_.end(), 0.0);
    std::fill(JR_.begin(), JR_.end(), 0.0);
    std::fill(JQ_.begin(), JQ_.end(), 0.0);
    uint32_t status = C_->eval(inst_->p, x.data(), sim, 0, RES_.data(), CHG_.data(), JR_.data(), JQ_.data());
    res_ = RES_;
    chg_ = CHG_;
    std::fill(jr_.begin(), jr_.end(), 0.0);
    std::fill(jq_.begin(), jq_.end(), 0.0);
    for (uint32_t k = 0; k < m_->num_jac_entries; ++k) {
      const vams_jacobian_entry& e = m_->jac_entries[k];
      if (e.flags & VAMS_JAC_RESIST) jr_[size_t(e.row) * N_ + e.col] = JR_[k];
      if (e.flags & VAMS_JAC_REACT) jq_[size_t(e.row) * N_ + e.col] = JQ_[k];
    }
    unscale(mf_);
    outcome(status, r);
    r.fatalCode = (status & VAMS_STATUS_FATAL2) ? 2 : 1;
    r.discontinuity = status & VAMS_STATUS_DISCONTINUITY;
    r.vetoed = status & VAMS_STATUS_VETO;
    r.boundStep = C_->bound_step(inst_->p);
    r.retryAt = C_->retry_at(inst_->p);
    r.breakpoint = C_->next_breakpoint(inst_->p, p.abstime);
    r.limited = false;
    // The bias point of an `//! analysis ac` (or noise) run without frequencies is evaluated
    // as the small-signal analysis: ac_stim is mag cos(phase) in it (the reference runner's
    // rule), where the node form has it as a small-signal source (0). Its residual and its
    // text are those of the small-signal evaluation, which computes the same values in the
    // same order (the Jacobian stays the node form's: ac_stim's own derivative along its
    // magnitude is not in it).
    if ((p.analysis == AnalysisKind::Ac || p.analysis == AnalysisKind::Noise) && m_->num_ac && m_->eval_small_signal &&
        r.failure.empty()) {
      const uint32_t U = U_;
      std::vector<double> res(U, 0.0), jac(size_t(U) * 2 * (U + 1), 0.0);
      if (C_->small_signal(inst_->p, x.data(), sim, 0.0, 2, res.data(), jac.data()) == 0) {
        for (uint32_t i = 0; i < U; ++i) res_[i] = mf_ != 1.0 && mf_ != 0.0 ? res[i] / mf_ : res[i];
        printed(r);
      }
    }
  }
  // The noise generators through the contract's noise_probe (vams_model ABI 11).
  bool noise(const DevicePoint& p, std::vector<NoiseGen>& out, std::string& why) override {
    if (m_->abi_version < 11u || !inst_) {
      why = "noise generators of a library of contract ABI " + std::to_string(m_->abi_version);
      return false;
    }
    vams_sim_state sim{};
    sim.t = p.abstime;
    sim.kind = static_cast<uint8_t>(p.analysis);
    sim.initial_step = p.initialStep;
    sim.final_step = p.finalStep;
    sim.iteration = static_cast<uint32_t>(p.iteration);
    std::vector<double> x(p.x.begin(), p.x.end());
    x.resize(U_, 0.0);
    auto probe = [&](int32_t k, double* sums, double* args) {
      return (C_->noise_probe(inst_->p, x.data(), sim, k, sums, args) & VAMS_STATUS_FATAL) == 0;
    };
    return compiledNoise(m_, probe, out, why);
  }
  void commit() override { C_->state_ctl(inst_->p, VAMS_STATE_COMMIT); }
  bool commitWaveforms() override {
    return C_->state_ctl(inst_->p, VAMS_STATE_COMMIT_WAVEFORMS) == VAMS_STATE_COMMIT_WAVEFORMS;
  }
  void keepEvents() override { C_->state_ctl(inst_->p, VAMS_STATE_KEEP_EVENTS); }
  bool holdsCrossings() const override { return top_->num_op_sites != 0; }  // (which they are it does not say)
  void restart() override {
    if (ready_) C_->init_state(inst_->p);
  }
  // What an evaluation printed, and how it ended.
  void printed(DeviceResult& r) {
    uint32_t len = 0;
    const char* t = C_->display(inst_->p, &len);
    r.text = text(t, len);
    t = C_->eval_text(inst_->p, VAMS_TEXT_DEBUG, 0, &len);
    r.debugText = text(t, len);
    r.messages.clear();
    for (uint32_t k = 0; (t = C_->eval_text(inst_->p, VAMS_TEXT_MESSAGE, k, &len)) != nullptr; ++k)
      r.messages.push_back(text(t, len));
  }
  void outcome(uint32_t status, DeviceResult& r) {
    printed(r);
    uint32_t len = 0;
    const char* t = C_->eval_text(inst_->p, VAMS_TEXT_FAILURE, 0, &len);
    r.failure = text(t, len);
    r.finish = status & VAMS_STATUS_FINISH;
    r.stop = status & VAMS_STATUS_STOP;
    r.initialFinish = status & VAMS_STATUS_NO_RUN;
    r.unknownRead = status & VAMS_STATUS_UNKNOWN;
    r.outsideDomain = status & VAMS_STATUS_DOMAIN;
    r.fatal = (status & VAMS_STATUS_FATAL) && r.failure.empty();
    r.errors = (status & VAMS_STATUS_ERROR) ? 1u : 0u;
  }
  // The contract's own small-signal evaluation (eval_small_signal: the interpreter's complex
  // tangents, the ac_stim phasors, every operator's frequency response).
  void smallSignal(const DevicePoint& p, DeviceResult& r) override {
    if (!m_->eval_small_signal) return LibraryDevice::smallSignal(p, r);
    const uint32_t U = U_;
    const std::string where = std::isnan(p.reportTime) ? std::string(p.reportAt) : timeText(p.reportTime);
    const std::string name(p.analysisName);
    C_->set_where(inst_->p, where.c_str(), name.c_str());
    vams_sim_state sim{};
    sim.t = p.abstime;
    sim.kind = static_cast<uint8_t>(p.analysis);
    sim.initial_step = p.initialStep;
    sim.final_step = p.finalStep;
    sim.iteration = static_cast<uint32_t>(p.iteration);
    std::vector<double> x(p.x.begin(), p.x.end());
    x.resize(U, 0.0);
    r.residual.assign(U, 0.0);
    r.jacobian.assign(size_t(U) * 2 * (U + 1), 0.0);
    uint32_t status =
        C_->small_signal(inst_->p, x.data(), sim, p.freq, p.smallSignal, r.residual.data(), r.jacobian.data());
    if (mf_ != 1.0 && mf_ != 0.0) {
      for (double& v : r.residual) v /= mf_;
      for (double& v : r.jacobian) v /= mf_;
    }
    outcome(status, r);
  }

 public:
  double* state(uint32_t which) { return C_->state(inst_->p, which); }
  // The instance state's first n cells (the memory variables): 0 accepted, 1 evaluated.
  std::span<double> cells(uint32_t which, uint32_t n) {
    if (!inst_) {  // before the first card: an instance to hold them (the runner binds before it evaluates)
      inst_ = std::make_unique<Blob>(m_->instance_size);
      C_->instance_create(m_, inst_->p);
    }
    double* p = state(which);
    return p ? std::span<double>(p, std::min(n, m_->num_state)) : std::span<double>();
  }

 private:
  struct Card {
    Blob blob;
    std::vector<std::string> texts;  // what card_set_text points at
    explicit Card(size_t n) : blob(n) {}
  };
  const vams_model* m_;
  const vams_contract* C_;
  std::unique_ptr<Card> card_;
  std::unique_ptr<Blob> inst_;
  bool ready_ = false;
  double mf_ = 1.0;
  std::vector<double> RES_, CHG_, JR_, JQ_;
};

// ---- OSDI 0.4 --------------------------------------------------------------------------------
// osdi_log: what the library reports, collected per evaluation (the logger has no context
// but the handle, which is the device).
void osdiLog(void* handle, const char* msg, uint32_t level);

class OsdiDevice final : public LibraryDevice {
 public:
  // The noise generators: OSDI's load_noise gives densities only, so through VerA's access
  // extension (VAMS_OSDI_NOISE_ID, vams_osdi.h) to the contract instance inside.
  bool noise(const DevicePoint& p, std::vector<NoiseGen>& out, std::string& why) override {
    auto* ext =
        static_cast<const vams_osdi_noise*>(d_->access(inst_.p, model_.p, VAMS_OSDI_NOISE_ID, VAMS_OSDI_ACCESS_NOISE));
    if (!ext || !ext->model || ext->model->abi_version < 11u || !ext->model->contract) {
      why = "noise generators of this OSDI library";
      return false;
    }
    const vams_model* m = ext->model;
    void* dev = ext->dev;
    vams_sim_state sim{};
    sim.t = p.abstime;
    sim.kind = static_cast<uint8_t>(p.analysis);
    sim.initial_step = p.initialStep;
    sim.final_step = p.finalStep;
    sim.iteration = static_cast<uint32_t>(p.iteration);
    std::vector<double> x(p.x.begin(), p.x.end());
    x.resize(U_, 0.0);
    auto probe = [&](int32_t k, double* sums, double* args) {
      return (m->contract->noise_probe(dev, x.data(), sim, k, sums, args) & VAMS_STATUS_FATAL) == 0;
    };
    return compiledNoise(m, probe, out, why);
  }
  // The tolerance of a ddt's output is an attribute of its unknown's nature (OSDI 0.4: OSDI_NATURES), where the ddt has
  // an unknown.
  bool abstolOf(std::string_view name, double& out) const override {
    if (LibraryDevice::abstolOf(name, out)) return true;
    const auto* natures = library_ ? static_cast<const char*>(dlsym(library_, "OSDI_NATURES")) : nullptr;
    const auto* attributes = library_ ? static_cast<const OsdiAttribute*>(dlsym(library_, "OSDI_ATTRIBUTES")) : nullptr;
    const auto* minor = library_ ? static_cast<const uint32_t*>(dlsym(library_, "OSDI_VERSION_MINOR")) : nullptr;
    if (!natures || !attributes || !minor || *minor != 4 || !d_->unknown_nature) return false;
    const std::string wanted = std::string(d_->name) + ":" + std::string(name);
    for (uint32_t i = 0; i < d_->num_nodes; ++i) {
      if (d_->unknown_nature[i].ref_type != NATREF_NATURE) continue;
      const OsdiNature_0_4& n = reinterpret_cast<const OsdiNature_0_4*>(natures)[d_->unknown_nature[i].index];
      if (wanted != n.name) continue;
      for (uint32_t k = 0; k < n.num_attr; ++k)
        if (const OsdiAttribute& a = attributes[n.attr_start + k];
            std::strcmp(a.name, "abstol") == 0 && a.value_type == ATTR_TYPE_REAL)
          return out = a.value.real, true;
    }
    return false;
  }
  // OSDI describes parameters and operating-point variables; a net has no description there.
  bool declMeta(std::vector<DeclMeta>& out, std::string&) const override {
    auto row = [&](const char* kind, const OsdiParamOpvar& p) {
      const std::string desc = p.description ? p.description : "", units = p.units ? p.units : "";
      if (!desc.empty() || !units.empty())
        out.push_back(DeclMeta{kind, p.name[0], desc, units, !desc.empty(), !units.empty()});
    };
    for (uint32_t i = 0; i < n_; ++i) row("parameter", d_->param_opvar[n_ + 1 + i]);
    for (uint32_t i = 0; i < d_->num_opvars; ++i) row("variable", d_->param_opvar[d_->num_params + i]);
    return true;
  }
  // OSDI has no call that ends an instance: the library frees what its instances hold
  // when it is unloaded (vams_device.c), which this device does when it ends.
  void own(void* library) { library_ = library; }
  ~OsdiDevice() override {
    d_->access(inst_.p, model_.p, VAMS_OSDI_RELEASE_ID, VAMS_OSDI_ACCESS_RELEASE);  // VerA's extension (vams_osdi.h)
    if (library_) dlclose(library_);
  }
  OsdiDevice(const OsdiDescriptor* d, const vams_model* top, const Device& like, double temperature,
             const vams_model* paramsOf, std::string* transcript)
      : LibraryDevice(top, like, temperature),
        d_(d),
        pm_(paramsOf),
        transcript_(transcript),
        model_(d->model_size),
        inst_(d->instance_size) {
    size(d->num_nodes);
    // Unknown i of the host is node i of the device; one dense matrix slot per entry.
    auto* mapping = reinterpret_cast<uint32_t*>(static_cast<char*>(inst_.p) + d->node_mapping_offset);
    for (uint32_t i = 0; i < d->num_nodes; ++i) mapping[i] = i;
    auto** resist = reinterpret_cast<double**>(static_cast<char*>(inst_.p) + d->jacobian_ptr_resist_offset);
    for (uint32_t k = 0; k < d->num_jacobian_entries; ++k) {
      const OsdiJacobianEntry& e = d->jacobian_entries[k];
      resist[k] = &jr_[size_t(e.nodes.node_1) * N_ + e.nodes.node_2];
      if (e.react_ptr_off != OSDI_NO_OFFSET)
        *reinterpret_cast<double**>(static_cast<char*>(inst_.p) + e.react_ptr_off) =
            &jq_[size_t(e.nodes.node_1) * N_ + e.nodes.node_2];
    }
    auto* idx = reinterpret_cast<uint32_t*>(static_cast<char*>(inst_.p) + d->state_idx_off);
    for (uint32_t k = 0; k < d->num_states; ++k) idx[k] = k;
    prevState_.assign(d->num_states + 1, 0.0);
    nextState_.assign(d->num_states + 1, 0.0);
    n_ = (d->num_params - 1) / 2;  // VerA 0.23's numbering: n instance parameters, $mfactor, n model parameters
  }

  bool bind(std::span<const ParamSetting> settings, std::string& report) override {
    CardValues card;
    if (!readSettings(pm_, params_, settings, card, report)) return false;
    texts_ = card.texts;
    std::memset(model_.p, 0, d_->model_size);  // a new model card: nothing given
    for (uint32_t i = 0; i < n_; ++i) {
      if (!card.given[i]) continue;
      void* slot = d_->access(nullptr, model_.p, n_ + 1 + i, ACCESS_FLAG_SET);
      if (!slot) continue;
      uint32_t type = d_->param_opvar[n_ + 1 + i].flags & PARA_TY_MASK;
      if (type == PARA_TY_STR)
        *static_cast<char**>(slot) = texts_[i].data();
      else if (type == PARA_TY_INT)
        *static_cast<int32_t*>(slot) = static_cast<int32_t>(card.values[i]);
      else
        *static_cast<double*>(slot) = card.values[i];
    }
    if (void* mf = d_->access(inst_.p, model_.p, n_, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE))
      *static_cast<double*>(mf) = card.mfactor;
    mf_ = card.mfactor;
    display_.clear(), fatal_.clear(), debug_.clear(), warnings_.clear();
    OsdiSimParas paras = simParas();
    OsdiInitInfo info{};
    d_->setup_model(this, model_.p, &paras, &info);
    bool failed = info.flags & EVAL_RET_FLAG_FATAL;
    std::free(info.errors);
    if (!failed) {
      info = OsdiInitInfo{};
      d_->setup_instance(this, inst_.p, model_.p, T_, d_->num_terminals, &paras, &info);
      failed = info.flags & EVAL_RET_FLAG_FATAL;
      std::free(info.errors);
    }
    if (failed) {
      report += translate(fatal_, pm_);
      fatal_.clear();
      return false;
    }
    std::fill(prevState_.begin(), prevState_.end(), 0.0);  // setup_instance started the device afresh
    for (uint32_t i = 0; i < n_; ++i)  // the values the device uses (access reads the instance's slot)
      if (const void* slot = d_->access(inst_.p, model_.p, i, ACCESS_FLAG_INSTANCE)) {
        uint32_t type = d_->param_opvar[i].flags & PARA_TY_MASK;
        if (type == PARA_TY_INT)
          card.values[i] = *static_cast<const int32_t*>(slot);
        else if (type == PARA_TY_REAL)
          card.values[i] = *static_cast<const double*>(slot);
      }
    described(card);
    return true;
  }

  void message(const char* msg, uint32_t level) {
    switch (level & 7u) {
      case LOG_LVL_DISPLAY: display_ += msg; break;
      case LOG_LVL_FATAL: fatal_ += msg; break;
      case LOG_LVL_DEBUG: debug_ += msg; break;
      default: warnings_.push_back(msg); break;
    }
  }

 protected:
  void publish() override {}  // OsdiSimParas go with every setup and eval
  void evalNodes(const DevicePoint& p, const std::vector<double>& x, DeviceResult& r) override {
    uint32_t flags = CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN;
    switch (p.analysis) {
      case AnalysisKind::Tran: flags |= p.dt > 0.0 ? ANALYSIS_TRAN : ANALYSIS_IC; break;
      case AnalysisKind::Ic: flags |= ANALYSIS_IC; break;
      case AnalysisKind::Nodeset: flags |= ANALYSIS_NODESET | ANALYSIS_DC; break;
      case AnalysisKind::Static: flags |= ANALYSIS_STATIC | ANALYSIS_DC; break;
      case AnalysisKind::Ac: flags |= ANALYSIS_AC; break;
      // the operating point of an ac analysis (analog3)
      case AnalysisKind::AcOp: flags |= ANALYSIS_AC | ANALYSIS_STATIC; break;
      case AnalysisKind::Noise: flags |= ANALYSIS_NOISE; break;
      case AnalysisKind::NoiseOp: flags |= ANALYSIS_NOISE | ANALYSIS_STATIC; break;
      case AnalysisKind::Dc: flags |= ANALYSIS_DC; break;
    }
    solve_ = x;
    solve_.push_back(0.0);  // never empty: a device without nodes still gets a prev_solve
    abstime_ = p.abstime;
    iteration_ = p.iteration;
    flags_ = flags;
    uint32_t ret = evalOsdi(flags);
    std::fill(res_.begin(), res_.end(), 0.0);
    std::fill(chg_.begin(), chg_.end(), 0.0);
    std::fill(jr_.begin(), jr_.end(), 0.0);
    std::fill(jq_.begin(), jq_.end(), 0.0);
    d_->load_residual_resist(inst_.p, model_.p, res_.data());
    d_->load_residual_react(inst_.p, model_.p, chg_.data());
    d_->load_jacobian_resist(inst_.p, model_.p);
    d_->load_jacobian_react(inst_.p, model_.p, 1.0);
    unscale(mf_);
    // What an accepted point printed reaches the host through osdi_log at the evaluation
    // with CALC_OP the host makes there (commit): straight into the transcript.
    r.text.clear();
    r.debugText = debug_;
    r.messages.clear();
    r.failure.clear();
    r.fatal = false;
    if (ret & EVAL_RET_FLAG_FATAL) {
      std::string why = fatal_;
      while (!why.empty() && why.back() == '\n') why.pop_back();
      std::string prefix = std::string("instance of `") + d_->name + "`: ";
      if (why.starts_with(prefix)) why = why.substr(prefix.size());
      // the model's $fatal: the point is still printed and accepted
      if (why == "the evaluation failed ($fatal)")
        r.fatal = true;
      else
        r.failure = why.empty() ? std::string("the evaluation failed") : why;
    }
    r.finish = ret & EVAL_RET_FLAG_FINISH;
    r.stop = ret & EVAL_RET_FLAG_STOP;
    r.discontinuity = false;
    // without limiting (no ENABLE_LIM), only a $discontinuity(-1) says "not converged"
    r.vetoed = (ret & EVAL_RET_FLAG_LIM) != 0;
    r.errors = 0;
    r.boundStep = INFINITY;
    if (d_->bound_step_offset != OSDI_NO_OFFSET)
      r.boundStep = *reinterpret_cast<const double*>(static_cast<const char*>(inst_.p) + d_->bound_step_offset);
    r.retryAt = NAN;
    r.breakpoint = INFINITY;
    r.limited = false;
  }
  // The accepted point: evaluated again with CALC_OP (as a simulator asks for the
  // operating-point variables there), where the library prints and commits.
  void commit() override {
    evalOsdi(flags_ | CALC_OP);
    if (transcript_) {
      *transcript_ += display_;
      for (const std::string& w : warnings_) *transcript_ += "warning: " + w;
    }
    prevState_ = nextState_;
  }
  uint32_t evalOsdi(uint32_t flags) {
    OsdiSimInfo info{};
    info.paras = simParas();
    info.abstime = abstime_;
    info.prev_solve = solve_.data();
    info.prev_state = prevState_.data();
    info.next_state = nextState_.data();
    info.flags = flags;
    display_.clear(), fatal_.clear(), debug_.clear(), warnings_.clear();
    return d_->eval(this, inst_.p, model_.p, &info);
  }
  void restart() override {
    // OSDI has no reset: the instance is set up again (a fresh start, vams_osdi.c).
    OsdiSimParas paras = simParas();
    OsdiInitInfo info{};
    d_->setup_instance(this, inst_.p, model_.p, T_, d_->num_terminals, &paras, &info);
    std::free(info.errors);
    std::fill(prevState_.begin(), prevState_.end(), 0.0);
  }

 private:
  OsdiSimParas simParas() {
    names_.clear(), vals_.clear(), namesStr_.clear(), valsStr_.clear();
    for (SimParam& sp : simParams_)
      if (sp.isString)
        namesStr_.push_back(sp.name.data()), valsStr_.push_back(sp.text.data());
      else
        names_.push_back(sp.name.data()), vals_.push_back(sp.value);
    static char iteration[] = "iteration";            // the Newton iteration of the evaluation ($simparam("iteration"))
    static char accepts[] = "vera_calc_op_accepts";   // this host marks its accepted points with CALC_OP (vams_osdi.c)
    names_.push_back(iteration), vals_.push_back(iteration_);
    names_.push_back(accepts), vals_.push_back(1.0);
    names_.push_back(nullptr), namesStr_.push_back(nullptr);
    vals_.push_back(0.0), valsStr_.push_back(nullptr);
    return OsdiSimParas{names_.data(), vals_.data(), namesStr_.data(), valsStr_.data()};
  }
  const OsdiDescriptor* d_;
  const vams_model* pm_;  // the program's model: the parameters' order and types (OSDI's are the same)
  std::string* transcript_;
  Blob model_, inst_;
  uint32_t n_ = 0;
  double mf_ = 1.0;
  std::vector<std::string> texts_;
  std::vector<double> prevState_, nextState_;
  void* library_ = nullptr;
  std::vector<double> solve_;
  double abstime_ = 0.0;
  int iteration_ = 1;
  uint32_t flags_ = 0;
  std::string display_, fatal_, debug_;
  std::vector<std::string> warnings_;
  std::vector<char*> names_, namesStr_, valsStr_;
  std::vector<double> vals_;
};

void osdiLog(void* handle, const char* msg, uint32_t level) {
  if (handle && msg) static_cast<OsdiDevice*>(handle)->message(msg, level);
}

// ---- a device of --emit=core (vams_core.h) ---------------------------------------------------
// It has numbers only, and its texts where the library has them. The reference runner has its events inside an evaluation (vams/sim/device.h): so
// where one happens (`accept` says it) the point is evaluated as the device is behind it.
class CoreDevice final : public LibraryDevice {
 public:
  CoreDevice(void* library, const vams_model* top, const Device& like, double temperature)
      : LibraryDevice(top, like, temperature),
        library_(library),
        at_(entry<const vams_core_layout>("layout")),
        linearize_(entry<vams_core_evaluate>("linearize")),
        accept_(entry<vams_core_evaluate>("accept")) {
    if (!at_) return;
    ctx_->hierName = top->name, ctx_->libraryCell = std::string("work.") + top->name;
    size(at_->unknown_count);
    card_.assign(at_->prepared_words, 0.0);
    out_.assign(at_->linearize_count, 0.0);
    state_.assign(at_->state_defaults, at_->state_defaults + at_->state_count);
    fields_.assign(at_->field_defaults, at_->field_defaults + at_->field_count);
    for (uint32_t k = 0; k < at_->field_count; ++k)
      for (size_t s = 0; s < std::size(kFields); ++s)
        if (std::string_view(at_->field_names[k]) == kFields[s]) place_[s] = k;
    watched_.assign(at_->watch_count, 0.0), levels_ = watched_, past_.resize(at_->delay_count);
  }
  bool fits() const {
    if (!at_ || at_->version != VAMS_CORE_VERSION || at_->layout_bytes != sizeof(vams_core_layout) ||
        at_->chunk_bytes != sizeof(vams_core_chunk) || N_ < U_)
      return false;
    for (uint32_t u = U_; u < N_; ++u)  // beyond the program's unknowns: derivatives alone
      if (!std::string_view(at_->unknown_names[u]).starts_with("ddt")) return false;
    return true;
  }
  bool callsLimit() const override { return at_->limits; }
  // The entry `limit`: the columns of the iterate stand before what an evaluation of the point before takes.
  bool limit(const DevicePoint& before, std::span<const double> now, std::vector<double>& to, std::string&) override {
    x_.assign(before.x.begin(), before.x.begin() + U_), field(Time, before.abstime);
    to.assign(now.begin(), now.end());
    std::vector<double*> outputs;
    for (uint32_t u = 0; u < U_; ++u) outputs.push_back(&to[u]);
    std::vector<const double*> first;
    for (uint32_t u = 0; u < U_; ++u) first.push_back(&now[u]);
    run(entry<vams_core_evaluate>("limit"), outputs, first);
    return true;
  }
  bool seed(const DevicePoint& point, std::vector<double>& to, std::vector<uint8_t>& set, std::string&) override {
    to.assign(point.x.size(), 0.0), set.assign(point.x.size(), 0);
    std::vector<double*> outputs;
    for (uint32_t u = 0; u < U_; ++u) outputs.push_back(&to[u]), set[u] = at_->seeds >> u & 1;
    const double* m = &fields_[0];
    const vams_core_chunk chunk{&m, outputs.data(), card_.data(), 0, 1, 1, nullptr, nullptr, nullptr};
    entry<vams_core_evaluate>("seed")(&chunk);
    return true;
  }
  // From the densities: what a source has in one place, by what it has in the first.
  bool noise(const DevicePoint& p, std::vector<NoiseGen>& out, std::string&) override {
    x_.assign(N_, 0.0), field(Time, p.abstime);
    std::copy_n(p.x.begin(), std::min<size_t>(p.x.size(), U_), x_.begin());
    const uint32_t n = at_->generator_count;
    std::vector<double> given(2 * size_t(n));
    std::vector<double*> outputs;
    for (double& v : given) outputs.push_back(&v);
    run(entry<vams_core_evaluate>("noise"), outputs);
    out.clear();
    for (uint32_t k = 0; k < n; ++k) {
      const vams_core_generator& g = at_->generators[k];
      NoiseGen& to = out.emplace_back();
      const bool flicker = g.kind == VAMS_CORE_FLICKER, table = g.kind >= VAMS_CORE_TABLE;
      to.kind = flicker ? "flicker" : table ? "table" : "thermal", to.name = g.name, to.source = g.first;
      to.row = place(g.row);
      to.col = g.row < unknowns_.size() && unknowns_[g.row].kind == DeviceUnknown::Flow ? to.row : place(g.return_row);
      // The density is that of what enters the row, where a potential is subtracted; the runner counts what is contributed.
      const double size = std::fabs(given[k]) / (mf_ == 0.0 ? 1.0 : mf_);
      uint32_t of = g.first;  // the first one of the source that is not silent: it has the coefficient 1
      while (of < k && (at_->generators[of].first != g.first || given[of] == 0.0)) ++of;
      to.coeff = std::copysign(given[k] == 0.0 ? 0.0 : std::sqrt(std::fabs(given[k] / given[of])), given[k]) *
                 (to.row == to.col ? -1.0 : 1.0);
      if (table) {
        auto* const knots = entry<vams_core_noise_knots>("noise_knots");
        std::vector<double> pairs(2 * size_t(knots(card_.data(), k, nullptr)));
        knots(card_.data(), k, pairs.data());
        for (size_t i = 0; i < pairs.size(); i += 2) to.points.emplace_back(pairs[i], pairs[i + 1] * size);
        to.logTable = g.kind == VAMS_CORE_TABLE_LOG;
        continue;
      }
      (flicker ? to.flicker : to.white) = size;
      to.ef = given[n + k];
    }
    return true;
  }

  bool bind(std::span<const ParamSetting> settings, std::string& report) override {
    CardValues card;
    if (!readSettings(top_, params_, settings, card, report)) return false;
    if (hasAccepted_) restart();  // (another card: another device)
    entry<vams_core_initialize>("initialize")(card_.data());
    tell("$temperature", T_);
    for (const SimParam& sp : simParams_)
      if (!sp.isString) tell(sp.name, sp.value);
    for (uint32_t i = 0; i < top_->num_params; ++i) {
      if (!card.given[i]) continue;
      const std::string_view name = params_[i].name;
      if (name.starts_with(kSimParamPrefix))
        tell(name.substr(kSimParamPrefix.size()), card.values[i]);
      else
        entry<vams_core_set>("set")(card_.data(), name.data(), name.size(), card.values[i]);
    }
    if (const uint8_t status = entry<vams_core_finish>("finish")(card_.data()); status != VAMS_CORE_OK) {
      const size_t before = report.size();
      for (uint32_t i = 0; i < top_->num_params; ++i) {
        const vams_param_info& p = top_->param_info[i];
        const double v = card.values[i];
        const bool above = p.flags & VAMS_PARAM_LO_INCLUSIVE ? v >= p.lo : v > p.lo,
                   below = p.flags & VAMS_PARAM_HI_INCLUSIVE ? v <= p.hi : v < p.hi;
        if (card.given[i] && (p.flags & VAMS_PARAM_RANGE) && !(above && below))
          report += rangeError(top_, params_, i, v);
      }
      if (report.size() == before)
        report += "error: the device refuses the card, status " + std::to_string(status) + "\n";
      return false;
    }
    entry<vams_core_prepare>("prepare")(card_.data());
    for (uint32_t i = 0; i < top_->num_params; ++i)
      entry<vams_core_value>("value")(card_.data(), params_[i].name.data(), params_[i].name.size(), &card.values[i]);
    mf_ = fields_[0] = card.mfactor;
    described(card);
    bound_ = true;
    return true;
  }

 protected:
  // The partials are straight in a delay line's `$ahead`, which is exp(-j omega td) here.
  void smallSignal(const DevicePoint& p, DeviceResult& r) override {
    if (at_->no_small_signal) return r.jacobian.clear();  // (the runner says that it cannot)
    if (at_->delay_count) {
      std::vector<double> x(N_, 0.0);
      std::copy_n(p.x.begin(), std::min<size_t>(p.x.size(), U_), x.begin());
      const double w = p.smallSignal == 1 ? 2.0 * M_PI * p.freq : 0.0;
      share_ = [w](double td) {
        return -std::sin(w * td);
      };
      evalNodes(p, x, r);
      ji_ = jr_;
      share_ = [](double) {
        return 0.0;
      };
      evalNodes(p, x, r);
      for (size_t k = 0; k < ji_.size(); ++k) ji_[k] -= jr_[k];
      if (p.smallSignal == 1)
        share_ = [w](double td) {
          return std::cos(w * td);
        };
    }
    LibraryDevice::smallSignal(p, r);
    ji_.clear(), share_ = nullptr;
  }
  void publish() override {
    if (!bound_) return;
    bool changed = false;
    for (const SimParam& sp : simParams_)
      if (!sp.isString) changed |= tell(sp.name, sp.value);
    if (changed) entry<vams_core_finish>("finish")(card_.data()), entry<vams_core_prepare>("prepare")(card_.data());
  }
  void evalNodes(const DevicePoint& p, const std::vector<double>& x, DeviceResult& r) override {
    x_ = x, field(Time, p.abstime), field(Static, p.dt > 0.0 || p.smallSignal ? 0.0 : 1.0),
    field(Final, p.finalStep ? 1.0 : 0.0), field(Analysis, static_cast<double>(p.analysis));
    r.boundStep = r.breakpoint = INFINITY;
    r.retryAt = NAN;
    uint32_t flags = 0;
    std::vector<double>
        was;  // the state that the point begins with, while it is evaluated with the one behind an event
    if (at_->watch_count || at_->jumped != VAMS_CORE_NO_STATE) {
      for (uint32_t k = 0; k < at_->delay_count; ++k) delays(p);  // (one line's input may be another's output)
      locate(p, r);
      std::vector<double> next = state_;
      flags = accepted(next);
      was = state_;
      state_ = next;
      look();
      for (uint32_t w = 0; w < at_->watch_count; ++w)
        if (const uint8_t kind = at_->watches[w].kind; kind == VAMS_CORE_UNTIL || kind == VAMS_CORE_LONGEST)
          (kind == VAMS_CORE_UNTIL ? r.breakpoint : r.boundStep) = watched_[w];
      if (at_->jumped == VAMS_CORE_NO_STATE || next[at_->jumped] == 0.0) state_ = was;
    }
    std::vector<double*> outputs;
    for (double& v : out_) outputs.push_back(&v);
    flags |= run(linearize_, outputs);
    if (!was.empty()) state_ = was;
    for (std::vector<double>* v : {&res_, &chg_, &jr_, &jq_}) std::ranges::fill(*v, 0.0);
    for (uint32_t k = 0; k < at_->linearize_count; ++k) {
      const auto [plane, row, column] = at_->outputs[k];
      if (plane == VAMS_CORE_F) res_[row] = out_[k];
      if (plane == VAMS_CORE_G) jr_[size_t(row) * N_ + column] = out_[k];
      for (uint32_t s = 0; plane >= VAMS_CORE_Q && s < at_->q_stamp_count; ++s) {
        const vams_core_stamp& to = at_->q_stamps[s];
        if (to.site == row)
          (plane == VAMS_CORE_Q ? chg_[to.row] : jq_[size_t(to.row) * N_ + column]) += to.minus ? -out_[k] : out_[k];
      }
    }
    unscale(mf_);
    r.fatal = flags & VAMS_CORE_FATAL;
    r.finish = flags & VAMS_CORE_FINISH;
    r.vetoed = flags & VAMS_CORE_LIMITED;
    r.stop = r.discontinuity = r.limited = false;
    r.errors = 0;
    r.text.clear(), r.debugText.clear(), r.messages.clear(), r.failure.clear();
    print(p, r);
  }
  void commit() override {
    vams_ctx_accept(ctx_.get());
    if (at_->watch_count) look();
    for (uint32_t k = 0; k < at_->delay_count; ++k) {  // (a point takes the place of what was there at its time)
      std::vector<std::pair<double, double>>& past = past_[k];
      const double now = fields_[place_[Time]];
      while (!past.empty() && past.back().first >= now) past.pop_back();
      past.emplace_back(now, watched_[at_->delays[k].input]);
    }
    std::vector<double> next = state_;
    accepted(next);
    state_ = next;
    if (at_->watch_count) look(), levels_ = watched_;
  }
  void restart() override {
    vams_ctx_reset(ctx_.get());
    std::copy_n(at_->state_defaults, at_->state_count, state_.begin());
    for (auto& past : past_) past.clear();
  }

 private:
  template <class T>
  T* entry(const char* name) const {
    return reinterpret_cast<T*>(
        dlsym(library_, ("vera_v" + std::to_string(VAMS_CORE_VERSION) + "_" + top_->name + "__" + name).c_str()));
  }
  // What the source prints, where the library has that (--messages): the numbers through the tasks of the reference itself.
  void print(const DevicePoint& p, DeviceResult& r) {
    const auto* all = entry<const vams_core_messages>("messages");
    if (!all) return;
    vams_step step{};
    step.abstime = p.abstime;
    vams_ctx* const ctx = ctx_.get();
    vams_ctx_begin(ctx, &step);
    ctx->reportTime = p.reportTime, ctx->reportAt = p.reportAt;
    std::vector<const double*> inputs;
    for (const std::vector<double>* v : {&x_, &fields_, &state_})
      for (const double& d : *v) inputs.push_back(&d);
    const vams_core_chunk chunk{inputs.data(), nullptr, card_.data(), 0, 1, 1, nullptr, nullptr, nullptr};
    auto* const say = entry<vams_core_say>("say");
    std::vector<double> records(say(&chunk, nullptr, 0));
    say(&chunk, records.data(), records.size());
    for (size_t at = 0; at < records.size();) {
      const auto which = static_cast<uint32_t>(records[at + 1]);
      const vams_core_message& m = all->list[which];
      const double* const numbers = &records[at] + 2;
      at += 2 + size_t(m.count);
      if ((m.when & VAMS_CORE_ONCE) && hasAccepted_) continue;
      const bool ends = m.task >= VAMS_CORE_FINISH_TEXT;
      std::vector<vams_arg> args(ends ? 0 : m.task == VAMS_CORE_FATAL_TEXT ? 2 : 1, vams_arg{});
      if (args.size() == 2) args[0].kind = VAMS_ARG_REAL, args[0].real = 1.0;  // ($fatal's own number)
      if (!ends)
        args.back().kind = VAMS_ARG_STRING, args.back().flags = VAMS_ARG_LITERAL,
        args.back().string = {m.format, std::strlen(m.format)};
      for (uint32_t k = 0; k < m.count; ++k) {
        vams_arg& a = args.emplace_back();
        a.real = numbers[k], a.integer = static_cast<int64_t>(numbers[k]);
        a.bits = m.kinds[k] & ~VAMS_CORE_TIME, a.kind = a.bits ? VAMS_ARG_INTEGER : VAMS_ARG_REAL;
        a.flags = static_cast<uint8_t>(VAMS_ARG_SIGNED | (m.kinds[k] & VAMS_CORE_TIME ? VAMS_ARG_TIME : 0));
      }
      vams_sys_task_fn* const task = ends                       ? vams_sys_control
                                     : m.task >= VAMS_CORE_INFO ? vams_sys_severity
                                                                : vams_sys_display;
      const uint32_t what = ends                          ? m.task - uint32_t(VAMS_CORE_FINISH_TEXT)
                            : m.task >= VAMS_CORE_INFO    ? m.task - uint32_t(VAMS_CORE_INFO)
                            : m.task == VAMS_CORE_MONITOR ? VAMS_MONITOR | (which + 1) << 16
                                                          : m.task;
      if (m.when & VAMS_CORE_INITIAL)
        vams_sys_initial_task(ctx, task, what, args.data(), static_cast<uint32_t>(args.size()));
      else
        task(ctx, what, args.data(), static_cast<uint32_t>(args.size()));
    }
    vams_ctx_end(ctx);
    r.text = ctx->text, r.debugText = ctx->debugText, r.messages = ctx->messages, r.errors = ctx->errors;
  }
  // An unknown by the name the runner has for the place of a generator (src/sim/noise.cpp).
  std::string place(uint32_t unknown) const {
    if (unknown >= unknowns_.size()) return "gnd";
    const DeviceUnknown& u = unknowns_[unknown];
    if (u.kind == DeviceUnknown::Potential) return exportedName(u.pos);
    return exportedName("flow(" + u.pos + (u.neg.empty() ? "" : "," + u.neg) + ")");
  }
  // A value of the simulator's; whether the card changes by it.
  bool tell(std::string_view name, double value) {
    const std::vector<double> before = card_;
    entry<vams_core_set>("set_simparam")(card_.data(), name.data(), name.size(), value);
    return std::memcmp(before.data(), card_.data(), before.size() * sizeof(double)) != 0;
  }
  // The fields that this simulator knows by name, where the device has them.
  enum Field { Time, Static, Final, Analysis };
  static constexpr const char* kFields[] = {"$abstime", "$static", "$final", "$analysis"};
  void field(Field f, double v) {
    if (place_[f] != UINT32_MAX) fields_[place_[f]] = v;
  }
  uint32_t accepted(std::vector<double>& next) {
    std::vector<double*> outputs;
    for (double& v : next) outputs.push_back(&v);
    return run(accept_, outputs);
  }
  void look() {
    std::vector<double*> outputs;
    for (double& v : watched_) outputs.push_back(&v);
    if (!outputs.empty()) run(entry<vams_core_evaluate>("watch"), outputs);
  }
  // What went into the delay lines, by straight lines between the accepted points and the present one.
  void delays(const DevicePoint& p) {
    look();
    for (uint32_t k = 0; k < at_->delay_count; ++k) {
      const vams_core_delay& line = at_->delays[k];
      const std::vector<std::pair<double, double>>& past = past_[k];
      const double at = p.abstime - watched_[line.delay];
      double was = 0.0, share = 1.0;
      if (p.dt > 0.0 && !past.empty() && watched_[line.delay] > 0.0) {
        const auto next = std::ranges::lower_bound(past, at, {}, &std::pair<double, double>::first);
        if (at <= past.front().first) {
          was = past.front().second, share = 0.0;
        } else if (next == past.end()) {
          const double f = (at - past.back().first) / (p.abstime - past.back().first);
          was = (1.0 - f) * past.back().second, share = f;
        } else {
          const auto [t0, v0] = next[-1];
          was = v0 + (next->first > t0 ? (at - t0) / (next->first - t0) : 1.0) * (next->second - v0), share = 0.0;
        }
      }
      if (share_) share = share_(watched_[line.delay]), was = (1.0 - share) * watched_[line.input];
      fields_[line.delayed] = was, fields_[line.ahead] = share;
    }
  }
  // A level that was passed too far before this point, by the tolerances of the source or the runner's: when to look for it
  // (locateCrossing, src/sim/analog_ops.cpp).
  void locate(const DevicePoint& p, DeviceResult& r) {
    look();
    if (!(p.dt > 0.0) || p.analysis != AnalysisKind::Tran) return;
    for (uint32_t w = 0; w < at_->watch_count; ++w) {
      const vams_core_watch& level = at_->watches[w];
      if (level.kind != VAMS_CORE_LEVEL || !(watched_[w] >= 0.0) || watched_[w] == levels_[w]) continue;
      double time = 0.0, value = 0.0;
      bool named = false;
      for (uint32_t t = 0; t < at_->watch_count; ++t)
        if (at_->watches[t].site == level.site && at_->watches[t].kind == VAMS_CORE_TIME_TOLERANCE)
          time = watched_[t], named = true;
        else if (at_->watches[t].site == level.site && at_->watches[t].kind == VAMS_CORE_VALUE_TOLERANCE)
          value = watched_[t], named = true;
      if (!named) time = p.eventTol;
      const double at = (p.abstime - p.dt) + levels_[w] / (levels_[w] - watched_[w]) * p.dt;
      if (!(time > 0.0 && p.abstime - at > time) && !(value > 0.0 && watched_[w] > value)) continue;
      double d = time > 0.0 ? time : p.abstime - at;
      if (value > 0.0) d = std::min(d, value * p.dt / std::fabs(watched_[w] - levels_[w]));
      const double when = at + d / 2.0;
      r.retryAt = std::isnan(r.retryAt) ? when : std::min(r.retryAt, when);
    }
  }
  uint32_t run(vams_core_evaluate* what, const std::vector<double*>& outputs, std::vector<const double*> inputs = {}) {
    for (const double& v : x_) inputs.push_back(&v);
    for (const double& v : fields_) inputs.push_back(&v);
    for (const double& v : state_) inputs.push_back(&v);
    const vams_core_chunk chunk{inputs.data(), outputs.data(), card_.data(), 0, 1, 1, nullptr, nullptr, nullptr};
    return what(&chunk);
  }
  void* library_;
  const vams_core_layout* at_;
  vams_core_evaluate *linearize_, *accept_;
  std::vector<double> card_, x_, out_, state_, fields_, watched_,
      levels_;                                                // levels_: what was watched at the last accepted point
  std::vector<std::vector<std::pair<double, double>>> past_;  // per delay line (time, input)
  uint32_t place_[std::size(kFields)] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
  std::unique_ptr<vams_ctx, void (*)(vams_ctx*)> ctx_{vams_ctx_new(), vams_ctx_free};
  std::function<double(double)> share_;  // in a small signal: a part of the gain of a delay line, by its delay
  double mf_ = 1.0;
  bool bound_ = false;
};

// The library stays loaded for the life of the program (its descriptors are referenced).
void* load(const std::string& path, std::string& err) {
  void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    const char* why = dlerror();
    err = why ? why : "cannot load";
  }
  return h;
}

// The library's model must have the program's unknowns: the same nets and flows.
bool sameShape(const vams_model* a, uint32_t nets, uint32_t flows, const char* const* names, std::string& err) {
  if (a->num_nets != nets || a->num_flows != flows) {
    err = "the library's model of `" + std::string(a->name) + "` has " + std::to_string(a->num_nets) + " nets and " +
          std::to_string(a->num_flows) + " branch flows, the program's " + std::to_string(nets) + " and " +
          std::to_string(flows);
    return false;
  }
  for (uint32_t i = 0; i < nets; ++i)
    if (std::strcmp(a->net_names[i], names[i]) != 0) {
      err = "net " + std::to_string(i) + " of the library's model is `" + a->net_names[i] + "`, the program's `" +
            names[i] + "`";
      return false;
    }
  return true;
}

// The memory cells of a contract device: what the digital half of a split design reads
// and drives (vams_contract.state, ABI 9).
class ContractCells final : public AnalogCells {
 public:
  ContractCells(ContractDevice& d, uint32_t n) : d_(d), n_(n) {}
  std::span<double> accepted() override { return d_.cells(0, n_); }
  std::span<const double> evaluated() override { return d_.cells(1, n_); }
  std::string text(const MixedLinks::Link& l, bool accepted) override {
    return compiledText(d_.cells(accepted ? 0 : 1, UINT32_MAX), l);
  }
  void setText(const MixedLinks::Link& l, std::string_view text) override {
    setCompiledText(d_.cells(0, UINT32_MAX), l, text);
  }
  vams_ctx* context() override { return d_.cells(0, 0), reinterpret_cast<vams_ctx*>(d_.state(2)); }

 private:
  ContractDevice& d_;
  uint32_t n_;
};

}  // namespace

const vams_mixed* libraryMixed(const std::string& spec, std::string& err) {
  if (!spec.starts_with("lib:")) {
    err = "a split mixed-signal design has no OSDI route (an OSDI device is analog only)";
    return nullptr;
  }
  void* h = load(spec.substr(4), err);
  if (!h) return nullptr;
  auto* mx = static_cast<const vams_mixed*>(dlsym(h, "vams_library_mixed"));
  if (!mx) err = "the library has no digital half (vams_library_mixed): not built from this split design";
  return mx;
}

std::unique_ptr<AnalogCells> libraryCells(Device& device, uint32_t n) {
  auto* d = dynamic_cast<ContractDevice*>(&device);
  if (!d) return nullptr;
  return std::make_unique<ContractCells>(*d, n);
}

std::unique_ptr<Device> openLibraryDevice(const std::string& spec, const vams_model* top, const Device& like,
                                          double temperature, std::string* transcript, std::string& err) {
  size_t colon = spec.find(':');
  std::string kind = colon == std::string::npos ? std::string() : spec.substr(0, colon),
              path = colon == std::string::npos ? spec : spec.substr(colon + 1);
  if (kind != "lib" && kind != "osdi" && kind != "core") {
    err = "expected lib:PATH, osdi:PATH or core:PATH";
    return nullptr;
  }
  void* h = load(path, err);
  if (!h) return nullptr;
  if (kind == "core") {
    auto device = std::make_unique<CoreDevice>(h, top, like, temperature);
    if (device->fits()) return device;
    err = std::string("no device `") + top->name + "` of `vera --emit=core --testbench-device`, or of another version";
    return nullptr;
  }
  if (kind == "lib") {
    auto* models = static_cast<const vams_model* const*>(dlsym(h, "vams_models"));
    auto* count = static_cast<const uint32_t*>(dlsym(h, "vams_model_count"));
    if (!models || !count) {
      err = "no vams_models table (not a library built by vera --emit=shared)";
      return nullptr;
    }
    for (uint32_t k = 0; k < *count; ++k) {
      const vams_model* m = models[k];
      if (std::strcmp(m->name, top->name) != 0) continue;
      if (!vams_contract_compatible(m) || !m->contract) {
        err = std::string("the library's model `") + m->name + "` has contract " +
              (m->abi_version >= 5 && m->version ? m->version : "(none)") + ", this program expects " +
              VAMS_CONTRACT_VERSION;
        return nullptr;
      }
      if (!m->eval_nodes) {
        err = std::string("the library's model `") + m->name +
              "` has no node form: " + (m->node_form_missing ? m->node_form_missing : "");
        return nullptr;
      }
      if (!sameShape(m, top->num_nets, top->num_flows, top->net_names, err)) return nullptr;
      return std::make_unique<ContractDevice>(m, top, like, temperature);
    }
    err = std::string("the library has no model `") + top->name + "`";
    return nullptr;
  }
  auto* major = static_cast<const uint32_t*>(dlsym(h, "OSDI_VERSION_MAJOR"));
  auto* minor = static_cast<const uint32_t*>(dlsym(h, "OSDI_VERSION_MINOR"));
  auto* num = static_cast<const uint32_t*>(dlsym(h, "OSDI_NUM_DESCRIPTORS"));
  auto* size = static_cast<const uint32_t*>(dlsym(h, "OSDI_DESCRIPTOR_SIZE"));
  auto* descriptors = static_cast<const char*>(dlsym(h, "OSDI_DESCRIPTORS"));
  auto* logger = static_cast<osdi_log_ptr*>(dlsym(h, "osdi_log"));
  if (!major || !minor || !num || !size || !descriptors) {
    err = "not an OSDI library (OSDI_VERSION_MAJOR, ..., OSDI_DESCRIPTORS)";
    return nullptr;
  }
  if (*major != 0 || *minor != 4 || *size < sizeof(OsdiDescriptor)) {
    err = "OSDI " + std::to_string(*major) + "." + std::to_string(*minor) + " with descriptors of " +
          std::to_string(*size) + " bytes; this host reads 0.4";
    return nullptr;
  }
  if (logger) *logger = osdiLog;
  for (uint32_t k = 0; k < *num; ++k) {
    auto* d = reinterpret_cast<const OsdiDescriptor*>(descriptors + size_t(k) * *size);
    if (std::strcmp(d->name, top->name) != 0) continue;
    if (d->num_params != 2 * top->num_params + 1) {
      err = "the OSDI device `" + std::string(d->name) + "` has " + std::to_string(d->num_params) +
            " parameter ids; the program's model has " + std::to_string(top->num_params) + " parameters";
      return nullptr;
    }
    if (d->num_nodes < top->num_nets + top->num_flows) {
      err = "the OSDI device `" + std::string(d->name) + "` has " + std::to_string(d->num_nodes) +
            " nodes, fewer than the program's unknowns";
      return nullptr;
    }
    for (uint32_t i = 0; i < top->num_nets; ++i)
      if (std::strcmp(d->nodes[i].name, top->net_names[i]) != 0) {
        err = "node " + std::to_string(i) + " of the OSDI device is `" + d->nodes[i].name + "`, the program's net `" +
              top->net_names[i] + "`";
        return nullptr;
      }
    auto device = std::make_unique<OsdiDevice>(d, top, like, temperature, top, transcript);
    device->own(h);
    return device;
  }
  err = std::string("the OSDI library has no device `") + top->name + "`";
  return nullptr;
}

}  // namespace vams::tb
