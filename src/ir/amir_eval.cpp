// Reference interpreter for AMIR (AmirMachine), the legacy one-shot `evaluate` built on
// it, the Jacobian checker and --eval output.
#include <algorithm>
#include <cmath>
#include <map>

#include "arith.h"
#include "vams/base/int_semantics.h"
#include "vams/ir/amir.h"
#include "vams/ir/amir_machine.h"
#include "vams/ir/runtime_calls.h"
#include "vams/sim/format.h"
#include "vams_gm.h"
#include "../vpi/analog_systf.h"  // VPI hook: Builtin::VpiSystf

namespace vams {

// ---- AmirMachine -------------------------------------------------------------------------------
AmirMachine::AmirMachine(const AmirModule& m, const StringInterner& names) : m_(m), names_(names) {
  params = m.paramDefaults;
  hierName = std::string(names.str(m.name));
  ctx_.libraryCell = "work." + std::string(names.str(m.name));
  for (const ir::Inst& inst : m.body.insts)
    if (static_cast<AOp>(inst.op) == AOp::FlowProbe) {
      bool known = false;
      for (const Probe& pr : probes_) known = known || (pr.key == kNone32 && pr.pos == inst.a && pr.neg == inst.b);
      if (!known) probes_.push_back(Probe{inst.a, inst.b, kNone32, 0.0, {}});
    } else if (static_cast<AOp>(inst.op) == AOp::FlowProbeKeyed) {
      bool known = false;
      for (const Probe& pr : probes_) known = known || pr.key == inst.a;
      if (!known) probes_.push_back(Probe{m.keyed[inst.a].pos, m.keyed[inst.a].neg, inst.a, 0.0, {}});
    }
  for (uint32_t k = 0; k < m_.flows.size(); ++k)  // I(<p>) is no branch between nets
    if (!m_.flows[k].port && flowPairs_.add(m_.flows[k].pos, m_.flows[k].neg) == flowOfPair_.size())
      flowOfPair_.push_back(k);
  ops_.assign(m_.numStates, vams_op_state{});
  opsNext_.assign(m_.numStates, vams_op_state{});
  reset();
}

AmirMachine::~AmirMachine() {
  for (vams_op_state& s : ops_) vams_op_state_free(&s);
  for (vams_op_state& s : opsNext_) vams_op_state_free(&s);
}

void AmirMachine::reset() {
  q_.assign(m_.numStates, 0.0);
  qAccepted_.assign(m_.numStates, 0.0);
  qValid_.assign(m_.numStates, 0);
  qSeen_.assign(m_.numStates, 0);
  restart_ = false;
  memAccepted_.assign(m_.memoryCells(), 0.0);
  for (const AmirModule::MemoryVar& mv : m_.memory)
    for (size_t k = 0; k < mv.init.size() && k < mv.count; ++k) memAccepted_[mv.first + k] = mv.init[k];
  mem_ = memAccepted_;
  for (vams_op_state& s : ops_) vams_op_state_free(&s);
  for (vams_op_state& s : opsNext_) vams_op_state_free(&s);
  tAccepted_ = 0.0;
  hasAccepted_ = false;
  analogInitialPending = true;
  vams_ctx_reset(&ctx_);
  strs_ = m_.strings;
  if (strs_.empty()) strs_.emplace_back();  // handle 0 is the empty string
  for (Probe& pr : probes_) {
    pr.value = 0.0;
    pr.tangent.clear();
  }
}

void AmirMachine::accept() {
  qAccepted_ = q_;
  std::fill(qValid_.begin(), qValid_.end(), uint8_t(1));
  memAccepted_ = mem_;
  for (size_t k = 0; k < ops_.size(); ++k) vams_op_state_copy(&ops_[k], &opsNext_[k]);
  tAccepted_ = tEval_;
  hasAccepted_ = true;
  restart_ = false;
  analogInitialPending = false;
  vams_ctx_accept(&ctx_);
}

bool AmirMachine::holdsWaveforms() const {
  return std::ranges::any_of(qSeen_, [](uint8_t seen) { return seen != 0; }) ||
         std::ranges::any_of(opsNext_, [](const vams_op_state& s) { return (s.flags & VAMS_OP_DYNAMIC) != 0; });
}

bool AmirMachine::acceptWaveforms() {
  if (!hasAccepted_ || !holdsWaveforms()) return false;
  for (size_t k = 0; k < q_.size(); ++k)
    if (qSeen_[k]) qAccepted_[k] = q_[k], qValid_[k] = 1;
  for (size_t k = 0; k < ops_.size(); ++k)
    if (opsNext_[k].flags & VAMS_OP_DYNAMIC) vams_op_state_copy(&ops_[k], &opsNext_[k]);
  restart_ = true;
  return true;
}

struct AmirMachine::Impl {
  AmirMachine& self;
  const AmirModule& m;
  const MachinePoint& p;
  MachineResult& r;
  size_t nU;
  bool tangents;
  // Tangent width: nU, or in a small-signal evaluation (DevicePoint::smallSignal) 2 * W,
  // W = nU + 1: the real parts of d/d x[u] and of d/d stimulus, then their imaginary parts.
  size_t nT = nU;
  size_t W = nU + 1;
  double omega = 0.0;
  uint8_t ss = 0;    // DevicePoint::smallSignal
  vams_step step{};  // where this evaluation is, as the run-time library sees it
  std::vector<BranchSum>& branch = self.branch_;
  std::vector<Probe> probeSums = {};                     // per probes_ entry: the flow contributed in this pass
  std::vector<double> phiValues = {}, phiTangents = {};  // of the block that begins (phis)
  std::vector<AmirMachine::TangentSpan> phiSpans = {};

  // The flow unknown of branch (pos, neg): its index and the sign with which (pos, neg)
  // reads it (a branch may be written in either direction). kNone32 if it has none.
  uint32_t flowOf(uint32_t pos, uint32_t neg, double& sign) const {
    const uint32_t pair = self.flowPairs_.find(pos, neg);
    if (pair == PairTable::kNone) return kNone32;
    const uint32_t k = self.flowOfPair_[pair];
    return sign = m.flows[k].pos == pos && m.flows[k].neg == neg ? 1.0 : -1.0, k;
  }
  uint32_t probeOf(uint32_t pos, uint32_t neg, double& sign) const {
    for (uint32_t k = 0; k < self.probes_.size(); ++k) {
      if (self.probes_[k].key != kNone32) continue;
      if (self.probes_[k].pos == pos && self.probes_[k].neg == neg) return sign = 1.0, k;
      if (self.probes_[k].pos == neg && self.probes_[k].neg == pos) return sign = -1.0, k;
    }
    return kNone32;
  }

