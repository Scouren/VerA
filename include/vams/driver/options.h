// Command-line options. One driver serves three languages, gcc-style: the language of
// each input comes from its extension (.v, .va, .vams) unless -x overrides it.
#pragma once
#include <expected>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/backend/codegen.h"
#include "vams/base/language.h"
#include "vams/diag/render.h"
#include "vams/pass/pass_manager.h"

namespace vams {

enum class Stage : uint8_t {
#define STAGE(name, cli) name,
#include "vams/defs/stages.def"
  Count_
};
inline constexpr std::string_view kStageNames[] = {
#define STAGE(name, cli) cli,
#include "vams/defs/stages.def"
};
constexpr size_t kNumStages = static_cast<size_t>(Stage::Count_);

// What --dump can show, and the stage that produces it.
struct DumpInfo {
  std::string_view name;
  Stage stage;
  std::string_view what;
};
inline constexpr DumpInfo kDumps[] = {
    {"tokens", Stage::Lex, "raw tokens of the input file"},
    {"pp", Stage::Preprocess, "token stream after preprocessing, with macro provenance"},
    {"ast", Stage::Parse, "syntax tree"},
    {"flat", Stage::Hier, "an analog hierarchy flattened into one module per top-level instance, as source text"},
    {"items", Stage::Items, "item tree: declarations with stable ids and signature hashes"},
    {"hir", Stage::Sema, "typed HIR"},
    {"consts", Stage::Sema, "evaluated parameter values"},
    {"kernel", Stage::Emit, "what the kernels are made of: AMIR, the batch, the node form with binding times"},
    {"llvm", Stage::Emit, "LLVM IR as emitted, before LLVM's passes"},
    {"llvm-opt", Stage::Emit, "LLVM IR after LLVM's optimisation pipeline"},
    {"elab", Stage::Elab, "instance hierarchy with parameter values"},
    {"amir", Stage::Opt, "analog IR after the pass pipeline"},
};

enum class ColorMode : uint8_t { Auto, Always, Never };

struct Options {
  std::vector<std::string> inputs;
  bool hasSourceText = false;  // compile `sourceText` under the name inputs[0] (tests, fuzzing, benchmarks)
  std::string sourceText;

  bool languageSet = false;  // -x given
  Language language = Language::VerilogAMS;
  std::vector<std::string> includeDirs, defines;
  std::vector<std::string> protectKeyFiles,
      protectKeys;        // --protect-keys=<file>, --protect-key=[owner:]name=<hex> (IEEE 1364-2005 clause 28)
  std::string protectIv;  // --protect-iv=<hex>: the CBC IV of protected envelopes

  // --license-library=<lib.so>: what a decrypt_license / runtime_license may load (28.4.28)
  std::vector<std::string> licenseLibraries;

  bool stopAfterSet = false;
  Stage stopAfter = Stage::Emit;
  std::string dump;  // one of kDumps
  PassOptions passes;
  std::string evalPoint;  // --eval=a=1.5,b=0
  bool run = false;       // --run: execute the `//!` testbench on the reference interpreter
  std::vector<std::pair<std::string, double>> runParams;  // --param name=value
  std::string runTolerance;                               // --tolerance=OPERANDS
  // +name, +name=value: what $test$plusargs and $value$plusargs see (--run of a Verilog design)
  std::vector<std::string> plusargs;
  // --event-budget: DigitalRunOptions::eventBudget; 0: its default
  uint64_t eventBudget = 0;
  uint8_t delayMode = 0;        // --delay-mode: elab::Scope::delayMode of every module; 0: as the source says
  bool negativeTiming = false;  // --negative-timing: negative $setuphold / $recrem limits (IEEE 1364-2005 15.5.4)
  std::string libmap;           // --libmap=<file>: the library map of a Verilog design (IEEE 1364-2005 13.2)
  // --liblist=<library>, repeatable: the library search order without a configuration (13.7.1)
  std::vector<std::string> liblist;
  // -v <file>, -y <dir>, +libext+.v+.vh: where undefined modules are looked up
  std::vector<std::string> libraryFiles, libraryDirs, libraryExtensions;
  // Of a parse the digital driver starts (src/run/digital_run.cpp): the files it reads, and the
  // include directories of single files (`-incdir` of the library map).
  std::vector<std::string> sourceFiles;
  std::unordered_map<std::string, std::vector<std::string>> fileIncludeDirs;
  // --std=1364-1995|1364-2001|1364-2005|VAMS-2023: the default keyword set and the rules of that standard ("" =
  // VAMS-2023)
  std::string std;
  // --vpi=<lib.so>, repeatable: VPI applications loaded into --run or into the program (IEEE 1364-2005 26.2)
  std::vector<std::string> vpi;
  // --vpi-access=full, or implied by the two others: a run or a program that applications can look into
  bool vpiAccess = false;
  // --vpi-systf=<file>: with --emit=exe, the tasks and functions of an application that is not loaded now
  std::string vpiSystf;
  // --vpi-testbench=<file>: the `//!` / `*!` testbench lines of an analog run come from this file
  std::string vpiTestbench;
  EmitKind emit = EmitKind::None;  // --emit=exe|lib|shared; none = check only, no output file
  std::string coreName;            // --name: the model in the symbols of --emit=core
  bool coreShared = false;         // --shared: --emit=core writes a shared library, not the text
  std::string depfile;             // --depfile: a rule of make with every file that the output is made of
  std::string coreShape;           // --shape: the file with the cards of a kernel
  CacheOptions cache;              // --cache-dir, --no-cache, --cache-size, --cache-verify, --cache-stats
  CodegenOptions codegen;          // -O, --target-cpu, --vector-width, ...
  std::string simd;                // --simd: the compiler's own SIMD kernels (default: best for this CPU)
  std::string output;              // -o
  std::string top;                 // --top

  ErrorFormat errorFormat = ErrorFormat::Human;
  ColorMode color = ColorMode::Auto;
  DiagOptions diag;
  std::string explain;  // --explain VA0201

  // the command line that the same `--run` would have, but for keys (28.3) and applications: a program that takes
  // some carries it
  std::vector<std::string> args;
  unsigned jobs = 1;  // -j
  bool time = false, stats = false, watch = false, help = false, version = false;
  std::string build = "(unknown build)";  // for --version: "0.1.0, commit 0123abcd" (tools/vera/main.cpp)
};

// Parses arguments (without argv[0]). `argv0` selects a default language when the
// binary is invoked through an alias: vlogc = Verilog, vac = Verilog-A. The error is a
// message for the user.
std::expected<Options, std::string> parseArgs(std::span<const std::string> args, std::string_view argv0 = "vera");
std::string usageText();
std::vector<std::string_view> optionNames();  // every option parseArgs knows, for a test of usageText
// The language an input is compiled as: -x, else the alias, else the extension.
Language languageFor(const Options& o, const std::string& path);
// How diagnostics are shown: --error-format, and --color for a standard error that is a terminal or not.
RenderOptions renderOptions(const Options& o, bool terminal);

}  // namespace vams
