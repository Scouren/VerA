// libvamstb: the testbench of an executable built by `vera --emit=exe` from a source
// with `//!` lines. The program runs that testbench on its compiled top model with the
// reference runner of the run-time library (vams/sim/runner.h, part of vamssim), so it
// prints what `vera --run` prints: the same runner, a compiled device instead of the
// interpreter.
//
// CompiledDevice is the device interface (vams/sim/device.h) over a vams_model's point
// form (eval_point, runtime/vams_model.h) and the run-time library's environment
// (vams_env): one context, two states per operator site, the instance state.
//
// Only the standard library, vamssim and the two runtime headers: no compiler code.
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

#include <memory>
#include <span>

#include "vams/sim/context.h"
#include "vams/sim/device.h"
#include "vams/sim/mixed.h"
#include "vams/sim/runner.h"
#include "vams/sim/structures.h"
#include "vams/sim/testbench.h"
#include "vams/sim/transcript.h"
#include "vams_model.h"
#include "vams_sim.h"
#include "vams_tb_device.h"

namespace vams::tb {

bool readSettings(const vams_model* m, std::span<const DeviceParam> params, std::span<const ParamSetting> settings,
                  CardValues& card, std::string& report) {
  const uint32_t n = m->num_params;
  card.values.assign(m->param_defaults, m->param_defaults + n);
  card.texts.assign(n, std::string());
  card.given.assign(n + 1, 0);
  card.mfactor = 1.0;
  for (const ParamSetting& s : settings)
    if (s.name == "$mfactor") card.mfactor = s.value;  // through `aliasparam m = $mfactor` (AmirDevice::bind)
  for (const ParamSetting& s : settings)
    for (uint32_t i = 0; i < n; ++i) {
      if (s.name != m->param_names[i]) continue;
      if (s.isString != (params[i].type == DeviceParam::String)) {
        report += "error: parameter `" + s.name + "` takes " +
                  (params[i].type == DeviceParam::String ? "a string" : "a number") + "\n";
        return false;
      }
      if (s.isString)
        card.texts[i] = s.text;
      else if (isLongParam(m, i))
        card.values[i] = s.value;  // the number (the adapters take its bits: longBits)
      // a whole number keeps its low 32 bits; a fraction is rounded, saturating
      else if (params[i].type == DeviceParam::Integer)
        card.values[i] =
            s.value == std::trunc(s.value) && std::fabs(s.value) < 9.2e18
                ? static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(static_cast<int64_t>(s.value))))
            : std::isnan(s.value) ? 0.0
                                  : std::clamp(std::round(s.value), -2147483648.0, 2147483647.0);
      else
        card.values[i] = s.value;
      card.given[i] = 1;
    }
  return true;
}

std::string rangeError(const vams_model* m, std::span<const DeviceParam> params, uint32_t i, double v) {
  const vams_param_info& r = m->param_info[i];
  std::string shown =
      params[i].type == DeviceParam::Integer ? std::to_string(static_cast<long long>(v)) : formatShortest(v);
  const std::string what =
      "error[VA0403]: value " + shown + " of parameter `" + params[i].name + "` is outside its declared range";
  if (!(r.flags & VAMS_PARAM_RANGE)) return what + "\n";  // `exclude` alone, or a bound that the card decides
  return what + " " + ((r.flags & VAMS_PARAM_LO_INCLUSIVE) ? "[" : "(") + formatShortest(r.lo) + ":" +
         formatShortest(r.hi) + ((r.flags & VAMS_PARAM_HI_INCLUSIVE) ? "]" : ")") + "\n";
}