  double potential(uint32_t net) const { return net == kNone32 || net >= p.x.size() ? 0.0 : p.x[net]; }
  // The tangent of instruction i, one entry per column. Few columns of a large system are
  // not zero, and those of neighbouring nets are close together, so each row has a span
  // that covers them: loops over a tangent run over its span, and what is outside it is 0.
  using Span = AmirMachine::TangentSpan;
  const double* T(uint32_t i) const { return self.tan_.data() + size_t(i) * nT; }
  Span spanOf(uint32_t i) const { return self.spans_[i]; }
  // A row holds what the instruction wrote when it last ran, in this evaluation or an earlier one: who writes one
  // clears it, and nobody reads the row of an instruction that has not run (SSA). An instruction that may write
  // nothing clears its row then, too.
  Span all() const { return Span{0, static_cast<uint32_t>(nT)}; }
  double* writeT(uint32_t i, Span s) {  // the row, to be written inside `s`: zero there and outside
    clearT(i);
    self.spans_[i] = s;
    return self.tan_.data() + size_t(i) * nT;
  }
  double* overwriteT(uint32_t i, Span s) {  // ... by one who writes every column of `s`: they are not zero before
    if (const Span old = self.spans_[i]; old.lo != s.lo || old.hi != s.hi) return writeT(i, s);
    return self.tan_.data() + size_t(i) * nT;
  }
  [[gnu::always_inline]] void clearT(uint32_t i) {
    Span& s = self.spans_[i];
    std::fill(self.tan_.begin() + static_cast<std::ptrdiff_t>(size_t(i) * nT + s.lo),
              self.tan_.begin() + static_cast<std::ptrdiff_t>(size_t(i) * nT + s.hi), 0.0);
    s = Span{0, 0};
  }
  static Span both(Span x, Span y) {
    return x.lo == x.hi ? y : y.lo == y.hi ? x : Span{std::min(x.lo, y.lo), std::max(x.hi, y.hi)};
  }

  // Whether value `id` is not 0. The bits of a 64-bit integer are no number: those of 1 << 63 are -0.0.
  bool truth(uint32_t id) const {
    const double v = self.val_[id];
    return m.body.insts[id].type == Type::Long ? longOf(v) != 0 : v != 0.0;
  }

  // The arguments of a task or function call: the `arg` cells of its list, in order.
  void collectArgs(uint32_t list, std::vector<uint32_t>& cells) const {
    cells.clear();
    for (uint32_t c = list; c != kNone32; c = m.body.insts[c].b) cells.push_back(c);
  }

  // One argument as the run-time library takes it (runtime/vams_sim.h).
  vams_arg argOf(uint32_t cell) const {
    const ir::Inst& a = m.body.insts[cell];
    uint32_t cls = a.c == kNone32 ? 0 : a.c;
    vams_arg out{};
    if (cls & argclass::kNull) {
      out.kind = VAMS_ARG_NULL;
      return out;
    }
    double v = self.val_[cell];
    switch (a.type) {
      case Type::String: {
        std::string_view text = stringOf(cell);
        out.kind = VAMS_ARG_STRING;
        out.flags = (cls & argclass::kLiteral) ? VAMS_ARG_LITERAL : 0;
        out.string = vams_str{text.data(), text.size()};
        break;
      }
      case Type::Long: {  // the 64 bits; wider values are them sign-extended
        uint32_t bits = cls & argclass::kBitsMask;
        out.kind = VAMS_ARG_INTEGER;
        out.flags = (bits == 0 || (cls & argclass::kSigned) ? VAMS_ARG_SIGNED : 0);
        out.bits = static_cast<uint16_t>(bits ? bits : 64);
        out.integer = longOf(v);
        out.real = static_cast<double>(out.integer);
        break;
      }
      case Type::Integer: {
        uint32_t bits = cls & argclass::kBitsMask;
        out.kind = VAMS_ARG_INTEGER;
        out.flags = (bits == 0 || (cls & argclass::kSigned) ? VAMS_ARG_SIGNED : 0) |
                    ((cls & argclass::kTime) ? VAMS_ARG_TIME : 0);
        out.bits = static_cast<uint16_t>(bits ? bits : 32);
        out.integer = std::isfinite(v) ? static_cast<int64_t>(v) : 0;
        out.real = v;
        break;
      }
      default:
        out.kind = VAMS_ARG_REAL;
        out.flags = (cls != kNone32 && (cls & argclass::kTime)) ? VAMS_ARG_TIME : 0;
        out.real = v;
        break;
    }
    return out;
  }
  std::vector<vams_arg> argsOf(const std::vector<uint32_t>& cells) const {
    std::vector<vams_arg> args;
    for (uint32_t c : cells) args.push_back(argOf(c));
    return args;
  }

  // EXTEND(builtin): a function with an effect, or one that fills variables ($scan$item
  // hands them out one by one, in the order of the arguments). What each one does is in
  // the run-time library (ir/runtime_calls.h names the function).
  void callImpure(uint32_t i, const ir::Inst& inst, const std::vector<uint32_t>& cells) {
    Builtin b = static_cast<Builtin>(inst.a);
    std::vector<double>& val = self.val_;
    vams_ctx* ctx = &self.ctx_;
    if (b == Builtin::ScanItem) {
      uint32_t k = cells.empty() ? 0 : static_cast<uint32_t>(val[cells[0]]);
      if (k >= ctx->scanned.size()) return;
      if (inst.type == Type::String)
        val[i] = static_cast<double>(internString(view(vams_sys_scan_string(ctx, k))));
      else if (inst.type == Type::Integer)
        val[i] = static_cast<double>(vams_sys_scan_integer(ctx, k));
      else
        val[i] = vams_sys_scan_real(ctx, k);
      return;
    }
    RuntimeFn fn = runtimeFn(b);
    std::vector<vams_arg> args = argsOf(cells);
    if (fn.strFn)
      val[i] = static_cast<double>(internString(view(fn.strFn(ctx, args.data(), static_cast<uint32_t>(args.size())))));
    else if (fn.fn)
      val[i] = fn.fn(ctx, args.data(), static_cast<uint32_t>(args.size()));
  }

  // EXTEND(systask): a task is executed by its group's function of the run-time library
  // (ir/runtime_calls.h); a new group gets its function there.
  void sysTask(const ir::Inst& inst) {
    std::vector<uint32_t> cells;
    collectArgs(inst.b, cells);
    std::vector<vams_arg> args = argsOf(cells);
    RuntimeTask task = runtimeTask(static_cast<SysTask>(inst.a));
    if (!task.fn) return;
    if (inst.flags & ir::kMonitorEmit) {  // the site number: the instruction's index (+1, 16 bits)
      task.fn(&self.ctx_, task.what | ((static_cast<uint32_t>(&inst - m.body.insts.data()) % 65535u + 1u) << 16),
              args.data(), static_cast<uint32_t>(args.size()));
      return;
    }
    if (inst.flags & ir::kInitialTask) {  // in an analog initial block (vamssim records what ends the run)
      vams_sys_initial_task(&self.ctx_, task.fn, task.what, args.data(), static_cast<uint32_t>(args.size()));
      return;
    }
    task.fn(&self.ctx_, task.what, args.data(), static_cast<uint32_t>(args.size()));
  }

  // Small signal: d(out) = (re + j im) * d(a), complex in the halves of the tangent.
  void acGain(uint32_t out, uint32_t a, double re, double im) {
    double* to = overwriteT(out, all());
    const double* ta = T(a);
    for (size_t u = 0; u < W; ++u) {
      double xr = ta[u], xi = ta[W + u];
      to[u] = (xr != 0.0 ? re * xr : 0.0) - (xi != 0.0 ? im * xi : 0.0);
      to[W + u] = (xi != 0.0 ? re * xi : 0.0) + (xr != 0.0 ? im * xr : 0.0);
    }
  }

