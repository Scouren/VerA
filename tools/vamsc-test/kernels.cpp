// The compiled kernels against the reference interpreter: the node form derived from the interpreter
// (nodeReference), and point and node form at a sequence of points (kernelVsMachine).
#include "kernels.h"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iostream>
#include <map>
#include <optional>

#include "../../runtime/vams_model.h"
#include "../../runtime/vams_sim.h"
#include "vams/ir/amir_machine.h"
#include "vams/sim/testbench.h"

NodeReference nodeReference(const AmirModule& m, EvalInput point) {
  NodeReference ref;
  ref.current.resize(m.nets.size());
  ref.charge.resize(m.nets.size());
  point.ddt.assign(m.numStates, 0.0);
  EvalOutput base;
  evaluate(m, point, base);
  auto stamp = [](std::vector<NodeReference::Sum>& into, uint32_t pos, uint32_t neg, double v) {
    if (pos != kNone32) into[pos].add(v);
    if (neg != kNone32) into[neg].add(-v);
  };
  for (const auto& c : base.contributions)
    if (c.flow) stamp(ref.current, c.pos, c.neg, c.value);
  for (const auto& j : base.jacobian) {
    const ir::Inst& contrib = m.body.insts[j.contribInst];
    if (static_cast<AOp>(contrib.op) != AOp::ContribFlow) continue;
    auto& into = j.reactive ? ref.react : ref.resist;
    if (contrib.a != kNone32) into[{contrib.a, j.net}].add(j.value);
    if (contrib.b != kNone32) into[{contrib.b, j.net}].add(-j.value);
  }
  const double big = 1099511627776.0;  // 2^40
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& inst = m.body.insts[i];
    if (static_cast<AOp>(inst.op) != AOp::Ddt || !base.executed[i]) continue;
    EvalInput probe = point;
    probe.ddt[inst.b] = big;
    EvalOutput with;
    evaluate(m, probe, with);
    double q = base.values[inst.a];
    for (const auto& c : base.contributions)
      for (const auto& w : with.contributions)
        if (w.inst == c.inst && c.flow && w.value != c.value)
          stamp(ref.charge, c.pos, c.neg, (w.value - c.value) / big * q);
  }
  return ref;
}

