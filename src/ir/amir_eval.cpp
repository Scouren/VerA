// Reference interpreter for AMIR (AmirMachine), the legacy one-shot `evaluate` built on
// it, the Jacobian checker and --eval output.
#include <algorithm>
#include <cmath>
#include <map>

#include "vams/ir/amir.h"
#include "vams/ir/amir_machine.h"
#include "vams/sim/format.h"

namespace vams {

namespace {
constexpr double kBoltzmann = 1.380649e-23, kCharge = 1.602176634e-19;

// Partial derivatives of a two-argument Math built-in at (x, y), where v = f(x, y).
// EXTEND(builtin): the derivative the reference interpreter uses. It is written
// independently of builtinDerivative in autodiff.cpp on purpose: the two are compared.
void builtinPartials(Builtin b, double x, double y, double v, double& dx, double& dy) {
  dx = 0.0;
  dy = 0.0;
  switch (b) {
    case Builtin::Sin: dx = std::cos(x); return;
    case Builtin::Cos: dx = -std::sin(x); return;
    case Builtin::Tan: dx = 1.0 + v * v; return;
    case Builtin::Tanh: dx = 1.0 - v * v; return;
    case Builtin::Atan: dx = 1.0 / (1.0 + x * x); return;
    case Builtin::Exp:
    case Builtin::Limexp: dx = v; return;
    case Builtin::Ln: dx = 1.0 / x; return;
    case Builtin::Log: dx = 1.0 / (x * std::log(10.0)); return;
    case Builtin::Sqrt: dx = 0.5 / v; return;
    case Builtin::Abs: dx = x < 0.0 ? -1.0 : 1.0; return;
    case Builtin::Pow:
      dx = y * std::pow(x, y - 1.0);
      dy = x > 0.0 ? v * std::log(x) : 0.0;
      return;
    case Builtin::Min:
      dx = x < y ? 1.0 : 0.0;
      dy = 1.0 - dx;
      return;
    case Builtin::Max:
      dx = x > y ? 1.0 : 0.0;
      dy = 1.0 - dx;
      return;
    case Builtin::Ddt:
    case Builtin::Idt:
    case Builtin::Temperature:
    case Builtin::Vt:
    case Builtin::Abstime:
    case Builtin::Count_:
      return;
  }
}
}  // namespace

std::string amirKernelGap(const AmirModule& m) {
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::SysTask: return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
      case AOp::FlowUnknown: return "a branch flow that is an unknown (a potential contribution or a current probe)";
      case AOp::FlowProbe: return "reading the flow of a branch (`I(a,b)` on the right-hand side)";
      default: break;
    }
  }
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Arg: return "an argument list";
      case AOp::Const:
        if (inst.type == Type::String) return "a string value";
        break;
      default: break;
    }
  }
  return {};
}

// ---- AmirMachine -------------------------------------------------------------------------------
AmirMachine::AmirMachine(const AmirModule& m, const StringInterner& names) : m_(m), names_(names) {
  params = m.paramDefaults;
  hierName = std::string(names.str(m.name));
  for (const ir::Inst& inst : m.body.insts)
    if (static_cast<AOp>(inst.op) == AOp::FlowProbe) {
      bool known = false;
      for (const Probe& pr : probes_) known = known || (pr.pos == inst.a && pr.neg == inst.b);
      if (!known) probes_.push_back(Probe{inst.a, inst.b, 0.0, {}});
    }
  reset();
}

void AmirMachine::reset() {
  q_.assign(m_.numStates, 0.0);
  qAccepted_.assign(m_.numStates, 0.0);
  qValid_.assign(m_.numStates, 0);
  strs_ = m_.strings;
  for (Probe& pr : probes_) {
    pr.value = 0.0;
    pr.tangent.clear();
  }
}

void AmirMachine::accept() {
  qAccepted_ = q_;
  std::fill(qValid_.begin(), qValid_.end(), uint8_t(1));
}