  void run() {
    const ir::Inst* const insts = m.body.insts.data();
    begin();
    uint64_t left = self.stepLimit;  // instructions that may still run
    for (uint32_t block = 0, prev = kNone32; block != kNone32;) {
      const ir::Block& blk = m.body.blocks[block];
      uint32_t i = phis(blk, prev);
      const uint32_t last = blk.first + blk.count - 1;  // the terminator
      if (self.trace) std::fill(r.executed.begin() + i, r.executed.begin() + last + 1, uint8_t(1));
      const bool endless = last - i >= left;
      const uint32_t end = endless ? i + static_cast<uint32_t>(left) : last;
      left -= last - i + 1;
      for (; i < end; ++i) execute(i, insts[i]);
      if (endless) {
        r.failure = "evaluation did not finish within " + std::to_string(self.stepLimit) +
                    " instructions (a loop that never ends?)";
        return;
      }
      const ir::Inst& to = insts[last];
      prev = block;
      block = to.op == ir::kOpBr ? to.a : to.op == ir::kOpCondBr ? (truth(to.a) ? to.b : to.c) : kNone32;
    }
    finishRun();
  }

  // Everything as it is before the first instruction: tables of this size, results empty, state from the accepted point.
  void begin() {
    const size_t n = m.body.insts.size();
    self.val_.assign(n, 0.0);
    beginTangents(tangents ? n : 0);  // a module without nets has rows without columns
    beginResult(n);
    self.mem_ = self.memAccepted_;
    self.memTan_.assign(tangents ? self.mem_.size() * nT : 0, 0.0);
    for (size_t k = 0; k < self.ops_.size(); ++k) {
      vams_op_state_copy(&self.opsNext_[k], &self.ops_[k]);
      self.opsNext_[k].flags = 0;  // requests are per evaluation
    }
    beginContext();
    branch.resize(m.flows.size());
    for (BranchSum& bs : branch) bs.mode = 0, bs.value = 0.0, bs.tangent.clear();
    probeSums = self.probes_;
    for (Probe& pr : probeSums) {
      pr.value = 0.0;
      pr.tangent.assign(tangents ? nT : 0, 0.0);
    }
  }
  void beginTangents(size_t rows) {
    ss = tangents ? p.smallSignal : 0;
    W = nU + 1;
    nT = ss ? 2 * W : nU;
    omega = 2.0 * M_PI * p.freq;
    if (self.spans_.size() == rows && self.tan_.size() == rows * nT && self.spanWidth_ == nT) return;
    self.tan_.assign(rows * nT, 0.0);
    self.spans_.assign(rows, Span{0, 0});
    self.spanWidth_ = nT;
  }
  void beginResult(size_t n) {
    r.residual.assign(nU, 0.0);
    r.jacobian.assign(tangents ? nU * nT : 0, 0.0);
    r.text.clear();
    r.debugText.clear();
    r.messages.clear();
    r.finish = r.stop = r.fatal = r.discontinuity = false;
    r.errors = 0;
    r.boundStep = INFINITY;
    r.failure.clear();
    r.values.clear();
    r.executed.clear();
    r.contributions.clear();
    r.jacInsts.clear();
    if (self.trace) r.executed.assign(n, 0);
    r.retryAt = NAN;
    r.breakpoint = INFINITY;
    r.limited = false;
  }
  void beginContext() {
    self.tEval_ = p.abstime;
    step.abstime = p.abstime;
    step.dt = p.dt;
    step.t_accepted = self.tAccepted_;
    step.temperature = p.temperature;
    step.has_accepted = self.hasAccepted_;
    step.initial_step = p.initialStep;
    step.final_step = p.finalStep;
    step.analysis = static_cast<uint8_t>(p.analysis);
    step.iteration = p.iteration;
    step.event_dt = self.restart_ ? p.abstime - self.tAccepted_ : 0.0;
    step.int_dt = p.dtInt;
    step.event_tol = p.eventTol;
    step.afresh = p.afresh;
    self.ctx_.hierName = self.hierName;
    self.ctx_.reportAt = p.reportAt;
    self.ctx_.reportTime = p.reportTime;
    self.ctx_.analysisName = p.analysisName;
    vams_ctx_begin(&self.ctx_, &step);
  }

  // d(out)/dx = ka * d(a)/dx + kb * d(b)/dx
  void lin(uint32_t out, uint32_t a, double ka, uint32_t b = kNone32, double kb = 0.0) {
    if (!tangents) return;
    const Span s = b == kNone32 ? spanOf(a) : both(spanOf(a), spanOf(b));
    double* to = overwriteT(out, s);
    const double* ta = T(a);
    // A zero tangent stays zero whatever the slope: an infinite or NaN slope must not
    // reach a column the operand does not depend on.
    if (b == kNone32) {
      for (size_t u = s.lo; u < s.hi; ++u) to[u] = ta[u] != 0.0 ? ka * ta[u] : 0.0;
    } else {
      const double* tb = T(b);
      for (size_t u = s.lo; u < s.hi; ++u)
        to[u] = (ta[u] != 0.0 ? ka * ta[u] : 0.0) + (tb[u] != 0.0 ? kb * tb[u] : 0.0);
    }
  }
  // d(a / b) = (da - v * db) * (1 / b), the form of autodiff.cpp and the compiled kernels
  void quotient(uint32_t out, uint32_t a, uint32_t b, double v, double y) {
    if (!tangents) return;
    const Span s = both(spanOf(a), spanOf(b));
    double* to = overwriteT(out, s);
    const double *ta = T(a), *tb = T(b), reciprocal = 1.0 / y;
    for (size_t u = s.lo; u < s.hi; ++u) {
      const double t = tb[u] != 0.0 ? ta[u] - v * tb[u] : ta[u];
      to[u] = t != 0.0 ? reciprocal * t : 0.0;
    }
  }

  // The phis of a block read their inputs together, before any of them is written. The first instruction behind them.
  [[gnu::always_inline]] uint32_t phis(const ir::Block& blk, uint32_t prev) {
    const std::vector<ir::Inst>& insts = m.body.insts;
    std::vector<double>& val = self.val_;
    uint32_t end = blk.first;
    while (end < blk.first + blk.count && insts[end].op == ir::kOpPhi) ++end;
    if (end == blk.first) return end;
    phiValues.clear(), phiTangents.clear(), phiSpans.clear();
    for (uint32_t k = blk.first; k < end; ++k) {
      const uint32_t src = blk.pred[0] == prev ? insts[k].a : insts[k].b;
      phiValues.push_back(val[src]);
      if (!tangents) continue;
      phiSpans.push_back(spanOf(src));
      phiTangents.insert(phiTangents.end(), T(src) + phiSpans.back().lo, T(src) + phiSpans.back().hi);
    }
    const double* from = phiTangents.data();
    for (uint32_t k = blk.first; k < end; ++k) {
      val[k] = phiValues[k - blk.first];
      if (self.trace) r.executed[k] = 1;
      if (!tangents) continue;
      const Span s = phiSpans[k - blk.first];
      std::copy_n(from, s.hi - s.lo, overwriteT(k, s) + s.lo);
      from += s.hi - s.lo;
    }
    return end;
  }

