// Pass manager for AMIR. The pipeline is data (defs/passes.def); this file only runs
// it, optionally verifying the IR after every pass and dumping it after a named one.
#pragma once
#include <string>
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

enum class PassId : uint8_t {
#define PASS(name, cli, enabled) name,
#include "vams/defs/passes.def"
  Count_
};
struct PassInfo {
  std::string_view name, cli;
  bool enabledByDefault;
  void (*run)(AmirModule&, PassContext&);
};
inline constexpr PassInfo kPasses[] = {
#define PASS(name, cli, enabled) {#name, cli, enabled, &run##name},
#include "vams/defs/passes.def"
};

struct PassOptions {
  bool explicitList = false;            // --passes=... given
  std::vector<std::string> passes;      // in pipeline order when explicitList
  bool verifyEach = false;              // --verify-each
#ifdef VAMS_CHECK_PASSES
  bool verifyResult = true;             // a development build looks at what goes into and comes out of the default passes
#else
  bool verifyResult = false;
#endif
  std::string dumpAfter;                // --dump-after=<pass>
};

bool isPassName(std::string_view name);
// Runs the pipeline on one module. Returns false if verification failed (a VA0901 is
// reported). `dump` receives the IR after the pass named in options.dumpAfter.
bool runPasses(AmirModule& m, const PassOptions& options, const StringInterner& strings, DiagSink& diags, std::string* dump);

}  // namespace vams
