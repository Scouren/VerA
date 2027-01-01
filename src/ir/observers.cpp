// splitObservers (include/vams/ir/observers.h).
#include "vams/ir/observers.h"

#include <algorithm>

#include "domain.h"
#include "vams/ir/runtime_calls.h"

namespace vams {
namespace {

bool isNoise(const ir::Inst& in) {
  return static_cast<AOp>(in.op) == AOp::CallN && info(static_cast<Builtin>(in.a)).cls == BuiltinClass::Noise;
}
bool isDdx(const ir::Inst& in) {
  return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx;
}
bool isContribution(AOp op) {
  return op == AOp::ContribFlow || op == AOp::ContribPotential || op == AOp::ContribKeyed || op == AOp::ContribIndirect;
}
bool isTerminator(const ir::Inst& in) {
  return (kAmirOps[in.op].flags & ir::Term) != 0;
}

// The instructions a kernel computes for some roots. Operands of what the set-up computes are not followed, nor those
// of a noise call where it is 0 (`quiet`).
struct Reach {
  const AmirModule& m;
  const std::vector<uint8_t>& setup;
  const std::vector<uint8_t>* told = nullptr;  // tasks whose arguments are not computed here
  bool quiet;
  std::vector<uint8_t> live;
  std::vector<uint32_t> work;
  Reach(const AmirModule& module, const std::vector<uint8_t>& computed, bool noNoise)
      : m(module), setup(computed), quiet(noNoise), live(module.body.insts.size(), 0) {}
  void root(uint32_t i) {
    if (i < live.size() && !live[i]) live[i] = 1, work.push_back(i);
  }
  void close() {
    while (!work.empty()) {
      const uint32_t i = work.back();
      work.pop_back();
      if (setup[i]) continue;
      const ir::Inst& in = m.body.insts[i];
      if ((quiet && isNoise(in)) || (told && (*told)[i])) continue;
      eachOperand(in, [&](uint32_t v) { root(v); });
    }
  }
};

// Whether contribution `c` adds to the flow that probe `p` reads.
bool feeds(const ir::Inst& c, const ir::Inst& p) {
  if (static_cast<AOp>(p.op) == AOp::FlowProbeKeyed) return static_cast<AOp>(c.op) == AOp::ContribKeyed && c.a == p.a;
  return static_cast<AOp>(p.op) == AOp::FlowProbe && static_cast<AOp>(c.op) == AOp::ContribFlow &&
         ((c.a == p.a && c.b == p.b) || (c.a == p.b && c.b == p.a));
}

// Whether instruction 0 is the constant 0 that stands in for what a part of a module leaves out.
bool startsWithZero(const AmirModule& m) {
  if (m.body.insts.empty()) return false;
  const ir::Inst& first = m.body.insts[0];
  return static_cast<AOp>(first.op) == AOp::Const && first.type != Type::String && m.consts[first.a] == 0.0;
}
void clear(const AmirModule& m, ir::Inst& in) {
  const Type type = in.type == Type::Integer || in.type == Type::Long ? in.type : Type::Real;
  in = ir::Inst{static_cast<uint8_t>(AOp::Const), type, 0, m.body.insts[0].a, kNone32, kNone32};
}

// To be made a part of m.
AmirModule copyOf(const AmirModule& m) {
  AmirModule part = m;
  part.simparams = cfgSimparams(m);
  return part;
}

// 0 for the calls that `which` names, and for what was computed for them alone.
template <class Which>
void clearCalls(AmirModule& part, Which&& which) {
  std::vector<ir::Inst>& insts = part.body.insts;
  std::vector<uint32_t> uses(insts.size(), 0), dropped;
  for (const ir::Inst& in : insts) eachOperand(in, [&](uint32_t v) { ++uses[v]; });
  auto drop = [&](ir::Inst& in) {
    eachOperand(in, [&](uint32_t v) {
      if (--uses[v] == 0) dropped.push_back(v);
    });
    if (static_cast<AOp>(in.op) != AOp::Phi) clear(part, in);  // (phis stand together, at the head of a block)
  };
  for (ir::Inst& in : insts)
    if (which(in)) drop(in);
  while (!dropped.empty()) {
    ir::Inst& in = insts[dropped.back()];
    dropped.pop_back();
    const AOp op = static_cast<AOp>(in.op);
    const bool pure = (kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt;
    if ((!pure && !(op == AOp::CallN && isPureMath(static_cast<Builtin>(in.a)))) || op == AOp::Const ||
        (in.flags & ir::kPinned) != 0)
      continue;
    drop(in);
  }
}

// Roots every contribution to a flow that something in r reads. Whether there were any.
bool rootProbedFlows(const AmirModule& m, Reach& r) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  bool any = false;
  for (uint32_t p = 0; p < insts.size(); ++p) {
    const AOp op = static_cast<AOp>(insts[p].op);
    if ((op != AOp::FlowProbe && op != AOp::FlowProbeKeyed) || !r.live[p]) continue;
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (isContribution(static_cast<AOp>(insts[i].op)) && feeds(insts[i], insts[p]) && !r.live[i])
        r.root(i), any = true;
  }
  return any;
}

// The module without the effects that r does not reach. What is pure a kernel leaves out by itself.
void keepOnly(const Reach& r, AmirModule& part) {
  part.setup.clear();
  for (uint32_t i = 0; i < part.body.insts.size(); ++i) {
    ir::Inst& in = part.body.insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (r.told && (*r.told)[i]) {
      in.b = kNone32, in.flags |= ir::kToldLater;
      continue;
    }
    const bool reached = r.live[i] && !(r.quiet && isNoise(in));
    const bool pure = (kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt;
    if (!reached && !pure && !r.setup[i] && !isTerminator(in) && op != AOp::FlowProbe && op != AOp::FlowProbeKeyed)
      clear(r.m, in);
  }
}

}  // namespace

std::vector<uint8_t> tasksToldLater(const AmirModule& m) {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  std::vector<uint8_t> later(n, 0);
  bool lines = false;  // something else writes a line where it stands
  auto none = [&] {
    return std::vector<uint8_t>(n, 0);
  };
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = m.body.insts[i];
    if ((static_cast<AOp>(in.op) == AOp::CallOp || static_cast<AOp>(in.op) == AOp::CallN) &&
        static_cast<Builtin>(in.a) == Builtin::VpiSystf)
      return none();
    if (static_cast<AOp>(in.op) != AOp::SysTask) continue;
    const SysTask t = static_cast<SysTask>(in.a);
    if (in.flags & (ir::kInitialTask | ir::kMonitorEmit))
      return none();  // an analog initial block's end can drop the strobes
    switch (kSysTasks[in.a].kind) {
      case SysTaskKind::Display:
        if (const uint32_t variant = runtimeTask(t).what & 0xff; variant == VAMS_MONITOR)
          return none();
        else
          later[i] = variant <= VAMS_STROBE;  // $debug: every iterate's, and a stream of its own
        break;
      case SysTaskKind::Severity: lines = true; break;
      case SysTaskKind::Control: {  // $finish(0) says nothing
        const uint32_t v = in.b == kNone32 ? kNone32 : m.body.insts[in.b].a;
        const bool silent = v != kNone32 && static_cast<AOp>(m.body.insts[v].op) == AOp::Const &&
                            m.body.insts[v].type != Type::String && m.consts[m.body.insts[v].a] == 0.0;
        lines = lines || !silent;
        break;
      }
      case SysTaskKind::Solver: break;
      case SysTaskKind::FileDisplay:
      case SysTaskKind::FileControl: return none();  // a file may be the transcript
    }
  }
  for (uint32_t i = 0; lines && i < n; ++i)
    if (later[i] && (runtimeTask(static_cast<SysTask>(m.body.insts[i].a)).what & 0xff) != VAMS_STROBE) later[i] = 0;
  return later;
}

namespace {

class ObserverSplitter {
 public:
  ObserverSplitter(const AmirModule& module, const std::vector<uint8_t>& setupComputes,
                   const std::vector<uint8_t>& noisyContributions, const std::vector<uint8_t>& storesFirst,
                   const std::vector<uint8_t>& toldLater)
      : m(module),
        setup(setupComputes),
        noisy(noisyContributions),
        storedFirst(storesFirst),
        later(toldLater),
        insts(module.body.insts),
        n(static_cast<uint32_t>(insts.size())),
        vars(static_cast<uint32_t>(m.memory.size())),
        output(vars, 0),
        carried(vars, 0),
        lean(module, setup, true),
        observer(module, setup, false) {
    lean.told = &later;
  }

