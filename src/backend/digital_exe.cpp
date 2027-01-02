// `vera --emit=exe design.v`: a Verilog design compiled to a native program that prints
// what `vera --run design.v` prints (docs/digital.md).
//
//   source -> parse -> dig::Sim::elaborate (src/run: every compile-time check, the
//   statements bound into the kernel's tables, as for `vera --run`) -> the image of the
//   bound design (vams/dig/image.h) + machine code for every body (digital_codegen.cpp)
//   -> linked with libvamsdig.a (the kernel `vera --run` runs) and libvamssim.a.
#include <cmath>
#include <filesystem>
#include <format>
#include <functional>

#include "../run/digital_sim.h"
#include "../run/digital_trial.h"
#include "digital_gen.h"
#include "../run/program_vpi.h"
#include "../vpi/vpi.h"
#include "vams/backend/codegen.h"
#include "vams/diag/render.h"
#include "vams/dig/image.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital_run.h"
#include "vams/sema/sema.h"
#include "vams/base/stages.h"
#include "../mixed/mixed_impl.h"
#include "core_facts.h"
#include "vams_core.h"

namespace vams {
namespace {

namespace fs = std::filesystem;
using dig::Sim;

// A diagnostic of kind `id` at `node`, rendered as `vera --run` renders it, with `args`
// as its arguments (the run substitutes the marks \x01 and \x02).
// Where diagnostics of the digital program are rendered: its own tokens, or (the digital
// half of a split design) the source the split came from, as appendRebased does.
struct Render {
  DiagContext ctx;                   // what is rendered against
  const TokenStream* own = nullptr;  // the digital program's tokens, when they are not ctx's
  DiagSpan span(Sim& sim, uint32_t node) const {
    DiagSpan sp = sim.span(node);
    if (!own) return sp;
    ResolvedSpan r = resolveSpan(sp, DiagContext{ctx.sm, own});
    return r.valid ? DiagSpan::source(r.range) : DiagSpan{};
  }
  Diagnostic rebased(Diagnostic d) const {
    if (!own) return d;
    auto fix = [&](DiagSpan& sp) {
      if (sp.kind != DiagSpan::Tokens && sp.kind != DiagSpan::AfterToken) return;
      ResolvedSpan r = resolveSpan(sp, DiagContext{ctx.sm, own});
      sp = r.valid ? DiagSpan::source(r.range) : DiagSpan{};
    };
    fix(d.primary.span);
    for (Label& l : d.secondary) fix(l.span);
    for (SubDiag& sd : d.subs) fix(sd.span);
    for (FixIt& f : d.fixits) fix(f.span);
    return d;
  }
};

std::string renderAt(Sim& sim, const Render& rd, DiagId id, uint32_t node, std::initializer_list<std::string> args) {
  const DiagContext& ctx = rd.ctx;
  DiagSink scratch;
  {
    auto b = node ? scratch.report(id, rd.span(sim, node)) : scratch.report(id);
    for (const std::string& a : args) b.arg(a);
  }
  std::string text;
  RenderOptions render;
  renderDiagnostics(scratch.all(), ctx, render, text);
  return text;
}

dig::DiagSite siteAt(Sim& sim, const Render& rd, uint32_t node, bool noProgress) {
  dig::DiagSite s;
  if (node) {
    ResolvedSpan r = resolveSpan(rd.span(sim, node), rd.ctx);
    if (r.valid) s.file = rd.ctx.sm.fileOf(r.range.begin).v + 1, s.offset = rd.ctx.sm.offsetOf(r.range.begin);
  }
  s.error = renderAt(sim, rd, DiagId::RunError, node, {"\x01"});
  s.warning = renderAt(sim, rd, DiagId::RunWarning, node, {"\x01"});
  if (noProgress) s.noProgress = renderAt(sim, rd, DiagId::RunNoProgress, node, {"\x01", "\x02"});
  return s;
}

// What a program needs of the syntax and of the compilation, recorded for every node a run
// can ask about (dig::ProgramInfo). `compiled`: the diagnostics of the elaboration.
dig::ProgramInfo programInfo(Sim& sim, Compilation& c, const Options& options, const Render& rd,
                             const DiagSink& compiled) {
  dig::ProgramInfo m;
  elab::Design& d = sim.design;
  auto site = [&](uint32_t node, bool noProgress) {
    if (!node) return;
    auto it = m.diagSites.find(node);
    if (it != m.diagSites.end() && (!noProgress || !it->second.noProgress.empty())) return;
    m.diagSites[node] = siteAt(sim, rd, node, noProgress);
  };
  for (const dig::Code& code : sim.codes)
    for (const dig::Instr& in : code.ins) {
      site(in.node, true);
      if (in.op != dig::SOp::SysTask || (in.a & dig::kUserSys)) continue;
      uint32_t nargs = d.extra[in.b];
      if (auto t = static_cast<elab::Sys>(in.a); t == elab::Sys::List || t == elab::Sys::SetScope) {
        // What a $list may show: its argument, or the scope set ($scope), at first the top module.
        uint32_t scope =
            nargs ? d.exprs[d.extra[in.b + 1]].op == elab::EOp::Scope ? d.exprs[d.extra[in.b + 1]].a : kNone32
                  : sim.currentScope();
        if (scope != kNone32 && scope < d.scopes.size()) m.nodeText[d.scopes[scope].defNode] = sim.scopeText(scope);
        continue;
      }
      if (nargs == 0) continue;
      const elab::Expr& a0 = d.exprs[d.extra[in.b + 1]];
      auto sys = static_cast<elab::Sys>(in.a);
      if (sys == elab::Sys::Printtimescale && a0.op != elab::EOp::Scope && a0.op != elab::EOp::Empty && a0.node) {
        uint32_t found = kNone32;
        std::string name;
        if (sim.printtimescaleName(in.scope, a0.node, found, name)) m.printTimescale[a0.node] = {found, name};
      }
      if (sys == elab::Sys::Dumpfile && a0.node) m.nodeText[a0.node] = sim.nodeText(a0.node);
    }
  for (const elab::Expr& e : d.exprs) {
    if (e.op == elab::EOp::Call || e.op == elab::EOp::SysCall) site(e.node, false);
    if (e.op == elab::EOp::Const && (e.flags & elab::EF_String) && e.node && sim.isStringLiteral(e.node))
      m.stringLiterals.insert(e.node);
  }
  for (const dig::TimingCheckRt& t : sim.timingChecks) site(t.node, false);
  m.noSite = siteAt(sim, rd, 0, true);

  const DiagContext& ctx = rd.ctx;
  std::vector<Diagnostic> ds = compiled.all();
  for (const Diagnostic& original : ds) {
    Diagnostic dg = rd.rebased(original);
    dig::CompiledDiag x;
    ResolvedSpan r = resolveSpan(dg.primary.span, ctx);
    if (r.valid) x.file = c.sm.fileOf(r.range.begin).v + 1, x.offset = c.sm.offsetOf(r.range.begin);
    x.seq = dg.seq;
    x.severity = dg.severity >= Severity::Error ? 2 : dg.severity == Severity::Warning ? 1 : 0;
    RenderOptions render;
    renderDiagnostic(dg, ctx, render, x.text);
    m.compiled.push_back(std::move(x));
  }
  m.compiledErrors = compiled.errorCount();
  m.compiledWarnings = compiled.warningCount();
  m.errorLimit = options.diag.errorLimit;
  m.inputName = options.inputs.empty() ? std::string("<input>") : options.inputs[0];
  if (options.diag.noWarnings) {  // -w holds for the program's run too: a site without a text is silent
    m.noSite.warning.clear();
    for (auto& [node, site] : m.diagSites) site.warning.clear();
  }
  return m;
}

// The bound design as a program's image: its storage laid out first (the code addresses it).
std::string imageOf(Sim& sim, const dig::ProgramInfo& info) {
  sim.allocateStorage();
  endStage("elaborate");
  sim.buildPlan();
  endStage("plan");
  sim.allocateStorage();  // (of what the plan has made)
  return dig::writeImage(sim, info);
}

// One object file: a program, a library's model (`model`), or the vd_program `programName`.
bool compileInto(Sim& sim, const dig::ProgramInfo& info, const CodegenOptions& codegen, const TargetInfo& target,
                 IrDump dump, const char* programName, const be::DigitalModelSpec* model,
                 std::vector<std::string>& objects, std::string& ir, std::string& err,
                 const std::function<std::unique_ptr<dig::TrialRun>()>& look = nullptr) {
  const std::string bytes = imageOf(sim, info);
  endStage("image");
  std::unique_ptr<dig::TrialRun> seen;
  const char* trial = std::getenv("VERA_DIG_TRIAL");  // 0: none, for tests
  if (look && !sim.plan.groups.empty() && !(trial && trial[0] == '0')) seen = look();
  endStage("trial run");
  sim.seen = seen.get();
  ObjectCode obj = be::compileDigitalProgram(sim, bytes, codegen, target, dump, programName, model);
  endStage("finish the code");
  ir += obj.ir;
  sim.seen = nullptr;
  std::string error = compileDeferred(obj, codegen, objects);
  if (!error.empty()) err += "vera: " + error + "\n";
  return error.empty();
}
bool targetOf(const CodegenOptions& codegen, TargetInfo& target, std::string& err) {
  auto t = resolveTarget(codegen);
  if (t)
    target = *t;
  else
    err += "vera: " + t.error() + "\n";
  return t.has_value();
}
int linkProgram(const std::vector<std::string>& objects, const Options& options, const CodegenOptions& codegen,
                const TargetInfo& target, std::string& err) {
  const std::string output =
      options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output;
  auto linked = be::linkDigitalProgram(objects, output, codegen, target);
  if (!linked) err += "vera: " + linked.error() + "\n";
  return linked ? 0 : 1;
}

// The model of the design in `sim` (vams_digital, ABI 6): its first top-level module, whose
// ports are the host's. `analog`: the module's analog part, whose continuous nets are no
// digital ports.
be::DigitalModelSpec modelOf(Sim& sim, const Compilation& c, const HModule* analog) {
  const uint32_t top = sim.design.topScopes[0];
  be::DigitalModelSpec spec;
  spec.name = sim.symText(sim.design.scopes[top].moduleName);
  spec.tick = std::pow(10.0, sim.design.precision);
  spec.strings = &c.strings;
  auto continuous = [&](std::string_view name) {
    for (size_t i = 0; analog && i < analog->nets.size(); ++i) {
      const HNet& n = analog->nets[i];
      const std::string_view net = c.strings.str(n.name);  // `p`, or `p[3]` of a vector
      if (net.starts_with(name) && (net.size() == name.size() || net[name.size()] == '[') && n.discipline.valid())
        return c.pool.discipline(n.discipline).potential.valid() || c.pool.discipline(n.discipline).flow.valid();
    }
    return false;
  };
  auto ports = sim.design.modulePorts.find(top);
  if (ports == sim.design.modulePorts.end()) return spec;
  for (const elab::PortInfo& p : ports->second) {
    if (p.obj == kNone32 || continuous(sim.symText(p.name))) continue;
    const elab::Decl& d = sim.design.objects[p.obj];
    spec.portNames.emplace_back(sim.symText(p.name));
    spec.portWidth.push_back(d.width);
    spec.portDir.push_back(d.dir == elab::PortDir::Input ? 1 : d.dir == elab::PortDir::Output ? 2 : 3);
    spec.portDecl.push_back(p.obj);
  }
  return spec;
}

// Verilog sources parsed and elaborated exactly as `vera --run` does it (src/run/digital_run.cpp); nothing runs here.
struct Front {
  Compilation c;
  RenderOptions render;
  DigitalRunOptions ro;
  std::string transcript;
  elab::Options eo;  // the simulator keeps references to all of these
  std::unique_ptr<Sim> sim;
  int status = 1;  // 0: elaborated; else the exit code, and `err` says why
  Front(const Options& options, std::string& err, bool stderrIsTerminal) : c(digitalParseOptions(options)) {
    status = start(options, err, stderrIsTerminal);
  }
  int start(const Options& options, std::string& err, bool stderrIsTerminal) {
    runPipeline(c, nullptr);
    endStage("parse");
    render.format = options.errorFormat;
    render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
    auto failed = [&] {
      return renderCompilationDiagnostics(c, render, true, err), 1;
    };
    if (c.diags.hasErrors()) return failed();
    resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);
    ro = digitalRunOptions(options, c.options);
    if (ro.vpi && !loadVpiApplications(options, err)) return 1;
    ro.elaborateOnly = true;
    eo.top = ro.top;
    if (!dig::loadLibraryMap(ro, eo, c.diags)) return failed();
    sim = std::make_unique<Sim>(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
    if (!sim->elaborate() || c.diags.hasErrors()) return failed();
    return 0;
  }
};

}  // namespace

// The driver's entry for `--emit=exe` of Verilog sources (src/driver/compilation.cpp).
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Front f(options, err, stderrIsTerminal);
  if (f.status) return f.status;
  Compilation& c = f.c;
  Sim& sim = *f.sim;
  dig::ProgramInfo info = programInfo(sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, c.diags);
  sim.closed = true;
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return 2;
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  IrDump dump = options.dump == "llvm"       ? IrDump::Emitted
                : options.dump == "llvm-opt" ? IrDump::Optimized
                                             : IrDump::None;
  std::vector<std::string> objects;
  auto look = [&] {
    return dig::tryDesign(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, f.ro, f.eo);
  };
  if (!compileInto(sim, info, codegen, target, dump, nullptr, nullptr, objects, out, err, look)) return 70;
  endStage("LLVM (this thread)");
  if (int status = linkProgram(objects, options, codegen, target, err)) return status;
  endStage("link (this process)");
  // The compiler's own warnings are the program's to print (after its transcript, as
  // `vera --run` prints them); nothing more is printed here.
  return 0;
}

