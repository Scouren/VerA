#include "vams/pass/pass_manager.h"

#include <algorithm>

namespace vams {

bool runPasses(AmirModule& m, const PassOptions& options, const StringInterner& strings, DiagSink& diags,
               std::string* dump) {
  PassContext ctx{diags};
  auto verify = [&](std::string_view after) {
    auto ok = verifyAmir(m);
    if (ok) return true;
    diags.report(DiagId::IrVerifyFailed)
        .arg("AMIR of module `" + std::string(strings.str(m.name)) + "`")
        .arg(after)
        .arg(ok.error())
        .note("this is a compiler bug; `--verify-each` names the pass and `--dump-after=PASS` shows the IR");
    return false;
  };
  if (!options.explicitList && !options.verifyEach && options.dumpAfter.empty()) {  // nobody looks between the passes
    if (options.verifyResult && !verify("lower")) return false;
    runDefaultPasses(m, ctx);
    return !options.verifyResult || verify("the default passes");
  }
  if (options.verifyEach && !verify("lower")) return false;
  for (const PassInfo& p : kPasses) {
    bool enabled = options.explicitList ? std::ranges::contains(options.passes, p.cli) : p.enabledByDefault;
    if (!enabled) continue;
    p.run(m, ctx);
    if (options.verifyEach && !verify(p.cli)) return false;
    if (dump && options.dumpAfter == p.cli) printAmir(m, strings, *dump);
  }
  return true;
}

}  // namespace vams