  std::optional<ObserverSplit> make() {
    if (!startsWithZero(m)) return std::nullopt;
    if (std::ranges::contains(m.memory, Type::String, &AmirModule::MemoryVar::type)) return std::nullopt;
    findOutputs();
    findRoots();
    closeOverState();
    if (!observerHasNoEffects()) return std::nullopt;
    orderMemory();
    out.reads = lean.live;
    out.lean = out.observer = out.whole;
    keepOnly(lean, out.lean);
    out.lean.memory.resize(static_cast<size_t>(std::ranges::count(carried, 1)));
    out.lean.outputs.clear();
    keepOnly(observer, out.observer);
    return std::move(out);
  }

 private:
  AOp opOf(uint32_t i) const { return static_cast<AOp>(insts[i].op); }

  // The variables an observer reads: scalars, stored whole at the end of every evaluation. One that is not stored in
  // every evaluation keeps its value.
  void findOutputs() {
    for (const AmirModule::OutputVar& o : m.outputs)
      if (o.memory < vars && m.memory[o.memory].count == 1) output[o.memory] = 1;
    std::vector<uint32_t> stores(vars, 0);
    for (uint32_t i = 0; i < n; ++i)
      if (opOf(i) == AOp::Store) ++stores[insts[i].a];
    const uint32_t last = m.body.blocks.back().first;
    for (uint32_t i = 0; i < n; ++i)
      if (const uint32_t v = insts[i].a; opOf(i) == AOp::Store && output[v] && (i < last || stores[v] != 1))
        carried[v] = 1;
  }