// The code of a program that takes VPI applications (vpi_exe.cpp): the object that defines `vd_vpi_program`,
// without an image: the program makes the tables again (src/run/program_vpi.h), and `hash` says whether they are these.
int compileForVpi(const Options& options, VpiProgram& program, std::vector<std::string>& objects, std::string& out,
                  std::string& err, bool stderrIsTerminal) {
  Front f(options, err, stderrIsTerminal);
  if (f.status) return f.status;
  f.sim->allocateStorage();
  program.hash = dig::hashTables(*f.sim);
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return 2;
  ObjectCode obj = be::compileDigitalProgram(*f.sim, {}, options.codegen, target,
                                             options.dump == "llvm"       ? IrDump::Emitted
                                             : options.dump == "llvm-opt" ? IrDump::Optimized
                                                                          : IrDump::None,
                                             "vd_vpi_program");
  out += obj.ir;
  std::string error = compileDeferred(obj, options.codegen, objects);
  if (!error.empty()) err += "vera: " + error + "\n";
  if (!error.empty()) return 70;
  if (f.sim->vpiCalls(false)) return 0;
  // The applications have registered nothing that is called here. So it may be when it runs: then it is the ordinary program.
  f.ro.vpi = false;
  DiagSink quiet(&f.c.options.diag);  // (the elaboration above has said it)
  Sim plain(f.c.ast, f.c.tokens, f.c.sm, f.c.strings, f.c.tokenValues, f.ro, quiet, f.transcript, f.eo);
  if (!plain.elaborate() || quiet.hasErrors()) return 0;
  plain.closed = true;
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  const dig::ProgramInfo info = programInfo(plain, f.c, options, Render{DiagContext{f.c.sm, &f.c.tokens}}, f.c.diags);
  auto look = [&] {
    return dig::tryDesign(f.c.ast, f.c.tokens, f.c.sm, f.c.strings, f.c.tokenValues, f.ro, f.eo);
  };
  if (!compileInto(plain, info, codegen, target, IrDump::None, be::kOrdinaryProgram, nullptr, objects, out, err, look))
    return 70;
  program.ordinary = true;
  for (const vpi::Systf& s : vpi::Vpi::get().systfs()) program.tasks.push_back(s.name);
  return 0;
}