  // EXTEND(amir-op): run-time meaning of a new op that is no branch.
  // (This, phis() and arithmetic() are part of the loop in run(): calls of them cost a tenth of the time.)
  [[gnu::always_inline]] void execute(uint32_t i, const ir::Inst& inst) {
    std::vector<double>& val = self.val_;
    const AOp op = static_cast<AOp>(inst.op);
    switch (op) {
      case AOp::Phi:
      case AOp::Br:
      case AOp::CondBr:
      case AOp::Ret:
      case AOp::Count_:
      case AOp::None_: break;  // run() and phis() do them
      case AOp::Const: val[i] = m.consts[inst.a]; break;
      case AOp::Param:
        if (inst.type == Type::String)
          val[i] = textValue(self.paramText, inst.a);
        else
          val[i] = inst.a < self.params.size() ? self.params[inst.a] : m.paramDefaults[inst.a];
        break;
      case AOp::Potential: readPotential(i, inst); break;
      case AOp::SysQuery: val[i] = sysQuery(static_cast<Builtin>(inst.a)); break;
      case AOp::Ddt: ddt(i, inst); break;
      case AOp::Select: {
        const uint32_t chosen = truth(inst.a) ? inst.b : inst.c;
        val[i] = val[chosen];
        lin(i, chosen, 1.0);
        break;
      }
      case AOp::Call: call(i, inst); break;
      case AOp::ContribFlow:
      case AOp::ContribPotential: contribute(i, inst, op == AOp::ContribFlow); break;
      case AOp::ContribIndirect: contributeIndirect(i, inst); break;
      case AOp::ContribKeyed: contributeKeyed(i, inst); break;
      case AOp::JacResist:
      case AOp::JacReact:
        if (self.trace) r.jacInsts.push_back(MachineResult::JacInst{inst.a, inst.b, op == AOp::JacReact, val[inst.c]});
        break;
      case AOp::FlowUnknown: {
        const size_t at = m.nets.size() + inst.a;
        val[i] = at < p.x.size() ? p.x[at] : 0.0;
        if (tangents) writeT(i, Span{static_cast<uint32_t>(at), static_cast<uint32_t>(at) + 1})[at] = 1.0;
        break;
      }
      case AOp::FlowProbeKeyed:
      case AOp::FlowProbe: probeFlow(i, inst); break;
      case AOp::Arg:
        val[i] = val[inst.a];
        lin(i, inst.a, 1.0);
        break;
      case AOp::Load: load(i, inst); break;
      case AOp::Store: store(inst); break;
      case AOp::CallN: callN(i, inst); break;
      case AOp::CallOp: callOp(i, inst); break;
      case AOp::SysTask: sysTask(inst); break;
      // Parameter set-up code (AmirModule::setup).
      case AOp::ParamIn:
        if (inst.type == Type::String)
          val[i] = textValue(self.paramTextIn, inst.a);
        else
          val[i] = inst.a < self.paramIn.size() ? self.paramIn[inst.a] : 0.0;
        break;
      case AOp::ParamSet: setParam(inst); break;
      case AOp::ParamCheck:
        if (val[inst.b] == 0.0) self.paramRangeFailures.push_back(inst.a);
        break;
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
      case AOp::Pow: arithmetic(i, inst); break;
      // Piecewise-constant results: no derivative.
      case AOp::CmpLt:
      case AOp::CmpLe:
      case AOp::CmpGt:
      case AOp::CmpGe:
      case AOp::CmpEq:
      case AOp::CmpNe:
        if (m.body.insts[inst.a].type == Type::String) {
          val[i] = compareTexts(op, stringOf(inst.a), stringOf(inst.b));
          break;
        }
        [[fallthrough]];
      case AOp::LogNot:
      case AOp::BitNot:
      case AOp::RealToInt:
      case AOp::LogAnd:
      case AOp::LogOr:
      case AOp::BitAnd:
      case AOp::BitOr:
      case AOp::BitXor:
      case AOp::Shl:
      case AOp::LShr:
      case AOp::AShr:
      case AOp::UDiv:
      case AOp::UMod: val[i] = evalArith(op, inst.type, val[inst.a], inst.b == kNone32 ? 0.0 : val[inst.b]); break;
      case AOp::Cvt:
        val[i] = evalConvert(m.body.insts[inst.a].type, inst.type, val[inst.a]);
        break;  // no derivative: an integer on one side
      case AOp::Bitcast: val[i] = val[inst.a]; break;
      case AOp::Same: val[i] = same(inst.a, inst.b); break;
      case AOp::Turn:
        if (tangents) writeT(i, Span{inst.c, inst.c + 1})[inst.c] = T(inst.a)[inst.b];
        break;
    }
  }

