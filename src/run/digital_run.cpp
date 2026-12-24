// `vamsc --run design.v`: the driver side of the digital reference simulator.
#include "vams/run/digital_run.h"

#include <filesystem>
#include <memory>
#include <pthread.h>

#include "digital_sim.h"
#include "../vpi/vpi.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital.h"

namespace vams {

DigitalRunResult simulateDigital(const Ast& ast, const TokenStream& ts, const SourceManager& sm, StringInterner& strings, const TokenValues& tokenValues,
                                 const DigitalRunOptions& options, DiagSink& diags, std::string& out) {
  DigitalRunResult r;
  elab::Options eo;
  eo.top = options.top;
  eo.analogMath = options.analogMath;
  if (!dig::loadLibraryMap(options, eo, diags)) return r;
  std::unique_ptr<dig::Sim> last;   // the run a reset ended
  for (;;) {
    size_t reported = diags.all().size();
    auto run = std::make_unique<dig::Sim>(ast, ts, sm, strings, tokenValues, options, diags, out, eo);
    dig::Sim& sim = *run;
    if (!sim.elaborate() || (!last && diags.hasErrors())) return r;
    r.elaborated = true;
    if (last) {   // what the first elaboration found is reported once
      diags.truncate(reported);
      sim.continueFrom(*last);
      last.reset();
    }
    sim.restartable = true;
    sim.closed = true;
    if (options.elaborateOnly) return r;
    r.exitCode = sim.run();
    r.finalTime = sim.now;
    r.endText = sim.endText;
    // $reset or vpi_control(vpiReset) ended the run; a new one starts at time 0 (Annex C.7).
    if (!sim.reset.requested) return r;
    if (!options.vpi.empty()) vpi::Vpi::get().restarting = true;
    last = std::move(run);
  }
}

bool elaborateDigital(Compilation& c) {
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);
  DigitalRunOptions ro;
  ro.top = c.options.top;
  ro.libmap = c.options.libmap;
  ro.liblist = c.options.liblist;
  ro.inputs = c.options.inputs;
  ro.elaborateOnly = true;
  std::string out;
  return simulateDigital(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, out).elaborated;
}

namespace {
Options parseOptionsFor(const Options& options, const std::vector<std::string>& inputs) {
  Options one = options;
  one.stopAfter = Stage::Parse;
  one.stopAfterSet = true;
  one.dump.clear();
  one.emit = EmitKind::None;
  one.sourceFiles = inputs;
  one.fileIncludeDirs = dig::libraryIncludeDirs(options.libmap, inputs);
  if (inputs.size() > 1) {
    // Several files are one compilation unit, read in command-line order: a macro or a
    // `timescale of one file is in force in the next (IEEE 1364-2005 19.3.1, 19.8).
    std::string text;
    for (const std::string& path : inputs) {
      std::error_code ec;
      std::filesystem::path abs = std::filesystem::absolute(path, ec);
      text += "`include \"" + (ec ? path : abs.string()) + "\"\n";
    }
    one.inputs = {"<command line>"};
    one.hasSourceText = true;
    one.sourceText = std::move(text);
    one.languageSet = true;
    one.language = Language::Verilog;
  }
  return one;
}
}  // namespace

Options digitalParseOptions(const Options& options) {
  std::vector<std::string> library = dig::findLibraryFiles(options, [&](const std::vector<std::string>& in) { return parseOptionsFor(options, in); });
  std::vector<std::string> inputs = options.inputs;
  inputs.insert(inputs.end(), library.begin(), library.end());
  Options one = parseOptionsFor(options, inputs);
  one.libraryFiles = std::move(library);
  return one;
}

DigitalRunOptions digitalRunOptions(const Options& options, const Options& parsed) {
  DigitalRunOptions ro;
  ro.top = options.top;
  ro.plusargs = options.plusargs;
  ro.negativeTiming = options.negativeTiming;
  ro.verify = options.passes.verifyEach;
  if (options.eventBudget) ro.eventBudget = options.eventBudget;
  ro.libmap = options.libmap;
  ro.liblist = options.liblist;
  ro.vamsRules = !options.std.starts_with("1364-");
  ro.vpi = options.vpi;
  ro.inputs = parsed.sourceFiles;
  ro.libraryFiles = parsed.libraryFiles;
  ro.elaborateOnly = options.stopAfterSet && static_cast<int>(options.stopAfter) < static_cast<int>(Stage::Lower);
  std::error_code ec;
  std::filesystem::path p = std::filesystem::absolute(options.inputs[0], ec);
  if (!ec) ro.sourceDir = p.parent_path().string();
  return ro;
}

static int runDigitalOnThisStack(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Options one = digitalParseOptions(options);
  Compilation c(one);
  runPipeline(c, nullptr);
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  if (c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);

  DigitalRunOptions ro = digitalRunOptions(options, c.options);
  if (!ro.vpi.empty() && !ro.elaborateOnly) {
    // IEEE 1364-2005 26.2.4: the applications' startup routines run before elaboration.
    vpi::Vpi& v = vpi::Vpi::get();
    v.argv = {"vamsc"};
    for (const std::string& i : options.inputs) v.argv.push_back(i);
    for (const std::string& p : options.plusargs) v.argv.push_back("+" + p);
    std::fflush(stdout);
    if (!v.load(ro.vpi, err)) return 1;
  } else {
    ro.vpi.clear();
  }
  DigitalRunResult r = simulateDigital(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, out);
  std::fflush(stdout);
  renderCompilationDiagnostics(c, render, true, err);
  if (!r.elaborated) return 1;
  if (options.errorFormat != ErrorFormat::Json) err += r.endText;
  return r.exitCode;
}

// Recursive automatic functions and tasks recurse on the C++ stack (one interpreter frame
// per call), so the run gets a stack of its own, large enough for Sim::kMaxCallDepth.
int runDigital(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  struct Job {
    const Options& options;
    std::string& out;
    std::string& err;
    bool tty;
    int result = 1;
  } job{options, out, err, stderrIsTerminal};
  pthread_attr_t attr;
  pthread_t thread;
  bool ok = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
            pthread_create(&thread, &attr, [](void* p) -> void* {
              Job& j = *static_cast<Job*>(p);
              j.result = runDigitalOnThisStack(j.options, j.out, j.err, j.tty);
              return nullptr;
            }, &job) == 0;
  pthread_attr_destroy(&attr);
  if (!ok) return runDigitalOnThisStack(options, out, err, stderrIsTerminal);
  pthread_join(thread, nullptr);
  return job.result;
}

}  // namespace vams