struct AmirMachine::Impl {
  AmirMachine& self;
  const AmirModule& m;
  const MachinePoint& p;
  MachineResult& r;
  size_t nU;
  bool tangents;
  std::string strobeText;   // $strobe prints at the end of the step (LRM 9.4): after everything else of this evaluation
  // Per branch-flow unknown: what was contributed to the branch in this pass. Contributions
  // of one kind add up; a contribution of the other kind discards them (LRM 5.6.1.3).
  struct BranchSum {
    uint8_t mode = 0;   // 0 nothing yet, 1 flow, 2 potential
    double value = 0.0;
    std::vector<double> tangent;
  };
  std::vector<BranchSum> branch;
  std::vector<Probe> probeSums;   // per probes_ entry: the flow contributed in this pass

  // The flow unknown of branch (pos, neg): its index and the sign with which (pos, neg)
  // reads it (a branch may be written in either direction). kNone32 if it has none.
  uint32_t flowOf(uint32_t pos, uint32_t neg, double& sign) const {
    for (uint32_t k = 0; k < m.flows.size(); ++k) {
      if (m.flows[k].pos == pos && m.flows[k].neg == neg) return sign = 1.0, k;
      if (m.flows[k].pos == neg && m.flows[k].neg == pos) return sign = -1.0, k;
    }
    return kNone32;
  }
  uint32_t probeOf(uint32_t pos, uint32_t neg, double& sign) const {
    for (uint32_t k = 0; k < self.probes_.size(); ++k) {
      if (self.probes_[k].pos == pos && self.probes_[k].neg == neg) return sign = 1.0, k;
      if (self.probes_[k].pos == neg && self.probes_[k].neg == pos) return sign = -1.0, k;
    }
    return kNone32;
  }

  double potential(uint32_t net) const { return net == kNone32 || net >= p.x.size() ? 0.0 : p.x[net]; }
  double* T(uint32_t i) { return self.tan_.data() + size_t(i) * nU; }

  // The arguments of a task or function call: the `arg` cells of its list, in order.
  void collectArgs(uint32_t list, std::vector<uint32_t>& cells) const {
    cells.clear();
    for (uint32_t c = list; c != kNone32; c = m.body.insts[c].b) cells.push_back(c);
  }

  FormatArg formatArg(uint32_t cell) const {
    const ir::Inst& a = m.body.insts[cell];
    uint32_t cls = a.c == kNone32 ? 0 : a.c;
    if (cls & argclass::kNull) return FormatArg::null();
    double v = self.val_[cell];
    switch (a.type) {
      case Type::String: {
        size_t id = static_cast<size_t>(v);
        return FormatArg::string(id < self.strs_.size() ? std::string_view(self.strs_[id]) : std::string_view(), (cls & argclass::kLiteral) != 0);
      }
      case Type::Integer: {
        uint32_t bits = cls & argclass::kBitsMask;
        return FormatArg::integer(std::isfinite(v) ? static_cast<int64_t>(v) : 0, static_cast<uint16_t>(bits ? bits : 32), bits == 0 || (cls & argclass::kSigned) != 0);
      }
      default: return FormatArg::real(v);
    }
  }

  void formatIssues(SysTask task, const std::vector<FormatIssue>& issues) {
    for (const FormatIssue& fi : issues) {
      std::string what;
      switch (fi.kind) {
        case FormatIssue::MissingArgument: what = std::string("conversion `%") + fi.conversion + "` has no argument"; break;
        case FormatIssue::ExtraArgument: what = "more arguments than the format string has conversions"; break;
        case FormatIssue::UnknownConversion: what = std::string("`%") + fi.conversion + "` is not a conversion"; break;
        case FormatIssue::TypeMismatch: what = std::string("conversion `%") + fi.conversion + "` does not match the type of its argument"; break;
      }
      r.messages.push_back(std::string(info(task).spelling) + ": " + what);
    }
  }

