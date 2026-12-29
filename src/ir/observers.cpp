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
    auto isValue = [](ir::Operand k) {
      return k == ir::Operand::V || k == ir::Operand::O;
    };
    while (!work.empty()) {
      const uint32_t i = work.back();
      work.pop_back();
      if (setup[i]) continue;
      const ir::Inst& in = m.body.insts[i];
      if ((quiet && isNoise(in)) || (told && (*told)[i])) continue;
      const ir::OpInfo& oi = kAmirOps[in.op];
      if (isValue(oi.a)) root(in.a);
      if (isValue(oi.b)) root(in.b);
      if (isValue(oi.c)) root(in.c);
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

std::optional<ObserverSplit> splitObservers(const AmirModule& m, const std::vector<uint8_t>& setup,
                                            const std::vector<uint8_t>& noisy, const std::vector<uint8_t>& storedFirst,
                                            const std::vector<uint8_t>& later) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  const uint32_t n = static_cast<uint32_t>(insts.size()), vars = static_cast<uint32_t>(m.memory.size());
  if (n == 0 || static_cast<AOp>(insts[0].op) != AOp::Const || insts[0].type == Type::String ||
      m.consts[insts[0].a] != 0.0)
    return std::nullopt;
  for (const AmirModule::MemoryVar& v : m.memory)
    if (v.type == Type::String) return std::nullopt;

  // The variables an observer reads: scalars, stored whole at the end of every evaluation.
  std::vector<uint8_t> output(vars, 0), carried(vars, 0), stored(vars, 0);
  for (const AmirModule::OutputVar& o : m.outputs)
    if (o.memory < vars && m.memory[o.memory].count == 1) output[o.memory] = 1;
  std::vector<uint32_t> probes;
  for (uint32_t i = 0; i < n; ++i) {
    const AOp op = static_cast<AOp>(insts[i].op);
    if (op == AOp::FlowProbe || op == AOp::FlowProbeKeyed) probes.push_back(i);
    if (op == AOp::Store) ++stored[insts[i].a];
  }
  const ir::Block& last = m.body.blocks.back();
  for (uint32_t i = 0; i < n; ++i)  // one that is not stored in every evaluation keeps its value
    if (const ir::Inst& in = insts[i];
        static_cast<AOp>(in.op) == AOp::Store && output[in.a] && (i < last.first || stored[in.a] != 1))
      carried[in.a] = 1;

  Reach lean(m, setup, true), observer(m, setup, false);
  lean.told = &later;
  bool effects = false;
  ObserverSplit out;
  for (uint32_t i = 0; i < n; ++i) {
    const ir::Inst& in = insts[i];
    const AOp op = static_cast<AOp>(in.op);
    if (later[i]) observer.root(i), out.tells = true;
    if (setup[i] || op == AOp::Store || op == AOp::Load) continue;
    const bool pure = (kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt;
    if (isTerminator(in) ||
        (!pure && !isNoise(in) && !isDdx(in) && !(op == AOp::CallN && isPureMath(static_cast<Builtin>(in.a)))))
      lean.root(i);
    if (isTerminator(in) ||
        (op == AOp::CallN &&
         (static_cast<Builtin>(in.a) == Builtin::WhiteNoise || static_cast<Builtin>(in.a) == Builtin::FlickerNoise)) ||
        (isContribution(op) && noisy[i]))
      observer.root(i);
  }
  // A variable whose old value either of them reads is carried from one evaluation to the next, and stored by both.
  for (bool changed = true; changed;) {
    changed = false;
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = insts[i];
      if (static_cast<AOp>(in.op) != AOp::Store) continue;
      if (carried[in.a]) lean.root(i), observer.root(i);
      if (output[in.a]) observer.root(i);
    }
    lean.close(), observer.close();
    for (uint32_t p : probes)
      if (observer.live[p])
        for (uint32_t i = 0; i < n; ++i)
          if (isContribution(static_cast<AOp>(insts[i].op)) && feeds(insts[i], insts[p]) && !observer.live[i])
            observer.root(i), changed = true;
    for (uint32_t i = 0; i < n; ++i)
      if (static_cast<AOp>(insts[i].op) == AOp::Load && (lean.live[i] || observer.live[i]) && !carried[insts[i].a])
        carried[insts[i].a] = 1, changed = true;
  }
  for (uint32_t i = 0; i < n; ++i) {
    if (!observer.live[i] || setup[i]) continue;
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) != AOp::CallOp) continue;
    const Builtin b = static_cast<Builtin>(in.a);
    if (b == Builtin::Ddx)
      out.derivatives = true;
    else if (b != Builtin::InitialStep && b != Builtin::FinalStep && b != Builtin::Limit)
      effects = true;
  }
  if (effects) return std::nullopt;

  // The order of the memory: what is carried; what every evaluation stores before it reads it; the rest.
  auto within = [&](uint32_t v) {
    return (storedFirst[v] && !output[v]) || (m.memory[v].count != 1 && !m.memory[v].retained);
  };
  std::vector<uint32_t> place(vars, 0);
  for (int group = 0; group < 3; ++group)
    for (uint32_t v = 0; v < vars; ++v)
      if ((carried[v] ? within(v) ? 1 : 0 : 2) == group)
        place[v] = static_cast<uint32_t>(out.order.size()), out.order.push_back(v);
  AmirModule& w = out.whole;
  w = m;
  w.memory.clear();
  uint32_t cells = 0, leanVars = 0;
  for (uint32_t v : out.order) {
    w.memory.push_back(m.memory[v]);
    w.memory.back().first = cells;
    cells += m.memory[v].count;
    if (carried[v]) ++leanVars;
    if (carried[v] && !within(v)) out.carried = cells;
  }
  for (ir::Inst& in : w.body.insts)
    if (const AOp op = static_cast<AOp>(in.op); op == AOp::Load || op == AOp::Store) in.a = place[in.a];
  for (AmirModule::OutputVar& o : w.outputs)
    if (o.memory < vars) o.memory = place[o.memory];

  auto only = [&](const Reach& r, AmirModule& part) {
    part = w;
    part.setup.clear();
    for (uint32_t i = 0; i < n; ++i) {
      ir::Inst& in = part.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (r.told && (*r.told)[i]) {
        in.b = kNone32, in.flags |= ir::kToldLater;
        continue;
      }
      if ((r.live[i] && !(r.quiet && isNoise(in))) || setup[i] || isTerminator(in) || op == AOp::FlowProbe ||
          op == AOp::FlowProbeKeyed)
        continue;
      if ((kAmirOps[in.op].flags & ir::Pure) != 0 && op != AOp::Ddt) continue;  // a kernel leaves it out by itself
      in = ir::Inst{static_cast<uint8_t>(AOp::Const),
                    in.type == Type::Integer || in.type == Type::Long ? in.type : Type::Real,
                    0,
                    insts[0].a,
                    kNone32,
                    kNone32};
    }
  };
  out.reads = lean.live;
  only(lean, out.lean);
  out.lean.memory.resize(leanVars);
  out.lean.outputs.clear();
  only(observer, out.observer);
  return out;
}

}  // namespace vams
