// What the two testbench runners share (vams/sim/runner_core.h): the unknowns a testbench names, the card, the operating
// point and Newton's method, the steps that a step controller asks for.
#include "vams/sim/runner_core.h"

#include <algorithm>
#include <cmath>
#include <functional>

#include "vams/base/config.h"
#include "vams/sim/filters.h"

namespace vams {

bool RunnerCore::resolve(const TbUnknown& u, size_t& index, double& sign, std::string& why) const {
  sign = 1.0;
  auto hasNet = [&](const std::string& name) {
    for (const DeviceUnknown& k : unknowns)
      if (k.kind == DeviceUnknown::Potential && k.pos == name) return true;
    return false;
  };
  switch (u.kind) {
    case TbUnknown::Potential:
      for (size_t k = 0; k < unknowns.size(); ++k)
        if (unknowns[k].kind == DeviceUnknown::Potential && unknowns[k].pos == u.a) return index = k, true;
      return why = "module `" + module + "` has no net `" + u.a + "`", false;
    case TbUnknown::Flow: {
      // `gnd`: ground
      std::string a = u.a == "gnd" && !hasNet(u.a) ? std::string() : u.a,
                  b = u.b == "gnd" && !hasNet(u.b) ? std::string() : u.b;
      if ((!a.empty() && !hasNet(a)) || (!b.empty() && !hasNet(b)))
        return why = "module `" + module + "` has no net `" + (!a.empty() && !hasNet(a) ? a : b) + "`", false;
      for (size_t k = 0; k < unknowns.size(); ++k) {
        const DeviceUnknown& f = unknowns[k];
        if (f.kind != DeviceUnknown::Flow) continue;
        if (f.pos == a && f.neg == b) return index = k, true;
        if (f.pos == b && f.neg == a) return index = k, sign = -1.0, true;
      }
      return why = "the flow of branch " + u.text + " is not an unknown of module `" + module + "`", false;
    }
    case TbUnknown::PortFlow:
      for (size_t k = 0; k < unknowns.size(); ++k)
        if (unknowns[k].kind == DeviceUnknown::Flow && unknowns[k].pos == "<" + u.a + ">") return index = k, true;
      return why = "port flow " + u.text + " is not an unknown of module `" + module + "`", false;
  }
  return false;
}

int RunnerCore::hold(const std::vector<TbBinding>& from, std::vector<Held>& to, bool portFlows) {
  for (const TbBinding& b : from) {
    if (!portFlows && b.unknown.kind == TbUnknown::PortFlow) return runUnsupported(err, "port flow " + b.unknown.text);
    size_t index;
    double sign;
    std::string why;
    if (!resolve(b.unknown, index, sign, why))
      return b.unknown.kind == TbUnknown::PortFlow ? runUnsupported(err, why)
                                                   : usage("line " + std::to_string(b.line) + ": " + why);
    to.push_back(Held{index, sign, &b});
    fixed[index] = 1;
  }
  return kRunOk;
}

void RunnerCore::applyWaves(double t) {
  if (waves.empty()) return;
  findSegment(t);
  for (const Held& h : waves) {
    const std::vector<double>& v = h.binding->values;
    const size_t n = std::min(v.size(), times.size()), k = segment - 1;
    double value = v.back();
    if (n > 0 && t <= times[0]) {
      value = v[0];
    } else if (segment < n && t == times[segment]) {
      value = v[segment];
    } else if (segment < n) {
      const double span = times[segment] - times[k];
      value = v[k] + (v[segment] - v[k]) * (t - times[k]) / span;
    }
    x[h.index] = h.sign * value;
  }
}

bool RunnerCore::waveCorner(double t) {
  findSegment(t);
  const size_t s = segment, n = times.size();
  if (s >= n || times[s] != t) return false;
  for (const Held& h : waves) {
    const std::vector<double>& v = h.binding->values;
    auto value = [&](size_t k) {
      return v[std::min(k, v.size() - 1)];
    };
    if (s + 1 == n || (value(s) - value(s - 1)) * (times[s + 1] - t) != (value(s + 1) - value(s)) * (t - times[s - 1]))
      return true;
  }
  return false;
}

double RunnerCore::stepEnd(double from, double to, double breakpoint, double bound) const {
  const double tol = 1e-12 * std::fabs(to);
  if (breakpoint > from + tol && breakpoint < to - tol) to = breakpoint;
  if (bound < to - from) {
    const double h = std::max(bound, 1e-9 * (times.back() - times.front()));
    if (h < (to - from) * (1 - 1e-9)) to = from + h;
  }
  return to;
}

int RunnerCore::countPoints(size_t& points) {
  constexpr size_t kMost = 4096;
  points = 1;
  for (const Testbench::SweepColumn c : tb.sweepOrder) {
    points *= tb.valuesOf(c).size();
    if (points > kMost) return usage("more than " + std::to_string(kMost) + " operating points");
  }
  return kRunOk;
}
std::vector<double> RunnerCore::sweepValues(size_t point) const {
  std::vector<double> values(tb.sweepOrder.size());
  for (size_t k = values.size(); k-- > 0;) {
    const std::vector<double>& column = tb.valuesOf(tb.sweepOrder[k]);
    values[k] = column[point % column.size()];
    point /= column.size();
  }
  return values;
}
std::vector<std::pair<std::string, double>> RunnerCore::sweptParameters(const std::vector<double>& values) const {
  std::vector<std::pair<std::string, double>> parameters;
  for (size_t k = 0; k < values.size(); ++k)
    if (tb.sweepOrder[k].parameter) parameters.emplace_back(tb.nameOf(tb.sweepOrder[k]), values[k]);
  return parameters;
}

bool RunnerCore::card(const std::vector<std::pair<std::string, double>>& psweep) {
  std::vector<ParamSetting> settings;
  std::vector<std::pair<std::string, std::string>> setNames;  // (parameter, as written)
  auto set = [&](const std::string& name, double v) -> bool {
    for (const DeviceParam& dp : device.params())
      if (dp.name == name) {
        if (dp.local) {
          err += "vera: --run: `" + name + "` of module `" + module +
                 "` is a localparam: nothing outside gives it a value (LRM 3.4.5)\n";
          return false;
        }
        ParamSetting ps;
        ps.name = dp.aliasOf.empty() ? name : dp.aliasOf;  // an alias sets its parameter (LRM 3.4.7)
        ps.value = v;
        for (const auto& [param, written] : setNames)
          if (param == ps.name && written != name) {
            err += "vera: --run: parameter `" + ps.name + "` of module `" + module + "` is given twice, as `" +
                   written + "` and as `" + name + "`\n";
            return false;
          }
        setNames.emplace_back(ps.name, name);
        settings.push_back(std::move(ps));
        return true;
      }
    if (isSimParamOverride(name)) return true;  // a simulator option (publishSimParams)
    err += "vera: --run: module `" + module + "` has no parameter `" + name + "`\n";
    return false;
  };
  for (const TbParam& p : tb.params)
    if (!set(p.name, p.values[0])) return status = kRunUsage, false;
  for (const auto& [name, v] : psweep)
    if (!set(name, v)) return status = kRunUsage, false;
  for (const auto& [name, v] : options.params)
    if (!set(name, v)) return status = kRunUsage, false;
  // What a default reads by `$simparam` is a parameter that the simulator gives (Analyzer::declareSimParams).
  std::vector<SimParam> table;  // made for the first such parameter
  for (const DeviceParam& dp : device.params()) {
    if (!dp.name.starts_with(kSimParamPrefix)) continue;
    if (table.empty()) table = publishedSimParams(0.0, 0.0, module), applySimParamOverrides(tb, table);
    for (const SimParam& sp : table)
      if (dp.name.substr(kSimParamPrefix.size()) == sp.name && sp.value != dp.defaultValue)
        settings.push_back({.name = dp.name, .value = sp.value});
  }
  std::string report;
  if (!device.bind(settings, report)) {
    out += report;
    status = kRunFailed;
    return false;
  }
  return true;
}

bool RunnerCore::satisfied(const DeviceResult& r) {
  const size_t nU = unknowns.size();
  const DeviceUnknown* const u = unknowns.data();
  for (size_t k = 0, n = freeIdx.size(); k < n; ++k) {
    const uint32_t i = freeIdx[k];
    const double* row = r.jacobian.data() + i * nU;
    const double off = std::fabs(r.residual[i]);
    if (off <= std::fabs(row[i]) * freeTol[k]) [[likely]]
      continue;  // its own unknown explains it
    if (std::isinf(freeTol[k])) continue;
    double sum = 0.0;
    for (size_t j = 0; j < nU; ++j)
      if (row[j] != 0.0 && !std::isinf(u[j].abstol)) sum += std::fabs(row[j]) * (u[j].abstol + 1e-6 * std::fabs(x[j]));
    if (!(off <= sum)) return unsatisfied = i, false;
  }
  return true;
}

bool RunnerCore::linear(PointInfo& pi, const DeviceResult& r) {
  const std::vector<double> at = x;
  for (size_t i : freeIdx) x[i] += 1.0 + 0.5 * std::fabs(x[i]);
  DeviceResult there;
  evalAt(pi, there);
  x = at;
  return there.jacobian == r.jacobian;
}

bool RunnerCore::newton(PointInfo& pi, DeviceResult& r) {
  const Found found = solve(pi, r);
  if (found == Found::No) {
    out += trouble;
    if (pi.step > 0.0) out += "note: with `//! tolerance` a step that fails is made shorter\n";
    status = kRunFailed;
  }
  return found == Found::Yes;
}

RunnerCore::Found RunnerCore::solve(PointInfo& pi, DeviceResult& r) {
  const size_t numFree = freeIdx.size();
  const Found found = numFree == 0 ? evaluate(pi, r) : solveFree(pi, r);
  if (freeIdx.size() != numFree) allHeld();  // (holdOpenLevels: for this point only)
  return found;
}

RunnerCore::Found RunnerCore::evaluate(PointInfo& pi, DeviceResult& r) {
  pi.iteration = ++iterations;
  evalAt(pi, r);
  if (!r.debugText.empty()) out += r.debugText;
  return checkEval(r) ? Found::Yes : Found::Failed;
}

// The unknowns a set of equations leaves open, by where its Jacobian (dense, over all unknowns) is not zero: those that
// can go without an equation when each equation is given to one unknown (the underdetermined part of Dulmage and
// Mendelsohn). `out` per entry of `free`.
static void openUnknowns(const std::vector<double>& jac, size_t numUnknowns, const std::vector<uint32_t>& free,
                         std::vector<uint8_t>& out) {
  const size_t n = free.size();
  std::vector<uint32_t> unknownOf(n, kNone32), equationOf(n, kNone32), stack;
  std::vector<uint8_t> tried;
  auto entry = [&](size_t row, size_t column) {
    return jac[free[row] * numUnknowns + free[column]] != 0.0;
  };
  std::function<bool(uint32_t)> give = [&](uint32_t column) {
    for (uint32_t row = 0; row < n; ++row) {
      if (tried[row] || !entry(row, column)) continue;
      tried[row] = 1;
      if (unknownOf[row] != kNone32 && !give(unknownOf[row])) continue;
      unknownOf[row] = column, equationOf[column] = row;
      return true;
    }
    return false;
  };
  for (uint32_t column = 0; column < n; ++column) {
    tried.assign(n, 0);
    give(column);
  }
  out.assign(n, 0);
  for (uint32_t column = 0; column < n; ++column)
    if (equationOf[column] == kNone32) out[column] = 1, stack.push_back(column);
  while (!stack.empty()) {  // an equation of an open unknown could be given to that one instead
    const uint32_t column = stack.back();
    stack.pop_back();
    for (uint32_t row = 0; row < n; ++row)
      if (const uint32_t other = unknownOf[row]; entry(row, column) && other != kNone32 && !out[other])
        out[other] = 1, stack.push_back(other);
  }
}

bool RunnerCore::holdOpenLevels(const DeviceResult& r) {
  if (r.jacobian.size() != x.size() * x.size()) return false;
  auto mayHold = [&](uint32_t i) {
    return tb.solve ? sim::isFilterNet(unknowns[i].name) : sim::isOwnNet(unknowns[i].name);
  };
  if (std::ranges::none_of(freeIdx, mayHold)) return false;
  const size_t before = freeIdx.size();
  for (std::vector<uint8_t> open;;) {  // one at a time: it may be what another one waits for
    openUnknowns(r.jacobian, x.size(), freeIdx, open);
    size_t k = 0;
    while (k < freeIdx.size() && !(open[k] && mayHold(freeIdx[k]))) ++k;
    if (k == freeIdx.size()) break;
    x[freeIdx[k]] = 0.0;
    freeIdx.erase(freeIdx.begin() + static_cast<std::ptrdiff_t>(k));
  }
  if (freeIdx.size() == before) return false;
  selectFree();
  return true;
}

RunnerCore::Found RunnerCore::solveFree(PointInfo& pi, DeviceResult& r) {
  const bool isStatic = pi.step == 0.0;
  if (isStatic) guess = x;
  Found found = iterate(pi, r, 100);
  if (found == Found::No && isStatic && holdOpenLevels(r)) found = iterate(pi, r, 100);
  if (found == Found::No) {
    const std::string why = trouble;
    for (bool gmin : {true, false}) {
      if (!isStatic || found != Found::No) break;
      x = guess;
      const bool near = gmin ? gminSteps(pi, r) : pseudoTransient(pi, r);
      shunt = 0.0;
      solver.forget();  // the entries of the shunts
      r.jacobian.clear();
      if (near)
        found = iterate(pi, r, 100);
      else if (status != kRunOk)
        found = Found::Failed;
    }
    if (found == Found::No) trouble = why;
  }
  return found;
}

bool RunnerCore::gminSteps(PointInfo& pi, DeviceResult& r) {
  shuntRef.assign(x.size(), 0.0);
  std::vector<double> at = x;
  double last = 0.0, factor = 10.0;
  shunt = 1e-2;
  for (;;) {
    const Found found = iterate(pi, r, 50);
    if (found == Found::Failed) return false;
    if (found == Found::Yes) {
      if (shunt <= 1e-13) return true;
      at = x;
      last = shunt;
      factor = std::min(factor * factor, 100.0);
    } else {
      x = at;
      if (last == 0.0) {
        if ((shunt *= 100.0) > 1e6) return false;
        continue;
      }
      if ((factor = std::sqrt(factor)) < 1.0001) return false;
    }
    shunt = std::max(last / factor, 1e-13);
  }
}

bool RunnerCore::pseudoTransient(PointInfo& pi, DeviceResult& r) {
  shuntRef = x;
  double h = 1e-6;
  for (int step = 0; step < 400 && h > 1e-30; ++step) {
    shunt = 1e-6 / h;
    const Found found = iterate(pi, r, 20);
    if (found == Found::Failed) return false;
    if (found == Found::Yes) {
      if (shunt < 1e-13) return true;
      shuntRef = x;
      h *= 4.0;
    } else {
      x = shuntRef;
      h /= 8.0;
    }
  }
  return false;
}

// A step that makes the residual non-finite, or a million times larger than at the last good iterate (an exponential
// overshot: `limexp` of a junction, LRM 4.5.13), is halved back towards that iterate. Past the halvings a finite one is
// taken.
RunnerCore::Found RunnerCore::evaluateIterate(PointInfo& pi, DeviceResult& r, bool first) {
  constexpr int kMaxHalvings = 60;
  constexpr double kGrowth = 1e6;
  auto isFinite = [&] {
    return finite(r.residual) && scan.finite;
  };
  double norm = 0.0;
  auto acceptable = [&] {
    scan = scanMatrix(r.jacobian, jacobianCells());
    norm = residualNorm(r);
    return isFinite() && (first || norm <= kGrowth * std::max(goodNorm, 1e-300));
  };
  evalAt(pi, r);
  if (!fatalAtIteration(r)) return Found::Failed;  // the iterate's output goes with it, $debug's too
  if (!r.debugText.empty()) out += r.debugText;
  if (!usable(r)) return Found::Failed;
  bool ok = acceptable();
  for (int h = 0; !ok && h < kMaxHalvings; ++h) {
    for (size_t i : freeIdx) x[i] = 0.5 * (x[i] + good[i]);
    evalAt(pi, r);
    if (!usable(r)) return Found::Failed;
    ok = acceptable();
  }
  if (!ok && !isFinite()) {
    trouble = r.failure.empty() ? "error: the residual of module `" + module + "` is not finite at this point\n"
                                : "error: " + r.failure + "\n";
    return Found::No;
  }
  good = x;
  goodNorm = norm;
  return Found::Yes;
}

// One Newton step. The update is always taken.
RunnerCore::Update RunnerCore::update(const DeviceResult& r, bool last) {
  Update u;
  const size_t n = freeIdx.size();
  const uint32_t* const at = freeIdx.data();
  const double *const tol = freeTol.data(), *const residual = r.residual.data();
  double *const step = b.data(), *const to = x.data(), relative = stepTol;
  for (size_t k = 0; k < n; ++k) step[k] = tol[k] == INFINITY ? 0.0 : -residual[at[k]];
  u.left = solver.solve(r.jacobian, scan, b, jacobianCells());
  if (last) [[unlikely]]
    findWorst();
  bool small = true;
  for (size_t k = 0; k < n; ++k) {
    const double from = to[at[k]], by = step[k];
    small &= std::fabs(by) <= tol[k] + relative * std::fabs(from);
    to[at[k]] = from + by;
  }
  u.small = small;
  return u;
}

void RunnerCore::findWorst() {
  worst = 0;
  double worstRatio = 0.0;
  for (size_t k = 0; k < freeIdx.size(); ++k) {
    const size_t i = freeIdx[k];
    const double ratio = std::fabs(b[k]) / (freeTol[k] + stepTol * std::fabs(x[i]));
    if (ratio > worstRatio || !std::isfinite(b[k])) worstRatio = ratio, worst = i;
  }
}

RunnerCore::Found RunnerCore::iterate(PointInfo& pi, DeviceResult& r, int maxIterations) {
  good = x;
  goodNorm = 0.0;
  for (int iteration = 0; iteration < maxIterations; ++iteration) {
    pi.iteration = ++iterations;
    if (const Found usableOne = evaluateIterate(pi, r, iteration == 0); usableOne != Found::Yes) return usableOne;
    const Update last = update(r, iteration + 1 == maxIterations);
    bool moves = true;
    if (last.small && !r.limited && !r.vetoed) {
      double size = 0.0;
      for (double v : x) size = std::max(size, std::fabs(v));
      if (last.left.significant(size) && shunt == 0.0 && linear(pi, r)) {
        if (pi.step == 0.0 && holdOpenLevels(r)) {
          good = x;
          continue;
        }
        out += "error: the equations of module `" + module + "` have no solution at this point: the one of `" +
               unknowns[freeIdx[last.left.equation]].name +
               "` contradicts the others (a loop of potential sources, or a flow that has nowhere to go)\n";
        status = kRunFailed;
        return Found::Failed;
      }
      // The solution is the updated x: the point is evaluated there (same iteration
      // number), and that evaluation is the one printed and accepted. If it vetoes
      // the point ($discontinuity(-1)), the iteration goes on.
      evalAt(pi, r);
      if (shunt > 0.0 ? !usable(r) : !checkEval(r)) return Found::Failed;
      if (!r.vetoed) {
        if (satisfied(r)) return Found::Yes;
        moves = false;
      }
    }
    if (iteration + 1 == maxIterations)
      trouble = options.title + ": did not converge after " + std::to_string(maxIterations) + " Newton iterations: " +
                (moves ? "x[" + unknowns[worst].name + "] still moving\n"
                       : "the equation of `" + unknowns[unsatisfied].name + "` is off by " +
                             sci(r.residual[unsatisfied]) + "\n");
  }
  return Found::No;
}

void RunnerCore::writeEquations(const DeviceResult& r) {
  const size_t nU = unknowns.size();
  for (size_t i = 0; i < nU; ++i) {
    out += "  res[" + unknowns[i].name + "] = " + sci(r.residual[i]) + "\n";
    if (r.jacobian.size() == nU * nU)
      for (size_t j = 0; j < nU; ++j)
        if (r.jacobian[i * nU + j] != 0.0)
          out += "    d res[" + unknowns[i].name + "]/d x[" + unknowns[j].name + "] = " + sci(r.jacobian[i * nU + j]) +
                 "\n";
  }
}

int RunnerCore::controlSteps() {
  stepOptions = tb.step;
  std::string why;
  if (!options.tolerance.empty() && !parseTolerance(options.tolerance, stepOptions, why))
    return usage("--tolerance: " + why);
  if (stepOptions.on && times.size() < 2) stepOptions.on = false;  // no transient
  if (stepOptions.on && !tb.solve) return usage("`//! tolerance` needs `//! solve`");
  if (stepOptions.on && !device.chargeSites(chargeSites, why)) return runUnsupported(err, why);
  return kRunOk;
}

bool RunnerCore::startAfresh(const PointInfo& to, DeviceResult& r) {
  control.startShort(lastTime, nextStop(to.time), nextBound);
  do {
    PointInfo pi = to;
    pi.initialStep = pi.finalStep = false;
    pi.time = lastTime + control.after();
    pi.since(pi.time - lastTime);
    pi.moveTo(pi.time);
    pi.integral = control.formShort();
    pi.afresh = true;
    device.chargeHistory(control.history());
    applyWaves(pi.time);
    const Found found = solve(pi, r);
    if (found == Found::Failed) return false;
    if (found == Found::No) {
      x = xLast;
      control.settle();
      return true;
    }
    readSolution();
  } while (!control.settled());
  return true;
}

void RunnerCore::formStep(PointInfo& pi) {
  pi.integral = control.form(pi.dt);
  pi.afresh = control.euler();
  pi.eventTol = control.reltol() * pi.dt;
  device.chargeHistory(control.history());
  if (control.smooth())
    for (const double ahead = pi.dt / (lastTime - timeBefore); uint32_t i : freeIdx)
      x[i] = xLast[i] + (xLast[i] - xBefore[i]) * ahead;
}

bool RunnerCore::shorterStep(const PointInfo& pi) {
  dropPoint();
  control.failed();
  if (!control.tooShort()) return true;
  out +=
      trouble + "error: at t = " + formatShortest(lastTime) + " no step is short enough (down to " + sci(pi.dt) + ")\n";
  status = kRunFailed;
  return false;
}

void RunnerCore::acceptStep(double t, bool restart) {
  control.accept(t);
  if (restart) control.restart();
  event = NAN;
  std::swap(xBefore, xLast);
  xLast = x;
  timeBefore = lastTime;
}

}  // namespace vams
