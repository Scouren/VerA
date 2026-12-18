// `vamsc --run` (see run/runner.h): from a compilation to a device, then the reference runner.
#include <filesystem>

#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/mixed/mixed.h"

namespace vams {

int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  if (c.options.inputs.empty() || !c.root.valid()) return kRunUsage;
  auto tb = parseTestbench(c.sm.text(c.root));
  if (!tb) {
    err += c.options.inputs[0] + ":" + std::to_string(tb.error().line) + ": error: " + tb.error().message + "\n";
    return kRunUsage;
  }
  if (c.mixed) return mixed::runMixedDesign(c, options, out, err);   // a split mixed-signal design (src/mixed)
  if (c.language == Language::Verilog) {   // EXTEND: the digital simulator takes over here
    err += "vamsc: --run: the reference runner executes analog modules; a Verilog design needs the digital simulator\n";
    return kRunUnsupported;
  }
  if (!tb->unsupported.empty()) return runUnsupported(err, "directive `//! " + tb->unsupported[0] + "`");

  // The testbench module is a root of the elaborated hierarchy. With several roots it is
  // the last one: a testbench file lists what it uses first.
  size_t top = SIZE_MAX;
  for (const InstanceNode& node : c.elab.nodes) {
    if (node.parent != kNone32) continue;
    for (size_t i = 0; i < c.hir.modules.size(); ++i)
      if (c.hir.modules[i].name == node.moduleName) top = i;
  }
  if (top == SIZE_MAX) {
    err += "vamsc: --run: the input has no module to run\n";
    return kRunUsage;
  }
  for (const HModule& m : c.hir.modules)
    if (!m.instances.empty()) return runUnsupported(err, "a module hierarchy (instances)");   // EXTEND(hierarchy): a device per instance, one system
  if (auto ok = verifyAmir(c.amir.modules[top]); !ok) {
    err += "vamsc: internal compiler error: AMIR of module `" + std::string(c.strings.str(c.hir.modules[top].name)) + "` failed verification after `lower`: " + ok.error() + "\n";
    return 70;
  }
  AmirDevice device(c, top);
  RunOptions ro = options;
  if (ro.title.empty()) ro.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  return runDevice(device, *tb, ro, out, err);
}

}  // namespace vams
