// The reference runner behind `vamsc --run` (see run/runner.h for what it does).
#include "vams/run/runner.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <memory>

#include "vams/run/testbench.h"
#include "vams/sema/const_eval.h"

namespace vams {
namespace {

// A mantissa with six decimals and a bare exponent: 1.000000e0, -1.000000e-3.
std::string sci(double v) {
  if (std::isnan(v)) return "nan";
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.6e", v);
  std::string s(buf);
  size_t e = s.find('e');
  if (e == std::string::npos) return s;
  std::string mantissa = s.substr(0, e);
  int exponent = std::atoi(s.c_str() + e + 1);
  return mantissa + "e" + std::to_string(exponent);
}

// Solves A dx = b for the n unknowns in place (the solution is left in b, indexed by
// column). Each row is first divided by its largest entry; pivoting is partial; a column
// without a usable pivot keeps dx = 0.
void solveDense(std::vector<double>& a, std::vector<double>& b, size_t n) {
  for (size_t r = 0; r < n; ++r) {
    double big = 0.0;
    for (size_t c = 0; c < n; ++c) big = std::max(big, std::fabs(a[r * n + c]));
    if (big == 0.0 || !std::isfinite(big)) continue;
    for (size_t c = 0; c < n; ++c) a[r * n + c] /= big;
    b[r] /= big;
  }
  std::vector<size_t> pivotRow(n, SIZE_MAX);
  size_t row = 0;
  for (size_t col = 0; col < n && row < n; ++col) {
    size_t best = row;
    for (size_t r = row + 1; r < n; ++r)
      if (std::fabs(a[r * n + col]) > std::fabs(a[best * n + col])) best = r;
    double pivot = a[best * n + col];
    if (!(std::fabs(pivot) > 1e-13)) continue;   // no usable pivot: this unknown is not determined
    if (best != row) {
      for (size_t c = 0; c < n; ++c) std::swap(a[row * n + c], a[best * n + c]);
      std::swap(b[row], b[best]);
    }
    for (size_t c = 0; c < n; ++c) a[row * n + c] /= pivot;
    b[row] /= pivot;
    for (size_t r = 0; r < n; ++r) {
      if (r == row) continue;
      double f = a[r * n + col];
      if (f == 0.0) continue;
      for (size_t c = 0; c < n; ++c) a[r * n + c] -= f * a[row * n + c];
      b[r] -= f * b[row];
    }
    pivotRow[col] = row++;
  }
  std::vector<double> dx(n, 0.0);
  for (size_t col = 0; col < n; ++col)
    if (pivotRow[col] != SIZE_MAX) dx[col] = b[pivotRow[col]];
  b = dx;
}

struct Runner {
  const Compilation& c;
  const RunOptions& options;
  const Testbench& tb;
  std::string& out;
  std::string& err;
  Runner(const Compilation& comp, const RunOptions& o, const Testbench& t, std::string& outText, std::string& errText)
      : c(comp), options(o), tb(t), out(outText), err(errText) {}

  const HModule* top = nullptr;
  const AmirModule* amir = nullptr;
  std::unique_ptr<AmirMachine> machine;
  std::string title;                    // the file stem
  std::vector<std::string> names;       // per unknown
  std::vector<double> abstol;           // per unknown
  std::vector<double> x;
  std::vector<uint8_t> fixed;
  int status = kRunOk;
  uint32_t solves = 0;                  // counts points, for `--- point N ---`
  bool stopRun = false;

  std::string str(Symbol s) const { return std::string(c.strings.str(s)); }
  int unsupported(const std::string& what) {
    err += "vamsc: --run: " + what + " is not supported by the reference runner yet\n";
    return kRunUnsupported;
  }
  int usage(const std::string& what) {
    err += "vamsc: --run: " + what + "\n";
    return kRunUsage;
  }

  // ---- the system ---------------------------------------------------------------------------
  bool pickTop() {
    // The testbench module is a root of the elaborated hierarchy. With several roots it
    // is the last one that has analog behaviour: a testbench file lists what it uses first.
    for (const InstanceNode& node : c.elab.nodes) {
      if (node.parent != kNone32) continue;
      for (size_t i = 0; i < c.hir.modules.size(); ++i)
        if (c.hir.modules[i].name == node.moduleName) {
          top = &c.hir.modules[i];
          amir = &c.amir.modules[i];
        }
    }
    return top != nullptr;
  }

