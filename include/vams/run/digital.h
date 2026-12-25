// The digital reference simulator: `vamsc --run design.v`.
//
// It takes the syntax tree of a Verilog compilation unit, elaborates it (hierarchy
// flattened, parameters and generate constructs evaluated, every expression sized by
// IEEE 1364-2005 5.4 and 5.5), and runs it on the stratified event queue of clause 11.
// It is an interpreter, written for exactness rather than speed: it is the oracle the
// compiled programs and libraries are checked against, and what the
// conformance suite's Verilog fixtures are judged with.
//
// Source: src/run/digital_*.cpp (see docs/notes/lang-digital.md for the map).
#pragma once
#include <string>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/base/interner.h"
#include "vams/diag/diagnostic.h"

namespace vams {

struct TokenValues;
namespace dig {
extern "C" struct vd_program;
}

struct DigitalRunOptions {
  bool analogMath = false;   // Verilog-AMS: analog math functions in digital expressions (elab::Options::analogMath)
  std::string top;                      // --top: the module to simulate (default: every module nobody instantiates)
  std::vector<std::string> plusargs;    // +name, +name=value (for $test$plusargs / $value$plusargs)
  uint8_t delayMode = 0;                // --delay-mode
  bool negativeTiming = false;          // --negative-timing: negative $setuphold / $recrem limits delay the checked signals (15.5)
  std::string libmap;                   // --libmap: the library map (13.2); "" = every cell in `work`
  std::vector<std::string> liblist;     // --liblist: the search order without a configuration (13.7.1)
  std::vector<std::string> inputs;      // the source files, for the library map
  std::vector<std::string> libraryFiles;   // those of them that -y and -v libraries give (elab::Options::libraryFiles)
  bool verify = false;                  // --verify-each: the bound design and its static schedule (src/dig/verify.cpp)
  bool elaborateOnly = false;           // stop after elaboration (every compile-time check has run)
  bool vamsRules = true;                // the Verilog-AMS rules for the digital subset (no --std=1364-*): port and net sizes match (LRM 6.5.7.1)
  bool vpi = false;                     // --vpi, --vpi-access: bound for VPI applications, which see every event (src/vpi)
  const dig::vd_program* program = nullptr;   // the code of a program that takes them, for the tables of hash `programHash` (src/run/program_vpi.h)
  uint64_t programHash = 0;
  uint64_t eventBudget = 50'000'000;    // statements a run may execute in one time step before it is ended as a runaway
  std::string workDir;                  // where relative file names of $fopen / $readmem are looked up ("" = the current directory)
  std::string sourceDir;                // ... and, failing that, beside the source file
};

struct DigitalRunResult {
  bool elaborated = false;   // false: errors were reported and nothing ran
  int exitCode = 0;          // 0: the run ended normally ($finish, or no more events)
  uint64_t finalTime = 0;    // in units of the simulation precision
  std::string endText;       // the message of $finish or $stop (17.4), for standard error
};

// Elaborates and simulates. The transcript ($display and friends on standard output) is
// appended to `out`; diagnostics, at compile time and at run time, go to `diags`.
DigitalRunResult simulateDigital(const Ast& ast, const TokenStream& ts, const SourceManager& sm, StringInterner& strings, const TokenValues& tokenValues,
                                 const DigitalRunOptions& options, DiagSink& diags, std::string& out);

}  // namespace vams
