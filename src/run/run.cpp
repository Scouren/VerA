// `vamsc --run` (see run/runner.h): from a compilation to a device, then the reference runner.
#include <filesystem>

#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/mixed/mixed.h"
#include "../vpi/analog_host.h"

namespace vams {

bool loadVpiApplications(const Options& options, std::string& err) {
  vpi::Vpi& v = vpi::Vpi::get();
  if (v.active()) return true;
  v.argv = {"vamsc"};
  for (const std::string& i : options.inputs) v.argv.push_back(i);
  std::fflush(stdout);
  return v.load(options.vpi, err);
}

int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  if (c.options.inputs.empty() || !c.root.valid()) return kRunUsage;
  // A VPI application may carry the testbench: its ` *! ` lines (--vpi-testbench).
  std::string tbText(c.sm.text(c.root));
  std::vector<std::string> more;   // the banner's later analyses, run one after the other
  std::vector<vpi::ExternalPoint> external;   // `*! external` points: no solve, the calls only
  if (!c.options.vpiTestbench.empty()) {
    std::string app;
    if (std::FILE* f = std::fopen(c.options.vpiTestbench.c_str(), "rb")) {
      char buf[4096];
      for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) app.append(buf, n);
      std::fclose(f);
    }
    std::string why;
    std::vector<std::string> all = c.mixed ? std::vector<std::string>{vpi::bannerTestbench(app, why)} : vpi::bannerTestbenches(app, why);
    if (!why.empty()) {
      err += c.options.vpiTestbench + ": error: " + why;
      return kRunUsage;
    }
    if (!c.mixed) external = vpi::bannerExternalPoints(app, why);
    if (!why.empty()) {
      err += c.options.vpiTestbench + ": error: " + why;
      return kRunUsage;
    }
    if (!all.empty() && !all[0].empty()) {
      tbText = all[0];
      more.assign(all.begin() + 1, all.end());
    }
  }
  if (c.mixed) return mixed::runMixedDesign(c, options, out, err, c.options.vpiTestbench.empty() ? std::string() : tbText);   // a split mixed-signal design (src/mixed)
  auto tb = parseTestbench(tbText);
  if (!tb) {
    err += c.options.inputs[0] + ":" + std::to_string(tb.error().line) + ": error: " + tb.error().message + "\n";
    return kRunUsage;
  }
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
  device.machine().domainErrors = true;
  RunOptions ro = options;
  // VPI applications (Verilog-AMS clause 12): loaded before the run, seen through its observer.
  std::unique_ptr<RunObserver> vpiHost;
  if (!c.options.vpi.empty()) {
    if (!loadVpiApplications(c.options, err)) return kRunUsage;
    device.machine().trace = true;   // the VPI reads the flows of branches from the contributions
    vpiHost = vpi::makeAnalogHost(c, top, &device, 1 + static_cast<int>(more.size()));
    ro.observer = vpiHost.get();
  }
  if (ro.title.empty()) ro.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  if (!vpiHost) return runDevice(device, *tb, ro, out, err);
  // With an application the standard output is the application's: the transcript goes to
  // the standard error (as the suite's VPI harness expects of an analog run).
  std::string transcript;
  if (!external.empty()) {
    vpi::runExternalPoints(*vpiHost, device.unknowns(), std::string(device.moduleName()), external);
    vpiHost.reset();
    err += transcript;
    return kRunOk;
  }
  int status = runDevice(device, *tb, ro, transcript, err);
  for (size_t i = 0; i < more.size() && status == kRunOk; ++i) {   // the banner's later analyses
    auto next = parseTestbench(more[i]);
    if (!next) {
      err += c.options.vpiTestbench + ": error: analysis " + std::to_string(i + 2) + ": " + next.error().message + "\n";
      status = kRunUsage;
      break;
    }
    status = runDevice(device, *next, ro, transcript, err);
  }
  vpiHost.reset();
  err += transcript;
  return status;
}

}  // namespace vams