  double natureAbstol(InternId nature, double fallback) const {
    if (!nature.valid()) return fallback;
    InternId a = c.pool.nature(nature).abstol;
    return a.valid() ? c.pool.value(a).asReal() : fallback;
  }

  void buildSystem() {
    machine = std::make_unique<AmirMachine>(*amir, c.strings);
    size_t nets = amir->nets.size();
    auto netName = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : str(amir->nets[n]); };
    auto discipline = [&](uint32_t n) -> InternId { return n != kNone32 && n < top->nets.size() ? top->nets[n].discipline : InternId(); };
    for (uint32_t n = 0; n < nets; ++n) {
      names.push_back(netName(n));
      InternId d = discipline(n);
      abstol.push_back(natureAbstol(d.valid() ? c.pool.discipline(d).potential : InternId(), 1e-6));
    }
    for (const AmirModule::FlowBranch& f : amir->flows) {
      names.push_back("I(" + netName(f.pos) + (f.neg == kNone32 ? "" : "," + netName(f.neg)) + ")");
      InternId d = discipline(f.pos != kNone32 ? f.pos : f.neg);
      abstol.push_back(natureAbstol(d.valid() ? c.pool.discipline(d).flow : InternId(), 1e-12));
    }
    x.assign(names.size(), 0.0);
    fixed.assign(names.size(), 0);
  }

  // The unknown a directive names: its index and the sign with which the directive's
  // spelling reads it. Returns false with `why` set if the module has no such unknown.
  bool resolve(const TbUnknown& u, size_t& index, double& sign, std::string& why) const {
    sign = 1.0;
    auto net = [&](const std::string& name) -> uint32_t {
      for (uint32_t n = 0; n < amir->nets.size(); ++n)
        if (c.strings.str(amir->nets[n]) == name) return n;
      return kNone32;
    };
    switch (u.kind) {
      case TbUnknown::Potential: {
        uint32_t n = net(u.a);
        if (n == kNone32) return why = "module `" + str(top->name) + "` has no net `" + u.a + "`", false;
        index = n;
        return true;
      }
      case TbUnknown::Flow: {
        uint32_t a = net(u.a), b = u.b.empty() ? kNone32 : net(u.b);
        if (a == kNone32 || (!u.b.empty() && b == kNone32))
          return why = "module `" + str(top->name) + "` has no net `" + (a == kNone32 ? u.a : u.b) + "`", false;
        for (size_t k = 0; k < amir->flows.size(); ++k) {
          const AmirModule::FlowBranch& f = amir->flows[k];
          if (f.pos == a && f.neg == b) return index = amir->nets.size() + k, true;
          if (f.pos == b && f.neg == a) return index = amir->nets.size() + k, sign = -1.0, true;
        }
        return why = "the flow of branch " + u.text + " is not an unknown of module `" + str(top->name) + "`", false;
      }
      case TbUnknown::PortFlow:
        return why = "port flow " + u.text, false;
    }
    return false;
  }

  // ---- the card -----------------------------------------------------------------------------
  // Parameter values: defaults, then `//! param`, then the current psweep values, then
  // --param. Dependent defaults are re-evaluated; ranges are checked.
  bool card(const std::vector<std::pair<std::string, double>>& psweep) {
    std::vector<ParamOverride> overrides;
    auto set = [&](const std::string& name, double v) -> bool {
      for (const HParam& hp : top->params)
        if (c.strings.str(hp.name) == name) {
          ConstValue cv = hp.type == Type::Integer ? ConstValue::integer(static_cast<int64_t>(std::llround(v))) : ConstValue::real(v);
          for (ParamOverride& o : overrides)
            if (o.name == hp.name) return o.value = cv, true;
          overrides.push_back(ParamOverride{hp.name, cv});
          return true;
        }
      err += "vamsc: --run: module `" + str(top->name) + "` has no parameter `" + name + "`\n";
      return false;
    };
    for (const TbParam& p : tb.params)
      if (!set(p.name, p.values[0])) return status = kRunUsage, false;
    for (const auto& [name, v] : psweep)
      if (!set(name, v)) return status = kRunUsage, false;
    for (const auto& [name, v] : options.params)
      if (!set(name, v)) return status = kRunUsage, false;
    std::vector<ConstValue> values;
    std::vector<ParamIssue> issues;
    evalModuleParams(*top, c.pool, overrides, values, issues);
    for (const ParamIssue& issue : issues) {
      const HParam& hp = top->params[issue.param.v];
      if (issue.kind == ParamIssue::OutOfRange)
        out += "error[VA0403]: value " + formatConst(values[issue.param.v], c.strings) + " of parameter `" + str(hp.name) + "` is outside its declared range " +
               formatRange(hp.range) + "\n";
      else
        out += "error[VA0401]: the value of parameter `" + str(hp.name) + "` cannot be evaluated\n";
      status = kRunFailed;
    }
    if (status != kRunOk) return false;
    machine->params.assign(values.size(), 0.0);
    for (size_t i = 0; i < values.size(); ++i) machine->params[i] = values[i].isNumeric() ? values[i].asReal() : 0.0;
    machine->paramGiven.assign(values.size(), 0);
    for (const ParamOverride& o : overrides)
      for (size_t i = 0; i < top->params.size(); ++i)
        if (top->params[i].name == o.name) machine->paramGiven[i] = 1;
    return true;
  }

