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

}  // namespace

std::string amirKernelGap(const AmirModule& m) {
  for (const ir::Inst& inst : m.body.insts) {
    switch (static_cast<AOp>(inst.op)) {
      case AOp::SysTask: return "system task `" + std::string(kSysTasks[inst.a].spelling) + "`";
      case AOp::CallN:
      case AOp::CallOp: return "`" + std::string(kBuiltins[inst.a].spelling) + "`";
      case AOp::Load:
      case AOp::Store: return "a variable that keeps its value from one point to the next";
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
  memAccepted_.assign(m_.memoryCells(), 0.0);
  for (const AmirModule::MemoryVar& mv : m_.memory)
    for (size_t k = 0; k < mv.init.size() && k < mv.count; ++k) memAccepted_[mv.first + k] = mv.init[k];
  mem_ = memAccepted_;
  ops_.assign(m_.numStates, OpState{});
  opsNext_ = ops_;
  tAccepted_ = 0.0;
  hasAccepted_ = false;
  strs_ = m_.strings;
  for (Probe& pr : probes_) {
    pr.value = 0.0;
    pr.tangent.clear();
  }
}

void AmirMachine::accept() {
  qAccepted_ = q_;
  std::fill(qValid_.begin(), qValid_.end(), uint8_t(1));
  memAccepted_ = mem_;
  ops_ = opsNext_;
  tAccepted_ = tEval_;
  hasAccepted_ = true;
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

  std::string where() const { return p.reportAt.empty() ? std::string() : " (at " + std::string(p.reportAt) + ")"; }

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
        r.text += line + where() + "\n";
        if (task == SysTask::Fatal) r.fatal = true;
        if (task == SysTask::Error) ++r.errors;
        break;
      }
      case SysTaskKind::Control: {
        // The argument is what to print (LRM 9.7.1, table 9-25): 0 nothing, 1 (the
        // default) the time and the location, 2 statistics as well.
        (task == SysTask::Finish ? r.finish : r.stop) = true;
        double level = cells.empty() ? 1.0 : self.val_[cells[0]];
        if (level >= 1.0) r.text += std::string(ti.spelling) + " called in `" + self.hierName + "`" + where() + "\n";
        break;
      }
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
    self.mem_ = self.memAccepted_;
    self.memTan_.assign(tangents ? self.mem_.size() * nU : 0, 0.0);
    self.opsNext_ = self.ops_;
    self.tEval_ = p.abstime;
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
            if (inst.type == Type::Integer) val[i] = std::trunc(val[i]);
            if (tangents && inst.type == Type::Real) {
              double args[2] = {x, y}, d[2] = {0.0, 0.0};
              builtinPartials(b, args, val[i], d);
              lin(i, inst.b, d[0], inst.c, d[1]);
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
          case AOp::Load: {
            size_t cell = memoryCell(inst);
            if (cell == SIZE_MAX) break;
            val[i] = self.mem_[cell];
            if (tangents) std::copy_n(self.memTan_.begin() + static_cast<std::ptrdiff_t>(cell * nU), nU, T(i));
            break;
          }
          case AOp::Store: {
            size_t cell = memoryCell(inst);
            if (cell == SIZE_MAX) break;
            self.mem_[cell] = val[inst.c];
            if (tangents) std::copy_n(T(inst.c), nU, self.memTan_.begin() + static_cast<std::ptrdiff_t>(cell * nU));
            break;
          }
          case AOp::CallN:
            callN(i, inst);
            break;
          case AOp::CallOp:
            callOp(i, inst);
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

  // The memory cell a load or store addresses (SIZE_MAX with `failure` set if the index is outside the variable).
  size_t memoryCell(const ir::Inst& inst) {
    const AmirModule::MemoryVar& mv = m.memory[inst.a];
    if (inst.b == kNone32) return mv.first;
    double index = self.val_[inst.b];
    if (!(index >= 0 && index < mv.count)) {
      r.failure = "index " + std::to_string(static_cast<long long>(index)) + " is outside array `" + std::string(self.names_.str(mv.name)) + "`";
      return SIZE_MAX;
    }
    return mv.first + static_cast<size_t>(index);
  }

  std::string_view stringOf(uint32_t cell) const {
    size_t id = static_cast<size_t>(self.val_[cell]);
    return id < self.strs_.size() ? std::string_view(self.strs_[id]) : std::string_view();
  }

  // analysis("name", ...): LRM 4.6.1, table 4-18. The kinds of the runner map onto the
  // table's columns: a dc analysis is "dc" and "static"; the operating point a transient
  // starts from is "tran", "ic" and "static"; a transient point is "tran".
  bool analysisIs(std::string_view name) const {
    switch (p.analysis) {
      case AnalysisKind::Static: return name == "static";
      case AnalysisKind::Ic: return name == "ic" || name == "static" || name == "tran";
      case AnalysisKind::Nodeset: return name == "nodeset" || name == "static";
      case AnalysisKind::Dc: return name == "dc" || name == "static";
      case AnalysisKind::Tran: return name == "tran";
      case AnalysisKind::Ac: return name == "ac";
      case AnalysisKind::Noise: return name == "noise";
    }
    return false;
  }

  // EXTEND(builtin): the meaning of a pure built-in that is not compiled as `call`.
  void callN(uint32_t i, const ir::Inst& inst) {
    Builtin b = static_cast<Builtin>(inst.a);
    std::vector<uint32_t> cells;
    collectArgs(inst.b, cells);
    std::vector<double>& val = self.val_;
    auto arg = [&](size_t k, double fallback) { return k < cells.size() ? val[cells[k]] : fallback; };
    if (isPureMath(b)) {
      std::vector<double> args, partials(cells.size(), 0.0);
      for (uint32_t c : cells) args.push_back(val[c]);
      val[i] = evalBuiltinN(b, args);
      if (inst.type == Type::Integer) val[i] = std::trunc(val[i]);
      if (!tangents || inst.type != Type::Real) return;
      builtinPartials(b, args, val[i], partials);
      double* to = T(i);
      for (size_t k = 0; k < cells.size(); ++k) {
        if (partials[k] == 0.0) continue;
        const double* from = T(cells[k]);
        for (size_t u = 0; u < nU; ++u) to[u] += partials[k] * from[u];
      }
      return;
    }
    switch (b) {
      case Builtin::Vt: val[i] = kBoltzmann * arg(0, p.temperature) / kCharge; return;
      case Builtin::Temperature: val[i] = p.temperature; return;
      case Builtin::Abstime:
      case Builtin::Realtime: val[i] = p.abstime; return;
      case Builtin::Analysis:
        for (uint32_t c : cells)
          if (analysisIs(stringOf(c))) val[i] = 1.0;
        return;
      case Builtin::Simparam: {
        std::string_view name = cells.empty() ? std::string_view() : stringOf(cells[0]);
        for (const auto& [key, value] : self.simparams)
          if (key == name) {
            val[i] = value;
            return;
          }
        if (cells.size() > 1) {
          val[i] = val[cells[1]];
          return;
        }
        r.failure = "$simparam: the simulator has no parameter \"" + std::string(name) + "\" and the call gives no default";
        return;
      }
      case Builtin::SimparamStr: {
        std::string_view name = cells.empty() ? std::string_view() : stringOf(cells[0]);
        for (const auto& [key, value] : self.simparamStrings)
          if (key == name) {
            val[i] = static_cast<double>(internString(value));
            return;
          }
        r.failure = "$simparam$str: the simulator has no string parameter \"" + std::string(name) + "\"";
        return;
      }
      case Builtin::ParamGiven: {
        size_t index = static_cast<size_t>(arg(0, 0.0));
        val[i] = index < self.paramGiven.size() && self.paramGiven[index] ? 1.0 : 0.0;
        return;
      }
      case Builtin::PortConnected: {
        size_t index = static_cast<size_t>(arg(0, 0.0));
        val[i] = self.portConnected.empty() || (index < self.portConnected.size() && self.portConnected[index]) ? 1.0 : 0.0;
        return;
      }
      case Builtin::Mfactor:
      case Builtin::Hflip:
      case Builtin::Vflip: val[i] = 1.0; return;
      case Builtin::Xposition:
      case Builtin::Yposition:
      case Builtin::Angle: val[i] = 0.0; return;
      // Small-signal sources: zero in every large-signal analysis (LRM 4.6.3, 4.6.4).
      case Builtin::AcStim:
      case Builtin::WhiteNoise:
      case Builtin::FlickerNoise: val[i] = 0.0; return;
      default: val[i] = 0.0; return;
    }
  }

  uint32_t internString(std::string_view text) {
    for (uint32_t k = 0; k < self.strs_.size(); ++k)
      if (self.strs_[k] == text) return k;
    self.strs_.emplace_back(text);
    return static_cast<uint32_t>(self.strs_.size() - 1);
  }

  // EXTEND(builtin): the meaning of an analog operator or event function. `st` is the
  // state the operator leaves for the next point; `acc` what the last accepted point left.
  void callOp(uint32_t i, const ir::Inst& inst) {
    Builtin b = static_cast<Builtin>(inst.a);
    std::vector<uint32_t> cells;
    collectArgs(inst.b, cells);
    std::vector<double>& val = self.val_;
    auto arg = [&](size_t k, double fallback) { return k < cells.size() ? val[cells[k]] : fallback; };
    const OpState& acc = self.ops_[inst.c];
    OpState& st = self.opsNext_[inst.c];
    st.valid = true;
    const bool stepping = p.dt > 0.0 && acc.valid;   // a transient step from an accepted point
    // d(result)/dx = k * d(argument 0)/dx
    auto follow = [&](double k) {
      if (!tangents || cells.empty() || k == 0.0) return;
      const double* from = T(cells[0]);
      double* to = T(i);
      for (size_t u = 0; u < nU; ++u) to[u] = k * from[u];
    };
    switch (b) {
      // ---- events (LRM 5.10) ------------------------------------------------------------------
      case Builtin::InitialStep:
      case Builtin::FinalStep: {
        bool flag = b == Builtin::InitialStep ? p.initialStep : p.finalStep;
        bool named = cells.empty();
        for (uint32_t c : cells) named = named || analysisIs(stringOf(c));
        val[i] = flag && named ? 1.0 : 0.0;
        return;
      }
      case Builtin::Cross: {   // the expression goes through zero between two transient points (LRM 5.10.3.1)
        double x = arg(0, 0.0), dir = arg(1, 0.0), enable = arg(4, 1.0);
        st.a = x;
        bool rising = stepping && acc.a < 0.0 && x >= 0.0, falling = stepping && acc.a > 0.0 && x <= 0.0;
        val[i] = enable != 0.0 && ((rising && dir >= 0.0) || (falling && dir <= 0.0)) ? 1.0 : 0.0;
        return;
      }
      case Builtin::Above: {   // the expression becomes non-negative; also at the first point of any analysis (LRM 5.10.3.2)
        double x = arg(0, 0.0), enable = arg(3, 1.0);
        st.a = x;
        val[i] = enable != 0.0 && x >= 0.0 && (!acc.valid || acc.a < 0.0) ? 1.0 : 0.0;
        return;
      }
      case Builtin::Timer: {   // at start_time, and every period after it (LRM 5.10.3.3)
        double start = arg(0, 0.0), period = arg(1, 0.0), enable = arg(3, 1.0);
        auto eventsUpTo = [&](double t) -> double {
          double tol = 1e-12 * std::max(1.0, std::fabs(t));
          if (t < start - tol) return 0.0;
          return period > 0.0 ? std::floor((t - start) / period + 1e-9) + 1.0 : 1.0;
        };
        double now = eventsUpTo(p.abstime);
        bool fire;
        if (self.hasAccepted_ && p.dt > 0.0) {
          fire = now > eventsUpTo(self.tAccepted_);
        } else {   // no step to look back over: an event time must be this very point
          double tol = 1e-12 * std::max(1.0, std::fabs(p.abstime));
          double last = period > 0.0 && now > 0.0 ? start + (now - 1.0) * period : start;
          fire = now > 0.0 && std::fabs(p.abstime - last) <= tol;
        }
        val[i] = enable != 0.0 && fire ? 1.0 : 0.0;
        return;
      }
      case Builtin::Absdelta: val[i] = 0.0; return;
      // ---- analog operators (LRM 4.5) -------------------------------------------------------
      case Builtin::Idt:
      case Builtin::Idtmod: {
        // Backward Euler: y(t) = y(t - dt) + dt x(t). A static solve yields the initial condition.
        double x = arg(0, 0.0), ic = arg(1, 0.0);
        bool reset = b == Builtin::Idt && arg(2, 0.0) != 0.0;
        double y = stepping && !reset ? acc.a + p.dt * x : ic;
        if (stepping && !reset) follow(p.dt);
        if (b == Builtin::Idtmod && cells.size() > 2) {
          double modulus = arg(2, 0.0), offset = arg(3, 0.0);
          if (modulus > 0.0) {
            double w = std::fmod(y - offset, modulus);
            if (w < 0.0) w += modulus;
            y = offset + w;
          }
        }
        st.a = y;
        val[i] = y;
        return;
      }
      case Builtin::Ddx: {   // argument 1 is the index of the unknown (lowering put it there)
        size_t unknown = static_cast<size_t>(arg(1, 0.0));
        val[i] = tangents && unknown < nU && !cells.empty() ? T(cells[0])[unknown] : 0.0;
        return;   // the derivative of a derivative is not tracked: it is taken as constant
      }
      case Builtin::Absdelay: {
        double x = arg(0, 0.0), td = std::max(0.0, arg(1, 0.0));
        st.hist = acc.hist;
        st.hist.push_back(p.abstime);
        st.hist.push_back(x);
        if (!stepping || td <= 0.0) {
          val[i] = x;
          follow(1.0);
          return;
        }
        double tq = p.abstime - td;
        const std::vector<double>& hs = st.hist;   // (time, value) pairs, ascending
        size_t n = hs.size() / 2;
        if (tq <= hs[0]) {
          val[i] = hs[1];   // before the history starts: the first value
          return;
        }
        for (size_t k = 1; k < n; ++k) {
          double t0 = hs[2 * (k - 1)], t1 = hs[2 * k];
          if (tq > t1 && k + 1 < n) continue;
          double f = t1 > t0 ? (tq - t0) / (t1 - t0) : 1.0;
          val[i] = hs[2 * (k - 1) + 1] + f * (hs[2 * k + 1] - hs[2 * (k - 1) + 1]);
          if (k + 1 == n) follow(f);   // interpolating towards the current point
          return;
        }
        val[i] = x;
        return;
      }
      case Builtin::Transition: {
        // A piecewise-constant input becomes a piecewise-linear output: a change of the
        // input seen at this point starts a ramp `td` later that takes the rise or the
        // fall time (LRM 4.5.8). State: a = the input last seen, b = the output before
        // the first scheduled ramp, hist = ramps as (start, end, target) triples.
        double x = arg(0, 0.0), td = std::max(0.0, arg(1, 0.0)), rise = std::max(0.0, arg(2, 0.0)), fall = cells.size() > 3 ? std::max(0.0, arg(3, 0.0)) : rise;
        auto outputAt = [](const OpState& s, double t) {
          double y = s.b;
          for (size_t k = 0; k + 3 <= s.hist.size(); k += 3) {
            double t0 = s.hist[k], t1 = s.hist[k + 1], target = s.hist[k + 2];
            if (t < t0) break;
            y = t >= t1 || t1 <= t0 ? target : y + (target - y) * (t - t0) / (t1 - t0);
            if (t < t1) break;
          }
          return y;
        };
        if (!stepping) {   // a static solve, or the first point: the output is the input
          st.a = x;
          st.b = x;
          st.hist.clear();
          val[i] = x;
          follow(1.0);
          return;
        }
        st = acc;
        st.valid = true;
        if (x != acc.a) {
          // Ramps that have not started by the time the new one does are cancelled; the
          // new ramp leaves from wherever the output is then.
          double t0 = p.abstime + td;
          OpState kept;
          kept.b = acc.b;
          for (size_t k = 0; k + 3 <= acc.hist.size(); k += 3)
            if (acc.hist[k] < t0) kept.hist.insert(kept.hist.end(), acc.hist.begin() + static_cast<std::ptrdiff_t>(k), acc.hist.begin() + static_cast<std::ptrdiff_t>(k) + 3);
          double from = outputAt(kept, t0);
          // A ramp still in progress at t0 is cut there.
          for (size_t k = 0; k + 3 <= kept.hist.size(); k += 3)
            if (kept.hist[k + 1] > t0) {
              kept.hist[k + 1] = t0;
              kept.hist[k + 2] = from;
            }
          double duration = x > from ? rise : fall;
          kept.hist.push_back(t0);
          kept.hist.push_back(t0 + duration);
          kept.hist.push_back(x);
          st.hist = kept.hist;
          st.b = kept.b;
          st.a = x;
        }
        val[i] = outputAt(st, p.abstime);
        return;
      }
      case Builtin::Slew: {   // the output follows the input no faster than the given rates (LRM 4.5.9)
        double x = arg(0, 0.0);
        double up = cells.size() > 1 ? arg(1, 0.0) : INFINITY;
        double down = cells.size() > 2 ? arg(2, 0.0) : -up;
        double y = x;
        bool limited = false;
        if (stepping) {
          double hi = acc.a + p.dt * std::fabs(up), lo = acc.a - p.dt * std::fabs(down);
          if (std::isfinite(up) && up != 0.0 && y > hi) y = hi, limited = true;
          if (std::isfinite(down) && down != 0.0 && y < lo) y = lo, limited = true;
        }
        st.a = y;
        val[i] = y;
        if (!limited) follow(1.0);
        return;
      }
      case Builtin::LastCrossing: {   // the time of the last zero crossing; negative before the first (LRM 4.5.10)
        double x = arg(0, 0.0), dir = arg(1, 0.0);
        st.a = x;
        st.b = acc.valid ? acc.b : -1.0;
        bool rising = stepping && acc.a < 0.0 && x >= 0.0, falling = stepping && acc.a > 0.0 && x <= 0.0;
        if ((rising && dir >= 0.0) || (falling && dir <= 0.0))
          st.b = self.tAccepted_ + (p.abstime - self.tAccepted_) * (x != acc.a ? (0.0 - acc.a) / (x - acc.a) : 1.0);
        val[i] = st.b;
        return;
      }
      case Builtin::Limit:   // limiting is a matter between the model and the solver's iteration: the value is the access itself
        val[i] = arg(0, 0.0);
        follow(1.0);
        return;
      default:
        val[i] = 0.0;
        return;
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
