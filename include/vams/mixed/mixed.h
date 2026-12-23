// Verilog-AMS mixed-signal designs (LRM chapter 7, 8): docs/notes/mixed.md.
//
// A design with digital behaviour (processes, continuous assignments, primitives) and
// analog behaviour is split, right after parsing, into two programs of the same source
// locations:
//
//   the analog program    the design without its digital behaviour; what an analog block
//                         reads of the digital half (`d`, `@(posedge d)`) and what the
//                         digital half reads of it (`V(a)`, `@(cross(...))`, analog
//                         variables) become variables that keep their value: the cells
//                         the two halves exchange. It replaces the compilation's tokens
//                         and goes on through flattening, sema, AMIR, the interpreter.
//   the digital program   the design without its analog blocks, `V(a)` in a digital
//                         expression a `real` variable, an analog event a named event.
//                         The digital reference simulator elaborates it (and reports what
//                         is wrong with it at compile time) and runs it.
//
// `vamsc --run` runs the two on the mixed-signal runner (sim/mixed.h).
#pragma once
#include <memory>
#include <string>

namespace vams {
struct Compilation;
struct RunOptions;
class ThreadPool;
}  // namespace vams

namespace vams::mixed {

struct MixedDesign;

// Whether `c` (parsed, not yet flattened) is a Verilog-AMS design the split applies to.
bool isMixed(const Compilation& c);

// Whether runPipeline splits `c`: a mixed design, unless compiled code or an IR dump is
// asked for and the whole design gets through the compiled path as it is (the compiled
// path has digital code for the small subset sema takes; `threads` is unused).
bool wantsSplit(Compilation& c, ThreadPool* threads);

// The mixed-signal rules alone, for a Verilog-AMS design that is not split.
void check(Compilation& c);

// Checks the mixed-signal rules, elaborates the digital program and replaces c.tokens and
// c.ast by the analog program. Errors go to c.diags.
void split(Compilation& c);

// A split design without analog modules: nothing is left for sema and lowering. With
// --emit, the compiled-code refusal is reported here.
bool digitalOnly(Compilation& c);

// `vamsc --run` of a split design (c lowered without errors). Returns the exit status.
// `testbench`: the testbench text when it is not the input's own (a VPI application's banner).
int runMixedDesign(const Compilation& c, const RunOptions& options, std::string& out, std::string& err, const std::string& testbench = {});

// Whether the compiled back end must refuse `c`: its digital half was split off (the
// compiled path has no code for it yet). `why` names it.
bool digitalHalfDropped(const Compilation& c, std::string& why);
// LRM 5.6.1: a contribution names nets declared with a continuous discipline (contribution_nets.cpp).
void checkContributionNets(Compilation& c);

}  // namespace vams::mixed