  // What each part is there for: an iterate for its effects, the observer for noise and what is told later.
  void findRoots() {
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = insts[i];
      const AOp op = opOf(i);
      if (later[i]) observer.root(i), out.tells = true;
      if (setup[i] || op == AOp::Store || op == AOp::Load) continue;
      const Builtin f = static_cast<Builtin>(in.a);
      const bool generator = op == AOp::CallN && (f == Builtin::WhiteNoise || f == Builtin::FlickerNoise);
      const bool computes = ((kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt) || isNoise(in) || isDdx(in) ||
                            (op == AOp::CallN && isPureMath(f));
      if (isTerminator(in) || !computes) lean.root(i);
      if (isTerminator(in) || generator || (isContribution(op) && noisy[i])) observer.root(i);
    }
  }

  // A variable whose old value either of them reads is carried from one evaluation to the next, and stored by both.
  void closeOverState() {
    for (bool changed = true; changed;) {
      for (uint32_t i = 0; i < n; ++i) {
        if (opOf(i) != AOp::Store) continue;
        if (carried[insts[i].a]) lean.root(i), observer.root(i);
        if (output[insts[i].a]) observer.root(i);
      }
      lean.close(), observer.close();
      changed = rootProbedFlows(m, observer);  // it needs all contributions to a flow that it reads
      for (uint32_t i = 0; i < n; ++i)
        if (opOf(i) == AOp::Load && (lean.live[i] || observer.live[i]) && !carried[insts[i].a])
          carried[insts[i].a] = 1, changed = true;
    }
  }
  bool observerHasNoEffects() {
    for (uint32_t i = 0; i < n; ++i) {
      if (!observer.live[i] || setup[i] || opOf(i) != AOp::CallOp) continue;
      const Builtin b = static_cast<Builtin>(insts[i].a);
      if (b == Builtin::Ddx)
        out.derivatives = true;
      else if (b != Builtin::InitialStep && b != Builtin::FinalStep && b != Builtin::Limit)
        return false;
    }
    return true;
  }