  // EXTEND(systask): what a new system task does in the analog reference interpreter.
  void sysTask(const ir::Inst& inst) {
    SysTask task = static_cast<SysTask>(inst.a);
    const SysTaskInfo& ti = info(task);
    std::vector<uint32_t> cells;
    collectArgs(inst.b, cells);
    std::vector<FormatArg> args;
    for (uint32_t c : cells) args.push_back(formatArg(c));
    FormatOptions fo;
    fo.radix = ti.radix;
    fo.hierName = self.hierName;
    std::string library = "work." + std::string(self.names_.str(m.name));
    fo.libraryCell = library;
    std::vector<FormatIssue> issues;
    switch (ti.kind) {
      case SysTaskKind::Display: {
        std::string line;
        formatDisplay(args, fo, line, &issues);
        bool write = task == SysTask::Write || task == SysTask::WriteB || task == SysTask::WriteO || task == SysTask::WriteH;
        if (!write) line += '\n';
        bool strobe = task == SysTask::Strobe || task == SysTask::StrobeB || task == SysTask::StrobeO || task == SysTask::StrobeH;
        if (task == SysTask::Debug) r.debugText += line;
        else if (strobe) strobeText += line;
        else r.text += line;
        break;
      }
      case SysTaskKind::Severity: {
        // $fatal's first argument is its finish number (LRM 9.7.3), not part of the message.
        std::span<const FormatArg> message(args);
        if (task == SysTask::Fatal && !message.empty()) message = message.subspan(1);
        std::string line = task == SysTask::Fatal ? "fatal: " : task == SysTask::Error ? "error: " : task == SysTask::Warning ? "warning: " : "info: ";
        formatDisplay(message, fo, line, &issues);
        r.text += line + "\n";
        if (task == SysTask::Fatal) r.fatal = true;
        if (task == SysTask::Error) ++r.errors;
        break;
      }
      case SysTaskKind::Control:
        (task == SysTask::Finish ? r.finish : r.stop) = true;
        break;
    }
    formatIssues(task, issues);
  }

