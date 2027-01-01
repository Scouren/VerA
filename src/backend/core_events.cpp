// The first point of a module for --emit=core (coreModule, codegen.h); all other events: src/ir/core_operators.cpp.
#include <algorithm>
#include <memory>

#include "kernel/card_only.h"
#include "vams/backend/codegen.h"
#include "vams/ir/control_deps.h"

namespace vams {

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
  if (others) coreOperators(write(), intern, {.initial = true, .others = false, .nets = false, .read = nullptr});
  return out;
}

}  // namespace vams