// ---- the device contract library (`--emit=shared|lib design.v`, vams_digital, ABI 6) ----------------
// One model per top-level module: the design elaborated under it, its ports the host's.
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Front f(options, err, stderrIsTerminal);
  if (f.status) return f.status;
  Compilation& c = f.c;
  Sim& first = *f.sim;
  renderCompilationDiagnostics(c, f.render, true, err);  // the compiler's warnings, as for any library
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return 2;
  CodegenOptions codegen = options.codegen;
  codegen.emit = options.emit;
  std::vector<std::string> objects, names;
  std::vector<std::string> tops;
  for (uint32_t t : first.design.topScopes) tops.emplace_back(first.symText(first.design.scopes[t].moduleName));
  for (const std::string& topName : tops) {
    elab::Options eoOne = f.eo;  // declared before `own`, which keeps a reference
    eoOne.top = topName;
    std::unique_ptr<Sim> own;
    Sim* sim = &first;
    DiagSink quiet(&c.options.diag);
    DigitalRunOptions one = f.ro;
    one.top = topName;
    if (tops.size() > 1) {  // the design under this module alone
      own = std::make_unique<Sim>(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, one, quiet, f.transcript, eoOne);
      if (!own->elaborate() || quiet.hasErrors()) continue;
      sim = own.get();
    }
    if (sim->design.topScopes.empty()) continue;
    dig::ProgramInfo info = programInfo(*sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, quiet);
    info.mixed = true;  // the library reports the run's diagnostics only
    const be::DigitalModelSpec spec = modelOf(*sim, c, nullptr);
    if (!compileInto(*sim, info, codegen, target, IrDump::None, nullptr, &spec, objects, out, err)) return 70;
    names.push_back(topName);
  }
  if (names.empty()) {
    err += "vera: no top-level module to build a model from\n";
    return 1;
  }
  ObjectCode registry = compileRegistry(names, std::string(), codegen, target);
  if (std::string error = compileDeferred(registry, codegen, objects); !error.empty()) {
    err += "vera: " + error + "\n";
    return 1;
  }
  std::string output = options.output.empty() ? defaultOutputName(options.emit, options.inputs[0]) : options.output;
  if (auto linked = linkOutput(options.emit, objects, output, codegen, target); !linked) {
    err += "vera: " + linked.error() + "\n";
    return 1;
  }
  return 0;
}

