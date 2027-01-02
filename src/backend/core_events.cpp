// The first point of a module for --emit=core, and what hangs on the analysis (coreModule, codegen.h); all other events:
// src/ir/core_operators.cpp.
#include <algorithm>
#include <memory>
#include <utility>

#include "../ir/amir_rebuild.h"
#include "kernel/card_only.h"
#include "vams/backend/codegen.h"
#include "vams/ir/control_deps.h"

namespace vams {

// Whether anything but the output variables hangs on the analysis: a current, a state (whoever reads it), a text, what `watch` says. (A model that computes
// values to be shown under analysis("static") computes them at every point, and has no field for it.)
static bool hangsOnAnalysis(const AmirModule& m) {
  const std::vector<ir::Inst>& insts = m.body.insts;
  std::vector<uint8_t> on(insts.size(), 0), memory(m.memory.size(), 0);
  bool any = false;
  for (uint32_t i = 0; i < insts.size(); ++i)
    if (static_cast<AOp>(insts[i].op) == AOp::CallN && static_cast<Builtin>(insts[i].a) == Builtin::Analysis)
      on[i] = asksForAnalysis(m, insts[i]), any = any || on[i];
  if (!any) return false;
  const std::vector<uint8_t> written = be::storedFirst(m);  // (any other one that is kept is a state)
  ControlDeps control(m.body);
  auto chooses = [&](uint32_t block) {
    const ir::Inst& end = insts[m.body.blocks[block].first + m.body.blocks[block].count - 1];
    return static_cast<AOp>(end.op) == AOp::CondBr && on[end.a] != 0;
  };
  auto decided = [&](uint32_t block) {
    return std::ranges::any_of(control.of(block), chooses);
  };
  for (bool more = true; more;) {
    more = false;
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
      const ir::Block& b = m.body.blocks[k];
      const bool by = decided(k);
      for (uint32_t i = b.first; i < b.first + b.count; ++i) {
        const ir::Inst& in = insts[i];
        const AOp op = static_cast<AOp>(in.op);
        bool is = on[i];
        eachOperand(in, [&](uint32_t v) { is = is || on[v]; });
        if (op == AOp::Load) is = is || memory[in.a];
        if (op == AOp::Phi)
          for (const uint32_t from : b.pred) is = is || (from != kNone32 && (chooses(from) || decided(from)));
        if (op == AOp::Store) {
          if ((is || by) && (m.core.asked(in.a) || (m.memory[in.a].retained && !written[in.a]))) return true;
          if ((is || by) && !std::exchange(memory[in.a], 1))
            more = true;  // (read by nothing else, it is one to be shown)
          continue;
        }
        const bool value = (kAmirOps[in.op].flags & (ir::Pure | ir::Term)) || op == AOp::Load || op == AOp::CallN ||
                           (op == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx);
        if (!value && (is || by)) return true;
        if (is && !std::exchange(on[i], 1)) more = true;
      }
    }
  }
  return false;
}

std::unique_ptr<AmirModule> coreModule(const AmirModule& given, const std::function<Symbol(std::string_view)>& intern) {
  std::unique_ptr<AmirModule> out;
  auto write = [&]() -> AmirModule& {
    if (!out) out = std::make_unique<AmirModule>(given);
    return *out;
  };
  for (uint32_t i = 0; i < given.body.insts.size(); ++i)  // a block `analog initial`: at the first point, too
    if (const ir::Inst& in = given.body.insts[i];
        static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::AnalogInitial)
      write().body.insts[i] = {static_cast<uint8_t>(AOp::CallOp),           in.type, in.flags,
                               static_cast<uint32_t>(Builtin::InitialStep), kNone32, kNone32};
  const std::unique_ptr<AmirModule> first = out ? std::make_unique<AmirModule>(*out) : nullptr;
  const AmirModule& m = first ? *first : given;
  std::unique_ptr<ControlDeps> on;
  std::vector<uint8_t> settled;
  const std::vector<ir::Inst>& insts = m.body.insts;
  const std::vector<uint8_t> elsewhere = readElsewhere(m);
  bool others = false;  // an event at the first point that does more
  for (uint32_t i = 0; i < insts.size(); ++i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallOp || static_cast<Builtin>(insts[i].a) != Builtin::InitialStep)
      continue;
    // (not one that reads a variable, `n = n + 1`: at the next evaluation that has the value of this one)
    if (!on) on = std::make_unique<ControlDeps>(m.body), settled = be::settledPhis(m, false, true);
    const Decided what = decidedBy(m, *on, i);
    // `@(initial_step) x = f(card);`, and nothing else assigns x: every evaluation may.
    if (insts[i].b != kNone32 || elsewhere[i] || !what.effects.empty() ||
        !std::ranges::all_of(what.phis, [&](uint32_t p) { return settled[p] != 0; })) {
      others = true;
      continue;
    }
    AmirModule& to = write();
    to.body.insts[i] = ir::Inst{static_cast<uint8_t>(AOp::Const),        insts[i].type, 0,
                                static_cast<uint32_t>(to.consts.size()), kNone32,       kNone32};
    to.consts.push_back(1.0);
    for (const uint32_t text : what.texts) to.body.insts[text].flags |= ir::kFirstPointTask;
  }
  const bool analysis =
      std::ranges::contains(m.core.fields, "$analysis", &AmirModule::Core::Field::name) || hangsOnAnalysis(m);
  if (others || analysis)
    coreOperators(write(), intern,
                  {.initial = others, .others = false, .nets = false, .read = nullptr, .analysis = analysis});
  // That a solution uses a digital value with x or z bits is an error (LRM 7.3.2), which a state says.
  const auto known = [](const ir::Inst& in) {
    return static_cast<AOp>(in.op) == AOp::CallN && static_cast<Builtin>(in.a) == Builtin::KnownBits;
  };
  if (std::ranges::none_of((out ? *out : given).body.insts, known)) return out;
  AmirModule& to = write();
  const uint32_t says = to.core.noValue = static_cast<uint32_t>(to.memory.size());
  to.memory.push_back({intern("$novalue"), Type::Real, to.memoryCells(), 1, {0.0}});
  to.core.told.push_back(says);
  auto after = [&](AmirBuilder& nb, const AmirModule&, uint32_t i, uint32_t, const uint32_t*) {
    if (i == 0) nb.effect(AOp::Store, says, kNone32, nb.zero());
  };
  auto replace = [&](AmirBuilder& nb, const AmirModule& old, uint32_t i, uint32_t, uint32_t list, uint32_t) {
    if (!known(old.body.insts[i])) return kNone32;
    const uint32_t value = nb.inst(list).a,
                   unknown = nb.inst(nb.inst(list).b).a;  // (its bits; which of them are x or z)
    const uint32_t some = nb.value(AOp::CmpNe, Type::Integer, unknown, nb.constant(0.0, Type::Integer));
    nb.effect(AOp::Store, says, kNone32,
              nb.value(AOp::Select, Type::Real, some, nb.constant(1.0), nb.value(AOp::Load, Type::Real, says)),
              old.body.origin[i]);
    return value;
  };
  rebuildAmir(to, after, replace, FpModel::Exact);
  return out;
}

}  // namespace vams