// Compares `R node v`, `Q node v`, `JR row col v`, `JQ row col v` lines (the --raw output
// of `model --nodes` and of the OSDI host) with the reference, scaled by `mfactor`.
// Every node must be reported, every reported Jacobian element must agree, and no
// element that is non-zero in the reference may be missing from the pattern.
// Do the node form's lines (`R node value`, ...) have rows for the nets alone: no ddt() is an unknown?
bool netsOnly(const std::string& text, const AmirModule& m) {
  return static_cast<size_t>(std::ranges::count_if(
             splitLines(text), [](const std::string& l) { return l.starts_with("R "); })) == m.nets.size();
}
std::string compareNodeForm(const NodeReference& ref, const std::string& text, double mfactor,
                            const std::string& which) {
  std::vector<double> current(ref.current.size(), 0.0), charge(ref.charge.size(), 0.0);
  std::vector<uint8_t> seenCurrent(ref.current.size(), 0), seenCharge(ref.charge.size(), 0);
  std::map<std::pair<uint32_t, uint32_t>, double> resist, react;
  for (const std::string& line : splitLines(text)) {
    std::vector<std::string> w = splitWords(line);
    if (w.empty()) continue;
    auto number = [&](size_t i) {
      return std::strtod(w[i].c_str(), nullptr);
    };
    auto index = [&](size_t i) {
      return static_cast<uint32_t>(std::strtoul(w[i].c_str(), nullptr, 10));
    };
    if ((w[0] == "R" || w[0] == "Q") && w.size() == 3 && index(1) < current.size()) {
      (w[0] == "R" ? current : charge)[index(1)] = number(2);
      (w[0] == "R" ? seenCurrent : seenCharge)[index(1)] = 1;
    } else if ((w[0] == "JR" || w[0] == "JQ") && w.size() == 4) {
      (w[0] == "JR" ? resist : react)[{index(1), index(2)}] = number(3);
    } else {
      return std::format("    {}: unexpected output line `{}`\n", which, line);
    }
  }
  for (uint32_t i = 0; i < current.size(); ++i) {
    if (!seenCurrent[i] || !seenCharge[i]) return std::format("    {}: node {} is not reported\n", which, i);
    if (!sameValue(current[i], ref.current[i].value * mfactor, ref.current[i].scale * std::fabs(mfactor)))
      return std::format("    {}: current into node {} is {:.12g}, interpreter {:.12g}\n", which, i, current[i],
                         ref.current[i].value * mfactor);
    if (!sameValue(charge[i], ref.charge[i].value * mfactor, ref.charge[i].scale * std::fabs(mfactor)))
      return std::format("    {}: charge of node {} is {:.12g}, interpreter {:.12g}\n", which, i, charge[i],
                         ref.charge[i].value * mfactor);
  }
  for (int reactive = 0; reactive < 2; ++reactive) {
    const auto& got = reactive ? react : resist;
    const auto& want = reactive ? ref.react : ref.resist;
    const char* what = reactive ? "dQ/dV" : "dI/dV";
    for (const auto& [at, value] : got) {
      auto it = want.find(at);
      double expected = it == want.end() ? 0.0 : it->second.value * mfactor,
             scale = it == want.end() ? 0.0 : it->second.scale * std::fabs(mfactor);
      if (std::isinf(value))
        continue;  // the autodiff pass has 0 for an infinite slope (powSlope, sema/builtins.h); the machine below has it
      if (!sameValue(value, expected, scale))
        return std::format("    {}: {} at ({}, {}) is {:.12g}, interpreter {:.12g}\n", which, what, at.first, at.second,
                           value, expected);
    }
    for (const auto& [at, sum] : want)
      if (sum.value != 0.0 && !got.contains(at))
        return std::format(
            "    {}: {} at ({}, {}) is {:.12g} in the interpreter and missing from the Jacobian pattern\n", which, what,
            at.first, at.second, sum.value * mfactor);
  }
  return {};
}

bool sameBits(double a, double b) {
  return (std::isnan(a) && std::isnan(b)) || std::memcmp(&a, &b, sizeof a) == 0;
}

// Solves A x = B in place for each column of B (A: n x n row-major, B: n x m). False if singular.
bool solveDense(std::vector<double> A, std::vector<double>& B, size_t n, size_t m) {
  for (size_t col = 0; col < n; ++col) {
    size_t pivot = col;
    for (size_t r = col + 1; r < n; ++r)
      if (std::fabs(A[r * n + col]) > std::fabs(A[pivot * n + col])) pivot = r;
    if (A[pivot * n + col] == 0.0) return false;
    if (pivot != col) {
      for (size_t c = 0; c < n; ++c) std::swap(A[col * n + c], A[pivot * n + c]);
      for (size_t c = 0; c < m; ++c) std::swap(B[col * m + c], B[pivot * m + c]);
    }
    for (size_t r = 0; r < n; ++r) {
      if (r == col) continue;
      double f = A[r * n + col] / A[col * n + col];
      if (f == 0.0) continue;
      for (size_t c = 0; c < n; ++c) A[r * n + c] -= f * A[col * n + c];
      for (size_t c = 0; c < m; ++c) B[r * m + c] -= f * B[col * m + c];
    }
  }
  for (size_t r = 0; r < n; ++r)
    for (size_t c = 0; c < m; ++c) B[r * m + c] /= A[r * n + r];
  return true;
}