// As AmirDevice::noise (src/run/amir_device.cpp) computes the values: the coefficient of a
// generator is what its branch's contributions change by when its source is probed.
bool compiledNoise(const vams_model* m, const std::function<bool(int32_t, double*, double*)>& probe,
                   std::vector<NoiseGen>& out, std::string& why) {
  out.clear();
  if (m->num_noise_gens == 0) return true;  // no noise call reaches a branch
  if (!m->eval_noise) {
    why = "noise generators of a compiled model without a point form";
    return false;
  }
  const uint32_t K = m->num_noise_keys, S = m->num_noise_sites, C = m->num_noise_cells;
  struct Run {
    std::vector<double> sums, args;
    std::vector<std::string> texts;  // per cell: a string argument's text (read before the next run)
  };
  auto run = [&](int32_t k, Run& r) {
    r.sums.assign(K ? K : 1, 0.0);
    r.args.assign(2 * size_t(C) + 1, 0.0);
    if (!probe(k, r.sums.data(), r.args.data())) return false;
    r.texts.assign(C, std::string());
    for (uint32_t s = 0; s < S; ++s) {
      const vams_noise_site& site = m->noise_sites[s];
      for (uint32_t c = 0; c < site.num_cells; ++c) {
        if (!site.is_string || !site.is_string[c]) continue;
        size_t at = 2 * size_t(site.first_cell + c);
        uint64_t bits;
        std::memcpy(&bits, &r.args[at], sizeof bits);
        const char* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(bits));
        size_t len = static_cast<size_t>(r.args[at + 1]);
        r.texts[site.first_cell + c] = p ? std::string(p, len) : std::string();
      }
    }
    return true;
  };
  Run base;
  std::vector<Run> probed(S);
  bool ok = run(-1, base);
  for (uint32_t k = 0; ok && k < S; ++k) ok = run(static_cast<int32_t>(k), probed[k]);
  if (!ok) {
    why = "an evaluation at the operating point";
    return false;
  }
  for (uint32_t i = 0; i < m->num_noise_gens; ++i) {
    const vams_noise_gen& gi = m->noise_gens[i];
    const vams_noise_site& site = m->noise_sites[gi.source];
    const Run& r = probed[gi.source];
    auto num = [&](uint32_t a) {
      return a < site.num_cells ? r.args[2 * size_t(site.first_cell + a)] : 0.0;
    };
    auto text = [&](uint32_t a) {
      return a < site.num_cells ? r.texts[site.first_cell + a] : std::string();
    };
    auto isString = [&](uint32_t a) {
      return a < site.num_cells && site.is_string && site.is_string[a];
    };
    NoiseGen g;
    g.coeff = r.sums[gi.key] - base.sums[gi.key];
    double c2 = g.coeff * g.coeff;
    g.row = gi.row;
    g.col = gi.col;
    g.source = gi.source;
    // (name, file | f0, p0, f1, p1, ...)
    if (site.kind == VAMS_NOISE_SITE_TABLE || site.kind == VAMS_NOISE_SITE_TABLE_LOG) {
      g.kind = "table";
      g.name = text(0);
      g.logTable = site.kind == VAMS_NOISE_SITE_TABLE_LOG;
      std::vector<std::pair<double, double>> points;
      if (site.num_cells == 2 && isString(1)) {
        if (!readNoiseTable(text(1), points, why)) return false;
      } else {
        for (uint32_t a = 1; a + 1 < site.num_cells; a += 2) points.emplace_back(num(a), num(a + 1));
      }
      std::ranges::sort(points, {}, &std::pair<double, double>::first);
      for (auto& pt : points) pt.second *= c2;
      g.points = std::move(points);
    } else if (site.kind == VAMS_NOISE_SITE_FLICKER) {  // (power, exponent [, name])
      g.kind = "flicker";
      g.flicker = c2 * num(0);
      g.ef = num(1);
      g.name = site.num_cells > 2 ? text(2) : std::string();
    } else {  // (power [, name])
      g.kind = "thermal";
      g.white = c2 * num(0);
      g.name = site.num_cells > 1 ? text(1) : std::string();
    }
    out.push_back(std::move(g));
  }
  return true;
}

}  // namespace vams::tb

