// What an evaluation computes that no solver reads: the operating-point variables and the arguments of the
// noise generators. A simulator asks for them at a few points; every Newton iterate would compute and store
// them. splitObservers makes three modules of one, with the same instruction numbers:
//   whole      the module itself; its memory variables reordered: first those that carry a value from one
//              evaluation to the next, then arrays that live inside one, then the rest
//   lean       what an iterate computes: no noise call, no store of a variable that only an observer reads
//   observer   the op-vars and the noise arguments (and what they are computed from), no equation
// What a module no longer computes is the constant 0 in its place, so analyses of `whole` that are indexed
// by instruction (the set-up plan, dependence sets) hold for the others.
#pragma once
#include <optional>
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

struct ObserverSplit {
  AmirModule whole, lean, observer;
  std::vector<uint32_t> order;  // whole.memory[k] was memory[order[k]]
  uint32_t carried = 0;         // cells of the variables that carry a value: the first ones
  std::vector<uint8_t> reads;   // per instruction: an iterate reads or computes it
  bool derivatives = false;     // the observer reads a derivative (ddx)
  bool tells = false;           // the observer makes text (`later`)
};
// `setup`: per instruction, whether it is computed once per card (its operands are not read by a kernel).
// `noisy`: per contribution, whether a noise call reaches it.
// `storedFirst`: per memory variable, whether every evaluation stores it before it loads it.
// `later`: per instruction, a display task whose text the observer makes: in `lean` it has the flag ir::kToldLater and
// no arguments.
// Nothing: the observer would need what an evaluation can do once only (an operator with a history, a
// function with an effect), or the module keeps strings.
std::optional<ObserverSplit> splitObservers(const AmirModule& m, const std::vector<uint8_t>& setup,
                                            const std::vector<uint8_t>& noisy, const std::vector<uint8_t>& storedFirst,
                                            const std::vector<uint8_t>& later);
// The display tasks ($strobe, $display, $write) whose text can be made at the accepted point instead of at every iterate,
// so that the transcript has the same lines in the same order: the strobes come last (vams_ctx_end), and nothing
// else in the module may write between lines that move.
std::vector<uint8_t> tasksToldLater(const AmirModule& m);

// A module without its noise, and its noise alone, with the instruction and variable numbers of the module: what a host of
// the device contract evaluates at every iterate, and what it asks for at a few points (vams_model.eval_nodes_noise).
struct NoiseSplit {
  AmirModule quiet;          // every noise call is 0
  AmirModule noise;          // the contributions that noise reaches, and what they and the arguments are computed from
  bool derivatives = false;  // `noise` reads a derivative (ddx)
  bool state = false;        // ... and what the last accepted point left
};
// `setup`, `noisy`: as for splitObservers. Nothing: no noise, or it needs what an evaluation can do once only, or a string
// variable. `ac`: the same for the ac_stim calls instead (LRM 4.6.4).
std::optional<NoiseSplit> splitNoise(const AmirModule& m, const std::vector<uint8_t>& setup,
                                     const std::vector<uint8_t>& noisy, bool ac = false);

// The module that does the effects `kept` (per instruction) and nothing else, with the module's instruction and variable numbers.
// A flow that is contributed is 0 in it. Nothing: a module that does not begin with the constant 0.
std::optional<AmirModule> onlyEffects(const AmirModule& m, const std::vector<uint8_t>& kept);

// The module without the effects `gone`, with its instruction and variable numbers. As it is, if it does not begin with the constant 0.
AmirModule withoutEffects(const AmirModule& m, const std::vector<uint8_t>& gone);
// The module without what somebody asks for between two evaluations (AmirModule::Core::asked); nothing where nobody does.
std::optional<AmirModule> withoutAsked(const AmirModule& m);
// m with the first argument in place of every $limit (`which`: of these alone), as at a point that was limited before; nothing
// where m has none.
std::optional<AmirModule> withoutLimits(const AmirModule& m, const std::vector<uint8_t>* which = nullptr);

// The module with the instructions `kept` and what they read. `setup`: as for splitObservers. Nothing: as onlyEffects.
std::optional<AmirModule> onlyWith(const AmirModule& m, const std::vector<uint8_t>& setup,
                                   const std::vector<uint8_t>& kept);

}  // namespace vams