// ---- the digital half of a split Verilog-AMS design (src/mixed) ----------------------------------
namespace {
// The digital program elaborated as src/mixed/run.cpp's DigitalAdapter elaborates it.
struct Half {
  DigitalRunOptions ro;
  elab::Options eo;  // the simulator keeps references to both
  std::string transcript;
  std::unique_ptr<Sim> sim;
};
std::unique_ptr<Half> elaborateHalf(Compilation& c, const std::string& top, DiagSink& sink) {
  const mixed::MixedDesign& md = *c.mixed;
  auto h = std::make_unique<Half>();
  h->ro.top = top;
  h->ro.plusargs = c.options.plusargs;
  h->ro.elaborateOnly = true;
  h->ro.verify = c.options.passes.verifyEach;
  std::error_code ec;
  fs::path p = fs::absolute(c.options.inputs[0], ec);
  if (!ec) h->ro.sourceDir = p.parent_path().string();
  h->eo.top = h->ro.top;
  h->eo.analogMath = true;  // a mixed design is Verilog-AMS (src/mixed/run.cpp DigitalAdapter)
  h->eo.givenAtTop = &c.benchParams;
  h->sim = std::make_unique<Sim>(md.ast, md.tokens, c.sm, c.strings, md.values, h->ro, sink, h->transcript, h->eo);
  if (!h->sim->elaborate() || sink.hasErrors()) return nullptr;
  return h;
}

dig::ProgramInfo halfInfo(Sim& sim, Compilation& c, const Options& options, const DiagSink& elaboration) {
  Render rd{DiagContext{c.sm, &c.tokens}, &c.mixed->tokens};
  dig::ProgramInfo info = programInfo(sim, c, options, rd, elaboration);
  info.mixed = true;
  return info;
}
}  // namespace