namespace {

using namespace vams;

vams_str view(const std::string& s) {
  return vams_str{s.data(), s.size()};
}

class CompiledDevice final : public Device {
 public:
  CompiledDevice(const vams_model* m, const vams_testbench* tb) : m_(m), tb_(tb), U_(m->num_nets + m->num_flows) {
    for (uint32_t i = 0; i < U_; ++i) {
      DeviceUnknown u;
      if (i < m->num_nets) {
        u.kind = DeviceUnknown::Potential;
        u.name = u.pos = m->net_names[i];
      } else {
        const vams_flow& f = m->flows[i - m->num_nets];
        u.kind = DeviceUnknown::Flow;
        u.name = m->node_names ? m->node_names[i] : "";
        if (f.pos >= 0) u.pos = m->net_names[f.pos];
        if (f.neg >= 0) u.neg = m->net_names[f.neg];
      }
      u.abstol = tb->abstol ? tb->abstol[i] : 0.0;
      if (tb->unknown_names)
        u.name = tb->unknown_names[3 * i], u.pos = tb->unknown_names[3 * i + 1], u.neg = tb->unknown_names[3 * i + 2];
      if (tb->nodeset && !std::isnan(tb->nodeset[i])) u.hasNodeset = true, u.nodeset = tb->nodeset[i];
      unknowns_.push_back(std::move(u));
    }
    for (uint32_t i = 0; i < m->num_params; ++i) {
      DeviceParam p;
      p.name = m->param_names[i];
      uint32_t f = m->param_info ? m->param_info[i].flags : 0u;
      p.type = (f & VAMS_PARAM_STRING)                        ? DeviceParam::String
               : (f & (VAMS_PARAM_INTEGER | VAMS_PARAM_LONG)) ? DeviceParam::Integer
                                                              : DeviceParam::Real;
      p.local = (f & VAMS_PARAM_LOCAL) != 0;
      p.defaultValue = p.value = (f & VAMS_PARAM_LONG) ? tb::longNumber(m->param_defaults[i]) : m->param_defaults[i];
      if (m->param_text_defaults && m->param_text_defaults[i]) p.defaultText = p.text = m->param_text_defaults[i];
      params_.push_back(std::move(p));
    }
    for (uint32_t i = 0; i < tb->num_aliases; ++i) {  // after the parameters, as AmirDevice lists them
      DeviceParam p;
      p.name = tb->alias_names[i];
      p.aliasOf = tb->alias_targets[i];
      for (const DeviceParam& q : params_)
        if (q.name == p.aliasOf) p.type = q.type, p.defaultValue = p.value = q.defaultValue;
      params_.push_back(std::move(p));
    }
    P_.assign(m->param_defaults, m->param_defaults + m->num_params);
    given_.assign(m->num_params + 1, 0);
    prev_.assign(m->point_num_state + 1, 0.0);
    if (m->state_init) std::copy_n(m->state_init, m->point_num_state, prev_.begin());
    next_ = prev_;
    acc_.assign(m->num_op_sites, vams_op_state{});
    nextOps_.assign(m->num_op_sites, vams_op_state{});
    for (uint32_t k = 0; k < tb->num_charges; ++k)
      sites_.push_back(ChargeSite{static_cast<ChargeSite::Kind>(tb->charge_sites[2 * k]), tb->charge_sites[2 * k + 1],
                                  tb->charge_abstol[k]});
    ctx_ = vams_ctx_new();
    std::string cell = std::string("work.") + m->name;
    vams_ctx_set_names(ctx_, vams_str{m->name, std::strlen(m->name)}, view(cell));
    env_.step = &step_;
    env_.ctx = ctx_;
    env_.op_acc = acc_.data();
    env_.op_next = nextOps_.data();
    env_.param_given = given_.data();
    env_.mfactor = 1.0;
    env_.domain_errors = 1;  // a runner's evaluation (vams_sys_domain_error)
    env_.analog_initial = 1;
    text_.assign(m->num_params, std::string());
    for (uint32_t i = 0; i < m->num_params; ++i)
      if (m->param_text_defaults && m->param_text_defaults[i]) text_[i] = m->param_text_defaults[i];
    for (const std::string& t : text_) textPtr_.push_back(t.c_str());
    env_.param_text = textPtr_.data();
  }
  ~CompiledDevice() override {
    for (auto* v : {&acc_, &nextOps_})
      for (vams_op_state& s : *v) vams_op_state_free(&s);
    vams_ctx_free(ctx_);
  }

  std::string_view moduleName() const override { return m_->name; }
  std::span<const DeviceUnknown> unknowns() const override { return unknowns_; }
  std::span<const DeviceParam> params() const override { return params_; }
  bool abstolOf(std::string_view name, double& out) const override {
    return tb::modelDdtAbstol(m_, name, out) || Device::abstolOf(name, out);
  }
  bool callsLimit() const override { return m_->num_limits != 0; }
  bool declMeta(std::vector<DeclMeta>& out, std::string&) const override {
    tb::modelDeclMeta(m_, out);
    return true;
  }