// The run-time library's view of one instance (vams_env), kept as the machine keeps its
// own: a context, two states per operator site, the step.
struct KernelEnv {
  vams_env env{};
  vams_step step{};
  vams_ctx* ctx = nullptr;
  std::vector<vams_op_state> acc, next;
  explicit KernelEnv(const vams_model* m, std::string_view module) : acc(m->num_op_sites), next(m->num_op_sites) {
    if (!acc.empty()) std::memset(acc.data(), 0, acc.size() * sizeof(vams_op_state));
    if (!next.empty()) std::memset(next.data(), 0, next.size() * sizeof(vams_op_state));
    ctx = vams_ctx_new();
    std::string cell = "work." + std::string(module);
    vams_ctx_set_names(ctx, vams_str{module.data(), module.size()}, vams_str{cell.data(), cell.size()});
    env.step = &step;
    env.ctx = ctx;
    env.op_acc = acc.data();
    env.op_next = next.data();
  }
  ~KernelEnv() {
    for (auto* v : {&acc, &next})
      for (vams_op_state& st : *v) vams_op_state_free(&st);
    vams_ctx_free(ctx);
  }
  KernelEnv(const KernelEnv&) = delete;
  vams_env* at(double temperature, double abstime, double dt, AnalysisKind analysis) {
    step.abstime = abstime;
    step.dt = dt;
    step.temperature = temperature;
    step.analysis = static_cast<uint8_t>(analysis);
    step.iteration = 0;  // as MachinePoint's default
    env.retry_at = NAN;  // what a kernel that calls no operator leaves
    env.breakpoint = INFINITY;
    return &env;
  }
  void accept() {
    for (size_t k = 0; k < acc.size(); ++k) vams_op_state_copy(&acc[k], &next[k]);
    vams_ctx_accept(ctx);
    step.t_accepted = step.abstime;
    step.has_accepted = 1;
  }
  std::string text() const {
    vams_str t = vams_ctx_text(ctx);
    return std::string(t.ptr, t.len);
  }
};

// One instance of a module's node form, driven like the machine (see above).
struct NodeInstance {
  const vams_model* model;
  uint32_t U, N, Y;  // unknowns of the machine (nets + flows), nodes, implicit ones
  std::vector<double> P, prev, next, accCHG, RES, CHG, JR, JQ;
  KernelEnv kenv;
  AnalysisKind analysis = AnalysisKind::Dc;
  NodeInstance(const vams_model* m, uint32_t unknowns, std::vector<double> params, std::string_view module)
      : model(m), U(unknowns), N(m->num_nodes), Y(m->num_nodes - unknowns), P(std::move(params)), kenv(m, module) {
    prev.assign(m->num_state, 0.0);
    if (m->state_init) std::copy_n(m->state_init, m->num_state, prev.begin());
    next = prev;
    accCHG.assign(N, 0.0);
  }
  uint32_t call(const std::vector<double>& v, double temperature, double abstime) {
    RES.assign(N, 0.0);
    CHG.assign(N, 0.0);
    JR.assign(model->num_jac_entries, 0.0);
    JQ.assign(model->num_jac_entries, 0.0);
    std::vector<double> cache(model->num_cache + 1, 0.0);
    if (model->setup) model->setup(P.data(), temperature, cache.data());
    return model->eval_nodes(v.data(), P.data(), cache.data(), temperature, abstime, RES.data(), CHG.data(), JR.data(),
                             JQ.data(), prev.data(), next.data(), kenv.at(temperature, abstime, dtNow, analysis));
  }
  // The machine's residual and Jacobian at x for this dt; `failure` if it cannot be formed.
  uint32_t eval(const std::vector<double>& x, double temperature, double abstime, double dt, std::vector<double>& r,
                std::vector<double>& J, std::vector<double>& rScale, std::vector<double>& jScale,
                std::string& failure) {
    dtNow = dt;
    std::vector<double> v(N, 0.0);
    std::copy(x.begin(), x.end(), v.begin());
    uint32_t status = 0;
    if (dt > 0.0 &&
        Y !=
            0) {  // the derivatives: iterate y = (CHG_y(x, y) - CHG_y,acc) / dt (exact after one pass per level of nesting)
      for (int pass = 0; pass < 12; ++pass) {
        status = call(v, temperature, abstime);
        bool same = true;
        for (uint32_t k = U; k < N; ++k) {
          double y = (CHG[k] - accCHG[k]) / dt;
          same = same && sameBits(y, v[k]);
          v[k] = y;
        }
        if (same) break;
      }
    }
    status = call(v, temperature, abstime);
    const double inv = dt > 0.0 ? 1.0 / dt : 0.0;
    std::vector<double> A(size_t(N) * N, 0.0), S(size_t(N) * N, 0.0);  // JR + JQ / dt, and the magnitudes
    for (uint32_t k = 0; k < model->num_jac_entries; ++k) {
      const vams_jacobian_entry& e = model->jac_entries[k];
      size_t at = size_t(e.row) * N + e.col;
      if (e.flags & VAMS_JAC_RESIST) A[at] += JR[k], S[at] += std::fabs(JR[k]);
      if ((e.flags & VAMS_JAC_REACT) && dt > 0.0) A[at] += JQ[k] * inv, S[at] += std::fabs(JQ[k]) * inv;
    }
    r.assign(U, 0.0);
    rScale.assign(U, 0.0);
    for (uint32_t i = 0; i < U; ++i) {
      r[i] = RES[i];
      rScale[i] = std::fabs(RES[i]);
      if (dt > 0.0 && (CHG[i] != 0.0 || accCHG[i] != 0.0)) {
        r[i] += (CHG[i] - accCHG[i]) * inv;
        rScale[i] += (std::fabs(CHG[i]) + std::fabs(accCHG[i])) * inv;
      }
    }
    J.assign(size_t(U) * U, 0.0);
    jScale.assign(size_t(U) * U, 0.0);
    for (uint32_t i = 0; i < U; ++i)
      for (uint32_t j = 0; j < U; ++j) J[i * U + j] = A[size_t(i) * N + j], jScale[i * U + j] = S[size_t(i) * N + j];
    if (Y != 0) {  // - A_xy A_yy^-1 A_yx
      std::vector<double> Ayy(size_t(Y) * Y), Ayx(size_t(Y) * U);
      for (uint32_t i = 0; i < Y; ++i)
        for (uint32_t j = 0; j < Y; ++j) Ayy[i * Y + j] = A[size_t(U + i) * N + U + j];
      for (uint32_t i = 0; i < Y; ++i)
        for (uint32_t j = 0; j < U; ++j) Ayx[i * U + j] = A[size_t(U + i) * N + j];
      if (!solveDense(Ayy, Ayx, Y, U)) {
        failure = "the implicit rows of the node form are singular";
        return status;
      }
      for (uint32_t i = 0; i < U; ++i)
        for (uint32_t k = 0; k < Y; ++k) {
          double a = A[size_t(i) * N + U + k];
          if (a == 0.0) continue;
          for (uint32_t j = 0; j < U; ++j) {
            J[i * U + j] -= a * Ayx[k * U + j];
            jScale[i * U + j] += std::fabs(a * Ayx[k * U + j]);
          }
        }
    }
    return status;
  }
  void accept() {
    prev = next;
    accCHG = CHG;
    kenv.accept();
  }
  double dtNow = 0.0;
};

