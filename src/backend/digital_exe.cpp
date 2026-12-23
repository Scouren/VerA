// `vamsc --emit=exe design.v`: a Verilog design compiled to a native program that prints
// what `vamsc --run design.v` prints (docs/notes/backend-digital.md, backend-unify.md).
//
//   source -> parse -> dig::Sim::elaborate (src/run: every compile-time check, the
//   statements bound into the kernel's tables, as for `vamsc --run`) -> the image of the
//   bound design (vams/dig/image.h) + machine code for every body (digital_codegen.cpp)
//   -> linked with libvamsdig.a (the kernel `vamsc --run` runs) and libvamssim.a.
#include <cmath>
#include <filesystem>
#include <format>

#include "../run/digital_sim.h"
#include "digital_gen.h"
#include "vams/backend/codegen.h"
#include "vams/diag/render.h"
#include "vams/dig/image.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital_run.h"
#include "vams/sema/sema.h"
#include "../mixed/mixed_impl.h"

namespace vams {
namespace {

namespace fs = std::filesystem;
using dig::Sim;

// A diagnostic of kind `id` at `node`, rendered as `vamsc --run` renders it, with `args`
// as its arguments (the run substitutes the marks \x01 and \x02).
// Where diagnostics of the digital program are rendered: its own tokens, or (the digital
// half of a split design) the source the split came from, as appendRebased does.
struct Render {
  DiagContext ctx;                     // what is rendered against
  const TokenStream* own = nullptr;    // the digital program's tokens, when they are not ctx's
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
dig::ProgramInfo programInfo(Sim& sim, Compilation& c, const Options& options, const Render& rd, const DiagSink& compiled) {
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
        uint32_t scope = nargs ? d.exprs[d.extra[in.b + 1]].op == elab::EOp::Scope ? d.exprs[d.extra[in.b + 1]].a : kNone32 : sim.currentScope();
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
    if (e.op == elab::EOp::Const && (e.flags & elab::EF_String) && e.node && sim.isStringLiteral(e.node)) m.stringLiterals.insert(e.node);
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
  if (options.diag.noWarnings) {   // -w holds for the program's run too: a site without a text is silent
    m.noSite.warning.clear();
    for (auto& [node, site] : m.diagSites) site.warning.clear();
  }
  return m;
}

// The bound design as a program's image: its storage laid out first (the code addresses it).
std::string imageOf(Sim& sim, const dig::ProgramInfo& info) {
  sim.allocateStorage();
  sim.buildPlan();
  sim.allocateStorage();   // (of what the plan has made)
  return dig::writeImage(sim, info);
}

}  // namespace

// The driver's entry for `--emit=exe` of Verilog sources (src/driver/compilation.cpp): the
// design parsed and elaborated exactly as `vamsc --run` does it (src/run/digital_run.cpp).
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Compilation c(digitalParseOptions(options));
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
  if (!ro.vpi.empty()) {
    err += "vamsc: a VPI application (--vpi) runs inside `vamsc --run`; a compiled program cannot load one\n";
    return 2;
  }
  ro.elaborateOnly = true;   // nothing runs here
  std::string transcript;
  elab::Options eo;   // the simulator keeps a reference
  eo.top = ro.top;
  if (!dig::loadLibraryMap(ro, eo, c.diags)) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  Sim sim(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
  if (!sim.elaborate() || c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  dig::ProgramInfo info = programInfo(sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, c.diags);
  std::string bytes = imageOf(sim, info);

  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  IrDump dump = options.dump == "llvm" ? IrDump::Emitted : options.dump == "llvm-opt" ? IrDump::Optimized : IrDump::None;
  ObjectCode obj = be::compileDigitalProgram(sim, bytes, codegen, *target, dump, nullptr);
  std::vector<std::string> objects;
  out += obj.ir;
  if (std::string error = compileDeferred(obj, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return 70;
  }
  std::string output = options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output;
  if (auto linked = be::linkDigitalProgram(objects, output, codegen, *target); !linked) {
    err += "vamsc: " + linked.error() + "\n";
    return 1;
  }
  // The compiler's own warnings are the program's to print (after its transcript, as
  // `vamsc --run` prints them); nothing more is printed here.
  return 0;
}

// ---- the device contract library (`--emit=shared|lib design.v`, vams_digital, ABI 6) ----------------
// One model per top-level module: the design elaborated under it, its ports the host's.
int buildDigitalLibrary(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Compilation c(digitalParseOptions(options));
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
  ro.vpi.clear();
  ro.elaborateOnly = true;
  std::string transcript;
  elab::Options eo;   // the simulator keeps a reference
  eo.top = ro.top;
  if (!dig::loadLibraryMap(ro, eo, c.diags)) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  Sim first(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
  if (!first.elaborate() || c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  renderCompilationDiagnostics(c, render, true, err);   // the compiler's warnings, as for any library
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = options.emit;
  std::vector<std::string> objects, names;
  std::vector<std::string> tops;
  for (uint32_t t : first.design.topScopes) tops.emplace_back(first.symText(first.design.scopes[t].moduleName));
  for (const std::string& topName : tops) {
    elab::Options eoOne = eo;   // declared before `own`, which keeps a reference
    eoOne.top = topName;
    std::unique_ptr<Sim> own;
    Sim* sim = &first;
    DiagSink quiet(&c.options.diag);
    DigitalRunOptions one = ro;
    one.top = topName;
    if (tops.size() > 1) {   // the design under this module alone
      own = std::make_unique<Sim>(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, one, quiet, transcript, eoOne);
      if (!own->elaborate() || quiet.hasErrors()) continue;
      sim = own.get();
    }
    if (sim->design.topScopes.empty()) continue;
    uint32_t top = sim->design.topScopes[0];
    dig::ProgramInfo info = programInfo(*sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, quiet);
    info.mixed = true;   // the library reports the run's diagnostics only
    std::string bytes = imageOf(*sim, info);
    be::DigitalModelSpec spec;
    spec.name = topName;
    spec.tick = std::pow(10.0, sim->design.precision);
    spec.strings = &c.strings;
    auto ports = sim->design.modulePorts.find(top);
    if (ports != sim->design.modulePorts.end())
      for (const elab::PortInfo& p : ports->second) {
        if (p.obj == kNone32) continue;
        const elab::Decl& d = sim->design.objects[p.obj];
        spec.portNames.emplace_back(sim->symText(p.name));
        spec.portWidth.push_back(d.width);
        spec.portDir.push_back(d.dir == elab::PortDir::Input ? 1 : d.dir == elab::PortDir::Output ? 2 : 3);
        spec.portDecl.push_back(p.obj);
      }
    ObjectCode obj = be::compileDigitalProgram(*sim, bytes, codegen, *target, IrDump::None, nullptr, &spec);
    if (std::string error = compileDeferred(obj, codegen, objects); !error.empty()) {
      err += "vamsc: " + error + "\n";
      return 70;
    }
      names.push_back(topName);
  }
  if (names.empty()) {
    err += "vamsc: no top-level module to build a model from\n";
    return 1;
  }
  ObjectCode registry = compileRegistry(names, std::string(), codegen, *target);
  if (std::string error = compileDeferred(registry, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return 1;
  }
  std::string output = options.output.empty() ? defaultOutputName(options.emit, options.inputs[0]) : options.output;
  if (auto linked = linkOutput(options.emit, objects, output, codegen, *target); !linked) {
    err += "vamsc: " + linked.error() + "\n";
    return 1;
  }
  (void)out;
  return 0;
}

// ---- the digital half of a split Verilog-AMS design (src/mixed) ----------------------------------
namespace {
// The digital program elaborated as src/mixed/run.cpp's DigitalAdapter elaborates it.
struct Half {
  DigitalRunOptions ro;
  elab::Options eo;   // the simulator keeps references to both
  std::string transcript;
  std::unique_ptr<Sim> sim;
};
std::unique_ptr<Half> elaborateHalf(Compilation& c, DiagSink& sink) {
  const mixed::MixedDesign& md = *c.mixed;
  auto h = std::make_unique<Half>();
  h->ro.top = md.top;
  h->ro.plusargs = c.options.plusargs;
  h->ro.elaborateOnly = true;
  h->ro.verify = c.options.passes.verifyEach;
  std::error_code ec;
  fs::path p = fs::absolute(c.options.inputs[0], ec);
  if (!ec) h->ro.sourceDir = p.parent_path().string();
  h->eo.top = h->ro.top;
  h->eo.analogMath = true;   // a mixed design is Verilog-AMS (src/mixed/run.cpp DigitalAdapter)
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

bool mixedDigitalOnly(const Compilation& c) { return c.mixed && !c.mixed->analogModules; }
bool mixedWithDigital(const Compilation& c) { return c.mixed && c.mixed->analogModules; }

// The digital half of a split design with analog modules: its program (the object that
// defines `vd_mixed_program`), with the links to the top model's memory cells planned
// as `vamsc --run` plans them (mixed::mixedLinkPlan, mixedLinks, keepDigitalOutputs).
bool addMixedDigital(Compilation& c, const Options& options, const std::string& top, TestbenchEmbed::Mixed& mixed, std::vector<std::string>& objects, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, elaboration);
  if (!half) {
    err += "vamsc: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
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
  mixed::keepDigitalOutputs(md, sigs, [&](uint32_t sig) { return sig < info.linkObjs.size() && info.linkObjs[sig] != kNone32; }, info.links);
  mixed.present = true;
  mixed.memoryCells = c.amir.modules[topModule].memoryCells();
  mixed.model = top;
  std::string bytes = imageOf(sim, info);
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return false;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = options.emit == EmitKind::SharedLib || options.emit == EmitKind::StaticLib ? options.emit : EmitKind::Executable;
  ObjectCode obj = be::compileDigitalProgram(sim, bytes, codegen, *target, IrDump::None, "vd_mixed_program");
  if (std::string error = compileDeferred(obj, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return false;
  }
  return true;
}

// A split design without analog modules: the digital half alone, as a program. `prefix`:
// what `vamsc --run` prints about the compilation before the run's own diagnostics.
int buildMixedDigitalOnly(Compilation& c, const Options& options, const std::string& prefix, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, elaboration);
  if (!half) {
    err += "vamsc: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return 1;
  }
  Sim& sim = *half->sim;
  dig::ProgramInfo info = halfInfo(sim, c, options, elaboration);
  info.prefix = prefix;
  std::string bytes = imageOf(sim, info);
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  ObjectCode obj = be::compileDigitalProgram(sim, bytes, codegen, *target, IrDump::None, nullptr);
  std::vector<std::string> objects;
  if (std::string error = compileDeferred(obj, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return 70;
  }
  std::string output = options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output;
  if (auto linked = be::linkDigitalProgram(objects, output, codegen, *target); !linked) {
    err += "vamsc: " + linked.error() + "\n";
    return 1;
  }
  return 0;
}

// `--emit=shared` of a split design without analog modules: the digital half as one
// digital model (vams_digital), named as the design's (first) top module. An instance starts with
// the half's elaboration diagnostics, as a run of `vamsc --run` reports them with its own.
int buildMixedDigitalLibrary(Compilation& c, const Options& options, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::unique_ptr<Half> half = elaborateHalf(c, elaboration);
  if (!half) {
    err += "vamsc: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return 1;
  }
  Sim& sim = *half->sim;
  if (sim.design.topScopes.empty()) {
    err += "vamsc: no top-level module to build a model from\n";
    return 1;
  }
  dig::ProgramInfo info = halfInfo(sim, c, options, elaboration);
  info.elaborationDiags = true;
  std::string bytes = imageOf(sim, info);
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = options.emit;
  uint32_t top = sim.design.topScopes[0];
  be::DigitalModelSpec spec;
  spec.name = sim.symText(sim.design.scopes[top].moduleName);
  spec.tick = std::pow(10.0, sim.design.precision);
  spec.strings = &c.strings;
  auto ports = sim.design.modulePorts.find(top);
  if (ports != sim.design.modulePorts.end())
    for (const elab::PortInfo& p : ports->second) {
      if (p.obj == kNone32) continue;
      const elab::Decl& d = sim.design.objects[p.obj];
      spec.portNames.emplace_back(sim.symText(p.name));
      spec.portWidth.push_back(d.width);
      spec.portDir.push_back(d.dir == elab::PortDir::Input ? 1 : d.dir == elab::PortDir::Output ? 2 : 3);
      spec.portDecl.push_back(p.obj);
    }
  ObjectCode obj = be::compileDigitalProgram(sim, bytes, codegen, *target, IrDump::None, nullptr, &spec);
  std::vector<std::string> objects;
  if (std::string error = compileDeferred(obj, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return 70;
  }
  std::vector<std::string> names{spec.name};
  ObjectCode registry = compileRegistry(names, std::string(), codegen, *target);
  if (std::string error = compileDeferred(registry, codegen, objects); !error.empty()) {
    err += "vamsc: " + error + "\n";
    return 1;
  }
  std::string output = options.output.empty() ? defaultOutputName(options.emit, options.inputs[0]) : options.output;
  if (auto linked = linkOutput(options.emit, objects, output, codegen, *target); !linked) {
    err += "vamsc: " + linked.error() + "\n";
    return 1;
  }
  return 0;
}

}  // namespace vams