  void readPotential(uint32_t i, const ir::Inst& inst) {
    self.val_[i] = potential(inst.a) - potential(inst.b);
    if (!tangents) return;
    const bool a = inst.a != kNone32 && inst.a < nU, b = inst.b != kNone32 && inst.b < nU;
    Span s{0, 0};
    if (a) s = Span{inst.a, inst.a + 1};
    if (b) s = both(s, Span{inst.b, inst.b + 1});
    double* to = writeT(i, s);
    if (a) to[inst.a] += 1.0;
    if (b) to[inst.b] -= 1.0;
  }
  double sysQuery(Builtin what) const {
    switch (what) {
      case Builtin::Temperature: return p.temperature;
      case Builtin::Vt: return vams_sys_vt(p.temperature);
      case Builtin::Abstime: return p.abstime;
      default: return 0.0;
    }
  }
  // Backward Euler from the last accepted point; a static solve has no d/dt.
  void ddt(uint32_t i, const ir::Inst& inst) {
    std::vector<double>& val = self.val_;
    if (p.ddtGiven) {  // the caller supplies d/dt
      if (tangents) clearT(i);
      val[i] = inst.b < p.ddtOverride.size() ? p.ddtOverride[inst.b] : 0.0;
      return;
    }
    self.q_[inst.b] = val[inst.a];
    self.qSeen_[inst.b] = 1;
    if (ss) {  // small signal: j omega times the operand (nothing in the static part)
      acGain(i, inst.a, 0.0, ss == 1 ? omega : 0.0);
    } else if (p.dt > 0.0 && self.qValid_[inst.b]) {
      const double h = p.dtInt > 0.0 ? p.dtInt : p.dt;
      val[i] = (val[inst.a] - self.qAccepted_[inst.b]) / h;
      lin(i, inst.a, 1.0 / h);
    } else if (tangents) {
      clearT(i);
    }
  }
  void call(uint32_t i, const ir::Inst& inst) {
    std::vector<double>& val = self.val_;
    const Builtin b = static_cast<Builtin>(inst.a);
    const double x = val[inst.b], y = inst.c == kNone32 ? 0.0 : val[inst.c];
    if (!(inst.flags & ir::kTangent)) domainCheck(b, x, y);
    val[i] = evalBuiltin(b, x, y);
    if (inst.type == Type::Integer) val[i] = wrapInt32(std::trunc(val[i]));
    if (!tangents || inst.type != Type::Real) return;
    double args[2] = {x, y}, d[2] = {0.0, 0.0};
    builtinPartials(b, args, val[i], d);
    lin(i, inst.b, d[0], inst.c, d[1]);
  }
  // What the previous pass over the body contributed to the branch (see eval).
  void probeFlow(uint32_t i, const ir::Inst& inst) {
    double sign = 1.0;
    const uint32_t k = static_cast<AOp>(inst.op) == AOp::FlowProbe ? probeOf(inst.a, inst.b, sign) : probeOfKey(inst.a);
    if (k == kNone32) return;
    const Probe& pr = self.probes_[k];
    self.val_[i] = sign * pr.value;
    if (!tangents) return;
    if (pr.tangent.size() != nT) return clearT(i);
    double* to = overwriteT(i, all());
    for (size_t u = 0; u < nT; ++u) to[u] = sign * pr.tangent[u];
  }
  void load(uint32_t i, const ir::Inst& inst) {
    const size_t cell = memoryCell(inst);
    if (cell == SIZE_MAX) {  // outside the array: the element type's default, 0 or "" (1800 7.4.6)
      self.val_[i] = inst.type == Type::String ? static_cast<double>(internString("")) : 0.0;
      if (tangents) clearT(i);
      return;
    }
    self.val_[i] = self.mem_[cell];
    if (tangents) std::copy_n(self.memTan_.begin() + static_cast<std::ptrdiff_t>(cell * nT), nT, overwriteT(i, all()));
  }
  void store(const ir::Inst& inst) {
    const size_t cell = memoryCell(inst);
    if (cell == SIZE_MAX) return;
    self.mem_[cell] = self.val_[inst.c];
    if (tangents) std::copy_n(T(inst.c), nT, self.memTan_.begin() + static_cast<std::ptrdiff_t>(cell * nT));
  }
  double textValue(const std::vector<std::string>& texts, uint32_t param) {
    return static_cast<double>(
        internString(param < texts.size() ? std::string_view(texts[param]) : std::string_view()));
  }
  void setParam(const ir::Inst& inst) {
    if (inst.a >= self.params.size()) return;
    if (m.body.insts[inst.b].type != Type::String)
      self.params[inst.a] = self.val_[inst.b];
    else if (inst.a < self.paramText.size())
      self.paramText[inst.a] = std::string(stringOf(inst.b));
  }
  // + - * / % ** of two reals or integers: the value has one shared definition (arith.h); the derivative is here.
  [[gnu::always_inline]] void arithmetic(uint32_t i, const ir::Inst& inst) {
    const double x = self.val_[inst.a], y = self.val_[inst.b];
    double& v = self.val_[i];
    if (inst.type != Type::Real) {
      if (inst.type != Type::Long && !(inst.flags & ir::kTangent)) checkOperands(static_cast<AOp>(inst.op), x, y);
      v = evalArith(static_cast<AOp>(inst.op), inst.type, x, y);
      return;
    }
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Add:
        v = arith(AOp::Add, Type::Real, x, y);
        lin(i, inst.a, 1.0, inst.b, 1.0);
        break;
      case AOp::Sub:
        v = arith(AOp::Sub, Type::Real, x, y);
        lin(i, inst.a, 1.0, inst.b, -1.0);
        break;
      case AOp::Mul:
        v = arith(AOp::Mul, Type::Real, x, y);
        lin(i, inst.a, y, inst.b, x);
        break;
      case AOp::Div:
        v = arith(AOp::Div, Type::Real, x, y);
        quotient(i, inst.a, inst.b, v, y);
        break;
      default: moduloOrPower(i, inst, x, y); break;
    }
  }
  void moduloOrPower(uint32_t i, const ir::Inst& inst, double x, double y) {
    const AOp op = static_cast<AOp>(inst.op);
    if (!(inst.flags & ir::kTangent)) checkOperands(op, x, y);
    const double v = self.val_[i] = evalArith(op, Type::Real, x, y);
    if (!tangents) return;
    if (op == AOp::Mod)
      lin(i, inst.a, 1.0, inst.b, -std::trunc(x / y));
    else
      lin(i, inst.a, powSlope(x, y, v), inst.b, x > 0.0 ? v * vams_gm_log(x) : 0.0);
  }
  void checkOperands(AOp op, double x, double y) {
    if (op == AOp::Mod && self.domainErrors) vams_sys_domain_error(&self.ctx_, VAMS_DOMAIN_MOD, x, y);
    if (op == AOp::Pow) domainCheck(Builtin::Pow, x, y);
  }
  static bool compareTexts(AOp op, std::string_view a, std::string_view b) {  // by their characters
    const int order = a.compare(b);
    switch (op) {
      case AOp::CmpLt: return order < 0;
      case AOp::CmpLe: return order <= 0;
      case AOp::CmpGt: return order > 0;
      case AOp::CmpGe: return order >= 0;
      case AOp::CmpEq: return order == 0;
      default: return order != 0;
    }
  }
  // Whether two values have the same bits, derivatives included.
  bool same(uint32_t a, uint32_t b) const {
    auto bits = [](double v) {
      return std::bit_cast<uint64_t>(v);
    };
    bool equal = bits(self.val_[a]) == bits(self.val_[b]);
    for (size_t u = 0; tangents && equal && u < nT; ++u) equal = bits(T(a)[u]) == bits(T(b)[u]);
    return equal;
  }

  // The memory cell a load or store addresses (SIZE_MAX if the index is outside the variable).
  size_t memoryCell(const ir::Inst& inst) {
    const AmirModule::MemoryVar& mv = m.memory[inst.a];
    if (inst.b == kNone32) return mv.first;
    double index = self.val_[inst.b];
    if (!(index >= 0 && index < mv.count)) return SIZE_MAX;  // a store there is dropped, a load reads the default
    return mv.first + static_cast<size_t>(index);
  }

  std::string_view stringOf(uint32_t cell) const {
    size_t id = static_cast<size_t>(self.val_[cell]);
    return id < self.strs_.size() ? std::string_view(self.strs_[id]) : std::string_view();
  }

  // The string arguments of a call, as the run-time library takes them.
  std::vector<vams_str> namesOf(const std::vector<uint32_t>& cells) const {
    std::vector<vams_str> names;
    for (uint32_t c : cells) {
      std::string_view text = stringOf(c);
      names.push_back(vams_str{text.data(), text.size()});
    }
    return names;
  }

  // EXTEND(builtin): the meaning of a pure built-in that is not compiled as `call`.
  // VPI hook: a call of an analog system task or function an application registered
  // (src/vpi/analog_systf.h): (site, mode, arguments...). Mode 0 calls a function, -1 a
  // task; mode k > 0 reads argument k of the task's last call, as the application put it.
  // The tangent of each output is the application's partials times the arguments' tangents.
  struct SystfResult {
    std::vector<double> outs, tan;  // tan: (1 + n) x nT
  };
  static std::map<uint32_t, SystfResult>& systfResults() {
    static std::map<uint32_t, SystfResult> r;
    return r;
  }
  void vpiSystf(uint32_t i, const std::vector<uint32_t>& cells) {
    std::vector<double>& val = self.val_;
    if (tangents) clearT(i);
    if (cells.size() < 2) return;
    uint32_t site = static_cast<uint32_t>(val[cells[0]]);
    int32_t mode = static_cast<int32_t>(val[cells[1]]);
    SystfResult& r = systfResults()[site];
    if (mode > 0) {
      size_t k = static_cast<size_t>(mode);
      val[i] = k < r.outs.size() ? r.outs[k] : 0.0;
      if (tangents && (k + 1) * nT <= r.tan.size())
        std::copy_n(r.tan.begin() + static_cast<std::ptrdiff_t>(k * nT), nT, overwriteT(i, all()));
      return;
    }
    size_t n = cells.size() - 2;
    std::vector<double> args(n), partials;
    for (size_t k = 0; k < n; ++k) args[k] = val[cells[2 + k]];
    struct Texts final : vpi::StringValues {
      AmirMachine& m;
      explicit Texts(AmirMachine& machine) : m(machine) {}
      std::string text(double value) override { return std::string(m.stringValue(value)); }
      double value(const std::string& text) override { return m.stringHandle(text); }
    } texts(self);
    vpi::callAnalogSystf(site, args, r.outs, partials, &texts);
    r.tan.assign(tangents ? (1 + n) * nT : 0, 0.0);
    if (tangents)
      for (size_t o = 0; o <= n; ++o)
        for (size_t k = 0; k < n; ++k) {
          double d = partials[o * n + k];
          if (d == 0.0) continue;
          const double* from = T(cells[2 + k]);
          for (size_t u = 0; u < nT; ++u) r.tan[o * nT + u] += d * from[u];
        }
    val[i] = mode == 0 ? r.outs[0] : 0.0;
    if (tangents && mode == 0) std::copy_n(r.tan.begin(), nT, overwriteT(i, all()));
  }