namespace {
// Where a module is evaluated: `x` its unknowns (nets, then branch flows).
struct OperatingPoint {
  std::vector<double> x, params;
  double temperature = 0.0;
};
// The test's `//@ eval:` words if this module accepts them, else the testbench's first values, else zeros.
OperatingPoint operatingPoint(const AmirModule& m, const StringInterner& strings, const std::string& evalText,
                              const Testbench& tb) {
  OperatingPoint at{std::vector<double>(m.nets.size() + m.flows.size(), 0.0), m.paramDefaults, tb.temperature};
  if (auto point = parseEvalPoint(m, strings, evalText); point && !evalText.empty()) {
    for (size_t i = 0; i < m.nets.size(); ++i) at.x[i] = point->netPotentials[i];
    at.params = point->params;
    at.temperature = point->temperature;
    return at;
  }
  for (const auto* bindings : {&tb.biases, &tb.sweeps, &tb.waves})
    for (const TbBinding& b : *bindings) {
      if (b.values.empty() || b.unknown.kind != TbUnknown::Potential) continue;
      for (size_t i = 0; i < m.nets.size(); ++i)
        if (strings.str(m.nets[i]) == b.unknown.a) at.x[i] = b.values[0];
    }
  for (const TbParam& p : tb.params)
    for (size_t i = 0; i < m.params.size(); ++i)
      if (strings.str(m.params[i]) == p.name && !p.values.empty()) at.params[i] = p.values[0];
  return at;
}

struct Step {
  double abstime, dt, scale;
  bool accept;
};
constexpr Step kSteps[] = {{0.0, 0.0, 0.0, true},
                           {1e-3, 1e-3, 1.0, false},
                           {1e-3, 1e-3, 0.5, true},
                           {2.5e-3, 1.5e-3, 1.0, true},
                           {2.5e-3, 0.0, 0.25, false}};

// One module's kernels and the interpreter side by side.
struct ModuleComparison {
  const AmirModule& m;
  const StringInterner& strings;
  const vams_model* model;
  const std::string name;
  const CodegenOptions& codegen;
  const OperatingPoint at;
  MachineComparison& out;

