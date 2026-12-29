// `vamsc --run` (see run/runner.h): from a compilation to a device, then the reference runner.
#include <algorithm>
#include <cmath>
#include <filesystem>

#include "program_vpi.h"
#include "vams/run/amir_device.h"
#include "vams/run/runner.h"
#include "vams/mixed/mixed.h"
#include "../vpi/analog_host.h"
#include "../vpi/analog_systf.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital_run.h"
#include "vams/sim/structures.h"
#include "vams/sim/transcript.h"
#include "vams/source/file_table.h"

namespace vams {

size_t testbenchModule(const Compilation& c, const Testbench* tb) {
  // The testbench module is a root of the elaborated hierarchy. With several roots it is
  // the last one that has analog behaviour (a testbench file lists what it uses first; a
  // root without an analog block has nothing to run), else the last one.
  // Among those, one that has every net the testbench's `bias`, `sweep` and `wave` name
  // is preferred (a module the design defines but uses only through a SPICE name, E.2.1).
  auto namesFit = [&](const HModule& m) {
    auto has = [&](const std::string& n) {
      if (n.empty() || n == "gnd" || (n.front() == '<' && n.back() == '>')) return true;
      for (const HNet& net : m.nets)
        if (c.strings.str(net.name) == n) return true;
      return false;
    };
    if (!tb) return true;
    for (const auto* list : {&tb->biases, &tb->sweeps, &tb->waves})
      for (const TbBinding& b : *list)
        if (b.unknown.kind != TbUnknown::PortFlow && (!has(b.unknown.a) || !has(b.unknown.b))) return false;
    return true;
  };
  size_t top = SIZE_MAX, topAnalog = SIZE_MAX, topFit = SIZE_MAX;
  for (const InstanceNode& node : c.elab.nodes) {
    if (node.parent != kNone32) continue;
    for (size_t i = 0; i < c.hir.modules.size(); ++i)
      if (c.hir.modules[i].name == node.moduleName) {
        // a connect module is placed by insertion, never run on its own (LRM 7.6)
        if (NodeId mn = c.hir.modules[i].node; mn.valid() && c.ast.mainToken(mn) > 0 &&
                                               c.tokens.kind(c.ast.mainToken(mn) - 1) == TokenKind::KwConnectmodule)
          continue;
        top = i;
        for (const HProcess& p : c.hir.modules[i].processes)
          if (p.kind == ProcessKind::Analog) {
            topAnalog = i;
            if (namesFit(c.hir.modules[i])) topFit = i;
          }
      }
  }
  if (topFit != SIZE_MAX)
    top = topFit;
  else if (topAnalog != SIZE_MAX)
    top = topAnalog;
  return top;
}

std::vector<std::string> structuralParams(const Compilation& c, size_t module) {
  std::vector<std::string> names;
  for (const HParam& p : c.hir.modules[module].params)
    if (p.shape && p.type != Type::String) names.emplace_back(c.strings.str(p.name));
  return names;
}

std::string mixedSweepRefused(const Compilation& c, size_t module, const Testbench& tb) {
  const std::vector<std::string> names = structuralParams(c, module);
  const AmirDevice device(c, module);
  for (const TbParam& swept : tb.psweeps)
    for (const DeviceParam& p : device.params())
      if (p.name == swept.name && std::ranges::contains(names, p.aliasOf.empty() ? p.name : p.aliasOf))
        return "a `//! psweep` of `" + swept.name +
               "`, which the structure of this mixed-signal design depends on (run it once per value with --param)";
  return {};
}

std::unique_ptr<Compilation> compileStructure(const Compilation& c, const ShapeValues& values, std::string& why) {
  Options one = c.options;
  one.runParams = values;
  auto unit = std::make_unique<Compilation>(one);
  runFrontEnd(*unit, nullptr);
  if (unit->diags.hasErrors()) {
    RenderOptions render;
    render.color = false;
    renderCompilationDiagnostics(*unit, render, false, why);
    why = "\n" + why;
  }
  return unit;
}

// $simparam("timeUnit") / ("timePrecision") (LRM 9.15): the `timescale in force where the
// module is declared (IEEE 1364 19.8), 1 s without one.
void runTimescale(const Compilation& c, size_t module, RunOptions& ro) {
  const HModule& hm = c.hir.modules[module];
  if (hm.node.v == 0) return;
  uint32_t at = c.ast.firstToken(hm.node);
  for (const TokenStream::Mark& m : c.tokens.marks) {
    if (m.token > at) break;
    if (m.kind == TokenStream::Mark::Resetall) ro.timeUnit = ro.timePrecision = 1.0;
    if (m.kind == TokenStream::Mark::Timescale)
      ro.timeUnit = std::pow(10.0, m.a), ro.timePrecision = std::pow(10.0, m.b);
  }
}

int runTestbench(const Compilation& c, const RunOptions& options, std::string& out, std::string& err) {
  if (c.options.inputs.empty() || !c.root.valid()) return kRunUsage;
  // A VPI application may carry the testbench: its ` *! ` lines (--vpi-testbench).
  std::string tbText(c.sm.text(c.root));
  std::vector<std::string> more;             // the banner's later analyses, run one after the other
  std::vector<vpi::ExternalPoint> external;  // `*! external` points: no solve, the calls only
  vpi::ExternalHost externalHost;            // ... `*! library`, `*! instances`
  if (!c.options.vpiTestbench.empty()) {
    const std::string app = readSource(c.options.vpiTestbench).value_or("");
    std::string why;
    std::vector<std::string> all =
        c.mixed ? std::vector<std::string>{vpi::bannerTestbench(app, why)} : vpi::bannerTestbenches(app, why);
    if (!why.empty()) {
      err += c.options.vpiTestbench + ": error: " + why;
      return kRunUsage;
    }
    if (!c.mixed) external = vpi::bannerExternalPoints(app, why);
    if (!c.mixed && why.empty()) externalHost = vpi::bannerExternalHost(app, why);
    if (why.empty() && external.empty() && (!externalHost.libraries.empty() || externalHost.instances != 1))
      why = "`*! library` and `*! instances` are an external host's (`*! external`)\n";
    if (!why.empty()) {
      err += c.options.vpiTestbench + ": error: " + why;
      return kRunUsage;
    }
    if (!all.empty() && !all[0].empty()) {
      tbText = all[0];
      more.assign(all.begin() + 1, all.end());
    }
  }
  if (c.mixed)
    return mixed::runMixedDesign(
        c, options, out, err,
        c.options.vpiTestbench.empty() ? std::string() : tbText);  // a split mixed-signal design (src/mixed)
  auto tb = parseTestbench(tbText);
  if (!tb) {
    err += c.options.inputs[0] + ":" + std::to_string(tb.error().line) + ": error: " + tb.error().message + "\n";
    return kRunUsage;
  }
  if (c.language == Language::Verilog) {  // EXTEND: the digital simulator takes over here
    err += "vamsc: --run: the reference runner executes analog modules; a Verilog design needs the digital simulator\n";
    return kRunUnsupported;
  }
  if (!tb->unsupported.empty()) return runUnsupported(err, "directive `//! " + tb->unsupported[0] + "`");

  size_t top = testbenchModule(c, &*tb);
  if (top == SIZE_MAX) {
    err += "vamsc: --run: the input has no module to run\n";
    return kRunUsage;
  }
  for (const HModule& m : c.hir.modules)
    if (!m.instances.empty())
      return runUnsupported(err,
                            "a module hierarchy (instances)");  // EXTEND(hierarchy): a device per instance, one system
  if (auto ok = verifyAmir(c.amir.modules[top]); !ok) {
    err += "vamsc: internal compiler error: AMIR of module `" + std::string(c.strings.str(c.hir.modules[top].name)) +
           "` failed verification after `lower`: " + ok.error() + "\n";
    return 70;
  }
  AmirDevice device(c, top);
  device.machine().domainErrors = true;
  RunOptions ro = options;
  runTimescale(c, top, ro);
  // VPI applications (Verilog-AMS clause 12): loaded before the run, seen through its observer.
  std::unique_ptr<RunObserver> vpiHost;
  if (c.options.vpiAccess) {
    device.machine().trace = true;  // the VPI reads the flows of branches from the contributions
    vpiHost = vpi::makeAnalogHost(c, top, &device, 1 + static_cast<int>(more.size()));
    ro.observer = vpiHost.get();
  }
  if (ro.title.empty()) ro.title = std::filesystem::path(c.options.inputs[0]).stem().string();
  if (!vpiHost) {
    const std::vector<std::string> names = structuralParams(c, top);
    auto structural = [&](const std::string& written) {  // the parameter a testbench names, or its alias
      return std::ranges::any_of(device.params(), [&](const DeviceParam& p) {
        return p.name == written && std::ranges::contains(names, p.aliasOf.empty() ? p.name : p.aliasOf);
      });
    };
    if (std::ranges::none_of(tb->psweeps, [&](const TbParam& p) { return structural(p.name); }))
      return runDevice(device, *tb, ro, out, err);
    std::vector<std::unique_ptr<Compilation>> units;  // a structure per value of the sweep
    std::vector<std::unique_ptr<AmirDevice>> devices;
    ShapeValues given;
    for (const TbParam& p : tb->params)
      if (structural(p.name)) given.emplace_back(p.name, p.values[0]);
    for (const auto& [name, v] : ro.params)
      if (structural(name)) given.emplace_back(name, v);
    StructuredDevice each(names, device, given, [&](const ShapeValues& values, std::string& why) -> Device* {
      units.push_back(compileStructure(c, values, why));
      if (!why.empty()) return nullptr;
      devices.push_back(std::make_unique<AmirDevice>(*units.back(), testbenchModule(*units.back(), &*tb)));
      devices.back()->machine().domainErrors = true;
      return devices.back().get();
    });
    return runDevice(each, *tb, ro, out, err);
  }
  // With an application the standard output is the application's: the transcript goes to
  // the standard error (as the suite's VPI harness expects of an analog run).
  std::string transcript;
  const sim::SideTranscript goesOut(transcript, out, err);
  if (!external.empty()) {
    std::vector<vpi::ExternalLibrary> libs(1);
    libs[0] = {vpiHost.get(), device.unknowns(), std::string(device.moduleName()), 0,
               static_cast<uint32_t>(vpi::analogSiteCount())};
    // `*! library`: a further design, compiled here with the applications loaded (its calls
    // are sites of its own), with a device and a host of its own.
    std::vector<std::unique_ptr<Compilation>> more;
    std::vector<std::unique_ptr<AmirDevice>> devices;
    std::vector<std::unique_ptr<RunObserver>> hosts;
    for (const std::string& lib : externalHost.libraries) {
      Options one = c.options;
      one.inputs = {vpi::externalLibraryPath(c.options.vpiTestbench, lib)};
      uint32_t firstSite = static_cast<uint32_t>(vpi::analogSiteCount());
      auto unit = std::make_unique<Compilation>(one);
      runFrontEnd(*unit, nullptr);
      RenderOptions render;
      render.color = false;
      renderCompilationDiagnostics(*unit, render, false, err);
      if (unit->diags.hasErrors()) return kRunUsage;
      size_t libTop = SIZE_MAX;
      for (const InstanceNode& node : unit->elab.nodes)
        if (node.parent == kNone32)
          for (size_t i = 0; i < unit->hir.modules.size(); ++i)
            if (unit->hir.modules[i].name == node.moduleName) libTop = i;
      if (libTop == SIZE_MAX) {
        err += one.inputs[0] + ": error: the library has no module to run\n";
        return kRunUsage;
      }
      devices.push_back(std::make_unique<AmirDevice>(*unit, libTop));
      hosts.push_back(vpi::makeAnalogHost(*unit, libTop, devices.back().get()));
      libs.push_back({hosts.back().get(), devices.back()->unknowns(), std::string(devices.back()->moduleName()),
                      firstSite, static_cast<uint32_t>(vpi::analogSiteCount())});
      more.push_back(std::move(unit));
    }
    vpi::runExternalPoints(libs, externalHost.instances, external);
    hosts.clear();
    vpiHost.reset();
    err += transcript;
    return kRunOk;
  }
  int status = runDevice(device, *tb, ro, transcript, err);
  for (size_t i = 0; i < more.size() && status == kRunOk; ++i) {  // the banner's later analyses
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

int runInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  // A Verilog design runs on the digital reference simulator, which elaborates the syntax tree itself
  // (digital_run.cpp).
  if (languageFor(options, options.inputs[0]) == Language::Verilog)
    return runDigital(options, out, err, stderrIsTerminal);
  // Before semantic analysis: the analog system tasks and functions of the applications are known to it (Verilog-AMS
  // 12.32).
  if (options.vpiAccess && !loadVpiApplications(options, err)) return 1;
  std::vector<std::unique_ptr<Compilation>> units;
  for (const std::string& input : options.inputs) {
    units.push_back(std::make_unique<Compilation>(options));
    units.back()->options.inputs = {input};
  }
  if (units.size() == 1) {
    runFrontEnd(*units[0], pool);
  } else {
    WorkQueue queue;
    for (auto& unit : units) queue.add(WorkQueue::kFirst, [&c = *unit] { runFrontEnd(c, nullptr); });
    queue.run(pool);
  }
  // The testbench of the first input; further inputs are compiled (they may be what it instantiates).
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  bool failed = false;
  for (auto& unit : units) {
    renderCompilationDiagnostics(*unit, render, true, err);
    failed = failed || unit->diags.hasErrors();
  }
  if (failed) return 1;
  if (options.stopAfter != Stage::Lower) {
    out += units[0]->output;
    return 0;
  }
  RunOptions ro;
  ro.params = options.runParams;
  ro.tolerance = options.runTolerance;
  return runTestbench(*units[0], ro, out, err);
}

}  // namespace vams

extern "C" int vams_vpi_analog_main(const vams::dig::vd_program*, const char* blob, int argc, char** argv) {
  return vams::runVpiProgram(blob, argc, argv,
                             [](const vams::Options& o, const vams::VpiProgram&, std::string& out, std::string& err,
                                bool terminal) { return vams::runInputs(o, nullptr, out, err, terminal); });
}