  // The card: the defaults, then the settings. With the module's parameter set-up code
  // (vams_model.param_setup) the defaults that depend on other parameters are evaluated
  // again and the ranges checked, as the interpreter's device does it; without, a card
  // the compiler bound (its dependent defaults evaluated) is used when the settings are
  // exactly its own, and other dependent defaults keep their default-card values.
  bool bind(std::span<const ParamSetting> settings, std::string& report) override {
    const uint32_t n = m_->num_params;
    tb::CardValues card;
    if (!tb::readSettings(m_, params_, settings, card, report)) return false;
    std::vector<double> values = std::move(card.values);
    std::vector<std::string> texts = std::move(card.texts);
    std::vector<uint8_t> given = std::move(card.given);
    for (uint32_t i = 0; i < n; ++i)
      if (given[i] && tb::isLongParam(m_, i)) values[i] = tb::longBits(values[i]);
    env_.mfactor = card.mfactor;
    std::vector<std::string> outText(n);
    if (m_->param_setup) {
      std::vector<const char*> inText(n, nullptr), out(n, nullptr);
      for (uint32_t i = 0; i < n; ++i) {
        if (given[i] && params_[i].type == DeviceParam::String) inText[i] = texts[i].c_str();
        out[i] = m_->param_text_defaults ? m_->param_text_defaults[i] : nullptr;
      }
      std::vector<double> result(m_->param_defaults, m_->param_defaults + n);
      std::vector<uint8_t> refused(n + 1, 0);
      if (m_->param_setup(values.data(), inText.data(), given.data(), result.data(), out.data(), refused.data()) != 0) {
        report += std::string("error: the parameters of module `") + m_->name + "` cannot be evaluated\n";
        return false;
      }
      bool ok = true;
      for (uint32_t i = 0; i < n; ++i) {
        if (!refused[i]) continue;
        report += rangeError(i, tb::isLongParam(m_, i) ? tb::longNumber(result[i]) : result[i]);
        ok = false;
      }
      if (!ok) return false;
      values = result;
      for (uint32_t i = 0; i < n; ++i) outText[i] = out[i] ? out[i] : "";
    } else {
      // A card the compiler bound: its values, dependent defaults included.
      const double* bound = nullptr;
      for (uint32_t k = 0, at = 0; k < tb_->num_cards; at += tb_->card_settings[k], ++k) {
        bool same = tb_->card_settings[k] == settings.size();
        for (uint32_t j = 0; same && j < settings.size(); ++j)
          same = !settings[j].isString && settings[j].name == tb_->card_setting_names[at + j] &&
                 settings[j].value == tb_->card_setting_values[at + j];
        if (same) bound = tb_->card_values + size_t(k) * n;
      }
      if (bound) {
        values.assign(bound, bound + n);  // numbers, as the interpreter's device reports them
        for (uint32_t i = 0; i < n; ++i)
          if (tb::isLongParam(m_, i)) values[i] = tb::longBits(values[i]);
      }
      bool ok = true;
      for (uint32_t i = 0; i < n; ++i) {
        outText[i] = given[i]                                                ? texts[i]
                     : m_->param_text_defaults && m_->param_text_defaults[i] ? m_->param_text_defaults[i]
                                                                             : "";
        if (!m_->param_info || !(m_->param_info[i].flags & VAMS_PARAM_RANGE) || params_[i].type == DeviceParam::String)
          continue;
        const vams_param_info& r = m_->param_info[i];
        double v = tb::isLongParam(m_, i) ? tb::longNumber(values[i]) : values[i];
        bool lo = (r.flags & VAMS_PARAM_LO_INCLUSIVE) ? v >= r.lo : v > r.lo,
             hi = (r.flags & VAMS_PARAM_HI_INCLUSIVE) ? v <= r.hi : v < r.hi;
        if (lo && hi) continue;
        report += rangeError(i, v);
        ok = false;
      }
      if (!ok) return false;
    }
    P_ = values;
    given_ = given;
    env_.domain_errors = 1;   // a runner's evaluation (vams_sys_domain_error)
    env_.analog_initial = 1;  // a new card runs the analog initial blocks again (LRM 5.2.1; AmirDevice::bind)
    text_ = outText;
    textPtr_.assign(n, nullptr);
    for (uint32_t i = 0; i < n; ++i) textPtr_[i] = text_[i].c_str();
    env_.param_given = given_.data();
    env_.param_text = textPtr_.data();
    for (uint32_t i = 0; i < n; ++i) {
      params_[i].value = tb::isLongParam(m_, i) ? tb::longNumber(values[i]) : values[i];
      params_[i].text = text_[i];
      params_[i].given = given[i] != 0;
    }
    return true;
  }
  std::string rangeError(uint32_t i, double v) const { return tb::rangeError(m_, params_, i, v); }

  void setSimParams(std::span<const SimParam> table) override {
    vams_ctx_clear_simparams(ctx_);
    for (const SimParam& sp : table) {
      if (sp.isString)
        vams_ctx_set_simparam_str(ctx_, view(sp.name), view(sp.text));
      else
        vams_ctx_set_simparam(ctx_, view(sp.name), sp.value);
    }
  }

  void setStep(const DevicePoint& p) {
    step_.abstime = p.abstime;
    step_.dt = p.dt;
    step_.t_accepted = tAccepted_;
    step_.temperature = p.temperature;
    step_.has_accepted = hasAccepted_;
    step_.initial_step = p.initialStep;
    step_.final_step = p.finalStep;
    step_.analysis = static_cast<uint8_t>(p.analysis);
    step_.iteration = p.iteration;
    step_.event_dt = restart_ ? p.abstime - tAccepted_ : 0.0;
    step_.int_dt = p.dtInt;
    step_.event_tol = p.eventTol;
    step_.afresh = p.afresh;
  }

