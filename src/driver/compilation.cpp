// The whole command (runCompiler): the options that only answer, the checks, and for every kind of input
// and output the pipeline that makes it. The front end is front_end.cpp, the emit stage emit.cpp, the link
// step output.cpp.
#include "vams/driver/compilation.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <thread>

#include "../../runtime/vams_core.h"
#include "../backend/digital_gen.h"
#include "../backend/object_cache.h"
#include "stage_timer.h"
#include "steps.h"
#include "vams/driver/session.h"
#include "vams/run/digital_run.h"
#include "vams/run/runner.h"
#include "vams/simd/kernels.h"

namespace vams {

void runPipeline(Compilation& c, ThreadPool* threads, WorkQueue* queue) {
  if (runFrontEnd(c, threads)) emitMachineCode(c, threads, queue);
}

// ---- what is written --------------------------------------------------------------------------
int writeText(const Options& options, const std::string& text, std::string& out, std::string& err) {
  if (options.output.empty()) {
    out += text;
    return 0;
  }
  if (options.coreShared) {
    if (writeOutput(options.output, text, true)) return 0;
  } else {
    std::ofstream file(options.output, std::ios::binary);
    file << text;
    file.close();  // a full disk shows here
    if (file) return 0;
  }
  err += "vera: cannot write `" + options.output + "`\n";
  return 2;
}

std::string statsReport(const Compilation& c) {
  std::string s;
  size_t source = c.root.valid() ? c.sm.text(c.root).size() : 0;
  auto row = [&](std::string_view what, size_t count, size_t bytes) {
    s += std::format("  {:<22} {:>10}  {:>10} bytes  {:>6.1f} bytes each\n", what, count, bytes,
                     count ? double(bytes) / double(count) : 0.0);
  };
  s += "table sizes for `" + (c.options.inputs.empty() ? std::string() : c.options.inputs[0]) + "` (" +
       std::to_string(source) + " bytes of source):\n";
  row("tokens", c.tokens.size(), c.tokens.toks.bytesUsed());
  row("syntax nodes", c.ast.size(), c.ast.bytesUsed());
  size_t exprs = 0, exprBytes = 0, insts = 0, instBytes = 0;
  for (const HModule& m : c.hir.modules) {
    exprs += m.exprs.size();
    exprBytes += m.exprs.bytesUsed();
  }
  for (const AmirModule& m : c.amir.modules) {
    insts += m.body.insts.size();
    instBytes += m.body.bytesUsed();
  }
  row("HIR expressions", exprs, exprBytes);
  row("AMIR instructions", insts, instBytes);
  row("interned strings", c.strings.size(), c.strings.bytesUsed());
  row("interned values", c.pool.size(), c.pool.bytesUsed());
  return s;
}

namespace {
std::string timeReport(const Compilation& c) {
  const std::string_view text = c.root.valid() ? c.sm.text(c.root) : std::string_view();
  const size_t lines = 1 + static_cast<size_t>(std::ranges::count(text, '\n'));
  std::string s = "time for `" + c.options.inputs[0] + "`:\n";
  double total = 0;
  for (int stage = 0; stage <= c.lastStage; ++stage) {
    total += c.stageMs[stage];
    s += std::format("  {:<6} {:>9.3f} ms\n", kStageNames[stage], c.stageMs[stage]);
  }
  const double perSecond = total > 0 ? double(lines) / (total / 1000.0) : 0.0;
  return s + std::format("  total  {:>9.3f} ms   {} lines   {:.0f} lines/s\n", total, lines, perSecond);
}

// ---- checks before any work -------------------------------------------------------------------
// What the options ask of these inputs that cannot be done; parseArgs has looked at the options alone.
std::string inputsError(const Options& o) {
  const bool verilog = languageFor(o, o.inputs[0]) == Language::Verilog,
             output = o.run || o.emit != EmitKind::None || !o.codegen.gpu.empty();
  if (o.emit == EmitKind::Osdi && o.codegen.freezeParams)
    return "--freeze-params cannot be combined with --emit=osdi: an OSDI model takes its parameters from the "
           "simulator's netlist";
  if (verilog && !o.codegen.gpu.empty())
    return "--gpu: `" + o.inputs[0] + "` is Verilog; GPU kernels are made of analog modules";
  if (verilog && output && !o.runParams.empty())
    return "--param sets a parameter of an analog module; `" + o.inputs[0] +
           "` is Verilog, whose top parameters a `defparam` or an instance sets";
  if (!verilog && o.emit != EmitKind::None && !o.dump.empty())
    return "--emit writes an output; with --dump=" + o.dump + " it is for the program of a Verilog design (`" +
           o.inputs[0] + "` is not Verilog: leave --emit out)";
  if (verilog && !o.depfile.empty() && o.emit != EmitKind::Core)
    return "--depfile lists the files of an analog or mixed output; `" + o.inputs[0] + "` is Verilog";
  if (verilog && !o.runTolerance.empty())
    return "--tolerance controls the analog time step; `" + o.inputs[0] + "` is Verilog";
  if (output)
    for (const std::string& input : o.inputs)
      if ((languageFor(o, input) == Language::Verilog) != verilog)
        return "`" + (verilog ? o.inputs[0] : input) + "` is Verilog and `" + (verilog ? input : o.inputs[0]) +
               "` is not: a run or an output is made of one of them (-x verilog-ams compiles both as Verilog-AMS)";
  if (std::ifstream file(o.vpiTestbench); !o.vpiTestbench.empty() && !file)
    return "--vpi-testbench=" + o.vpiTestbench + ": cannot open it";
  std::error_code ignored;
  const std::filesystem::path directory = std::filesystem::path(o.output).parent_path();
  if (!directory.empty() && !std::filesystem::is_directory(directory, ignored))
    return "cannot write `" + o.output + "`: there is no directory `" + directory.string() + "`";
  if (!o.output.empty() && std::filesystem::is_directory(o.output, ignored))
    return "cannot write `" + o.output + "`: it is a directory";
  if (!o.output.empty())
    for (const std::string& input : o.inputs)
      if (std::filesystem::equivalent(o.output, input, ignored))
        return "`" + input + "` is an input, it cannot be the output (-o) as well";
  return {};
}

// ---- the pipelines ----------------------------------------------------------------------------
// A check of Verilog is its elaboration by the digital simulator, which knows all of the language;
// its files are one compilation unit. The analog forms are not made for it.
int checkVerilog(Options options, std::string& out, std::string& err, bool stderrIsTerminal) {
  const std::string form = !options.dump.empty()        ? "--dump=" + options.dump
                           : !options.evalPoint.empty() ? "--eval"
                                                        : "";
  if (!form.empty()) {
    err += "vera: " + form + ": this form exists for analog modules, `" + options.inputs[0] + "` is Verilog" +
           (form.starts_with("--dump=llvm") ? " (its program's: add --emit=exe)\n" : "\n");
    return 2;
  }
  options.stopAfter = Stage::Elab;
  options.stopAfterSet = true;
  return runDigital(options, out, err, stderrIsTerminal);
}

// Every input is its own compilation unit with its own tables, so units share nothing and can be
// compiled on separate threads: one queue takes every input's front end, and from it their codegen
// units and LLVM modules (base/work_queue.h), so all threads are busy until the last module of the
// last input. With a single input the front end uses the threads inside (one task per module).
std::vector<std::unique_ptr<Compilation>> compileUnits(const Options& options, ThreadPool* pool) {
  std::vector<std::unique_ptr<Compilation>> units;
  for (const std::string& input : options.inputs) {
    Options one = options;
    one.inputs = {input};
    units.push_back(std::make_unique<Compilation>(one));
  }
  if (units.size() == 1) {
    runPipeline(*units[0], pool);
    return units;
  }
  WorkQueue queue;
  for (const auto& unit : units)
    queue.add(WorkQueue::kFirst, [&queue, c = unit.get()] { runPipeline(*c, nullptr, &queue); });
  queue.run(pool);
  for (const auto& unit : units)
    if (unit->finishEmit) unit->finishEmit();
  return units;
}

}  // namespace

// --depfile: `output: input include ...`, as `gcc -MD` writes it, in the order in which they were read.
int writeDependencies(const Options& options, const std::vector<const Compilation*>& units, std::string& err) {
  std::vector<std::string> files;
  auto add = [&](const std::string& path) {
    std::error_code ignored;  // (a text of VerA's own, a standard file say, stands in no directory)
    if (std::filesystem::exists(path, ignored) && !std::ranges::contains(files, path)) files.push_back(path);
  };
  for (const Compilation* unit : units) {
    for (uint32_t f = 0; f < unit->sm.fileCount(); ++f) add(unit->sm.path(FileId{f}));
    for (const std::string& path : unit->alsoRead) add(path);
  }
  if (!options.coreShape.empty()) add(options.coreShape);
  auto escaped = [](const std::string& path) {
    std::string s;
    for (const char ch : path)
      s += ch == '$' ? "$$" : ch == ' ' || ch == '#' ? std::string("\\") + ch : std::string(1, ch);
    return s;
  };
  std::ofstream file(options.depfile, std::ios::binary);
  file << escaped(options.output) << ":";
  for (const std::string& path : files) file << " \\\n  " << escaped(path);
  file << "\n";
  file.close();
  if (file) return 0;
  err += "vera: cannot write `" + options.depfile + "`\n";
  return 2;
}

namespace {
int writeDependencies(const Options& options, const std::vector<std::unique_ptr<Compilation>>& units,
                      std::string& err) {
  std::vector<const Compilation*> all;
  for (const auto& unit : units) all.push_back(unit.get());
  return writeDependencies(options, all, err);
}

// Analog and mixed-signal inputs: checked, dumped, or compiled into the output.
int compileAnalog(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  const std::vector<std::unique_ptr<Compilation>> units = compileUnits(options, pool);
  bool failed = false;
  std::string dumps;
  std::string diagnostics;          // what a testbench program says again: not --time or --stats (reproducible builds)
  for (const auto& unit : units) {  // in the order of the inputs
    Compilation& c = *unit;
    if (options.emit == EmitKind::Core && options.codegen.coreDigital && mixedDigitalOnly(c) && !c.diags.hasErrors())
      coreDigitalHalf(c, nullptr, options.coreName, {}, c.output);
    const size_t before = err.size();
    renderCompilationDiagnostics(c, renderOptions(options, stderrIsTerminal), true, err);
    diagnostics.append(err, before, std::string::npos);
    if (!c.usageError.empty()) {
      err += "vera: " + c.usageError + "\n";
      return 2;
    }
    failed = failed || c.diags.hasErrors();
    dumps += c.output;
    if (options.time) err += timeReport(c);
    if (options.stats) err += statsReport(c);
  }
  if (failed || options.emit == EmitKind::None || options.emit == EmitKind::Core) {
    if (failed) out += dumps;
    if (const int status = failed ? 1 : writeText(options, dumps, out, err); status != 0 || options.depfile.empty())
      return status;
    return writeDependencies(options, units, err);
  }
  const int status = linkUnits(units, options, diagnostics, stderrIsTerminal, pool, err);
  return status != 0 || options.depfile.empty() ? status : writeDependencies(options, units, err);
}

int compileInputs(const Options& options, ThreadPool* pool, std::string& out, std::string& err, bool stderrIsTerminal) {
  if (options.run) return runInputs(options, pool, out, err, stderrIsTerminal);
  const auto isVerilog = [&](const std::string& input) {
    return languageFor(options, input) == Language::Verilog;
  };
  const bool verilog = isVerilog(options.inputs[0]);
  switch (options.emit) {
    case EmitKind::Executable:
      if (options.vpiAccess) return buildVpiProgram(options, pool, out, err, stderrIsTerminal);
      if (verilog) return buildDigitalExecutable(options, out, err, stderrIsTerminal);
      break;
    case EmitKind::SharedLib:
    case EmitKind::StaticLib:
      if (verilog) return buildDigitalLibrary(options, out, err, stderrIsTerminal);
      break;
    case EmitKind::Osdi:
      if (!verilog) break;
      err += "error[VA0902]: an OSDI device from a Verilog design is not implemented yet: OSDI has no digital half\n";
      return 1;
    case EmitKind::Rtlil: return emitRtlil(options, out, err, stderrIsTerminal);
    case EmitKind::Core:
      if (!verilog) break;
      if (options.codegen.coreDigital) return buildDigitalCore(options, out, err, stderrIsTerminal);
      err += "error[VA0902]: a Verilog design has no analog device: --emit=core --digital makes its digital file\n";
      return 1;
    case EmitKind::None: {
      // Verilog and analog inputs of one check are checked apart; --dump of tokens or trees knows all languages.
      if (!options.codegen.gpu.empty() || options.stopAfter <= Stage::Parse) break;
      Options digital = options, others = options;
      std::erase_if(digital.inputs, std::not_fn(isVerilog));
      std::erase_if(others.inputs, isVerilog);
      const int status = digital.inputs.empty() ? 0 : checkVerilog(digital, out, err, stderrIsTerminal);
      if (others.inputs.empty() || status == 2) return status;
      if (options.vpiAccess && !loadVpiApplications(options, err)) return 1;  // their system tasks are known
      return std::max(status, compileAnalog(others, pool, out, err, stderrIsTerminal));
    }
  }
  return compileAnalog(options, pool, out, err, stderrIsTerminal);
}

// Options that ask for text about vera: help, version, --explain, and --cache-stats without an input.
std::optional<int> answer(const Options& options, std::string& out, std::string& err) {
  if (options.help) {
    out += usageText();
    return 0;
  }
  if (options.version) {
    out += std::format("vera {}\nVerilog, Verilog-A, Verilog-AMS; --emit=core has interface version {}\n",
                       options.build, VAMS_CORE_VERSION);
    return 0;
  }
  if (!options.explain.empty()) {
    const std::string_view text = explainDiagnostic(options.explain);
    out += text;
    if (!text.empty()) return 0;
    err += "vera: `" + options.explain + "` is not a diagnostic code (codes look like VA0201)\n";
    return 2;
  }
  if (!options.inputs.empty()) return std::nullopt;
  if (options.cache.stats) {
    std::string why;
    const auto cache = be::ObjectCache::open(options.cache, why);
    out += cache ? cache->statsReport() : "object cache: none (" + why + ")\n";
    return 0;
  }
  err += "vera: no input files (see --help)\n";
  return 2;
}

// Machine code: with the object cache, the threads and the link tools (BackendServices).
int compileWithServices(const Options& options, ThreadPool* pool, std::string& out, std::string& err,
                        bool stderrIsTerminal) {
  std::string whyNone;
  const std::unique_ptr<be::ObjectCache> cache = be::ObjectCache::open(options.cache, whyNone);
  BackendServices services;
  services.cache = cache.get();
  services.threads = pool;
  resolveTools(options.codegen, options.emit, services);
  Options with = options;
  with.codegen.services = &services;
  int status = compileInputs(with, pool, out, err, stderrIsTerminal);
  if (cache)
    for (const std::string& m : cache->mismatches()) {
      err += "vera: --cache-verify: " + m +
             ": the cache held something else than LLVM and the linker make now (replaced)\n";
      status = std::max(status, 1);
    }
  if (options.cache.stats) err += cache ? cache->statsReport() : "object cache: none (" + whyNone + ")\n";
  return status;
}
}  // namespace

int runCompiler(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  if (const auto status = answer(options, out, err)) return *status;
  if (!options.simd.empty() && !simd::selectKernels(options.simd)) {
    err += "vera: --simd=" + options.simd + ": this build or this CPU has no such kernel set (available:";
    for (const simd::Kernels* k : simd::usableKernels()) err += std::string(" ") + k->name;
    err += ")\n";
    return 2;
  }
  if (const std::string why = inputsError(options); !why.empty()) {
    err += "vera: " + why + "\n";
    return 2;
  }
  if (const std::string why = targetError(options.codegen); !why.empty()) {
    err += "vera: " + why + "\n";
    return 2;
  }
  if (options.watch) return runWatch(options, renderOptions(options, stderrIsTerminal));
  const unsigned jobs = options.jobs ? options.jobs : std::max(1u, std::thread::hardware_concurrency());
  const std::unique_ptr<ThreadPool> pool = jobs > 1 ? std::make_unique<ThreadPool>(jobs) : nullptr;
  const bool machineCode = options.emit != EmitKind::None && options.emit != EmitKind::Rtlil && options.emit != EmitKind::Core;
  return (machineCode ? compileWithServices : compileInputs)(options, pool.get(), out, err, stderrIsTerminal);
}

}  // namespace vams