  // The order of the memory: what is carried; what every evaluation stores before it reads it; the rest.
  void orderMemory() {
    auto within = [&](uint32_t v) {
      return (storedFirst[v] && !output[v]) || (m.memory[v].count != 1 && !m.memory[v].retained);
    };
    auto group = [&](uint32_t v) {
      return !carried[v] ? 2 : within(v) ? 1 : 0;
    };
    for (uint32_t v = 0; v < vars; ++v) out.order.push_back(v);
    std::ranges::stable_sort(out.order, {}, group);
    std::vector<uint32_t> place(vars, 0);
    AmirModule& w = out.whole;
    w = copyOf(m);
    w.memory.clear();
    uint32_t cells = 0;
    for (uint32_t v : out.order) {
      place[v] = static_cast<uint32_t>(w.memory.size());
      w.memory.push_back(m.memory[v]);
      w.memory.back().first = cells;
      cells += m.memory[v].count;
      if (group(v) == 0) out.carried = cells;
    }
    for (ir::Inst& in : w.body.insts)
      if (const AOp op = static_cast<AOp>(in.op); op == AOp::Load || op == AOp::Store) in.a = place[in.a];
    for (AmirModule::OutputVar& o : w.outputs)
      if (o.memory < vars) o.memory = place[o.memory];
  }

  const AmirModule& m;
  const std::vector<uint8_t>&setup, &noisy, &storedFirst, &later;
  const std::vector<ir::Inst>& insts;
  const uint32_t n, vars;
  std::vector<uint8_t> output, carried;  // per variable
  Reach lean, observer;
  ObserverSplit out;
};

}  // namespace

std::optional<ObserverSplit> splitObservers(const AmirModule& m, const std::vector<uint8_t>& setup,
                                            const std::vector<uint8_t>& noisy, const std::vector<uint8_t>& storedFirst,
                                            const std::vector<uint8_t>& later) {
  return ObserverSplitter(m, setup, noisy, storedFirst, later).make();
}

// With a load come the stores of the variable, in this evaluation or before it in a loop.
static void closeWithStores(const AmirModule& m, Reach& r) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  for (bool changed = true; changed;) {
    r.close();
    changed = rootProbedFlows(m, r);
    std::vector<uint8_t> loaded(m.memory.size(), 0);
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (r.live[i] && static_cast<AOp>(insts[i].op) == AOp::Load) loaded[insts[i].a] = 1;
    for (uint32_t i = 0; i < insts.size(); ++i)
      if (static_cast<AOp>(insts[i].op) == AOp::Store && loaded[insts[i].a] && !r.live[i]) r.root(i), changed = true;
  }
}

std::optional<AmirModule> onlyEffects(const AmirModule& m, const std::vector<uint8_t>& kept) {
  if (!startsWithZero(m)) return std::nullopt;
  AmirModule part = copyOf(m);
  // A flow says by being contributed what it says here: its value is not asked for.
  for (uint32_t i = 0; i < part.body.insts.size(); ++i)
    if (ir::Inst& in = part.body.insts[i]; kept[i] && (static_cast<AOp>(in.op) == AOp::ContribFlow ||
                                                       (static_cast<AOp>(in.op) == AOp::ContribKeyed && in.b != 0)))
      in.c = 0;
  const std::vector<uint8_t> nothing(m.body.insts.size(), 0);
  const AmirModule source = part;
  Reach r(source, nothing, false);
  for (uint32_t i = 0; i < source.body.insts.size(); ++i)
    if (isTerminator(source.body.insts[i]) || kept[i]) r.root(i);
  closeWithStores(source, r);
  keepOnly(r, part);
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  runDce(part, ctx);
  return part;
}

AmirModule withoutEffects(const AmirModule& m, const std::vector<uint8_t>& gone) {
  AmirModule part = copyOf(m);
  for (uint32_t i = 0; startsWithZero(m) && i < gone.size(); ++i)
    if (gone[i]) clear(m, part.body.insts[i]);
  return part;
}