bool mixedDigitalOnly(const Compilation& c) {
  return c.mixed && !c.mixed->analogModules;
}
bool mixedWithDigital(const Compilation& c) {
  return c.mixed && c.mixed->analogModules;
}

// The digital half of a split design with analog modules: its program (the object that
// defines `vd_mixed_program`), with the links to the top model's memory cells planned
// as `vera --run` plans them (mixed::mixedLinkPlan, mixedLinks, keepDigitalOutputs).
bool addMixedDigital(Compilation& c, const Options& options, const std::string& top, TestbenchEmbed::Mixed& mixed,
                     std::vector<std::string>& objects, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, c.mixed->top, elaboration);
  if (!half) {
    err += "vera: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return false;
  }
  Sim& sim = *half->sim;
  size_t topModule = SIZE_MAX;
  for (size_t i = 0; i < c.hir.modules.size(); ++i)
    if (c.strings.str(c.hir.modules[i].name) == top) topModule = i;
  if (topModule == SIZE_MAX) return false;
  const mixed::MixedDesign& md = *c.mixed;
  dig::ProgramInfo info = halfInfo(sim, c, options, elaboration);
  std::vector<std::pair<std::string, std::string>> sigs;
  mixed::mixedLinkPlan(c, topModule, info.links, sigs);
  mixed::mixedLinks(sim, md, sigs, info.linkObjs, info.linkWreal, info.links, elaboration);
  if (elaboration.hasErrors()) {
    mixed::appendRebased(c.diags, elaboration.all(), c.sm, md.tokens);
    return false;
  }
  mixed::keepDigitalOutputs(
      md, sigs, [&](uint32_t sig) { return sig < info.linkObjs.size() && info.linkObjs[sig] != kNone32; }, info.links);
  mixed.present = true;
  mixed.memoryCells = c.amir.modules[topModule].memoryCells();
  mixed.model = top;
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return false;
  CodegenOptions codegen = options.codegen;
  codegen.emit =
      options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib ? options.emit : EmitKind::Executable;
  std::string ir;
  return compileInto(sim, info, codegen, target, IrDump::None, "vd_mixed_program", nullptr, objects, ir, err);
}