  void eval(const DevicePoint& p, DeviceResult& r) override {
    setStep(p);
    ctx_->reportAt = p.reportAt;
    ctx_->reportTime = p.reportTime;
    vams_ctx_set_analysis_name(ctx_, vams_str{p.analysisName.data(), p.analysisName.size()});
    // an ac analysis: complex tangents (vams_model.h)
    const bool ss = p.smallSignal != 0 && p.tangents && m_->eval_small_signal;
    r.residual.resize(U_);  // the kernel clears both
    const size_t elements = size_t(U_) * (ss ? 2 * (U_ + 1) : U_);
    const bool keeps = !ss || tb_->small_signal_cells;  // the kernel clears what it wrote, no more
    if ((keeps && r.jacobianOf != this) || r.jacobian.size() != elements) r.jacobian.assign(elements, 0.0);
    r.jacobianOf = keeps ? this : nullptr;
    x_.assign(p.x.begin(), p.x.end());
    x_.resize(U_, 0.0);
    env_.index_name = nullptr;
    env_.retry_at = NAN;  // a kernel without operators leaves them as they are
    env_.breakpoint = INFINITY;
    uint32_t status;
    if (ss) {  // the state is read, not changed: the operator sites and the memory cells to scratch copies
      std::vector<vams_op_state> keep(nextOps_.size(), vams_op_state{});
      for (size_t k = 0; k < keep.size(); ++k) vams_op_state_copy(&keep[k], &nextOps_[k]);
      std::vector<double> scratch(next_.size() + 1, 0.0);
      status = m_->eval_small_signal(x_.data(), P_.data(), pointCache(p.temperature), p.temperature, p.abstime,
                                     2.0 * M_PI * p.freq, p.smallSignal | (keeps ? VAMS_SMALL_JACOBIAN_KEPT : 0u),
                                     prev_.data(), scratch.data(), r.residual.data(), r.jacobian.data(), &env_);
      for (size_t k = 0; k < keep.size(); ++k) {
        vams_op_state_copy(&nextOps_[k], &keep[k]);
        vams_op_state_free(&keep[k]);
      }
    } else {
      status = m_->eval_point(x_.data(), P_.data(), pointCache(p.temperature), p.temperature, p.abstime,
                              p.dtInt > 0.0 ? p.dtInt : p.dt, VAMS_POINT_JACOBIAN_KEPT, prev_.data(), next_.data(),
                              r.residual.data(), r.jacobian.data(), &env_);
    }
    if (!p.tangents || (p.smallSignal && !ss)) r.jacobian.clear();  // no small-signal evaluation: the runner says so
    r.messages.clear();
    r.failure.clear();
    takeOutcome(*ctx_, r);
    if (status & VAMS_STATUS_UNSETTLED)
      r.messages.push_back("a branch flow that is read depends on itself: its value did not settle in 8 passes");
    r.retryAt = env_.retry_at;
    r.breakpoint = env_.breakpoint;
    r.limited = false;
    if (status & (VAMS_STATUS_RUNAWAY | VAMS_STATUS_INDEX)) r.outsideDomain = false;
    if ((status & VAMS_STATUS_RUNAWAY) && r.failure.empty())
      r.failure = "evaluation did not finish within 200000000 instructions (a loop that never ends?)";
    if ((status & VAMS_STATUS_INDEX) && r.failure.empty())  // the interpreter's words
      r.failure = env_.index_name ? "index " + std::to_string(static_cast<long long>(env_.index_value)) +
                                        " is outside array `" + env_.index_name + "`"
                                  : std::string("an array index is outside its variable");
    if (!ss) tEval_ = p.abstime;
  }

  std::span<const uint32_t> jacobianCells() const override {
    const uint32_t* cells = tb_->jacobian_cells;
    return cells ? std::span<const uint32_t>(cells + 1, *cells) : std::span<const uint32_t>();
  }

  std::span<const uint32_t> smallSignalCells() const override {
    const uint32_t* cells = tb_->small_signal_cells;
    return cells ? std::span<const uint32_t>(cells + 1, *cells) : std::span<const uint32_t>();
  }

  bool noise(const DevicePoint& p, std::vector<NoiseGen>& out, std::string& why) override {
    setStep(p);
    std::vector<double> x(p.x.begin(), p.x.end());
    x.resize(U_, 0.0);
    std::vector<double> res(U_ + 1, 0.0), jac(size_t(U_) * U_ + 1, 0.0), scratch(next_.size() + 1, 0.0);
    auto probe = [&](int32_t k, double* sums, double* args) {
      env_.index_name = nullptr;
      env_.retry_at = NAN;
      env_.breakpoint = INFINITY;
      uint32_t status = m_->eval_noise(x.data(), P_.data(), p.temperature, p.abstime, p.dt, 0, prev_.data(),
                                       scratch.data(), res.data(), jac.data(), &env_, k, sums, args);
      return !(status & (VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY)) && vams_ctx_failure(ctx_).len == 0;
    };
    std::vector<vams_op_state> keep(nextOps_.size(), vams_op_state{});  // the operator sites are read, not changed
    for (size_t k = 0; k < keep.size(); ++k) vams_op_state_copy(&keep[k], &nextOps_[k]);
    bool ok = tb::compiledNoise(m_, probe, out, why);
    for (size_t k = 0; k < keep.size(); ++k) {
      vams_op_state_copy(&nextOps_[k], &keep[k]);
      vams_op_state_free(&keep[k]);
    }
    return ok;
  }