  void run() {
    const ir::Body& body = m.body;
    const size_t n = body.insts.size();
    std::vector<double>& val = self.val_;
    val.assign(n, 0.0);
    self.tan_.assign(tangents ? n * nU : 0, 0.0);
    r.residual.assign(nU, 0.0);
    r.jacobian.assign(tangents ? nU * nU : 0, 0.0);
    r.text.clear();
    r.debugText.clear();
    r.messages.clear();
    r.finish = r.stop = r.fatal = false;
    r.errors = 0;
    r.failure.clear();
    r.values.clear();
    r.executed.clear();
    r.contributions.clear();
    r.jacInsts.clear();
    if (self.trace) r.executed.assign(n, 0);
    strobeText.clear();
    branch.assign(m.flows.size(), BranchSum{});
    probeSums = self.probes_;
    for (Probe& pr : probeSums) {
      pr.value = 0.0;
      pr.tangent.assign(tangents ? nU : 0, 0.0);
    }

    // d(out)/dx = ka * d(a)/dx + kb * d(b)/dx
    auto lin = [&](uint32_t out, uint32_t a, double ka, uint32_t b = kNone32, double kb = 0.0) {
      if (!tangents) return;
      double* to = T(out);
      const double* ta = T(a);
      if (b == kNone32) {
        for (size_t u = 0; u < nU; ++u) to[u] = ka * ta[u];
      } else {
        const double* tb = T(b);
        for (size_t u = 0; u < nU; ++u) to[u] = ka * ta[u] + kb * tb[u];
      }
    };

    uint32_t block = 0, prev = kNone32;
    uint64_t steps = 0;
    std::vector<double> phiValues, phiTangents;
    for (;;) {
      const ir::Block& blk = body.blocks[block];
      uint32_t next = kNone32;
      uint32_t i = blk.first;
      // The phis of a block read their inputs together, before any of them is written.
      uint32_t phiEnd = i;
      while (phiEnd < blk.first + blk.count && body.insts[phiEnd].op == ir::kOpPhi) ++phiEnd;
      if (phiEnd != i) {
        phiValues.clear();
        phiTangents.clear();
        for (uint32_t k = i; k < phiEnd; ++k) {
          uint32_t src = blk.pred[0] == prev ? body.insts[k].a : body.insts[k].b;
          phiValues.push_back(val[src]);
          if (tangents) phiTangents.insert(phiTangents.end(), T(src), T(src) + nU);
        }
        for (uint32_t k = i; k < phiEnd; ++k) {
          val[k] = phiValues[k - i];
          if (tangents) std::copy_n(phiTangents.begin() + static_cast<std::ptrdiff_t>((k - i) * nU), nU, T(k));
          if (self.trace) r.executed[k] = 1;
        }
        i = phiEnd;
      }
      for (; i < blk.first + blk.count; ++i) {
        const ir::Inst& inst = body.insts[i];
        AOp op = static_cast<AOp>(inst.op);
        if (self.trace) r.executed[i] = 1;
        if (++steps > self.stepLimit) {
          r.failure = "evaluation did not finish within " + std::to_string(self.stepLimit) + " instructions (a loop that never ends?)";
          return;
        }
        // EXTEND(amir-op): run-time meaning of a new non-arithmetic op.
        switch (op) {
          case AOp::Phi: break;   // handled above
          case AOp::Br: next = inst.a; break;
          case AOp::CondBr: next = val[inst.a] != 0.0 ? inst.b : inst.c; break;
          case AOp::Ret: finishRun(); return;
          case AOp::Const: val[i] = m.consts[inst.a]; break;
          case AOp::Param: val[i] = inst.a < self.params.size() ? self.params[inst.a] : m.paramDefaults[inst.a]; break;
          case AOp::Potential:
            val[i] = potential(inst.a) - potential(inst.b);
            if (tangents) {
              if (inst.a != kNone32 && inst.a < nU) T(i)[inst.a] += 1.0;
              if (inst.b != kNone32 && inst.b < nU) T(i)[inst.b] -= 1.0;
            }
            break;
          case AOp::SysQuery:
            switch (static_cast<Builtin>(inst.a)) {
              case Builtin::Temperature: val[i] = p.temperature; break;
              case Builtin::Vt: val[i] = kBoltzmann * p.temperature / kCharge; break;
              case Builtin::Abstime: val[i] = p.abstime; break;
              default: val[i] = 0.0; break;
            }
            break;
          case AOp::Ddt:
            if (p.ddtGiven) {   // legacy: the caller supplies d/dt
              val[i] = inst.b < p.ddtOverride.size() ? p.ddtOverride[inst.b] : 0.0;
              break;
            }
            // Backward Euler from the last accepted point; a static solve has no d/dt.
            self.q_[inst.b] = val[inst.a];
            if (p.dt > 0.0 && self.qValid_[inst.b]) {
              val[i] = (val[inst.a] - self.qAccepted_[inst.b]) / p.dt;
              lin(i, inst.a, 1.0 / p.dt);
            }
            break;
          case AOp::Select: {
            uint32_t chosen = val[inst.a] != 0.0 ? inst.b : inst.c;
            val[i] = val[chosen];
            lin(i, chosen, 1.0);
            break;
          }
          case AOp::Call: {
            Builtin b = static_cast<Builtin>(inst.a);
            double x = val[inst.b], y = inst.c == kNone32 ? 0.0 : val[inst.c];
            val[i] = evalBuiltin(b, x, y);
            if (tangents) {
              double dx, dy;
              builtinPartials(b, x, y, val[i], dx, dy);
              lin(i, inst.b, dx, inst.c, dy);
            }
            break;
          }
          case AOp::ContribFlow:
          case AOp::ContribPotential:
            contribute(i, inst, op == AOp::ContribFlow);
            break;
          case AOp::JacResist:
          case AOp::JacReact:
            if (self.trace) r.jacInsts.push_back(MachineResult::JacInst{inst.a, inst.b, op == AOp::JacReact, val[inst.c]});
            break;
          case AOp::FlowUnknown: {
            size_t at = m.nets.size() + inst.a;
            val[i] = at < p.x.size() ? p.x[at] : 0.0;
            if (tangents) T(i)[at] = 1.0;
            break;
          }
          case AOp::FlowProbe: {   // what the previous pass over the body contributed to the branch (see eval)
            double sign = 1.0;
            uint32_t k = probeOf(inst.a, inst.b, sign);
            if (k == kNone32) break;
            const Probe& pr = self.probes_[k];
            val[i] = sign * pr.value;
            if (tangents && pr.tangent.size() == nU)
              for (size_t u = 0; u < nU; ++u) T(i)[u] = sign * pr.tangent[u];
            break;
          }
          case AOp::Arg:
            val[i] = val[inst.a];
            lin(i, inst.a, 1.0);
            break;
          case AOp::SysTask:
            sysTask(inst);
            break;
          // Arithmetic: the value has one shared definition (evalArith); the derivative is here.
          case AOp::Neg:
            val[i] = evalArith(op, inst.type, val[inst.a], 0.0);
            lin(i, inst.a, -1.0);
            break;
          case AOp::IntToReal:
            val[i] = evalArith(op, inst.type, val[inst.a], 0.0);
            lin(i, inst.a, 1.0);
            break;
          case AOp::Add:
          case AOp::Sub:
          case AOp::Mul:
          case AOp::Div:
          case AOp::Mod:
          case AOp::Pow: {
            double x = val[inst.a], y = val[inst.b];
            double v = val[i] = evalArith(op, inst.type, x, y);
            if (!tangents || inst.type != Type::Real) break;
            switch (op) {
              case AOp::Add: lin(i, inst.a, 1.0, inst.b, 1.0); break;
              case AOp::Sub: lin(i, inst.a, 1.0, inst.b, -1.0); break;
              case AOp::Mul: lin(i, inst.a, y, inst.b, x); break;
              case AOp::Div: lin(i, inst.a, 1.0 / y, inst.b, -v / y); break;
              case AOp::Mod: lin(i, inst.a, 1.0, inst.b, -std::trunc(x / y)); break;
              default: lin(i, inst.a, y * std::pow(x, y - 1.0), inst.b, x > 0.0 ? v * std::log(x) : 0.0); break;
            }
            break;
          }
          // Piecewise-constant results: no derivative.
          case AOp::LogNot:
          case AOp::BitNot:
          case AOp::RealToInt:
          case AOp::CmpLt:
          case AOp::CmpLe:
          case AOp::CmpGt:
          case AOp::CmpGe:
          case AOp::CmpEq:
          case AOp::CmpNe:
          case AOp::LogAnd:
          case AOp::LogOr:
          case AOp::BitAnd:
          case AOp::BitOr:
          case AOp::BitXor:
            val[i] = evalArith(op, inst.type, val[inst.a], inst.b == kNone32 ? 0.0 : val[inst.b]);
            break;
          case AOp::Count_:
          case AOp::None_:
            break;
        }
      }
      if (next == kNone32) {
        finishRun();
        return;
      }
      prev = block;
      block = next;
    }
  }