// ---- the digital file of --emit=core (docs/core-mixed.md) -------------------------------------------
// What a simulator's instance cannot have: there are thousands of them, on several threads, and the simulator prints and
// keeps the files. Empty, or what it is.
std::string notInTurns(const Sim& sim) {
  for (const dig::Code& code : sim.codes)
    for (const dig::Instr& in : code.ins) {
      if (in.op != dig::SOp::SysTask) continue;
      switch (static_cast<dig::Sys>(in.a)) {
        case dig::Sys::Dumpfile:
        case dig::Sys::Dumpvars:
        case dig::Sys::Dumpports: return "a value change dump";
        case dig::Sys::Save:
        case dig::Sys::Incsave:
        case dig::Sys::Restart: return "$save or $restart";
        case dig::Sys::Reset: return "$reset";
        case dig::Sys::SdfAnnotate: return "$sdf_annotate";
        default: break;
      }
    }
  for (const elab::Expr& x : sim.design.exprs)
    if (x.op == elab::EOp::SysCall && x.a >= uint32_t(dig::Sys::Fopen) && x.a <= uint32_t(dig::Sys::Ferror) &&
        x.a != uint32_t(dig::Sys::Sscanf))
      return "a file that the design opens or reads (but by $readmemh and $readmemb)";
  return {};
}

// A Verilog design by itself: its pins are the ports of its top module, a vector from its left bound to its right. Empty, or what
// has no form as one.
std::string pinsOf(Sim& sim, const Compilation& c, const std::string& coreName, be::DigitalTurnSpec& turn) {
  const be::DigitalModelSpec ports = modelOf(sim, c, nullptr);
  turn.symbol = std::format("vera_v{}_{}__", VAMS_CORE_DIGITAL_VERSION, coreName.empty() ? ports.name : coreName);
  for (size_t i = 0; i < ports.portNames.size(); ++i) {
    if (ports.portDir[i] == 3) return "the inout port `" + ports.portNames[i] + "`";
    std::vector<be::DigitalTurnSpec::Value>& to = ports.portDir[i] == 1 ? turn.in : turn.out;
    const elab::Decl& d = sim.design.objects[ports.portDecl[i]];
    if (d.kind == elab::ObjKind::Real) {
      to.push_back({ports.portNames[i], VAMS_CORE_TURN_NUMBER, 0, ports.portDecl[i], 0});
      continue;
    }
    for (uint32_t bit = ports.portWidth[i]; bit-- > 0;) {
      const int64_t index = d.range.left >= d.range.right ? d.range.right + int64_t(bit) : d.range.right - int64_t(bit);
      to.push_back({!d.hasRange ? ports.portNames[i] : std::format("{}[{}]", ports.portNames[i], index),
                    VAMS_CORE_TURN_BIT, 0, ports.portDecl[i], bit});
    }
  }
  return {};
}

