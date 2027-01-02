// The batch pipeline: a straight line through the stage functions, with no memoisation.
// A Compilation owns every artefact of one compilation unit, so tools and tests can run
// the pipeline up to any stage and inspect what it produced.
#pragma once
#include <functional>
#include <map>
#include <memory>
#include <unordered_set>

#include "vams/backend/codegen.h"
#include "vams/backend/rtlil.h"
#include "vams/base/thread_pool.h"
#include "vams/driver/options.h"
#include "vams/hier/flatten.h"
#include "vams/lower/lower.h"
#include "vams/items/item_tree.h"
#include "vams/parser/parser.h"
#include "vams/pp/preprocessor.h"
#include "vams/sema/elaborate.h"
#include "vams/sema/sema.h"

namespace vams::mixed {
struct MixedDesign;
}

namespace vams {

struct Compilation {
  explicit Compilation(const Options& o) : options(o), diags(&options.diag) {}
  Compilation(const Compilation&) = delete;
  Compilation& operator=(const Compilation&) = delete;

  Options options;
  Language language = Language::VerilogAMS;
  SourceManager sm;
  StringInterner strings;
  InternPool pool;
  DiagSink diags;

  FileId root;
  std::map<uint32_t, std::unique_ptr<RawTokens>> rawTokens;  // per file, lexed once
  TokenStream tokens;
  Ast ast;
  ItemTree items;
  TokenValues tokenValues;
  // a flattened hierarchy (hier/flatten.h): the tokens whose meaning changed
  std::vector<hier::TokenPatch> tokenPatches;
  // ... and its module instances and generate blocks, pre-order (for the VPI)
  std::vector<hier::FlatInstance> flatInstances;
  // ... and the first token of each of its analog blocks -> the one it is from
  std::vector<std::pair<uint32_t, uint32_t>> flatOrigins;
  // the top module's parameters the testbench of this run gives (`//! param`, `//! psweep`, --param)
  std::unordered_set<std::string> benchParams;
  std::vector<hier::FlatBus> flatBuses;             // ... and its vector ports whose bits are different nets
  std::vector<hier::NetSegments> netSegments;       // ... and the disciplines each flat net joins (LRM 7.2.4)
  std::shared_ptr<const TokenStream> sourceTokens;  // ... and, with --vpi, the design before it (for the VPI)
  std::shared_ptr<const Ast> sourceAst;
  // ... the parameters its structure depends on (`module.name`), before flattening (hier/shape_params.cpp
  // collectShapeNames)
  std::unordered_set<std::string> shapeNames;
  // ... whose generate constructs, instances or ranges parameters decided: a card may not change one the code does
  // not read
  bool shapedByParams = false;
  Hir hir;
  Elaboration elab;
  Amir amir;
  std::vector<std::string>
      alsoRead;  // files beside the sources that the output was made of: the table of a noise_table

  // The nets declared without a discipline that discipline resolution (mixed/connect.cpp) wrote a
  // declaration for: (module name << 32) | net name. Empty for nearly every design.
  std::unordered_set<uint64_t> resolvedNets;
  static uint64_t netKey(Symbol module, Symbol net) { return (uint64_t(module.v) << 32) | net.v; }

  int lastStage = -1;  // index of the last stage that ran
  double stageMs[kNumStages] = {};
  std::function<void(Stage, bool begin)>
      onStage;                                // called as each stage begins and ends (vera-bench counts between them)
  std::string output;                         // dumps and --eval results
  TargetInfo target;                          // resolved when code is generated
  std::vector<std::string> objects;           // the relocatable objects of every codegen unit, in order
  std::function<void()> finishEmit;           // the emit stage left tasks on a caller's queue: collects their results
  std::vector<std::string> modelNames;        // the analog modules those objects define
  std::vector<OsdiModel> osdiModels;          // --emit=osdi: what the OSDI registry needs per module
  std::string usageError;                     // e.g. an --eval point that names no net of any module
  std::shared_ptr<mixed::MixedDesign> mixed;  // a split mixed-signal design (mixed/mixed.h): its digital program
  bool mixedWhole = false;  // compile a mixed-signal design whole, without the split (mixed::wantsSplit)

  ElabHost elabHost() const;
};

// Runs the pipeline for options.inputs[0] up to options.stopAfter. Diagnostics are left
// in c.diags (unsorted); `threads` may be null. With a `queue`, the emit stage only adds its
// tasks to it (several inputs share one queue): when the queue has run empty, the caller
// calls c.finishEmit, if it is set.
void runPipeline(Compilation& c, ThreadPool* threads, WorkQueue* queue = nullptr);
// Its stages before the back end, for what has none (`--run`, a program that takes VPI applications): up to the
// syntax tree (true: options.stopAfter wants more), up to the optimised IR (true: and machine code).
bool parseInput(Compilation& c, ThreadPool* threads);
bool runFrontEnd(Compilation& c, ThreadPool* threads);

// The whole command: every input, diagnostics rendered, exit code.
//   0 success   1 compile errors   2 usage error
int runCompiler(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal = false);

// The body of a process's main: `command` on a stack of its own, large enough for any nesting; what it
// leaves in `out` and `err` goes to the standard output as it comes, and to the standard error.
int runCommand(const std::function<int(std::string& out, std::string& err, bool terminal)>& command);

// Sorted, rendered diagnostics of a finished compilation, plus the summary line.
void renderCompilationDiagnostics(Compilation& c, const RenderOptions& render, bool summary, std::string& err);
std::string statsReport(const Compilation& c);
// Where a text output goes: the file of -o, else `out`. Returns the exit code, 0 or 2 (cannot write).
int writeText(const Options& options, const std::string& text, std::string& out, std::string& err);
int writeDependencies(const Options& options, const std::vector<const Compilation*>& units,
                      std::string& err);  // --depfile

}  // namespace vams