  void callN(uint32_t i, const ir::Inst& inst) {
    Builtin b = static_cast<Builtin>(inst.a);
    if (i == self.noiseProbe) {
      self.val_[i] = 1.0;
      return;
    }
    std::vector<uint32_t>& cells = self.callCells_;
    collectArgs(inst.b, cells);
    std::vector<double>& val = self.val_;
    auto arg = [&](size_t k, double fallback) {
      return k < cells.size() ? val[cells[k]] : fallback;
    };
    if (isPureMath(b)) return pureCall(i, inst, cells);
    switch (b) {
      case Builtin::VpiSystf: vpiSystf(i, cells); return;
      case Builtin::Vt: val[i] = vams_sys_vt(arg(0, p.temperature)); return;
      case Builtin::Temperature: val[i] = p.temperature; return;
      case Builtin::Abstime:
      case Builtin::Realtime: val[i] = p.abstime; return;
      case Builtin::Analysis: {
        std::vector<vams_str> names = namesOf(cells);
        val[i] = vams_sys_analysis(&step, names.data(), static_cast<uint32_t>(names.size()));
        return;
      }
      case Builtin::Simparam:
      case Builtin::SimparamStr:  // asks the simulator: the context holds its answers
        callImpure(i, inst, cells);
        return;
      case Builtin::ParamGiven: {
        size_t index = static_cast<size_t>(arg(0, 0.0));
        val[i] = index < self.paramGiven.size() && self.paramGiven[index] ? 1.0 : 0.0;
        return;
      }
      case Builtin::PortConnected: {
        size_t index = static_cast<size_t>(arg(0, 0.0));
        val[i] =
            self.portConnected.empty() || (index < self.portConnected.size() && self.portConnected[index]) ? 1.0 : 0.0;
        return;
      }
      case Builtin::Mfactor: val[i] = self.mfactor; return;
      case Builtin::AnalogInitial: val[i] = self.analogInitialPending ? 1.0 : 0.0; return;
      case Builtin::Hflip:
      case Builtin::Vflip: val[i] = 1.0; return;
      case Builtin::Xposition:
      case Builtin::Yposition:
      case Builtin::Angle: val[i] = 0.0; return;
      // Small-signal sources: zero in every large-signal analysis (LRM 4.6.3, 4.6.4).
      case Builtin::AcStim: acStim(i, cells); return;
      case Builtin::WhiteNoise: val[i] = vams_op_white_noise(&step, nullptr, 0); return;
      case Builtin::FlickerNoise: val[i] = vams_op_flicker_noise(&step, nullptr, 0); return;
      default: val[i] = 0.0; return;
    }
  }

  void pureCall(uint32_t i, const ir::Inst& inst, const std::vector<uint32_t>& cells) {
    const Builtin b = static_cast<Builtin>(inst.a);
    std::vector<double>&val = self.val_, &args = self.callArgs_, &partials = self.callPartials_;
    args.clear();
    partials.assign(cells.size(), 0.0);
    for (uint32_t c : cells) args.push_back(val[c]);
    domainCheck(b, args.empty() ? 0.0 : args[0], args.size() > 1 ? args[1] : 0.0);
    val[i] = evalBuiltinN(b, args);
    if (inst.type == Type::Integer) val[i] = wrapInt32(std::trunc(val[i]));
    if (!tangents || inst.type != Type::Real) return;
    builtinPartials(b, args, val[i], partials);
    chain(i, cells, partials);
  }
  // d(out)/dx = the sum of partials[k] * d(cells[k])/dx
  void chain(uint32_t out, const std::vector<uint32_t>& cells, const std::vector<double>& partials) {
    Span s{0, 0};
    for (uint32_t c : cells) s = both(s, spanOf(c));
    double* to = writeT(out, s);
    for (size_t k = 0; k < cells.size(); ++k)
      if (partials[k] != 0.0) addScaled(to, partials[k], cells[k]);
  }
  void addScaled(double* to, double k, uint32_t cell) const {
    const double* from = T(cell);
    const Span s = spanOf(cell);
    for (size_t u = s.lo; u < s.hi; ++u)
      if (from[u] != 0.0) to[u] += k * from[u];
  }

  // ac_stim("name", mag, phase): the name is a string literal.
  void acStim(uint32_t i, const std::vector<uint32_t>& cells) {
    std::vector<double>& val = self.val_;
    const std::string_view text = cells.empty() ? std::string_view() : stringOf(cells[0]);
    const vams_str name{text.data(), text.size()};
    const double args[2] = {cells.size() > 1 ? val[cells[1]] : std::nan(""),
                            cells.size() > 2 ? val[cells[2]] : std::nan("")};
    val[i] = vams_op_ac_stim(&step, name, args, 2);
    if (tangents) clearT(i);
    if (ss) {  // small signal: the phasor mag e^(j phase) in the stimulus column
      double re = 0.0, im = 0.0;
      if (!vams_op_ac_phasor(&step, name, args, 2, &re, &im)) return;
      double* to = writeT(i, all());
      to[nU] = re;
      to[W + nU] = im;
    } else if (tangents && cells.size() > 1 && val[i] != 0.0) {  // d/d mag = cos(phase)
      addScaled(writeT(i, spanOf(cells[1])), vams_gm_cos(cells.size() > 2 ? val[cells[2]] : 0.0), cells[1]);
    }
  }

  uint32_t internString(std::string_view text) {
    for (uint32_t k = 0; k < self.strs_.size(); ++k)
      if (self.strs_[k] == text) return k;
    self.strs_.emplace_back(text);
    return static_cast<uint32_t>(self.strs_.size() - 1);
  }