  void accept() override {
    env_.analog_initial = 0;
    prev_ = next_;
    for (size_t k = 0; k < acc_.size(); ++k) vams_op_state_copy(&acc_[k], &nextOps_[k]);
    vams_ctx_accept(ctx_);
    tAccepted_ = tEval_;
    hasAccepted_ = true;
    restart_ = false;
  }
  // The history of ddt follows the memory cells in the state (kernel/setup_plan.cpp).
  bool holdsWaveforms() const override {
    return m_->point_num_state > m_->num_state ||
           std::ranges::any_of(nextOps_, [](const vams_op_state& s) { return (s.flags & VAMS_OP_DYNAMIC) != 0; });
  }
  bool acceptWaveforms() override {
    if (!hasAccepted_ || !holdsWaveforms()) return false;
    for (uint32_t k = m_->num_state; k < m_->point_num_state; ++k) prev_[k] = next_[k];
    for (size_t k = 0; k < acc_.size(); ++k)
      if (nextOps_[k].flags & VAMS_OP_DYNAMIC) vams_op_state_copy(&acc_[k], &nextOps_[k]);
    restart_ = true;
    return true;
  }
  bool holdsCrossings() const override {
    return std::ranges::any_of(nextOps_, [](const vams_op_state& s) { return (s.flags & VAMS_OP_CROSSING) != 0; });
  }
  void keepEvents() override {
    for (size_t k = 0; k < acc_.size(); ++k) vams_op_keep_event(&acc_[k], &nextOps_[k]);
  }

  bool chargeSites(std::vector<ChargeSite>& out, std::string&) const override { return out = sites_, true; }
  // (the history of ddt: holdsWaveforms)
  bool charges(std::span<double> q, std::span<double> slope) const override {
    return readCharges(sites_, next_.data() + m_->num_state, prev_.data() + m_->num_state, nextOps_.data(), acc_.data(),
                       q, slope);
  }
  void chargeHistory(std::span<const double> from) override {
    writeHistory(sites_, from, prev_.data() + m_->num_state, acc_.data());
  }

  // The memory cells of the point form (src/backend/kernel/: the state's first cells): what the
  // next evaluation starts from, and what the last one left (AmirMachine's two memories).
  std::span<double> accepted(uint32_t n) { return std::span<double>(prev_.data(), std::min<size_t>(n, prev_.size())); }
  std::span<const double> evaluated(uint32_t n) const {
    return std::span<const double>(next_.data(), std::min<size_t>(n, next_.size()));
  }
  vams_ctx& context() { return *ctx_; }

  void reset() override {
    env_.analog_initial = 1;
    std::fill(prev_.begin(), prev_.end(), 0.0);
    if (m_->state_init) std::copy_n(m_->state_init, m_->point_num_state, prev_.begin());
    next_ = prev_;
    for (auto* v : {&acc_, &nextOps_})
      for (vams_op_state& s : *v) {
        vams_op_state_free(&s);
        s = vams_op_state{};
      }
    vams_ctx_reset(ctx_);
    tAccepted_ = tEval_ = 0.0;
    hasAccepted_ = restart_ = false;
  }

 private:
  // The point form's cache for the card as it is.
  const double* pointCache(double temperature) {
    if (!m_->point_setup) return nullptr;
    if (cache_.empty() || cacheOf_ != P_ || cacheAt_ != temperature) {
      cache_.resize(size_t(m_->point_num_cache) + 1);
      cacheOf_ = P_, cacheAt_ = temperature;
      m_->point_setup(P_.data(), temperature, cache_.data());
    }
    return cache_.data();
  }

  const vams_model* m_;
  const vams_testbench* tb_;
  std::vector<double> cache_, cacheOf_;  // cacheOf_, cacheAt_: the card and the temperature it is for
  double cacheAt_ = 0.0;
  uint32_t U_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<DeviceParam> params_;
  std::vector<double> P_, prev_, next_, x_;
  std::vector<uint8_t> given_;
  std::vector<std::string> text_;     // string parameters of the card
  std::vector<const char*> textPtr_;  // vams_env.param_text
  std::vector<vams_op_state> acc_, nextOps_;
  std::vector<ChargeSite> sites_;
  vams_ctx* ctx_ = nullptr;
  vams_env env_{};
  vams_step step_{};
  double tAccepted_ = 0.0, tEval_ = 0.0;
  bool hasAccepted_ = false, restart_ = false;
};

class CompiledCells final : public AnalogCells {
 public:
  CompiledCells(CompiledDevice& d, uint32_t n) : d_(d), n_(n) {}
  std::span<double> accepted() override { return d_.accepted(n_); }
  std::span<const double> evaluated() override { return d_.evaluated(n_); }
  std::string text(const MixedLinks::Link& l, bool accepted) override {
    return compiledText(accepted ? d_.accepted(UINT32_MAX) : d_.evaluated(UINT32_MAX), l);
  }
  void setText(const MixedLinks::Link& l, std::string_view text) override {
    setCompiledText(d_.accepted(UINT32_MAX), l, text);
  }
  vams_ctx* context() override { return &d_.context(); }