  // A contribution to the branch (pos, neg). A flow leaves `pos` and enters `neg`.
  void contribute(uint32_t i, const ir::Inst& inst, bool flow) {
    double v = self.val_[inst.c];
    if (self.trace) r.contributions.push_back(MachineResult::Contribution{i, flow, inst.a, inst.b, v});
    const double* t = tangents ? T(inst.c) : nullptr;
    double sign = 1.0;
    if (uint32_t k = flowOf(inst.a, inst.b, sign); k != kNone32) {
      // The branch has its flow as an unknown: the contribution goes into its branch equation.
      BranchSum& bs = branch[k];
      uint8_t mode = flow ? 1 : 2;
      if (bs.mode != mode) {
        bs.mode = mode;
        bs.value = 0.0;
        bs.tangent.assign(tangents ? nU : 0, 0.0);
      }
      bs.value += sign * v;
      if (t)
        for (size_t u = 0; u < nU; ++u) bs.tangent[u] += sign * t[u];
      return;
    }
    if (!flow) return;   // lowering gives every potential-contributed branch a flow unknown
    stamp(inst.a, inst.b, v, t);
    if (uint32_t k = probeOf(inst.a, inst.b, sign); k != kNone32) {
      probeSums[k].value += sign * v;
      if (t)
        for (size_t u = 0; u < nU; ++u) probeSums[k].tangent[u] += sign * t[u];
    }
  }

