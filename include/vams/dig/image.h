// The image of a bound digital design: what `vamsc --emit=exe design.v` writes into the
// program beside the machine code, and what the program reads back into a Kernel.
//
// It is the elaborated design (elab::Design and the names of its interner), the tables
// the binder filled (Kernel: instructions, lvalues, drivers, primitives, paths, timing
// checks, storage slots), and `ProgramInfo`: the answers to the Kernel's questions about
// the syntax tree (diagnostics rendered per syntax node, string literals, ...), recorded
// by the compiler for every node a run can ask about. One description of every structure
// (src/dig/image.cpp) serves writing and reading.
#pragma once
#include <map>
#include <set>
#include <string>
#include <vector>

#include "vams/dig/kernel.h"
#include "vams/sim/mixed.h"

namespace vams::dig {

// A diagnostic the run may print at a syntax node, rendered by the compiler with the
// message `\x01` (and `\x02`, a second argument): the run puts the text in.
struct DiagSite {
  uint32_t file = 0, offset = 0;   // the sort key of src/diag/render.cpp (file 0: no location)
  std::string error, warning, noProgress;
};
struct CompiledDiag {   // a diagnostic of the compilation, as `vamsc --run` prints it
  uint32_t file = 0, offset = 0, seq = 0;
  uint8_t severity = 0;   // 0 note, 1 warning, 2 error
  std::string text;
};

struct ProgramInfo {
  // the syntax, as far as a run looks at it
  std::map<uint32_t, DiagSite> diagSites;   // syntax node -> its rendered run-time diagnostics
  DiagSite noSite;                          // a run-time diagnostic without a location
  std::set<uint32_t> stringLiterals;        // expression nodes written as string literals
  std::map<uint32_t, std::string> nodeText;                                // $dumpfile's argument as written
  std::map<uint32_t, std::pair<uint32_t, std::string>> printTimescale;     // $printtimescale node -> (scope, name)
  // printing
  std::vector<CompiledDiag> compiled;       // the compilation's diagnostics
  uint32_t compiledErrors = 0, compiledWarnings = 0;
  uint32_t errorLimit = 0xFFFFFFFFu;
  std::string inputName;
  // The digital half of a split Verilog-AMS design (src/mixed): diagnostics are printed as
  // `vamsc --run` prints the digital half's (src/mixed/run.cpp): `compiled` (its
  // elaboration) again for every run of the half, then the run's, sorted, with no summary,
  // after `prefix` (what the compiler printed).
  bool mixed = false;
  std::string prefix;
  bool elaborationDiags = false;   // a library model (vams_digital) of a digital half: an instance starts with `compiled`
  // ... and its links to the analog half (src/mixed: mixedLinkPlan): per link signal its
  // declaration (kNone32: none) and whether it is a real-valued net (`wreal`).
  MixedLinks links;
  std::vector<uint32_t> linkObjs;
  std::vector<uint8_t> linkWreal;
};

// The kernel's tables, its design and `info` as bytes.
std::string writeImage(const Kernel& k, const ProgramInfo& info);
// The tables alone, as a number: equal for the design a program was compiled from, elaborated again (src/run/program_vpi.h; defined in src/run/digital_run.cpp: no program without VPI has it).
uint64_t hashTables(Kernel& k);
// Reads them into `k`, a kernel over an empty design and interner. False: damaged.
bool readImage(const char* data, size_t size, Kernel& k, ProgramInfo& info);

}  // namespace vams::dig
