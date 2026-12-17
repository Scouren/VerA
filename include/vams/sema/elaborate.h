// Elaboration: the instance hierarchy. Starting from the top modules (those nobody
// instantiates), it resolves each instance to its module, evaluates the parameter
// overrides in the parent's environment, and re-evaluates the child's parameters under
// them (const_value(module, ParamEnv)). Diagnostics raised below the top level carry
// the instantiation path automatically.
#pragma once
#include <functional>

#include "vams/sema/const_eval.h"

namespace vams {

struct InstanceNode {
  Symbol name;             // instance name (module name for a top)
  Symbol moduleName;
  uint64_t moduleId = 0;   // stable id of the instantiated module
  uint32_t parent = kNone32;
  uint32_t depth = 0;
  InternId paramEnv;       // interned overrides
  std::vector<ConstValue> params;
};
struct Elaboration {
  std::vector<InstanceNode> nodes;   // pre-order
};

// How elaboration looks modules up. Batch mode answers from the Hir in memory; the
// incremental session answers through queries so the dependencies are recorded.
struct ElabHost {
  std::function<const HModule*(Symbol)> findModule;
  std::function<void(std::vector<const HModule*>&)> allModules;
  // Optional: const_value(module, ParamEnv). When unset, parameters are evaluated
  // directly; the incremental session sets it so the result is a memoised query.
  std::function<void(const HModule&, InternId env, std::span<const ParamOverride>, std::vector<ConstValue>&, std::vector<ParamIssue>&)> paramValues;
};

struct ElabOptions {
  Symbol top;   // invalid = every module that is not instantiated
};

void elaborate(const ElabHost& host, const Ast& ast, const StringInterner& strings, InternPool& pool,
               const ElabOptions& options, DiagSink& diags, Elaboration& out);
void dumpElaboration(const Elaboration& e, const ElabHost& host, const StringInterner& strings, std::string& out);

}  // namespace vams