// What the two halves of a mixed design tell each other, in the order of vams_dig::Turn: the device has it where `across` says. What
// it has no place for, for it never looks, is left out.
void acrossOf(Sim& sim, dig::ProgramInfo& info, const CoreAcross& across, be::DigitalTurnSpec& turn) {
  const auto name = [&](const MixedLinks::Link& l) {
    const uint32_t h = info.linkObjs[l.sig];
    if (h == kNone32) return std::string();
    const elab::Decl& d = sim.design.objects[h];
    std::string s = sim.design.scopes[d.scope].path + "." + std::string(sim.symText(d.name));
    if (d.count > 1) s += std::format("[{}]", l.elem);
    if (l.select)
      return s + (l.first == l.last ? std::format("[{}]", l.first) : std::format("[{}:{}]", l.first, l.last));
    return d.hasRange && l.plane && l.plane < 3 ? s + std::format("[{}:{}]", d.range.left, d.range.right) : s;
  };
  const auto take = [&](std::vector<MixedLinks::Link>& links, const std::vector<uint32_t>& places,
                        std::vector<be::DigitalTurnSpec::Value>& to) {
    std::erase_if(links, [&](const MixedLinks::Link& l) { return places[l.cell] == kNone32; });
    for (const MixedLinks::Link& l : links)
      to.push_back({name(l),
                    static_cast<uint8_t>(l.plane == 1   ? VAMS_CORE_TURN_VALUE
                                         : l.plane == 2 ? VAMS_CORE_TURN_UNKNOWN
                                                        : VAMS_CORE_TURN_NUMBER),
                    places[l.cell], 0, 0});
  };
  take(info.links.probes, across.stateOf, turn.in);
  take(info.links.outputs, across.stateOf, turn.in);
  take(info.links.events, across.stateOf, turn.in);
  take(info.links.inputs, across.fieldOf, turn.out);
  take(info.links.flags, across.fieldOf, turn.out);
  turn.device = true;
  turn.kept = across.kept, turn.carried = across.carried, turn.noValue = across.noValue;
}

// The text of a digital file. Empty, or why there is none.
std::string digitalText(Sim& sim, const dig::ProgramInfo& info, be::DigitalTurnSpec& turn,
                        const CodegenOptions& codegen, std::string& ir) {
  if (const std::string what = notInTurns(sim); !what.empty()) return what;
  turn.tick = std::pow(10.0, sim.design.precision);
  std::string err;
  TargetInfo target;
  if (!targetOf(codegen, target, err)) return err;
  const std::string bytes = imageOf(sim, info);
  ir = be::portableIr(
      be::compileDigitalProgram(sim, bytes, codegen, target, IrDump::Emitted, nullptr, nullptr, &turn).ir);
  return {};
}
std::string notInDigitalFile(const std::string& what) {
  return "error[VA0902]: " + what + " in a digital file of --emit=core is not implemented yet\n";
}

int buildDigitalCore(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Front f(options, err, stderrIsTerminal);
  if (f.status) return f.status;
  renderCompilationDiagnostics(f.c, f.render, true, err);
  dig::ProgramInfo info = programInfo(*f.sim, f.c, options, Render{DiagContext{f.c.sm, &f.c.tokens}}, f.c.diags);
  info.mixed = true;  // (the run's diagnostics alone)
  be::DigitalTurnSpec turn;
  std::string ir, why = pinsOf(*f.sim, f.c, options.coreName, turn);
  if (why.empty()) why = digitalText(*f.sim, info, turn, options.codegen, ir);
  if (!why.empty()) return err += notInDigitalFile(why), 1;
  const int status = writeText(options, ir, out, err);
  return status || options.depfile.empty() ? status : writeDependencies(options, {&f.c}, err);
}

