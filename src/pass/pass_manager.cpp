#include "vams/pass/pass_manager.h"

#include <algorithm>

namespace vams {

bool isPassName(std::string_view name) {
  return std::ranges::contains(kPasses, name, &PassInfo::cli);
}

bool runPasses(AmirModule& m, const PassOptions& options, const StringInterner& strings, DiagSink& diags, std::string* dump) {
  PassContext ctx{diags};
  auto verify = [&](std::string_view after) {
    auto ok = verifyAmir(m);
    if (ok) return true;
    diags.report(DiagId::IrVerifyFailed).arg("AMIR of module `" + std::string(strings.str(m.name)) + "`").arg(after).arg(ok.error())
        .note("this is a compiler bug; `--dump-after=" + std::string(after) + "` shows the IR");
    return false;
  };
  if (!options.explicitList && !options.verifyEach && options.dumpAfter.empty()) {   // nobody looks between the passes
    runDefaultPasses(m, ctx);
    return true;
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