std::optional<AmirModule> withoutAsked(const AmirModule& m) {
  if (m.core.watches.empty() && m.core.tables.empty()) return std::nullopt;
  std::vector<uint8_t> gone(m.body.insts.size(), 0);
  for (uint32_t i = 0; i < gone.size(); ++i)
    if (const ir::Inst& in = m.body.insts[i]; static_cast<AOp>(in.op) == AOp::Store) gone[i] = m.core.asked(in.a);
  return withoutEffects(m, gone);
}

std::optional<AmirModule> withoutLimits(const AmirModule& m, const std::vector<uint8_t>* which) {
  std::vector<uint32_t> is(m.body.insts.size());
  bool any = false;
  for (uint32_t i = 0; i < is.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    const bool limits = static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Limit &&
                        in.b != kNone32 && (!which || (*which)[i]);
    is[i] = limits ? is[m.body.insts[in.b].a] : i;  // (an argument stands before the call)
    any = any || limits;
  }
  if (!any || !startsWithZero(m)) return std::nullopt;
  AmirModule plain = copyOf(m);
  for (uint32_t i = 0; i < is.size(); ++i) {
    ir::Inst& in = plain.body.insts[i];
    if (is[i] != i) {
      clear(m, in);
      continue;
    }
    const ir::OpInfo& info = kAmirOps[in.op];
    for (const auto& [kind, v] : {std::pair(info.a, &in.a), std::pair(info.b, &in.b), std::pair(info.c, &in.c)})
      if ((kind == ir::Operand::V || kind == ir::Operand::O) && *v < is.size()) *v = is[*v];
  }
  return plain;
}

std::optional<AmirModule> onlyWith(const AmirModule& m, const std::vector<uint8_t>& setup,
                                   const std::vector<uint8_t>& kept) {
  if (!startsWithZero(m)) return std::nullopt;
  Reach r(m, setup, false);
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (isTerminator(m.body.insts[i]) || kept[i]) r.root(i);
  closeWithStores(m, r);
  AmirModule part = copyOf(m);
  keepOnly(r, part);
  return part;
}

std::optional<NoiseSplit> splitNoise(const AmirModule& m, const std::vector<uint8_t>& setup,
                                     const std::vector<uint8_t>& noisy, bool ac) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  auto isSource = [&](const ir::Inst& in) {
    return isNoise(in) && (static_cast<Builtin>(in.a) == Builtin::AcStim) == ac;
  };
  if (!startsWithZero(m) || std::ranges::none_of(insts, isSource)) return std::nullopt;
  Reach r(m, setup, false);
  for (uint32_t i = 0; i < insts.size(); ++i)
    if (isTerminator(insts[i]) || isSource(insts[i]) || (isContribution(static_cast<AOp>(insts[i].op)) && noisy[i]))
      r.root(i);
  closeWithStores(m, r);
  NoiseSplit out;
  for (uint32_t i = 0; i < insts.size(); ++i) {
    if (!r.live[i] || setup[i]) continue;
    const AOp op = static_cast<AOp>(insts[i].op);
    const Builtin b = static_cast<Builtin>(insts[i].a);
    if (op == AOp::Load && insts[i].type == Type::String) return std::nullopt;
    if (op == AOp::Load || (op == AOp::CallN && b == Builtin::AnalogInitial)) out.state = true;
    if (op != AOp::CallOp) continue;
    if (b == Builtin::Ddx)
      out.derivatives = true;
    else if (b != Builtin::InitialStep && b != Builtin::FinalStep && b != Builtin::Limit)
      return std::nullopt;
  }
  out.quiet = copyOf(m);
  clearCalls(out.quiet, isSource);
  out.noise = copyOf(m);
  keepOnly(r, out.noise);
  for (uint32_t i = 0; i < insts.size(); ++i)  // the other part checks it
    if (!r.live[i] && domainChecked(insts[i])) clear(m, out.noise.body.insts[i]);
  clearCalls(out.noise, [&](const ir::Inst& in) { return isNoise(in) && !isSource(in); });
  return out;
}

}  // namespace vams