  const uint32_t U = static_cast<uint32_t>(m.nets.size() + m.flows.size());
  AmirMachine machine{m, strings};
  KernelEnv pointEnv{model, name};
  std::optional<NodeInstance> nodes{};
  std::vector<double> prev = std::vector<double>(model->point_num_state + 1, 0.0), next{};
  std::vector<double> residual = std::vector<double>(U), jacobian = std::vector<double>(size_t(U) * U);
  uint64_t seed = 0x9E3779B97F4A7C15ull;

  size_t index = 0;  // of the step
  std::vector<double> x{};
  MachineResult expected{};
  bool overflowed = false;  // some value of the interpreter's evaluation is infinite or NaN

  void run();
  bool evaluate(const Step& step);
  void comparePoint(const vams_env& env);
  void compareNodes(const Step& step, uint32_t pointStatus);
  std::vector<double> perturbed(double scale);
  void differs(const char* form, const std::string& how) {
    out.failure = std::format("    module `{}`, {}, point {} (t = {}, dt = {}): {}\n", name, form, index,
                              kSteps[index].abstime, kSteps[index].dt, how);
  }
};

std::vector<double> ModuleComparison::perturbed(double scale) {
  std::vector<double> p = at.x;
  for (size_t i = 0; i < U; ++i) {
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    const double unit = static_cast<double>(static_cast<int64_t>(seed >> 11) % 2001 - 1000) / 1000.0;  // -1 .. 1
    p[i] += scale * unit * (i < m.nets.size() ? 0.05 * (1.0 + std::fabs(at.x[i])) : 1e-4);
  }
  return p;
}

void ModuleComparison::run() {
  machine.trace = true;  // expected.values
  machine.params = at.params;
  if (model->state_init) std::copy_n(model->state_init, model->point_num_state, prev.begin());
  next = prev;
  if (model->eval_nodes) nodes.emplace(model, U, at.params, name);
  ++out.modules;
  out.nodeModules += nodes.has_value();
  for (index = 0; index < std::size(kSteps); ++index) {
    if (!evaluate(kSteps[index]) || !out.failure.empty()) return;
    if (!kSteps[index].accept) continue;
    machine.accept();
    prev = next;
    pointEnv.accept();
    if (nodes) nodes->accept();
  }
}

// One point through the interpreter and every form of the kernels; false: nothing more can be compared.
bool ModuleComparison::evaluate(const Step& step) {
  x = perturbed(step.scale);
  MachinePoint p;
  p.x = x;
  p.temperature = at.temperature;
  p.abstime = step.abstime;
  p.dt = step.dt;
  p.analysis = step.dt > 0.0 ? AnalysisKind::Tran : AnalysisKind::Dc;
  expected = {};
  machine.eval(p, expected);
  overflowed = std::ranges::any_of(expected.values, [](double v) { return !std::isfinite(v); });
  std::ranges::fill(residual, 7.0);
  std::ranges::fill(jacobian, 7.0);
  vams_env* env = pointEnv.at(at.temperature, step.abstime, step.dt, p.analysis);
  std::vector<double> cache(size_t(model->point_num_cache) + 1, 0.0);
  if (model->point_setup) model->point_setup(at.params.data(), at.temperature, cache.data());
  const uint32_t status =
      model->eval_point(x.data(), at.params.data(), cache.data(), at.temperature, step.abstime, step.dt, 0, prev.data(),
                        next.data(), residual.data(), jacobian.data(), env);
  const bool failed = (status & VAMS_STATUS_INDEX) != 0 || vams_ctx_failure(pointEnv.ctx).len != 0;
  if (failed != !expected.failure.empty())
    differs("eval_point",
            std::format("status {} from the kernel, the interpreter says `{}`", status, expected.failure));
  if (failed) return false;  // both stopped, at an index outside its array
  comparePoint(*env);
  if (nodes && out.failure.empty()) {
    nodes->analysis = p.analysis;
    compareNodes(step, status);
  }
  ++out.points;
  return true;
}

void ModuleComparison::comparePoint(const vams_env& env) {
  const MachineResult& r = expected;
  // --fast-math lets LLVM reassociate: then the kernel is as close as the node form, not exact.
  auto same = [&](double a, double b) {
    return codegen.fastMath ? sameValue(a, b, 0.0, 1e-9) : sameBits(a, b);
  };
  out.values += U + size_t(U) * U;
  for (size_t i = 0; i < U; ++i)
    if (!same(residual[i], r.residual[i]))
      return differs("eval_point", std::format("residual[{}] is {:a} ({}), the interpreter has {:a} ({})", i,
                                               residual[i], residual[i], r.residual[i], r.residual[i]));
  for (size_t i = 0; i < size_t(U) * U; ++i) {
    if (same(jacobian[i], r.jacobian[i])) continue;
    if (std::isnan(r.jacobian[i]) && !std::isnan(jacobian[i])) {  // see kernels.h
      ++out.nanOnlyInInterpreter;
      continue;
    }
    if (std::isnan(jacobian[i]) && overflowed) continue;
    return differs("eval_point", std::format("jacobian[{}][{}] is {:a} ({}), the interpreter has {:a} ({})", i / U,
                                             i % U, jacobian[i], jacobian[i], r.jacobian[i], r.jacobian[i]));
  }
  if (!codegen.skipSysTasks && pointEnv.text() != r.text)
    return differs("eval_point", std::format("printed\n{}\nthe interpreter printed\n{}", pointEnv.text(), r.text));
  const bool sameRetry =
      std::isnan(env.retry_at) ? std::isnan(r.retryAt) : !std::isnan(r.retryAt) && env.retry_at == r.retryAt;
  if (!sameRetry || env.breakpoint != r.breakpoint)
    differs("eval_point", std::format("retry at {}, breakpoint {}; the interpreter: {}, {}", env.retry_at,
                                      env.breakpoint, r.retryAt, r.breakpoint));
}

void ModuleComparison::compareNodes(const Step& step, uint32_t pointStatus) {
  const MachineResult& r = expected;
  std::vector<double> residuals, entries, residualScale, entryScale;
  std::string why;
  const uint32_t status =
      nodes->eval(x, at.temperature, step.abstime, step.dt, residuals, entries, residualScale, entryScale, why);
  out.values += U + size_t(U) * U;
  if (!why.empty()) return differs("eval_nodes", why);
  if ((status & VAMS_STATUS_INDEX) != (pointStatus & VAMS_STATUS_INDEX))
    return differs("eval_nodes", std::format("status {}, eval_point's is {}", status, pointStatus));
  for (size_t i = 0; i < U; ++i)
    if (!sameValue(residuals[i], r.residual[i], residualScale[i]))
      return differs("eval_nodes", std::format("row {} ({}) is {:.15g}, the interpreter has {:.15g}", i,
                                               model->node_names[i], residuals[i], r.residual[i]));
  for (size_t i = 0; i < size_t(U) * U; ++i) {
    if (sameValue(entries[i], r.jacobian[i], entryScale[i])) continue;
    // Not finite in the interpreter, a number in the kernel: inf * 0 there and a structural zero here.
    if (!std::isfinite(r.jacobian[i]) && std::isfinite(entries[i])) continue;
    if (std::isnan(entries[i]) && overflowed) continue;
    return differs("eval_nodes",
                   std::format("d row {} ({}) / d {} ({}) is {:.15g}, the interpreter has {:.15g}", i / U,
                               model->node_names[i / U], i % U, model->node_names[i % U], entries[i], r.jacobian[i]));
  }
}

// The library with every kernel of the file, loaded; null: `failure` says why.
void* kernelLibrary(const Options& options, const fs::path& directory, std::string& failure) {
  // A new name for every library: a library dlopen keeps loaded (dlclose may leave it, as
  // a sanitizer build's are) would be found again under the old name.
  static std::atomic<uint64_t> libraries{0};
  const fs::path lib = directory / std::format("kernel{}.so", libraries++);
  Options build = options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::SharedLib;
  build.dump.clear();
  build.output = lib.string();
  build.codegen.pointKernel = true;
  std::string text, err;
  if (runCompiler(build, text, err) != 0) {
    failure = "cannot build the library:\n" + err;
    return nullptr;
  }
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) failure = std::string("cannot load the library: ") + dlerror() + "\n";
  return handle;
}