// The digital file of a split design (c.diags has its warnings): of the one whose device is `module`, or null: of one without analog
// modules, whose top has the pins. What is refused is reported.
bool coreDigitalHalf(Compilation& c, const ModelInput* device, const std::string& name, const CoreAcross& across,
                     std::string& ir) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, c.mixed->top, elaboration);
  if (!half) return mixed::appendRebased(c.diags, elaboration.all(), c.sm, c.mixed->tokens), false;
  Sim& sim = *half->sim;
  dig::ProgramInfo info = halfInfo(sim, c, c.options, elaboration);
  be::DigitalTurnSpec turn;
  std::string why;
  if (device) {
    const size_t module = static_cast<size_t>(device->hir - c.hir.modules.data());
    std::vector<std::pair<std::string, std::string>> sigs;
    mixed::mixedLinkPlan(c, module, info.links, sigs);
    mixed::mixedLinks(sim, *c.mixed, sigs, info.linkObjs, info.linkWreal, info.links, elaboration);
    mixed::keepDigitalOutputs(
        *c.mixed, sigs, [&](uint32_t sig) { return sig < info.linkObjs.size() && info.linkObjs[sig] != kNone32; },
        info.links);
    acrossOf(sim, info, across, turn);
    turn.symbol = std::format("vera_v{}_{}__", VAMS_CORE_DIGITAL_VERSION, name);
  } else {
    why = pinsOf(sim, c, name, turn);
  }
  if (why.empty()) why = digitalText(sim, info, turn, c.options.codegen, ir);
  if (!why.empty()) c.diags.report(DiagId::Unimplemented).arg(why + " in a digital file of --emit=core");
  return why.empty();
}

// A split design without analog modules: the digital half alone, as a program. `prefix`:
// what `vera --run` prints about the compilation before the run's own diagnostics.
int buildMixedDigitalOnly(Compilation& c, const Options& options, const std::string& prefix, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, c.mixed->top, elaboration);
  if (!half) {
    err += "vera: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return 1;
  }
  Sim& sim = *half->sim;
  dig::ProgramInfo info = halfInfo(sim, c, options, elaboration);
  info.prefix = prefix;
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return 2;
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  std::vector<std::string> objects;
  std::string ir;
  if (!compileInto(sim, info, codegen, target, IrDump::None, nullptr, nullptr, objects, ir, err)) return 70;
  return linkProgram(objects, options, codegen, target, err);
}

// The digital models of a library (vams_digital): one per top-level module of the digital half
// that has digital behaviour and no link to its analog part (mixed::ownDigitalModel); of a
// design without analog modules, one per top-level module. A module that is an analog model too
// has one descriptor with both parts, made with the analog one (compileModels). An instance starts
// with its elaboration's diagnostics, as a run of `vera --run` reports them with its own.
bool addDigitalModels(Compilation& c, const Options& options, std::vector<std::string>& names,
                      std::vector<std::string>& objects, std::string& err) {
  DiagSink whole(&c.options.diag);
  std::unique_ptr<Half> all = elaborateHalf(c, c.mixed->top, whole);
  if (!all || all->sim->design.topScopes.empty()) {
    err += "vera: the digital half of `" + c.options.inputs[0] + "` does not elaborate\n";
    return false;
  }
  TargetInfo target;
  if (!targetOf(options.codegen, target, err)) return false;
  CodegenOptions codegen = options.codegen;
  codegen.emit = options.emit;
  std::vector<std::string> tops;
  if (options.codegen.testbenchDevice)
    tops.emplace_back(all->sim->symText(
        all->sim->design.scopes[all->sim->design.topScopes.at(0)].moduleName));  // the whole design, as `--run` runs it
  else
    for (uint32_t t : all->sim->design.topScopes)
      tops.emplace_back(all->sim->symText(all->sim->design.scopes[t].moduleName));
  for (const std::string& top : tops) {
    const HModule* analog = nullptr;
    for (size_t i = 0; i < c.hir.modules.size(); ++i)
      if (c.strings.str(c.hir.modules[i].name) == top) analog = &c.hir.modules[i];
    if (c.mixed->analogModules && !mixed::ownDigitalModel(c, top)) continue;
    DiagSink elaboration(&c.options.diag);
    std::unique_ptr<Half> half;  // the design under this module alone
    if (tops.size() == 1)
      half = std::move(all), elaboration = std::move(whole);
    else
      half = elaborateHalf(c, top, elaboration);
    if (!half) {
      err += "vera: the digital half of `" + top + "` does not elaborate on its own\n";
      return false;
    }
    dig::ProgramInfo info = halfInfo(*half->sim, c, options, elaboration);
    info.elaborationDiags = true;
    be::DigitalModelSpec spec = modelOf(*half->sim, c, analog);
    spec.part = std::ranges::contains(names, top);
    std::string ir;
    if (!compileInto(*half->sim, info, codegen, target, IrDump::None, nullptr, &spec, objects, ir, err)) return false;
    if (!spec.part) names.push_back(top);
  }
  return true;
}

}  // namespace vams