  // ---- one point ------------------------------------------------------------------------------
  struct PointInfo {
    double time = 0.0, dt = 0.0;
    AnalysisKind analysis = AnalysisKind::Dc;
    bool initialStep = false, finalStep = false;
    std::string reportAt;   // "t = 1e-09" or, in a dc sweep, "drive = 1.375"
    int iteration = 0;      // the Newton iteration, from 1 ($simparam("iteration"))
  };

  // The simulation parameters of LRM 9.15, table 9-27, as this runner has them.
  void simparams(const PointInfo& pi) {
    machine->simparams = {{"gdev", 0.0},          {"gmin", 1e-12},  {"imax", 1.0},     {"imelt", 1.0},           {"iteration", static_cast<double>(pi.iteration)},
                          {"scale", 1.0},         {"shrink", 0.0},  {"reltol", 1e-3},  {"simulatorSubversion", 0.0}, {"simulatorVersion", 0.1},
                          {"sourceScaleFactor", 1.0}, {"tnom", 27.0},   {"timeUnit", 1.0}, {"timePrecision", 1.0}};
    static constexpr std::string_view kKinds[] = {"static", "ic", "nodeset", "dc", "tran", "ac", "noise"};
    std::string module = str(top->name);
    machine->simparamStrings = {{"analysis_name", tb.analysisName.empty() ? std::string(kKinds[static_cast<size_t>(pi.analysis)]) : tb.analysisName},
                                {"analysis_type", std::string(kKinds[static_cast<size_t>(pi.analysis)])},
                                {"cwd", std::filesystem::current_path().string()},
                                {"module", module},
                                {"instance", module},
                                {"path", module}};
  }

  void evalAt(const PointInfo& pi, MachineResult& r, bool tangents) {
    simparams(pi);
    MachinePoint p;
    p.reportAt = pi.reportAt;
    p.x = x;
    p.temperature = tb.temperature;
    p.abstime = pi.time;
    p.dt = pi.dt;
    p.analysis = pi.analysis;
    p.analysisName = tb.analysisName;
    p.initialStep = pi.initialStep;
    p.finalStep = pi.finalStep;
    p.tangents = tangents;
    machine->eval(p, r);
  }

  static bool finite(const std::vector<double>& v) {
    for (double d : v)
      if (!std::isfinite(d)) return false;
    return true;
  }