  // Adds a flow `v` through (pos, neg) to the node equations.
  void stamp(uint32_t pos, uint32_t neg, double v, const double* t) {
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? pos : neg;
      double sign = side == 0 ? 1.0 : -1.0;
      if (node == kNone32 || node >= nU) continue;
      r.residual[node] += sign * v;
      if (t)
        for (size_t u = 0; u < nU; ++u) r.jacobian[node * nU + u] += sign * t[u];
    }
  }

  void finishRun() {
    // Branches whose flow is an unknown: the flow enters the node equations, and the
    // branch gets its own equation (row nets + k):
    //   potential source   V(pos) - V(neg) - (what was contributed) = 0
    //   flow source        I - (what was contributed) = 0
    //   probe              V(pos) - V(neg) = 0
    const size_t nets = m.nets.size();
    for (uint32_t k = 0; k < m.flows.size(); ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      const BranchSum& bs = branch[k];
      size_t row = nets + k;
      double flow = row < p.x.size() ? p.x[row] : 0.0;
      std::vector<double> unit(tangents ? nU : 0, 0.0);
      if (tangents) unit[row] = 1.0;
      stamp(f.pos, f.neg, flow, tangents ? unit.data() : nullptr);
      bool potentialEquation = bs.mode == 2 || (bs.mode == 0 && f.probeOnly);
      if (potentialEquation) {
        r.residual[row] = potential(f.pos) - potential(f.neg) - bs.value;
        if (tangents) {
          if (f.pos != kNone32) r.jacobian[row * nU + f.pos] += 1.0;
          if (f.neg != kNone32) r.jacobian[row * nU + f.neg] -= 1.0;
        }
      } else {
        r.residual[row] = flow - bs.value;
        if (tangents) r.jacobian[row * nU + row] += 1.0;
      }
      if (tangents && bs.tangent.size() == nU)
        for (size_t u = 0; u < nU; ++u) r.jacobian[row * nU + u] -= bs.tangent[u];
    }
    r.text += strobeText;
    if (self.trace) r.values = self.val_;
  }
};

void AmirMachine::eval(const MachinePoint& p, MachineResult& r) {
  Impl impl{*this, m_, p, r, numUnknowns(), p.tangents, {}, {}, {}};
  // A flow_probe reads what the whole body contributes to its branch, wherever in the
  // body it stands (LRM 5.4.2.2). So the body is run again with the sums of the last
  // pass until a pass reproduces them; without a probe one pass is all there is.
  constexpr int kMaxPasses = 8;
  for (int pass = 0;; ++pass) {
    impl.run();
    if (probes_.empty() || !r.failure.empty()) return;
    bool same = true;
    for (size_t k = 0; k < probes_.size(); ++k) {
      double a = probes_[k].value, b = impl.probeSums[k].value;
      same = same && (a == b || std::fabs(a - b) <= 1e-15 * std::max(std::fabs(a), std::fabs(b)) || (std::isnan(a) && std::isnan(b)));
      same = same && probes_[k].tangent == impl.probeSums[k].tangent;
    }
    probes_ = impl.probeSums;
    if (same) return;
    if (pass + 1 == kMaxPasses) {
      r.messages.push_back("a branch flow that is read depends on itself: its value did not settle in " + std::to_string(kMaxPasses) + " passes");
      return;
    }
  }
}