 private:
  CompiledDevice& d_;
  uint32_t n_;
};

// A split Verilog-AMS design: vamssim's mixed-signal runner over the compiled device and
// the compiled digital half, as src/mixed/run.cpp runs the interpreters.
// With `--device=lib:PATH`, the analog half is the library's model (through the device
// contract) and the digital half the library's own (vams_library_mixed).
int runMixedDesign(const vams_testbench* tb, const vams_model* m, const Testbench& parsed, const RunOptions& ro,
                   const std::string& deviceSpec, const char* self, std::string& out, std::string& err) {
  const vams_mixed* mx = tb->mixed;
  CompiledDevice own(m, tb);
  CompiledCells ownCells(own, mx->memory_cells);
  Device* device = &own;
  AnalogCells* cellsOf = &ownCells;
  std::unique_ptr<Device> lib;
  std::unique_ptr<AnalogCells> libCells;
  if (!deviceSpec.empty()) {
    std::string why;
    mx = tb::libraryMixed(deviceSpec, why);
    if (mx && (std::strcmp(mx->model ? mx->model : "", m->name) != 0 || mx->memory_cells != tb->mixed->memory_cells))
      why = std::string("the library's digital half links to `") + (mx->model ? mx->model : "") +
            "`, the program's to `" + m->name + "`",
      mx = nullptr;
    if (mx) lib = tb::openLibraryDevice(deviceSpec, m, own, parsed.temperature, &out, why);
    if (lib) libCells = tb::libraryCells(*lib, mx->memory_cells);
    if (!mx || !lib || !libCells) {
      err += std::string(self) + ": --device=" + deviceSpec + ": " +
             (why.empty() ? std::string("not a contract device") : why) + "\n";
      return 70;
    }
    device = lib.get();
    cellsOf = libCells.get();
  }
  AnalogCells& cells = *cellsOf;
  MixedLinks links;
  void* session = mx->session_new(mx->program);
  if (!mx->links(session, &links)) {
    char* diags = mx->session_end(session);
    std::free(diags);
    err += "vera program: the design image is damaged\n";
    return 70;
  }
  MixedOptions mo;
  static_cast<RunOptions&>(mo) = ro;
  bool failed = false;
  mo.makeDigital = [&]() -> std::unique_ptr<DigitalHalf> {
    auto* h = static_cast<DigitalHalf*>(mx->half_new(session, &out));
    if (!h) failed = true;
    return std::unique_ptr<DigitalHalf>(h);
  };
  int status = runMixed(*device, cells, links, parsed, mo, out, err);
  char* diags = mx->session_end(session);
  err += diags;
  std::free(diags);
  return failed ? 1 : status;
}

// Whether the program holds the structure of the first card of the run.
bool holdsFirstCard(StructuredDevice& device, const Testbench& tb, const RunOptions& ro, std::string& why) {
  std::vector<ParamSetting> card;
  auto set = [&](const std::string& name, double v) {
    ParamSetting s;
    for (const DeviceParam& p : device.params())
      if (p.name == name) s.name = p.aliasOf.empty() ? name : p.aliasOf;
    s.value = v;
    card.push_back(std::move(s));
  };
  for (const auto* list : {&tb.params, &tb.psweeps})
    for (const TbParam& p : *list)
      if (!p.values.empty()) set(p.name, p.values[0]);
  for (const auto& [name, v] : ro.params) set(name, v);
  return device.serves(card) || device.bind(card, why);
}

// The command line of a program that runs its testbench. False: `wrong` says what is wrong with it.
bool readArguments(int argc, char** argv, RunOptions& ro, std::string& deviceSpec, std::string& wrong) {
  for (int a = 1; a < argc; ++a) {
    std::string arg = argv[a];
    if (arg.starts_with("--device=")) {
      deviceSpec = arg.substr(9);
      continue;
    }
    if (arg.starts_with("--tolerance=")) {
      ro.tolerance = arg.substr(12);
      continue;
    }
    if (arg == "--param" && a + 1 < argc) arg = "--param=" + std::string(argv[++a]);
    if (!arg.starts_with("--param=")) {
      wrong =
          "usage: [--param NAME=VALUE]... [--tolerance=OPERANDS] [--device=lib:LIBRARY.so | "
          "--device=osdi:LIBRARY.osdi]";
      return false;
    }
    const std::string setting = arg.substr(8);
    const size_t eq = setting.find('=');
    const char* text = eq == std::string::npos ? "" : setting.c_str() + eq + 1;
    char* end = nullptr;
    const double value = std::strtod(text, &end);
    if (eq == 0 || end == text || *end != '\0') {  // in the words of VerA
      wrong = "--param expects <name>=<number>, got `" + setting + "`";
      return false;
    }
    ro.params.emplace_back(setting.substr(0, eq), value);
  }
  return true;
}

}  // namespace