  // EXTEND(builtin): an analog operator or event function is executed by its function of
  // the run-time library (ir/runtime_calls.h): it reads the state the last accepted point
  // left at this site and writes the state this evaluation leaves.
  void callOp(uint32_t i, const ir::Inst& inst) {
    Builtin b = static_cast<Builtin>(inst.a);
    std::vector<uint32_t>& cells = self.callCells_;
    collectArgs(inst.b, cells);
    std::vector<double>& val = self.val_;
    if (b == Builtin::TableModel) {  // Impure with a state slot (the captured data) and a derivative
      std::vector<vams_arg> args = argsOf(cells);
      std::vector<double> partials(cells.size(), 0.0);
      val[i] = vams_op_table_model(&self.ctx_, &step, &self.ops_[inst.c], &self.opsNext_[inst.c], args.data(),
                                   static_cast<uint32_t>(args.size()), partials.data());
      if (tangents) chain(i, cells, partials);
      return;
    }
    if (info(b).cls == BuiltinClass::Impure || b == Builtin::Simparam || b == Builtin::SimparamStr)
      return callImpure(i, inst, cells);
    const vams_op_state* acc = &self.ops_[inst.c];
    vams_op_state* next = &self.opsNext_[inst.c];
    switch (b) {
      case Builtin::InitialStep:
      case Builtin::FinalStep: {
        std::vector<vams_str> names = namesOf(cells);
        uint32_t n = static_cast<uint32_t>(names.size());
        val[i] = b == Builtin::InitialStep ? vams_op_initial_step(&step, names.data(), n)
                                           : vams_op_final_step(&step, names.data(), n);
        return;
      }
      case Builtin::Ddx: {  // argument 1 is the index of the unknown (lowering put it there)
        size_t unknown = cells.size() > 1 ? static_cast<size_t>(val[cells[1]]) : SIZE_MAX;
        val[i] = tangents && unknown < nU && !cells.empty() ? T(cells[0])[unknown] : 0.0;
        return;  // the derivative of a derivative is not tracked: it is taken as constant
      }
      default: break;
    }
    RuntimeOp op = runtimeOp(b);
    if (!op.fn) {
      val[i] = 0.0;
      return;
    }
    // Numeric arguments in source order; an omitted one is NaN.
    std::vector<double>&args = self.callArgs_, &partials = self.callPartials_;
    args.clear();
    partials.assign(cells.size(), 0.0);
    for (uint32_t c : cells) {
      const ir::Inst& a = m.body.insts[c];
      bool omitted = a.c != kNone32 && (a.c & argclass::kNull);
      args.push_back(omitted || a.type == Type::String ? std::nan("") : val[c]);
    }
    uint32_t n = static_cast<uint32_t>(args.size());
    next->flags = 0;
    val[i] = op.fn(&step, acc, next, args.data(), n, partials.data());
    if (next->flags & VAMS_OP_RETRY)
      r.retryAt = std::isnan(r.retryAt) ? next->retry_at : std::min(r.retryAt, next->retry_at);
    if (next->flags & VAMS_OP_BREAKPOINT) r.breakpoint = std::min(r.breakpoint, next->breakpoint);
    if (!tangents) return;
    if (ss && !cells.empty()) {  // small signal: an operator with a frequency response (vamssim)
      double re = 0.0, im = 0.0;
      if (vams_op_ac_gain(&step, acOpOf(b), acc, args.data(), n, ss == 1 ? omega : -1.0, &re, &im)) {
        acGain(i, cells[0], re, im);
        return;
      }
    }
    chain(i, cells, partials);
  }
  static uint32_t acOpOf(Builtin b) {
    switch (b) {
      case Builtin::Idt: return VAMS_AC_IDT;
      case Builtin::Idtmod: return VAMS_AC_IDTMOD;
      case Builtin::Absdelay: return VAMS_AC_ABSDELAY;
      case Builtin::LaplaceZp: return VAMS_AC_LAPLACE_ZP;
      case Builtin::LaplaceZd: return VAMS_AC_LAPLACE_ZD;
      case Builtin::LaplaceNp: return VAMS_AC_LAPLACE_NP;
      case Builtin::LaplaceNd: return VAMS_AC_LAPLACE_ND;
      case Builtin::ZiZp: return VAMS_AC_ZI_ZP;
      case Builtin::ZiZd: return VAMS_AC_ZI_ZD;
      case Builtin::ZiNp: return VAMS_AC_ZI_NP;
      case Builtin::ZiNd: return VAMS_AC_ZI_ND;
      default: return VAMS_AC_NONE;
    }
  }

  // LRM 4.2.4, 4.3.2: a math function outside its domain fails the run (vamssim decides).
  void domainCheck(Builtin b, double x, double y) {
    if (!self.domainErrors || !r.failure.empty()) return;
    uint32_t fn;
    switch (b) {
      case Builtin::Sqrt: fn = VAMS_DOMAIN_SQRT; break;
      case Builtin::Ln: fn = VAMS_DOMAIN_LN; break;
      case Builtin::Log: fn = VAMS_DOMAIN_LOG; break;
      case Builtin::Ln1p: fn = VAMS_DOMAIN_LN1P; break;
      case Builtin::Pow: fn = VAMS_DOMAIN_POW; break;
      case Builtin::Asin: fn = VAMS_DOMAIN_ASIN; break;
      case Builtin::Acos: fn = VAMS_DOMAIN_ACOS; break;
      case Builtin::Acosh: fn = VAMS_DOMAIN_ACOSH; break;
      case Builtin::Atanh: fn = VAMS_DOMAIN_ATANH; break;
      case Builtin::KnownBits: fn = VAMS_DOMAIN_UNKNOWN; break;
      default: return;
    }
    vams_sys_domain_error(&self.ctx_, fn, x, y);
  }

  void traceContribution(uint32_t i, const ir::Inst& inst, bool flow, uint32_t pos, uint32_t neg) {
    MachineResult::Contribution k{i, flow, pos, neg, self.val_[inst.c], {}};
    if (ss) k.tangent.assign(T(inst.c), T(inst.c) + nT);
    r.contributions.push_back(std::move(k));
  }
  // A contribution to the branch (pos, neg). A flow leaves `pos` and enters `neg`.
  void contribute(uint32_t i, const ir::Inst& inst, bool flow) {
    double v = self.val_[inst.c];
    if (self.trace) traceContribution(i, inst, flow, inst.a, inst.b);
    const double* t = tangents ? T(inst.c) : nullptr;
    const Span s = tangents ? spanOf(inst.c) : Span{0, 0};
    double sign = 1.0;
    if (uint32_t k = flowOf(inst.a, inst.b, sign); k != kNone32) {
      // The branch has its flow as an unknown: the contribution goes into its branch equation.
      BranchSum& bs = branch[k];
      uint8_t mode = flow ? 1 : 2;
      if (bs.mode != mode) {
        bs.mode = mode;
        bs.value = 0.0;
        bs.tangent.assign(tangents ? nT : 0, 0.0);
      }
      bs.value += sign * v;
      for (size_t u = s.lo; u < s.hi; ++u) bs.tangent[u] += sign * t[u];
      return;
    }
    if (!flow) return;  // lowering gives every potential-contributed branch a flow unknown
    stamp(inst.a, inst.b, v, t, s);
    if (uint32_t k = probeOf(inst.a, inst.b, sign); k != kNone32) {
      probeSums[k].value += sign * v;
      for (size_t u = s.lo; u < s.hi; ++u) probeSums[k].tangent[u] += sign * t[u];
    }
  }

  // An indirect branch assignment (LRM 5.6.7): `value` (f - g) is the equation of the
  // branch's flow unknown (mode 3); the flow enters the node equations like any other.
  void contributeIndirect(uint32_t i, const ir::Inst& inst) {
    double v = self.val_[inst.c];
    if (self.trace) traceContribution(i, inst, false, inst.a, inst.b);
    const double* t = tangents ? T(inst.c) : nullptr;
    const Span s = tangents ? spanOf(inst.c) : Span{0, 0};
    double sign = 1.0;
    uint32_t k = flowOf(inst.a, inst.b, sign);
    if (k == kNone32) return;  // lowering gives every indirectly assigned branch a flow unknown
    BranchSum& bs = branch[k];
    if (bs.mode != 3) {
      bs.mode = 3;
      bs.value = 0.0;
      bs.tangent.assign(tangents ? nT : 0, 0.0);
    }
    bs.value += v;
    for (size_t u = s.lo; u < s.hi; ++u) bs.tangent[u] += t[u];
  }