// ---- the one-shot interface ----------------------------------------------------------------------
void evaluate(const AmirModule& m, const EvalInput& in, EvalOutput& out) {
  StringInterner noNames;
  AmirMachine machine(m, noNames);
  machine.trace = true;
  if (!in.params.empty()) machine.params = in.params;
  std::vector<double> x(m.nets.size(), 0.0);
  for (size_t i = 0; i < x.size() && i < in.netPotentials.size(); ++i) x[i] = in.netPotentials[i];
  MachinePoint p;
  p.x = x;
  p.temperature = in.temperature;
  p.abstime = in.abstime;
  p.ddtOverride = in.ddt;
  p.ddtGiven = true;
  p.tangents = false;
  MachineResult r;
  machine.eval(p, r);
  out.values = std::move(r.values);
  out.executed = std::move(r.executed);
  if (out.values.size() < m.body.insts.size()) out.values.resize(m.body.insts.size(), 0.0);
  out.contributions.clear();
  out.jacobian.clear();
  for (const MachineResult::Contribution& c : r.contributions) out.contributions.push_back(EvalOutput::Contribution{c.inst, c.flow, c.pos, c.neg, c.value});
  for (const MachineResult::JacInst& j : r.jacInsts) out.jacobian.push_back(EvalOutput::JacEntry{j.contribInst, j.net, j.reactive, j.value});
}

namespace {
double contributionValue(const EvalOutput& o, uint32_t inst, bool* found) {
  for (const EvalOutput::Contribution& c : o.contributions)
    if (c.inst == inst) {
      *found = true;
      return c.value;
    }
  *found = false;
  return 0.0;
}
}  // namespace

bool checkJacobian(const AmirModule& m, const EvalInput& in, double relTolerance, std::string& report) {
  EvalOutput base;
  evaluate(m, in, base);
  // Sum the Jacobian instructions per (contribution, net, channel).
  std::map<std::pair<uint32_t, uint32_t>, double> adResist, adReact;
  for (const EvalOutput::JacEntry& j : base.jacobian) (j.reactive ? adReact : adResist)[{j.contribInst, j.net}] += j.value;

  std::vector<std::pair<uint32_t, uint32_t>> ddts;   // (state slot, operand instruction)
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Ddt && base.executed[i]) ddts.emplace_back(m.body.insts[i].b, m.body.insts[i].a);

  bool ok = true;
  char line[256];
  auto compare = [&](const char* what, uint32_t contrib, uint32_t net, double ad, double fd) {
    double scale = std::max({1.0, std::fabs(ad), std::fabs(fd)});
    bool match = std::fabs(ad - fd) <= relTolerance * scale;
    std::snprintf(line, sizeof(line), "  %s  d(@%u)/dV(net %u): autodiff %.9g, finite difference %.9g  %s\n", what, contrib, net, ad, fd, match ? "ok" : "MISMATCH");
    report += line;
    ok = ok && match;
  };

  for (uint32_t net = 0; net < m.nets.size(); ++net) {
    EvalInput plus = in, minus = in;
    plus.netPotentials.resize(m.nets.size(), 0.0);
    minus.netPotentials.resize(m.nets.size(), 0.0);
    double h = 1e-6 * std::max(1.0, std::fabs(plus.netPotentials[net]));
    plus.netPotentials[net] += h;
    minus.netPotentials[net] -= h;
    EvalOutput op, om;
    evaluate(m, plus, op);
    evaluate(m, minus, om);
    for (const EvalOutput::Contribution& c : base.contributions) {
      bool fp, fm;
      double vp = contributionValue(op, c.inst, &fp), vm = contributionValue(om, c.inst, &fm);
      if (!fp || !fm) continue;   // the step crossed a branch: no derivative to compare
      double fdResist = (vp - vm) / (2 * h);
      double ad = adResist.count({c.inst, net}) ? adResist[{c.inst, net}] : 0.0;
      if (ad != 0.0 || std::fabs(fdResist) > 1e-12) compare("resistive", c.inst, net, ad, fdResist);

      // Reactive: sum over ddt states of dC/d(ddt_s) * d(q_s)/dV(net).
      double fdReact = 0.0;
      for (const auto& d : ddts) {
        EvalInput dp = in, dm = in;
        dp.ddt.resize(m.numStates, 0.0);
        dm.ddt.resize(m.numStates, 0.0);
        dp.ddt[d.first] += 1e-3;
        dm.ddt[d.first] -= 1e-3;
        EvalOutput odp, odm;
        evaluate(m, dp, odp);
        evaluate(m, dm, odm);
        bool a, b;
        double dCdD = (contributionValue(odp, c.inst, &a) - contributionValue(odm, c.inst, &b)) / 2e-3;
        double dQdV = (op.values[d.second] - om.values[d.second]) / (2 * h);
        if (a && b) fdReact += dCdD * dQdV;
      }
      double adQ = adReact.count({c.inst, net}) ? adReact[{c.inst, net}] : 0.0;
      if (adQ != 0.0 || std::fabs(fdReact) > 1e-12) compare("reactive ", c.inst, net, adQ, fdReact);
    }
  }
  return ok;
}

