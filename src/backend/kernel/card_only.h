// What the card decides: the parameters, the given flags and the temperature, but no potential, time or state.
#pragma once
#include <algorithm>
#include <memory>
#include <vector>

#include "deps.h"

namespace vams::be {

// The conditional branches a block is (transitively) control dependent on: B depends on
// branch A when B postdominates a successor of A but does not strictly postdominate A.
// Computed for one block at a time, by walking the postdominator tree.
struct ControlDeps {
  const ir::Body& body;
  ir::Dominators pdom;
  std::vector<std::vector<uint32_t>> direct;  // per block: the branches it depends on directly
  std::vector<std::vector<uint32_t>> memo;
  std::vector<uint8_t> done;
  explicit ControlDeps(const ir::Body& b);
  // transitively
  const std::vector<uint32_t>& of(uint32_t blk);
};

struct CardOnly {
  const AmirModule& m;
  std::vector<int8_t> memo;           // -1 unknown, 0 no, 1 yes
  std::shared_ptr<ControlDeps> on;    // made for the first phi
  bool atInitialStep;                 // of an evaluation in which initial_step is true
  std::shared_ptr<CardOnly> initial;  // that view, for settled()
  std::vector<uint32_t> storedOnce;   // per memory variable: the value of its only store, or kNone32
  bool simparams = false;             // the card has what $simparam reads (--emit=core)
  bool freshState = false;            // at the initial step the variables hold their initial values (an OSDI instance)
  explicit CardOnly(const AmirModule& module, bool initialStep = false)
      : m(module), memo(module.body.insts.size(), -1), atInitialStep(initialStep) {}
  bool phi(uint32_t i, const ir::Inst& in);
  bool runs(uint32_t block);  // the card alone decides whether this block runs
  bool chooses(uint32_t i);   // the card alone decides between the inputs of this phi
  // A variable the card determines at the initial step and nothing assigns later (`@(initial_step)
  // mode = ...;`, how BSIM4 sets itself up): the phi behind the event block, whose value is
  // also what the evaluation leaves in the variable.
  bool settled(uint32_t i, const ir::Inst& in);
  bool isInitialStep(uint32_t v) const {
    const ir::Inst& in = m.body.insts[v];
    return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::InitialStep &&
           in.b == kNone32;
  }
  bool operator()(uint32_t i);
};

// The phis of variables that an `@(initial_step)` sets from the card for good (CardOnly::settled).
// `freshState`: whenever that event is true, no point has been accepted since the state was set to its initial values.
// `simparams`: CardOnly::simparams.
std::vector<uint8_t> settledPhis(const AmirModule& m, bool freshState, bool simparams = false);

// The module without the variables that only seem to keep a value: `if (flsh == 0) t = f(card); else t = g(V);`, or no
// else at all. The card decides whether an evaluation assigns the variable. If it does, nothing reads what the last one
// left; if not, that is the initial value for good. So the load is that constant. For an instance whose state starts
// afresh with every card (OSDI). Null: there is none.
std::unique_ptr<AmirModule> withoutIdleState(const AmirModule& m);

// Per instruction of a device of --emit=core whether a potential, a flow, the state, the time or the instance can reach it: by a
// value, by what decides between values, round loops and through variables. CardOnly asks the opposite of what stands in the set-up and
// says no to all that goes round a loop. `Unknowns`: what the time and the instance's fields reach does not count.
enum class Reach : uint8_t { Point, Unknowns };
std::vector<uint8_t> reachedByThePoint(const AmirModule& m, Reach by = Reach::Point);
// Per block whether the card alone decides that it runs, by the same reading.
std::vector<uint8_t> blocksOfTheCard(const AmirModule& m, Reach by = Reach::Point);
// Whether one evaluation says all there is to say of such a device while its card, its fields and the time stay: every contribution is a
// straight line in the potentials and flows, and neither they nor the state decide whether the model stops or how often a loop runs.
bool straightInTheUnknowns(const AmirModule& m);

// Per memory variable: every evaluation stores it whole before it loads it (what a loop computes in): it carries nothing
// from one evaluation to the next.
std::vector<uint8_t> storedFirst(const AmirModule& m);

}  // namespace vams::be