  // A contribution to a keyed branch: its branch equation if its flow is an unknown,
  // else the node equations of its nets and its own probe.
  void contributeKeyed(uint32_t i, const ir::Inst& inst) {
    const AmirModule::KeyedBranch& kb = m.keyed[inst.a];
    bool flow = inst.b != 0;
    double v = self.val_[inst.c];
    if (self.trace) traceContribution(i, inst, flow, kb.pos, kb.neg);
    const double* t = tangents ? T(inst.c) : nullptr;
    const Span s = tangents ? spanOf(inst.c) : Span{0, 0};
    if (kb.flow != kNone32) {
      BranchSum& bs = branch[kb.flow];
      uint8_t mode = flow ? 1 : 2;
      if (bs.mode != mode) {
        bs.mode = mode;
        bs.value = 0.0;
        bs.tangent.assign(tangents ? nT : 0, 0.0);
      }
      bs.value += v;
      for (size_t u = s.lo; u < s.hi; ++u) bs.tangent[u] += t[u];
      return;
    }
    if (!flow) return;
    stamp(kb.pos, kb.neg, v, t, s);
    if (uint32_t k = probeOfKey(inst.a); k != kNone32) {
      probeSums[k].value += v;
      for (size_t u = s.lo; u < s.hi; ++u) probeSums[k].tangent[u] += t[u];
    }
  }
  uint32_t probeOfKey(uint32_t key) const {
    for (uint32_t k = 0; k < self.probes_.size(); ++k)
      if (self.probes_[k].key == key) return k;
    return kNone32;
  }

  // Adds a flow `v` through (pos, neg) to the node equations. `s`: of the tangent `t`; empty without one.
  void stamp(uint32_t pos, uint32_t neg, double v, const double* t, Span s) {
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? pos : neg;
      double sign = side == 0 ? 1.0 : -1.0;
      if (node == kNone32 || node >= nU) continue;
      r.residual[node] += sign * v;
      for (size_t u = s.lo; u < s.hi; ++u) r.jacobian[node * nT + u] += sign * t[u];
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
      if (f.port) continue;  // after every other flow is in the node equations
      const BranchSum& bs = branch[k];
      size_t row = nets + k;
      double flow = row < p.x.size() ? p.x[row] : 0.0;
      for (const auto& [node, sign] : {std::pair(f.pos, 1.0), std::pair(f.neg, -1.0)}) {
        if (node >= nU) continue;  // ground
        r.residual[node] += sign * flow;
        if (tangents) r.jacobian[node * nT + row] += sign;
      }
      bool potentialEquation = bs.mode == 2 || (bs.mode == 0 && f.probeOnly);
      if (bs.mode == 3) {  // indirect: f - g = 0
        r.residual[row] = bs.value;
        if (tangents && bs.tangent.size() == nT)
          for (size_t u = 0; u < nT; ++u) r.jacobian[row * nT + u] += bs.tangent[u];
        continue;
      }
      if (potentialEquation) {
        r.residual[row] = potential(f.pos) - potential(f.neg) - bs.value;
        if (tangents) {
          if (f.pos != kNone32) r.jacobian[row * nT + f.pos] += 1.0;
          if (f.neg != kNone32) r.jacobian[row * nT + f.neg] -= 1.0;
        }
      } else {
        r.residual[row] = flow - bs.value;
        if (tangents) r.jacobian[row * nT + row] += 1.0;
      }
      if (tangents && bs.tangent.size() == nT)
        for (size_t u = 0; u < nT; ++u) r.jacobian[row * nT + u] -= bs.tangent[u];
    }
    // Port branches (LRM 5.4.3): the flow into the module through port p is what the
    // module sends out of p, the node equation of p: flow - residual[p] = 0.
    for (uint32_t k = 0; k < m.flows.size(); ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (!f.port) continue;
      size_t row = nets + k;
      if (row >= nU || f.pos >= nU) continue;
      r.residual[row] = p.x[row] - r.residual[f.pos];
      if (tangents) {
        for (size_t u = 0; u < nT; ++u) r.jacobian[row * nT + u] = -r.jacobian[f.pos * nT + u];
        r.jacobian[row * nT + row] += 1.0;
      }
    }
    // What the tasks did, from the context: text (strobes last), flags, warnings.
    vams_ctx& ctx = self.ctx_;
    vams_ctx_end(&ctx);
    takeOutcome(ctx, r);
    if (self.trace) r.values = self.val_;
  }
};

void AmirMachine::eval(const MachinePoint& p, MachineResult& r) {
  Impl impl{*this, m_, p, r, numUnknowns(), p.tangents};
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
      same = same && (a == b || std::fabs(a - b) <= 1e-15 * std::max(std::fabs(a), std::fabs(b)) ||
                      (std::isnan(a) && std::isnan(b)));
      same = same && probes_[k].tangent == impl.probeSums[k].tangent;
    }
    probes_ = impl.probeSums;
    if (same) return;
    if (pass + 1 == kMaxPasses) {
      r.messages.push_back("a branch flow that is read depends on itself: its value did not settle in " +
                           std::to_string(kMaxPasses) + " passes");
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
  for (const MachineResult::Contribution& c : r.contributions)
    out.contributions.push_back(EvalOutput::Contribution{c.inst, c.flow, c.pos, c.neg, c.value});
  for (const MachineResult::JacInst& j : r.jacInsts)
    out.jacobian.push_back(EvalOutput::JacEntry{j.contribInst, j.net, j.reactive, j.value});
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
  for (const EvalOutput::JacEntry& j : base.jacobian)
    (j.reactive ? adReact : adResist)[{j.contribInst, j.net}] += j.value;

  std::vector<std::pair<uint32_t, uint32_t>> ddts;  // (state slot, operand instruction)
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Ddt && base.executed[i])
      ddts.emplace_back(m.body.insts[i].b, m.body.insts[i].a);

  bool ok = true;
  char line[256];
  auto compare = [&](const char* what, uint32_t contrib, uint32_t net, double ad, double fd) {
    double scale = std::max({1.0, std::fabs(ad), std::fabs(fd)});
    bool match = std::fabs(ad - fd) <= relTolerance * scale;
    std::snprintf(line, sizeof(line), "  %s  d(@%u)/dV(net %u): autodiff %.9g, finite difference %.9g  %s\n", what,
                  contrib, net, ad, fd, match ? "ok" : "MISMATCH");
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
      if (!fp || !fm) continue;  // the step crossed a branch: no derivative to compare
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
  auto net = [&](uint32_t n) {
    return n == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[n]));
  };
  out += "module " + std::string(strings.str(m.name)) + "\n";
  for (const EvalOutput::Contribution& c : o.contributions) {
    out += std::string("  ") + (c.flow ? "I(" : "V(") + net(c.pos) + ", " + net(c.neg) + ") <+ " + formatReal(c.value) +
           "\n";
    std::map<std::pair<bool, uint32_t>, double> sums;  // (reactive, net) -> value
    for (const EvalOutput::JacEntry& j : o.jacobian)
      if (j.contribInst == c.inst) sums[{j.reactive, j.net}] += j.value;
    for (const auto& s : sums)
      out += std::string("    ") + (s.first.first ? "d(charge)/dV(" : "d/dV(") + net(s.first.second) +
             ") = " + formatReal(s.second) + "\n";
  }
}

std::expected<EvalInput, std::string> parseEvalPoint(const AmirModule& m, const StringInterner& strings,
                                                     std::string_view text) {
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
    const std::string written(item.substr(eq + 1));
    char* end = nullptr;
    const double value = std::strtod(written.c_str(), &end);
    if (written.empty() || *end != 0)
      return std::unexpected("expected a number after `" + std::string(name) + "=`, got `" + written + "`");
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
    if (!found)
      return std::unexpected("module `" + std::string(strings.str(m.name)) + "` has no net or parameter named `" +
                             std::string(name) + "`");
  }
  return in;
}

}  // namespace vams