void dumpEval(const AmirModule& m, const EvalInput& in, const StringInterner& strings, std::string& out) {
  EvalOutput o;
  evaluate(m, in, o);
  auto net = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[n])); };
  out += "module " + std::string(strings.str(m.name)) + "\n";
  for (const EvalOutput::Contribution& c : o.contributions) {
    out += std::string("  ") + (c.flow ? "I(" : "V(") + net(c.pos) + ", " + net(c.neg) + ") <+ " + formatReal(c.value) + "\n";
    std::map<std::pair<bool, uint32_t>, double> sums;   // (reactive, net) -> value
    for (const EvalOutput::JacEntry& j : o.jacobian)
      if (j.contribInst == c.inst) sums[{j.reactive, j.net}] += j.value;
    for (const auto& s : sums)
      out += std::string("    ") + (s.first.first ? "d(charge)/dV(" : "d/dV(") + net(s.first.second) + ") = " + formatReal(s.second) + "\n";
  }
}

std::expected<EvalInput, std::string> parseEvalPoint(const AmirModule& m, const StringInterner& strings, std::string_view text) {
  EvalInput in;
  in.netPotentials.assign(m.nets.size(), 0.0);
  in.params = m.paramDefaults;
  while (!text.empty()) {
    size_t comma = text.find_first_of(", ");
    std::string_view item = text.substr(0, comma);
    text = comma == std::string_view::npos ? std::string_view() : text.substr(comma + 1);
    if (item.empty()) continue;
    size_t eq = item.find('=');
    if (eq == std::string_view::npos) return std::unexpected("expected name=value, got `" + std::string(item) + "`");
    std::string_view name = item.substr(0, eq);
    double value = std::strtod(std::string(item.substr(eq + 1)).c_str(), nullptr);
    bool found = false;
    for (size_t i = 0; i < m.nets.size(); ++i)
      if (strings.str(m.nets[i]) == name) {
        in.netPotentials[i] = value;
        found = true;
      }
    for (size_t i = 0; i < m.params.size(); ++i)
      if (strings.str(m.params[i]) == name) {
        in.params[i] = value;
        found = true;
      }
    if (name == "$temperature") {
      in.temperature = value;
      found = true;
    }
    if (!found) return std::unexpected("module `" + std::string(strings.str(m.name)) + "` has no net or parameter named `" + std::string(name) + "`");
  }
  return in;
}

}  // namespace vams