// The descriptor of a module, if it says the same of the module as the front end does.
const vams_model* descriptorOf(void* library, const AmirModule& m, const std::string& name, std::string& failure) {
  const auto* model = static_cast<const vams_model*>(dlsym(library, ("vams_model_" + name).c_str()));
  if (!model || !model->eval_point) {
    failure = "module `" + name + "`: the library has no eval_point (" +
              (model && model->point_form_missing ? model->point_form_missing : "no descriptor") + ")\n";
    return nullptr;
  }
  if (model->abi_version == VAMS_ABI_VERSION && model->num_flows == m.flows.size() &&
      (!model->eval_nodes || model->num_nodes >= m.nets.size() + m.flows.size()))
    return model;
  failure = "module `" + name + "`: the descriptor disagrees with the module (ABI version or unknown count)\n";
  return nullptr;
}

}  // namespace

// `evalText`: the test's operating point ("a=1 b=0 r=2k"), may be empty.
// `libraryDir` must exist; the library is written there.
MachineComparison kernelVsMachine(Options options, const std::string& evalText, const fs::path& libraryDir) {
  MachineComparison out;
  Options front = options;
  front.stopAfter = Stage::Opt;
  front.emit = EmitKind::None;
  front.dump.clear();
  Compilation c(front);
  runPipeline(c, nullptr);
  if (c.diags.hasErrors()) {
    out.failure = "does not compile\n";
    renderCompilationDiagnostics(c, RenderOptions{}, false, out.failure);
    return out;
  }
  // The testbench of the file, if it has one: its biases and parameters are a better
  // operating point than zeros.
  Testbench tb;
  if (c.root.valid())
    if (auto parsed = parseTestbench(c.sm.text(c.root))) tb = std::move(*parsed);

  std::vector<const AmirModule*> modules;
  for (const AmirModule& m : c.amir.modules) {
    if (contributionCount(m) == 0) continue;
    if (const std::string gap = cfgKernelGap(m, options.codegen.skipSysTasks); !gap.empty())
      out.gaps.push_back(std::string(c.strings.str(m.name)) + ": " + gap);
    else
      modules.push_back(&m);
  }
  if (modules.empty() || !out.gaps.empty()) return out;  // one module that cannot be compiled stops the library
  void* library = kernelLibrary(options, libraryDir, out.failure);
  if (!library) return out;
  for (const AmirModule* m : modules) {
    const std::string name(c.strings.str(m->name));
    const vams_model* model = descriptorOf(library, *m, name, out.failure);
    if (!model) break;
    ModuleComparison{*m, c.strings, model, name, options.codegen, operatingPoint(*m, c.strings, evalText, tb), out}
        .run();
    if (!out.failure.empty()) break;
  }
  dlclose(library);
  return out;
}

