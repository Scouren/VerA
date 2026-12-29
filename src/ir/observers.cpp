// splitObservers (include/vams/ir/observers.h).
#include "vams/ir/observers.h"

#include <algorithm>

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
    if (n == 0 || opOf(0) != AOp::Const || insts[0].type == Type::String || m.consts[insts[0].a] != 0.0)
      return std::nullopt;
    if (std::ranges::contains(m.memory, Type::String, &AmirModule::MemoryVar::type)) return std::nullopt;
    findOutputs();
    findRoots();
    closeOverState();
    if (!observerHasNoEffects()) return std::nullopt;
    orderMemory();
    out.reads = lean.live;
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
      changed = observeProbedFlows();
      for (uint32_t i = 0; i < n; ++i)
        if (opOf(i) == AOp::Load && (lean.live[i] || observer.live[i]) && !carried[insts[i].a])
          carried[insts[i].a] = 1, changed = true;
    }
  }
  // The observer needs all contributions to a flow that it reads.
  bool observeProbedFlows() {
    bool changed = false;
    for (uint32_t p = 0; p < n; ++p) {
      if ((opOf(p) != AOp::FlowProbe && opOf(p) != AOp::FlowProbeKeyed) || !observer.live[p]) continue;
      for (uint32_t i = 0; i < n; ++i)
        if (isContribution(opOf(i)) && feeds(insts[i], insts[p]) && !observer.live[i]) observer.root(i), changed = true;
    }
    return changed;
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
    w = m;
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

  // `whole` without the effects that are not reached. What is pure a kernel leaves out by itself.
  void keepOnly(const Reach& r, AmirModule& part) {
    part = out.whole;
    part.setup.clear();
    for (uint32_t i = 0; i < n; ++i) {
      ir::Inst& in = part.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (r.told && (*r.told)[i]) {
        in.b = kNone32, in.flags |= ir::kToldLater;
        continue;
      }
      const bool reached = r.live[i] && !(r.quiet && isNoise(in));
      const bool pure = (kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt;
      if (reached || pure || setup[i] || isTerminator(in) || op == AOp::FlowProbe || op == AOp::FlowProbeKeyed)
        continue;
      const Type type = in.type == Type::Integer || in.type == Type::Long ? in.type : Type::Real;
      in = ir::Inst{static_cast<uint8_t>(AOp::Const), type, 0, insts[0].a, kNone32, kNone32};
    }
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

}  // namespace vams