// `./model [--param NAME=VALUE]...`: the run of `vera --run model.va [--param ...]`.
// (`--param` of a parameter the structure depends on, to a value it was not built with: refused before the run.)
extern "C" int vams_run_testbench(const vams_testbench* tb, const vams_model* m, int argc, char** argv) {
  std::string out, err;
  int status = 0;
  sim::streamTranscript(out);
  RunOptions ro;
  ro.title = tb->title;
  // runTimescale, src/run/run.cpp
  if (tb->time_unit > 0.0) ro.timeUnit = tb->time_unit, ro.timePrecision = tb->time_precision;
  std::string deviceSpec, wrong;  // --device=lib:PATH | osdi:PATH: the model of a library instead of the program's own
  if (!readArguments(argc, argv, ro, deviceSpec, wrong)) {
    std::fprintf(stderr, "%s: %s\n", argv[0], wrong.c_str());
    return kRunUsage;
  }
  for (uint32_t k = tb->num_set; k-- > 0;)
    ro.params.insert(ro.params.begin(), {tb->given_names[tb->num_given + k], tb->given_values[tb->num_given + k]});
  auto parsed = parseTestbench(tb->text);
  if (parsed && tb->mixed) std::erase(parsed->unsupported, std::string("discipline-resolution"));  // src/mixed/run.cpp
  CompiledDevice own(m, tb);
  // The structures of the module this program holds (`//! psweep` of parameters it depends on).
  std::vector<std::unique_ptr<CompiledDevice>> others;
  auto given = [](const vams_testbench* of) {
    ShapeValues values;
    for (uint32_t k = 0; k < of->num_given; ++k) values.emplace_back(of->given_names[k], of->given_values[k]);
    return values;
  };
  std::vector<std::string> names;
  for (uint32_t i = 0; m->param_info && i < m->num_params; ++i)
    if (m->param_info[i].flags & VAMS_PARAM_STRUCTURE) names.emplace_back(m->param_names[i]);
  StructuredDevice device(names, own, given(tb), [&](const ShapeValues&, std::string& why) -> Device* {
    return why =
               "this program does not hold it: the structure is made when the program is built (`vera --emit=exe "
               "--param NAME=VALUE`, or a `//! psweep` of the values)",
           nullptr;
  });
  for (uint32_t k = 0; k < tb->num_structures; ++k) {
    others.push_back(std::make_unique<CompiledDevice>(tb->structure_models[k], tb->structures[k]));
    device.add(given(tb->structures[k]), *others.back());
  }
  if (!parsed) {
    err += std::string(tb->input) + ":" + std::to_string(parsed.error().line) + ": error: " + parsed.error().message +
           "\n";
    status = kRunUsage;
  } else if (std::string why; !holdsFirstCard(device, *parsed, ro, why)) {
    err += why;
    status = kRunUsage;
  } else if (tb->mixed && !tb->unsupported) {  // runMixed refuses unsupported directives itself
    status = runMixedDesign(tb, m, *parsed, ro, deviceSpec, argv[0], out, err);
  } else if (!parsed->unsupported.empty()) {
    status = runUnsupported(err, "directive `//! " + parsed->unsupported[0] + "`");
  } else if (tb->unsupported) {
    status = runUnsupported(err, tb->unsupported);
  } else if (!deviceSpec.empty()) {
    // The same runner over a library built from the same source: the program's own model
    // names the unknowns and parameters; the library computes (vams_tb_lib.cpp).
    std::string why;
    std::unique_ptr<Device> device = tb::openLibraryDevice(deviceSpec, m, own, parsed->temperature, &out, why);
    if (!device) {
      err += std::string(argv[0]) + ": --device=" + deviceSpec + ": " + why + "\n";
      status = 70;
    } else {
      status = runDevice(*device, *parsed, ro, out, err);
    }
  } else {
    status = names.empty() ? runDevice(own, *parsed, ro, out, err) : runDevice(device, *parsed, ro, out, err);
  }
  // As VerA prints: the transcript to stdout, then (diagnostics + messages) to stderr, with
  // stdio's buffering, so a merged stream interleaves the two as it does for `vera --run`.
  if (tb->diagnostics) err.insert(0, tb->diagnostics);
  sim::flushTranscript();  // the rest of `out`
  sim::printAll(err, stderr);
  return status;
}