// The node form of `module` from a shared library of the same file (eval_nodes, a reset
// instance), at the nodes and parameters the words name, printed as the OSDI host's
// --raw prints it. For an OSDI device whose node form has unknowns besides the nets, which
// `check: backend` compares with the interpreter: the OSDI library must say the same.
std::expected<std::vector<std::pair<std::string, double>>, std::string> nodeFormFromLibrary(
    Options options, const std::string& module, const std::vector<std::string>& words, const fs::path& dir) {
  Options build = options;
  build.stopAfter = Stage::Emit;
  build.emit = EmitKind::SharedLib;
  build.dump.clear();
  build.output = (dir / "nodes.so").string();
  std::string text, err;
  if (runCompiler(build, text, err) != 0) return std::unexpected("cannot build the library:\n" + err);
  void* handle = dlopen(build.output.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!handle) return std::unexpected(std::string("cannot load the library: ") + dlerror());
  struct Close {
    void* h;
    ~Close() { dlclose(h); }
  } close{handle};
  const vams_model* m = static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + module).c_str()));
  if (!m || !m->eval_nodes) return std::unexpected("the library has no node form for `" + module + "`");
  std::vector<double> V(m->num_nodes, 0.0), P(m->param_defaults, m->param_defaults + m->num_params),
      cache(m->num_cache + 1, 0.0);
  std::vector<double> RES(m->num_nodes), CHG(m->num_nodes), JR(m->num_jac_entries + 1), JQ(m->num_jac_entries + 1),
      prev(m->num_state + 1, 0.0), next(prev);
  double temperature = 300.15, mfactor = 1.0;
  for (int pass = 0; pass < 2; ++pass)  // model parameters first, then the instance's, which override them
    for (const std::string& w : words) {
      size_t eq = w.find('=');
      if (eq == std::string::npos) continue;
      bool instance = w.starts_with("inst.");
      if (instance != (pass == 1)) continue;
      std::string name = w.substr(instance ? 5 : 0, eq - (instance ? 5 : 0));
      double value = std::strtod(w.c_str() + eq + 1, nullptr);
      if (name == "$mfactor") mfactor = value;
      if (name == "$temperature") temperature = value;
      for (uint32_t i = 0; i < m->num_nodes; ++i)
        if (!instance && name == m->node_names[i]) V[i] = value;
      for (uint32_t i = 0; i < m->num_params; ++i)
        if (name == m->param_names[i]) P[i] = value;
    }
  if (m->setup) m->setup(P.data(), temperature, cache.data());
  m->eval_nodes(V.data(), P.data(), cache.data(), temperature, 0.0, RES.data(), CHG.data(), JR.data(), JQ.data(),
                prev.data(), next.data(), nullptr);
  std::vector<std::pair<std::string, double>> out;
  for (uint32_t i = 0; i < m->num_nodes; ++i) out.emplace_back(std::format("R {}", i), RES[i] * mfactor);
  for (uint32_t i = 0; i < m->num_nodes; ++i) out.emplace_back(std::format("Q {}", i), CHG[i] * mfactor);
  for (uint32_t k = 0; k < m->num_jac_entries; ++k) {
    const vams_jacobian_entry& e = m->jac_entries[k];
    if (e.flags & VAMS_JAC_RESIST) out.emplace_back(std::format("JR {} {}", e.row, e.col), JR[k] * mfactor);
    if (e.flags & VAMS_JAC_REACT) out.emplace_back(std::format("JQ {} {}", e.row, e.col), JQ[k] * mfactor);
  }
  return out;
}

