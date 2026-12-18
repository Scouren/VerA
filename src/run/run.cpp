// `vamsc --run` (see run/runner.h): from a compilation to a device, then the reference runner.
#include <filesystem>

#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/mixed/mixed.h"
#include "../vpi/analog_host.h"

namespace vams {

int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  if (c.options.inputs.empty() || !c.root.valid()) return kRunUsage;
  if (c.mixed) return mixed::runMixedDesign(c, options, out, err);   // a split mixed-signal design (src/mixed)
  // A VPI application may carry the testbench: its ` *! ` lines (--vpi-testbench).
  std::string tbText(c.sm.text(c.root));
  if (!c.options.vpiTestbench.empty()) {
    std::string app;
    if (std::FILE* f = std::fopen(c.options.vpiTestbench.c_str(), "rb")) {
      char buf[4096];
      for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) app.append(buf, n);
      std::fclose(f);
    }
    std::string lines;
    for (size_t at = 0; at < app.size();) {
      size_t eol = app.find('\n', at);
      std::string line = app.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
      at = eol == std::string::npos ? app.size() : eol + 1;
      size_t p = line.find_first_not_of(" \t");
      if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
      std::string body = line.substr(p + 2);
      size_t w = body.find_first_not_of(" \t");
      std::string kw = w == std::string::npos ? "" : body.substr(w, body.find_first_of(" \t", w) - w);
      if (kw.empty() || kw == "design" || kw == "expect" || kw == "library" || kw == "instances" || kw == "external") continue;
      lines += "//!" + body + "\n";
    }
    if (!lines.empty()) tbText = lines;
  }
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
    vpi::Vpi& v = vpi::Vpi::get();
    v.argv = {"vamsc"};
    for (const std::string& i : c.options.inputs) v.argv.push_back(i);
    if (!v.load(c.options.vpi, err)) return kRunUsage;
    vpiHost = vpi::makeAnalogHost();
    ro.observer = vpiHost.get();
  }
  if (ro.title.empty()) ro.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  if (!vpiHost) return runDevice(device, *tb, ro, out, err);
  // With an application the standard output is the application's: the transcript goes to
  // the standard error (as the suite's VPI harness expects of an analog run).
  std::string transcript;
  int status = runDevice(device, *tb, ro, transcript, err);
  vpiHost.reset();
  err += transcript;
  return status;
}

}  // namespace vams