  // Newton's method on the unknowns that no directive holds. Returns false (with the
  // message printed) if it fails. `r` is the evaluation at the solution.
  bool solvePoint(PointInfo& pi, MachineResult& r) {
    std::vector<size_t> freeIdx;
    for (size_t i = 0; i < x.size(); ++i)
      if (!fixed[i]) freeIdx.push_back(i);
    if (!tb.solve || freeIdx.empty()) {
      pi.iteration = 1;
      evalAt(pi, r, true);
      out += r.debugText;
      return checkEval(r);
    }
    const size_t n = freeIdx.size(), nU = x.size();
    constexpr int kMaxIterations = 100, kMaxHalvings = 60;
    std::vector<double> good = x;
    for (int iteration = 0; iteration < kMaxIterations; ++iteration) {
      pi.iteration = iteration + 1;
      evalAt(pi, r, true);
      out += r.debugText;
      if (!checkEval(r)) return false;
      bool ok = finite(r.residual) && finite(r.jacobian);
      // Non-finite: halve the step back towards the last good iterate.
      for (int h = 0; !ok && h < kMaxHalvings; ++h) {
        for (size_t i : freeIdx) x[i] = 0.5 * (x[i] + good[i]);
        evalAt(pi, r, true);
        if (!checkEval(r)) return false;
        ok = finite(r.residual) && finite(r.jacobian);
      }
      if (!ok) {
        out += "error: the residual of module `" + str(top->name) + "` is not finite at this point\n";
        status = kRunFailed;
        return false;
      }
      good = x;
      std::vector<double> a(n * n), b(n);
      for (size_t i = 0; i < n; ++i) {
        b[i] = -r.residual[freeIdx[i]];
        for (size_t j = 0; j < n; ++j) a[i * n + j] = r.jacobian[freeIdx[i] * nU + freeIdx[j]];
      }
      solveDense(a, b, n);
      bool converged = true;
      size_t worst = 0;
      double worstRatio = 0.0;
      for (size_t j = 0; j < n; ++j) {
        size_t i = freeIdx[j];
        double tol = abstol[i] + 1e-12 * std::fabs(x[i]);
        double ratio = std::fabs(b[j]) / tol;
        if (!(std::fabs(b[j]) <= tol)) converged = false;
        if (ratio > worstRatio || !std::isfinite(b[j])) worstRatio = ratio, worst = i;
      }
      if (converged) return true;   // `r` is the evaluation at x
      for (size_t j = 0; j < n; ++j) x[freeIdx[j]] += b[j];
      if (iteration + 1 == kMaxIterations) {
        out += title + ": did not converge after " + std::to_string(kMaxIterations) + " Newton iterations: x[" + names[worst] + "] still moving\n";
        status = kRunFailed;
        return false;
      }
    }
    return false;
  }

  bool checkEval(const MachineResult& r) {
    if (r.failure.empty()) return true;
    out += "error: " + r.failure + "\n";
    status = kRunFailed;
    return false;
  }

  void printPoint(const PointInfo& pi, const MachineResult& r) {
    if (tb.print == TbPrint::Residual) {
      out += "--- point " + std::to_string(solves) + " ---\n";
      for (size_t i = 0; i < x.size(); ++i) out += "  x[" + names[i] + "] = " + sci(x[i]) + "\n";
      if (pi.time != 0.0 || pi.dt != 0.0) out += "  t = " + sci(pi.time) + "  dt = " + sci(pi.dt) + "\n";
    }
    out += r.text;
    for (const std::string& m : r.messages) out += "warning: " + m + "\n";
    if (tb.print == TbPrint::Residual) {
      const size_t nU = x.size();
      for (size_t i = 0; i < nU; ++i) {
        out += "  res[" + names[i] + "] = " + sci(r.residual[i]) + "\n";
        if (r.jacobian.size() == nU * nU)
          for (size_t j = 0; j < nU; ++j)
            if (r.jacobian[i * nU + j] != 0.0) out += "    d res[" + names[i] + "]/d x[" + names[j] + "] = " + sci(r.jacobian[i * nU + j]) + "\n";
      }
    }
  }

