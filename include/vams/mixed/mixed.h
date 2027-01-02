// Verilog-AMS mixed-signal designs (LRM chapter 7, 8): docs/mixed.md.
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
// `vera --run` runs the two on the mixed-signal runner (sim/mixed.h).
#pragma once
#include <memory>
#include <string>

namespace vams {
struct Compilation;
struct RunOptions;
}  // namespace vams

namespace vams::mixed {

struct MixedDesign;

// Whether `c` (parsed, not yet flattened) is a Verilog-AMS design the split applies to.
bool isMixed(const Compilation& c);

// Whether runPipeline splits `c`: a mixed design, unless a dump of a stage is asked for that
// can show the modules as they are written (sema takes a small digital subset).
bool wantsSplit(Compilation& c);

// The mixed-signal rules alone, for a Verilog-AMS design that is not split.
void check(Compilation& c);

// Checks the mixed-signal rules, elaborates the digital program and replaces c.tokens and
// c.ast by the analog program. Errors go to c.diags.
void split(Compilation& c);

// A split design without analog modules: nothing is left for sema and lowering. With
// --emit, the compiled-code refusal is reported here.
bool digitalOnly(Compilation& c);

// `vera --run` of a split design (c lowered without errors). Returns the exit status.
// `testbench`: the testbench text when it is not the input's own (a VPI application's banner).
int runMixedDesign(const Compilation& c, const RunOptions& options, std::string& out, std::string& err,
                   const std::string& testbench = {});

// Whether top-level module `name` shares anything with the digital half: then a library has that half as
// vams_library_mixed. Else its digital behaviour, if it has any, is a model of its own (vams_digital).
bool sharesDigital(const Compilation& c, const std::string& name);
bool ownDigitalModel(const Compilation& c, const std::string& name);
bool connectModule(const Compilation& c,
                   const std::string& name);  // placed by insertion, never run on its own (LRM 7.6)

// The analog half as a device of --emit=core (docs/core-mixed.md), before the passes: what the digital half gives it are fields, and
// what that reads stays in the state.
void coreHalf(Compilation& c, size_t module, DiagSink& sink);
// Whether the compiled back end must refuse `c`: its digital half was split off (the
// compiled path has no code for it yet). `why` names it.
bool digitalHalfDropped(const Compilation& c, std::string& why);

}  // namespace vams::mixed
