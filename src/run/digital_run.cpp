// `vera --run design.v`: the driver side of the digital reference simulator.
#include "vams/run/digital_run.h"

#include <memory>

#include "digital_sim.h"
#include "vams/base/hash.h"
#include "vams/base/large_stack.h"
#include "../vpi/vpi.h"
#include "vams/dig/image.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital.h"
#include "vams/source/file_table.h"

namespace vams {

uint64_t dig::hashTables(Kernel& k) {
  std::vector<std::string> plusargs;
  plusargs.swap(k.plusargs);  // the run's
  const std::string bytes = writeImage(k, ProgramInfo{});
  plusargs.swap(k.plusargs);
  return hashString(bytes);
}

DigitalRunResult simulateDigital(const Ast& ast, const TokenStream& ts, const SourceManager& sm,
                                 StringInterner& strings, const TokenValues& tokenValues,
                                 const DigitalRunOptions& options, DiagSink& diags, std::string& out) {
  DigitalRunResult r;
  elab::Options eo;
  eo.top = options.top;
  eo.analogMath = options.analogMath;
  if (!dig::loadLibraryMap(options, eo, diags)) return r;
  std::unique_ptr<dig::Sim> last;  // the run a reset ended
  DigitalRunOptions without = options;
  without.vpi = false;
  bool alone = false;  // there are applications, and none is called
  for (;;) {
    size_t reported = diags.all().size();
    auto run = std::make_unique<dig::Sim>(ast, ts, sm, strings, tokenValues, alone ? without : options, diags, out, eo);
    dig::Sim& sim = *run;
    if (!sim.elaborate()) return r;
    if (options.program) {
      // The compiled bodies address the storage: it is laid out before an application can read a value (which
      // gives cells to what has none). They fit these tables or are left out.
      sim.allocateStorage();
      if (dig::hashTables(sim) == options.programHash)
        sim.program = options.program;
      else if (!last)
        std::fputs(
            "warning: not the design the program was compiled from (does a system function of the application have "
            "another width?): it is interpreted\n",
            stderr);
    }
    if (sim.vpi && !options.elaborateOnly) sim.vpiEndOfCompile();
    // Nobody will look: the run is one without an application, elaborated as such. (If somebody is to be called later, there is no going
    // over then: what it may ask for is there only in a run that has kept it all from the start.)
    if (sim.vpi && !options.elaborateOnly && !options.program && !sim.vpiCalls(true)) {
      diags.truncate(reported);
      alone = true;
      continue;
    }
    if (alone) sim.fio.vpiChannels = true;
    if (!last && diags.hasErrors()) return r;
    r.elaborated = true;
    if (last) {  // what the first elaboration found is reported once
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
    if (sim.vpi) vpi::Vpi::get().restarting = true;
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
    for (const std::string& path : inputs) text += "`include \"" + absolutePath(path).string() + "\"\n";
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
  std::vector<std::string> library =
      dig::findLibraryFiles(options, [&](const std::vector<std::string>& in) { return parseOptionsFor(options, in); });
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
  ro.delayMode = options.delayMode;
  ro.verify = options.passes.verifyEach;
  if (options.eventBudget) ro.eventBudget = options.eventBudget;
  ro.libmap = options.libmap;
  ro.liblist = options.liblist;
  ro.vamsRules = !options.std.starts_with("1364-");
  ro.vpi = options.vpiAccess;
  ro.inputs = parsed.sourceFiles;
  ro.libraryFiles = parsed.libraryFiles;
  ro.elaborateOnly = options.stopAfterSet && static_cast<int>(options.stopAfter) < static_cast<int>(Stage::Lower);
  ro.sourceDir = absolutePath(options.inputs[0]).parent_path().string();
  return ro;
}

bool loadVpiApplications(const Options& options, std::string& err) {
  vpi::Vpi& v = vpi::Vpi::get();
  if (v.active()) return true;
  for (const std::string& i : options.inputs) v.argv.push_back(i);
  for (const std::string& p : options.plusargs) v.argv.push_back("+" + p);
  std::fflush(stdout);
  return options.vpiSystf.empty() ? v.load(options.vpi, err) : v.declare(options.vpiSystf, err);
}

static int runDigitalOnThisStack(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal,
                                 const dig::vd_program* program, uint64_t programHash) {
  Options one = digitalParseOptions(options);
  Compilation c(one);
  parseInput(c, nullptr);
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  if (c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);

  DigitalRunOptions ro = digitalRunOptions(options, c.options);
  ro.program = program, ro.programHash = programHash;
  if (ro.vpi && !loadVpiApplications(options, err))
    return 1;  // the startup routines run before elaboration (IEEE 1364-2005 26.2.4)
  DigitalRunResult r = simulateDigital(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, out);
  std::fflush(stdout);
  renderCompilationDiagnostics(c, render, true, err);
  // To check a source without a top-level module, a library file, is no failure; to run one is.
  if (!r.elaborated) return !options.run && !c.diags.hasErrors() ? 0 : 1;
  if (options.errorFormat != ErrorFormat::Json) err += r.endText;
  return r.exitCode;
}

// Recursive automatic functions and tasks recurse on the C++ stack (one interpreter frame
// per call), so the run gets a stack of its own, large enough for Sim::kMaxCallDepth.
int runDigital(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal,
               const dig::vd_program* program, uint64_t programHash) {
  int status = 1;
  onLargeStack([&] { status = runDigitalOnThisStack(options, out, err, stderrIsTerminal, program, programHash); });
  return status;
}

}  // namespace vams