// `vamsc-test --kernel-vs-machine [compiler options] file`: one line.
//   same M module(s) (K with a node form): P points, V values      gap <module>: <what cannot be compiled yet>
//   DIFF ...                                                        none: the file has no module with contributions
// Exit status: 0 nothing differs, 1 a difference or an error, 3 nothing could be compared.
int kernelVsMachineMain(std::vector<std::string> args) {
  args.insert(args.begin(), {"--verify-each", "--color=never"});
  auto options = parseArgs(args);
  if (!options) {
    std::cerr << "vamsc-test: " << options.error() << "\n";
    return 2;
  }
  fs::path dir = fs::temp_directory_path() / std::format("vamsc-kvm-{}", getpid());
  fs::create_directories(dir);
  MachineComparison cmp = kernelVsMachine(*options, "", dir);
  fs::remove_all(dir);
  for (const std::string& gap : cmp.gaps) std::cout << "gap " << gap << "\n";
  if (!cmp.failure.empty()) {
    std::cout << "DIFF " << cmp.failure;
    return 1;
  }
  if (cmp.modules == 0) {
    if (cmp.gaps.empty()) std::cout << "none\n";
    return 3;
  }
  std::cout << std::format("same {} module(s) ({} with a node form): {} points, {} values", cmp.modules,
                           cmp.nodeModules, cmp.points, cmp.values);
  if (cmp.nanOnlyInInterpreter)
    std::cout << std::format(", {} Jacobian elements NaN in the interpreter and a structural 0 in eval_point",
                             cmp.nanOnlyInInterpreter);
  std::cout << "\n";
  return 0;
}