  // ---- the run ----------------------------------------------------------------------------------
  int run() {
    if (!tb.unsupported.empty()) return unsupported("directive `//! " + tb.unsupported[0] + "`");
    if (!pickTop()) return usage("the input has no module to run");
    for (const HModule& m : c.hir.modules)
      if (!m.instances.empty()) return unsupported("a module hierarchy (instances)");
    if (auto ok = verifyAmir(*amir); !ok) {
      err += "vamsc: internal compiler error: AMIR of module `" + str(top->name) + "` failed verification after `lower`: " + ok.error() + "\n";
      return 70;
    }
    title = std::filesystem::path(c.options.inputs[0]).stem().string();
    buildSystem();

    // Unknowns a directive holds. `bias` is one value for the whole run; `sweep` and
    // `wave` are filled in per point.
    struct Held {
      size_t index;
      double sign;
      const TbBinding* binding;
    };
    std::vector<Held> biases, sweeps, waves;
    auto hold = [&](const std::vector<TbBinding>& from, std::vector<Held>& to) -> int {
      for (const TbBinding& b : from) {
        size_t index;
        double sign;
        std::string why;
        if (!resolve(b.unknown, index, sign, why)) return b.unknown.kind == TbUnknown::PortFlow ? unsupported(why) : usage("line " + std::to_string(b.line) + ": " + why);
        to.push_back(Held{index, sign, &b});
        fixed[index] = 1;
      }
      return kRunOk;
    };
    if (int s = hold(tb.biases, biases); s != kRunOk) return s;
    if (int s = hold(tb.sweeps, sweeps); s != kRunOk) return s;
    if (int s = hold(tb.waves, waves); s != kRunOk) return s;

    // Operating points: the cartesian product of the sweep columns, last one fastest.
    std::vector<size_t> radix;
    size_t points = 1;
    for (uint32_t col : tb.sweepOrder) {
      size_t count = (col & 0x80000000u) ? tb.psweeps[col & 0x7fffffffu].values.size() : tb.sweeps[col].values.size();
      radix.push_back(count);
      points *= count;
      if (points > 4096) return usage("more than 4096 operating points");
    }
    std::vector<double> times = tb.times.empty() ? std::vector<double>{0.0} : tb.times;
    const bool grid = times.size() >= 2;
    AnalysisKind analysis = tb.analysisSet ? tb.analysis : grid ? AnalysisKind::Tran : AnalysisKind::Dc;

    if (tb.print == TbPrint::Residual) out += "=== " + title + " ===\n";
    for (size_t point = 0; point < points && !stopRun; ++point) {
      // The digits of `point` in the mixed radix of the columns.
      std::vector<size_t> digit(radix.size(), 0);
      for (size_t k = radix.size(), rest = point; k-- > 0;) {
        digit[k] = rest % radix[k];
        rest /= radix[k];
      }
      std::vector<std::pair<std::string, double>> psweep;
      for (size_t k = 0; k < tb.sweepOrder.size(); ++k)
        if (uint32_t col = tb.sweepOrder[k]; col & 0x80000000u) {
          const TbParam& p = tb.psweeps[col & 0x7fffffffu];
          psweep.emplace_back(p.name, p.values[digit[k]]);
        }
      if (point == 0 || !psweep.empty())
        if (!card(psweep)) return status;
      // With a time grid every sweep point is an analysis of its own, with fresh state;
      // otherwise the sweep points are the steps of one analysis.
      if (grid || point == 0) {
        machine->reset();
        std::fill(x.begin(), x.end(), 0.0);
      }
      for (const Held& h : biases) x[h.index] = h.sign * h.binding->values[0];
      for (size_t k = 0; k < tb.sweepOrder.size(); ++k)
        if (uint32_t col = tb.sweepOrder[k]; !(col & 0x80000000u)) x[sweeps[col].index] = sweeps[col].sign * tb.sweeps[col].values[digit[k]];

      for (size_t ti = 0; ti < times.size() && !stopRun; ++ti) {
        for (const Held& h : waves) {
          const std::vector<double>& v = h.binding->values;
          x[h.index] = h.sign * v[std::min(ti, v.size() - 1)];   // a short list holds its last value
        }
        PointInfo pi;
        pi.time = times[ti];
        pi.dt = ti == 0 ? 0.0 : times[ti] - times[ti - 1];
        pi.initialStep = grid ? ti == 0 : point == 0;
        pi.finalStep = grid ? ti + 1 == times.size() : point + 1 == points;
        // The first point of a transient is the operating point it starts from.
        pi.analysis = analysis == AnalysisKind::Tran && ti == 0 ? AnalysisKind::Ic : analysis;
        // What a report names: the time on a grid, else the innermost swept variable.
        if (grid) {
          pi.reportAt = "t = " + formatReal(pi.time);
        } else if (!tb.sweepOrder.empty()) {
          uint32_t col = tb.sweepOrder.back();
          size_t d = digit.back();
          pi.reportAt = (col & 0x80000000u) ? tb.psweeps[col & 0x7fffffffu].name + " = " + formatReal(tb.psweeps[col & 0x7fffffffu].values[d])
                                            : tb.sweeps[col].unknown.text + " = " + formatReal(tb.sweeps[col].values[d]);
        }
        MachineResult r;
        bool solved = solvePoint(pi, r);
        if (!solved) return status;
        printPoint(pi, r);
        ++solves;
        machine->accept();
        if (r.fatal) return kRunFailed;
        if (r.finish || r.stop) stopRun = true;
      }
    }
    return status;
  }
};

}  // namespace

int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  if (c.options.inputs.empty() || !c.root.valid()) return kRunUsage;
  auto tb = parseTestbench(c.sm.text(c.root));
  if (!tb) {
    err += c.options.inputs[0] + ":" + std::to_string(tb.error().line) + ": error: " + tb.error().message + "\n";
    return kRunUsage;
  }
  if (c.language == Language::Verilog) {   // EXTEND: the digital simulator takes over here
    err += "vamsc: --run: the reference runner executes analog modules; a Verilog design needs the digital simulator\n";
    return kRunUnsupported;
  }
  Runner runner(c, options, *tb, out, err);
  return runner.run();
}

}  // namespace vams
