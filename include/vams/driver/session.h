// Incremental compilation session: the same stage functions as the batch pipeline,
// wrapped as memoised queries (defs/queries.def) over one QueryDb. Used by --watch and
// meant as the core of a language server.
//
//   source(file) -> tokens(file) -> preprocessed(unit) -> ast(unit) -> item_tree(unit)
//                                                            |              |
//                                             globals(unit) -+-> module_text(module) -> module_hir(module) -> module_amir(module)
//                                                                                           |            \-> module_dmir(module)
//                                                                                           +-> const_value(module, env) -> elaborate(unit)
//
// After an edit only the queries whose inputs really changed re-run; a query whose
// result is unchanged (same fingerprint) shields everything downstream of it. module_text
// is a module's own tokens without their place in the unit: a module an edit only moves is
// not analysed again; the node ids and diagnostics of its results are moved instead.
#pragma once
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/query/query_engine.h"

namespace vams {

struct BuildResult {
  std::string output;        // what --dump asked for
  std::string diagnostics;   // rendered
  uint32_t errors = 0, warnings = 0;
  bool hierarchy = false;    // parsed only: the unit needs flattening or the mixed-signal split
  double ms = 0;
  QueryDb::Stats stats;      // which queries ran, which were reused
  std::string ranSummary() const;      // e.g. "tokens ast module_hir(2) module_amir"
  uint32_t executed(QueryKind k) const { return stats.executed[idx(k)]; }
  uint32_t reused(QueryKind k) const { return stats.reused[idx(k)]; }
  uint32_t totalExecuted() const;
  uint32_t totalReused() const;
};

class IncrementalSession {
 public:
  explicit IncrementalSession(const Options& options);
  ~IncrementalSession();
  IncrementalSession(const IncrementalSession&) = delete;
  IncrementalSession& operator=(const IncrementalSession&) = delete;

  // Sets or replaces the text of a file (the root, or any file it includes).
  void setSource(const std::string& path, std::string text);
  // Re-reads from disk every file the last build used. Returns true if any changed.
  bool refreshFromDisk();
  // `stopAtHierarchy`: a unit that is more than flat analog modules is only parsed, and the
  // result says so (BuildResult::hierarchy). The queries analyse each module as written.
  BuildResult build(const RenderOptions& render, bool stopAtHierarchy = false);
  std::vector<std::string> filesUsed() const;
  // Serialises the cached syntax tree of the unit (the on-disk-cache hook in action).
  bool serializeAst(std::string& out);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

// What --watch does after an edit: the queries first, then, without errors, the batch
// compile if there is an output to write, a testbench to run or a hierarchy to check.
class Watcher {
 public:
  Watcher(const Options& options, const RenderOptions& render);
  struct Build {
    BuildResult front;
    std::string output, diagnostics;
    int status = 0;          // as the exit code of a batch compile
    bool compiled = false;   // the batch compile ran
  };
  Build build();
  bool refreshFromDisk();

 private:
  Options options_;
  RenderOptions render_;
  std::vector<std::unique_ptr<IncrementalSession>> sessions_;   // one per input
};

// --watch: rebuild whenever an input file changes, until interrupted.
int runWatch(const Options& options, const RenderOptions& render);

}  // namespace vams
