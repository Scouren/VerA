// `vamsc --emit=exe design.v`: a Verilog design compiled to a native program that prints
// what `vamsc --run design.v` prints (docs/notes/backend-digital.md).
//
//   source -> parse -> dig::Sim::elaborate (src/run: every compile-time check, the
//   statements bound as instructions) -> the image (runtime/vams_dig.h) + machine code
//   for every body (digital_codegen.cpp) -> linked with libvamsdig.a and libvamssim.a.
#include <cmath>
#include <filesystem>
#include <format>

#include "../run/digital_sim.h"
#include "digital_gen.h"
#include "vams/backend/codegen.h"
#include "vams/diag/render.h"
#include "vams/driver/compilation.h"
#include "vams/sema/sema.h"
#include "../mixed/mixed_impl.h"

namespace vams {
namespace {

namespace fs = std::filesystem;
using dig::Sim;

template <class To, class From>
std::vector<To> convertAll(const std::vector<From>& from, auto&& f) {
  std::vector<To> out;
  out.reserve(from.size());
  for (const From& x : from) out.push_back(f(x));
  return out;
}

vd::LVal conv(const dig::LVal& l) { return vd::LVal{static_cast<vd::LOp>(l.op), l.obj, l.width, l.index, l.a, l.b, l.isReal, l.node}; }
vd::Instr conv(const dig::Instr& i) { return vd::Instr{static_cast<vd::SOp>(i.op), i.flags, i.a, i.b, i.c, i.node, i.scope}; }
vd::Driver conv(const dig::Driver& d) {
  vd::Driver r;
  r.obj = d.obj, r.elem = d.elem, r.lo = d.lo, r.width = d.width, r.value = d.value, r.str0 = d.str0, r.str1 = d.str1, r.strength = d.strength;
  return r;
}
vd::ContAssign conv(const dig::ContAssign& a) {
  vd::ContAssign r;
  r.lval = a.lval, r.expr = a.expr, r.scope = a.scope, r.node = a.node, r.drivers = a.drivers;
  for (int k = 0; k < 3; ++k) r.delay[k] = a.delay[k];
  r.delays = a.delays, r.str0 = a.str0, r.str1 = a.str1, r.isReal = a.isReal, r.isPort = a.isPort, r.srcObj = a.srcObj, r.pathOut = a.pathOut;
  return r;
}
vd::Gate conv(const dig::Gate& g) {
  vd::Gate r;
  r.kind = static_cast<vd::GateKind>(g.kind), r.scope = g.scope, r.node = g.node, r.outputs = g.outputs, r.outDrivers = g.outDrivers, r.inputs = g.inputs;
  for (int k = 0; k < 3; ++k) r.delay[k] = g.delay[k];
  r.delays = g.delays, r.str0 = g.str0, r.str1 = g.str1, r.udp = g.udp, r.state = g.state, r.udpState = g.udpState;
  r.outStrength = g.outStrength, r.lastStrength = g.lastStrength, r.lastInputs = g.lastInputs, r.hasLast = g.hasLast;
  return r;
}
vd::Terminal conv(const dig::Terminal& t) { return vd::Terminal{t.obj, t.elem, t.lo}; }
vd::SwitchRt conv(const dig::SwitchRt& s) {
  vd::SwitchRt r;
  r.a = conv(s.a), r.b = conv(s.b), r.ctl = s.ctl, r.enable = s.enable, r.activeHigh = s.activeHigh, r.resistive = s.resistive;
  r.state = s.state, r.pendingState = s.pendingState, r.hasPending = s.hasPending;
  for (int k = 0; k < 3; ++k) r.delay[k] = s.delay[k];
  r.delays = s.delays, r.scope = s.scope, r.node = s.node;
  return r;
}
vd::PathRt conv(const dig::PathRt& p) {
  vd::PathRt r;
  r.dst = p.dst, r.srcs = p.srcs, r.srcExprs = p.srcExprs;
  for (int k = 0; k < 12; ++k) r.delay[k] = p.delay[k];
  r.cond = p.cond, r.ifnone = p.ifnone, r.edge = p.edge, r.edgeSensitive = p.edgeSensitive, r.scope = p.scope;
  return r;
}
vd::TimingCond conv(const dig::TimingCond& c) { return vd::TimingCond{c.full, c.sig, c.nondeterministic}; }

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

vd::DiagSite siteAt(Sim& sim, const Render& rd, uint32_t node, bool noProgress) {
  vd::DiagSite s;
  if (node) {
    ResolvedSpan r = resolveSpan(rd.span(sim, node), rd.ctx);
    if (r.valid) s.file = rd.ctx.sm.fileOf(r.range.begin).v + 1, s.offset = rd.ctx.sm.offsetOf(r.range.begin);
  }
  s.error = renderAt(sim, rd, DiagId::RunError, node, {"\x01"});
  s.warning = renderAt(sim, rd, DiagId::RunWarning, node, {"\x01"});
  if (noProgress) s.noProgress = renderAt(sim, rd, DiagId::RunNoProgress, node, {"\x01", "\x02"});
  return s;
}

// What the reference simulator bound, as the run time's image.
// `compiled`: the diagnostics of the elaboration (rendered into the image).
vd::Image makeImage(Sim& sim, Compilation& c, const Options& options, const Render& rd, const DiagSink& compiled) {
  vd::Image m;
  elab::Design& d = sim.design;
  m.precision = d.precision;
  m.objects = d.objects;
  for (elab::Decl& o : m.objects) o.name = Symbol();
  for (const elab::Decl& o : d.objects) m.objNames.emplace_back(sim.symText(o.name));
  uint32_t n = static_cast<uint32_t>(d.objects.size());
  m.slot.assign(n, vd::kNone);
  m.alias.assign(n, vd::kNone);
  for (uint32_t i = 0; i < n; ++i) {
    const elab::Decl& o = d.objects[i];
    if (i < sim.objRt.size()) m.alias[i] = sim.objRt[i].alias;
    if (o.isAuto) {
      m.slot[i] = i < sim.objRt.size() ? sim.objRt[i].slot : 0;
      continue;
    }
    // Declarations in elaboration order: one instance's next to each other.
    if (o.kind == elab::ObjKind::Real) m.slot[i] = m.numReals, m.numReals += o.count;
    else m.slot[i] = m.numVals, m.numVals += o.count;
  }
  for (const elab::Scope& s : d.scopes) {
    vd::ScopeImg x;
    x.kind = s.kind, x.parent = s.parent, x.module = s.module, x.timeUnit = s.timeUnit, x.timePrec = s.timePrec;
    x.path = s.path, x.name = sim.symText(s.name), x.moduleName = sim.symText(s.moduleName), x.library = sim.symText(s.library), x.children = s.children;
    m.scopes.push_back(std::move(x));
  }
  m.topScopes = d.topScopes;
  for (uint32_t r = 0; r < d.routines.size(); ++r) {
    const elab::Routine& rt = d.routines[r];
    vd::RoutineImg x;
    x.kind = rt.kind, x.automatic = rt.automatic, x.scope = rt.scope, x.result = rt.result;
    if (r < sim.routineRt.size() && sim.routineRt[r].compiled) x.code = sim.routineRt[r].code, x.frameVals = sim.routineRt[r].frameVals, x.frameReals = sim.routineRt[r].frameReals;
    x.ports = rt.ports, x.autoObjects = rt.autoObjects, x.portDirs = rt.portDirs, x.name = sim.symText(rt.name);
    m.routines.push_back(std::move(x));
  }
  for (const elab::Udp& u : d.udps) m.udps.push_back(vd::UdpImg{u.inputs, u.sequential, u.rows});
  m.exprs = d.exprs;
  m.extra = d.extra;
  m.consts = d.consts;
  m.realConsts = d.realConsts;
  m.stringLiteral.assign(d.exprs.size(), 0);
  for (uint32_t i = 0; i < d.exprs.size(); ++i) {
    const elab::Expr& e = d.exprs[i];
    m.stringLiteral[i] = e.op == elab::EOp::Const && (e.flags & elab::EF_String) && e.node && sim.kind(e.node) == NodeKind::StringLit;
  }
  m.lvals = convertAll<vd::LVal>(sim.lvals, [](const dig::LVal& l) { return conv(l); });
  for (const dig::Code& code : sim.codes) m.codes.push_back(vd::Code{convertAll<vd::Instr>(code.ins, [](const dig::Instr& i) { return conv(i); })});
  for (const dig::EventControl& ec : sim.eventControls) {
    vd::EventControl x;
    for (const dig::EventItem& it : ec.items) x.items.push_back(vd::EventItem{it.expr, it.edge});
    x.deps = ec.deps;
    m.eventControls.push_back(std::move(x));
  }
  m.assigns = convertAll<vd::ContAssign>(sim.assigns, [](const dig::ContAssign& a) { return conv(a); });
  m.drivers = convertAll<vd::Driver>(sim.drivers, [](const dig::Driver& x) { return conv(x); });
  m.gates = convertAll<vd::Gate>(sim.gates, [](const dig::Gate& g) { return conv(g); });
  m.messages = sim.messages;
  for (auto& [code, scope] : sim.processes) m.processCode.push_back(code), m.processScope.push_back(scope);
  m.switches = convertAll<vd::SwitchRt>(sim.switches, [](const dig::SwitchRt& s) { return conv(s); });
  m.objSwitches = sim.objSwitches;
  m.paths = convertAll<vd::PathRt>(sim.paths, [](const dig::PathRt& p) { return conv(p); });
  for (auto& [port, ids] : sim.portPaths) m.portPaths[port] = ids;
  for (const dig::TimingCheckRt& t : sim.timingChecks) {
    vd::TimingCheckRt x;
    x.check = sim::TimingCheck(t.check.spec());
    x.scope = t.scope, x.node = t.node, x.refExpr = t.refExpr, x.dataExpr = t.dataExpr;
    x.refCond = conv(t.refCond), x.dataCond = conv(t.dataCond), x.stampCond = conv(t.stampCond), x.checkCond = conv(t.checkCond), x.notifier = t.notifier;
    x.name = std::string(sim.tokText(sim.ast.mainToken(NodeId(t.node))));
    m.timingChecks.push_back(std::move(x));
  }
  for (auto& [obj, nd] : sim.netDelays) {
    vd::NetDelayRt x;
    for (int k = 0; k < 3; ++k) x.delay[k] = nd.delay[k];
    x.n = nd.n, x.scope = nd.scope;
    m.netDelays[obj] = x;
  }
  for (const auto& list : sim.watchers) {
    std::vector<vd::Watch> w;
    for (const dig::Watch& x : list) w.push_back(vd::Watch{static_cast<vd::Watch::Kind>(x.kind), x.id, x.serial});
    m.watchers.push_back(std::move(w));
  }
  m.objDrivers = sim.objDrivers;
  m.settleFirst = sim.settleFirst;

  // What the run time reads of the syntax: resolved here.
  const DiagContext& ctx = rd.ctx;
  auto site = [&](uint32_t node, bool noProgress) {
    if (!node) return;
    auto it = m.diagSites.find(node);
    if (it != m.diagSites.end() && (!noProgress || !it->second.noProgress.empty())) return;
    m.diagSites[node] = siteAt(sim, rd, node, noProgress);
  };
  for (const vd::Code& code : m.codes)
    for (const vd::Instr& in : code.ins) {
      site(in.node, true);
      if (in.op != vd::SOp::SysTask) continue;
      uint32_t nargs = d.extra[in.b];
      auto arg = [&](uint32_t i) { return d.extra[in.b + 1 + i]; };
      auto sys = static_cast<elab::Sys>(in.a);
      if (sys == elab::Sys::Printtimescale && nargs > 0 && d.exprs[arg(0)].op != elab::EOp::Scope && d.exprs[arg(0)].op != elab::EOp::Empty) {
        uint32_t found = kNone32, node = d.exprs[arg(0)].node;
        if (node && sim.lookupHier(in.scope, node, &found, true).kind != elab::Entity::None && found != kNone32)
          m.printTimescale[node] = {found, d.scopes[found].path + "." + std::string(identName(sim.tokText(sim.ast.mainToken(NodeId(node)))))};
      }
      if (sys == elab::Sys::Dumpfile && nargs > 0 && d.exprs[arg(0)].node) {
        uint32_t node = d.exprs[arg(0)].node;
        std::string text;
        for (uint32_t t = sim.ast.firstToken(NodeId(node)); t <= sim.ast.lastToken(NodeId(node)); ++t) text += sim.tokText(t);
        m.nodeText[node] = text;
      }
    }
  for (const elab::Expr& e : d.exprs)
    if (e.op == elab::EOp::Call || e.op == elab::EOp::SysCall) site(e.node, false);
  for (const vd::TimingCheckRt& t : m.timingChecks) site(t.node, false);
  m.noSite = siteAt(sim, rd, 0, true);

  std::vector<Diagnostic> ds = compiled.all();
  for (const Diagnostic& original : ds) {
    Diagnostic dg = rd.rebased(original);
    vd::CompiledDiag x;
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
  m.eventBudget = 50'000'000;
  m.errorLimit = options.diag.errorLimit;
  m.inputName = options.inputs.empty() ? std::string("<input>") : options.inputs[0];
  std::error_code ec;
  fs::path p = fs::absolute(options.inputs[0], ec);
  if (!ec) m.sourceDir = p.parent_path().string();
  return m;
}

}  // namespace

// The driver's entry for `--emit=exe` of Verilog sources (src/driver/compilation.cpp).
int buildDigitalExecutable(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Options one = options;
  one.stopAfter = Stage::Parse;
  one.stopAfterSet = true;
  one.dump.clear();
  one.emit = EmitKind::None;
  if (options.inputs.size() > 1) {   // one compilation unit, as `vamsc --run` reads several files (runDigital)
    std::string text;
    for (const std::string& path : options.inputs) {
      std::error_code ec;
      fs::path abs = fs::absolute(path, ec);
      text += "`include \"" + (ec ? path : abs.string()) + "\"\n";
    }
    one.inputs = {"<command line>"};
    one.hasSourceText = true;
    one.sourceText = std::move(text);
    one.languageSet = true;
    one.language = Language::Verilog;
  }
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
  DigitalRunOptions ro;
  ro.top = options.top;
  ro.elaborateOnly = true;
  std::string transcript;
  elab::Options eo(ro.top);   // the simulator keeps a reference
  Sim sim(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
  if (!sim.elaborate() || c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  vd::Image image = makeImage(sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, c.diags);

  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  IrDump dump = options.dump == "llvm" ? IrDump::Emitted : options.dump == "llvm-opt" ? IrDump::Optimized : IrDump::None;
  ObjectCode obj = be::compileDigitalProgram(image, codegen, *target, dump, nullptr);
  out += obj.ir;
  if (!obj.error.empty()) {
    err += "vamsc: " + obj.error + "\n";
    return 70;
  }
  std::string output = options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output;
  std::vector<std::string> objects{std::move(obj.object)};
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
  Options one = options;
  one.stopAfter = Stage::Parse;
  one.stopAfterSet = true;
  one.dump.clear();
  one.emit = EmitKind::None;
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
  DigitalRunOptions ro;
  ro.top = options.top;
  ro.elaborateOnly = true;
  std::string transcript;
  elab::Options eo(ro.top);   // the simulator keeps a reference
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
    elab::Options eoOne(topName);   // declared before `own`, which keeps a reference
    std::unique_ptr<Sim> own;
    Sim* sim = &first;
    DiagSink quiet(&c.options.diag);
    if (tops.size() > 1) {   // the design under this module alone
      DigitalRunOptions one = ro;
      one.top = topName;
      own = std::make_unique<Sim>(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, one, quiet, transcript, eoOne);
      if (!own->elaborate() || quiet.hasErrors()) continue;
      sim = own.get();
    }
    if (sim->design.topScopes.empty()) continue;
    uint32_t top = sim->design.topScopes[0];
    vd::Image image = makeImage(*sim, c, options, Render{DiagContext{c.sm, &c.tokens}}, quiet);
    image.mixed = true;   // the library reports the run's diagnostics only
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
    ObjectCode obj = be::compileDigitalProgram(image, codegen, *target, IrDump::None, nullptr, &spec);
    if (!obj.error.empty()) {
      err += "vamsc: " + obj.error + "\n";
      return 70;
    }
    objects.push_back(std::move(obj.object));
    names.push_back(topName);
  }
  if (names.empty()) {
    err += "vamsc: no top-level module to build a model from\n";
    return 1;
  }
  ObjectCode registry = compileRegistry(names, std::string(), codegen, *target);
  if (!registry.error.empty()) {
    err += "vamsc: " + registry.error + "\n";
    return 1;
  }
  objects.push_back(std::move(registry.object));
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
std::unique_ptr<Sim> elaborateHalf(Compilation& c, DiagSink& sink, std::string& transcript) {
  const mixed::MixedDesign& md = *c.mixed;
  DigitalRunOptions ro;
  ro.top = md.top;
  ro.elaborateOnly = true;
  std::error_code ec;
  fs::path p = fs::absolute(c.options.inputs[0], ec);
  if (!ec) ro.sourceDir = p.parent_path().string();
  static thread_local elab::Options eoMixed;   // outlives `sim`, which may be returned
  eoMixed = elab::Options(ro.top);
  auto sim = std::make_unique<Sim>(md.ast, md.tokens, c.sm, c.strings, md.values, ro, sink, transcript, eoMixed);
  if (!sim->elaborate() || sink.hasErrors()) return nullptr;
  return sim;
}

vd::Image halfImage(Sim& sim, Compilation& c, const Options& options, const DiagSink& elaboration) {
  Render rd{DiagContext{c.sm, &c.tokens}, &c.mixed->tokens};
  vd::Image image = makeImage(sim, c, options, rd, elaboration);
  image.mixed = true;
  return image;
}

bool startsWith(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
}  // namespace

bool mixedDigitalOnly(const Compilation& c) { return c.mixed && !c.mixed->analogModules; }
bool mixedWithDigital(const Compilation& c) { return c.mixed && c.mixed->analogModules; }

// The digital half of a split design with analog modules: its program (the object that
// defines `vd_mixed_program`) and its links to the top model's memory cells, found by
// name as src/mixed/run.cpp (runMixedDesign) finds them.
bool addMixedDigital(Compilation& c, const Options& options, const std::string& top, TestbenchEmbed& tb, std::vector<std::string>& objects, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::string transcript;
  std::unique_ptr<Sim> sim = elaborateHalf(c, elaboration, transcript);
  if (!sim) {
    err += "vamsc: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return false;
  }
  size_t topModule = SIZE_MAX;
  for (size_t i = 0; i < c.hir.modules.size(); ++i)
    if (c.strings.str(c.hir.modules[i].name) == top) topModule = i;
  if (topModule == SIZE_MAX) return false;
  const AmirModule& am = c.amir.modules[topModule];
  const mixed::MixedDesign& md = *c.mixed;
  std::unordered_map<std::string, uint32_t> scopeByPath;
  for (uint32_t s = 0; s < sim->design.scopes.size(); ++s) scopeByPath[sim->design.scopes[s].path] = s;
  auto lookup = [&](const std::string& path, const std::string& name) -> uint32_t {
    auto it = scopeByPath.find(path);
    if (it == scopeByPath.end()) return kNone32;
    Symbol sym = c.strings.find(name);
    if (!sym.valid()) return kNone32;
    const elab::Scope& s = sim->design.scopes[it->second];
    auto e = s.names.find(sym.v);
    if (e == s.names.end() || e->second.kind != elab::Entity::Object) return kNone32;
    return e->second.id;
  };
  TestbenchEmbed::Mixed& mx = tb.mixed;
  mx.present = true;
  mx.memoryCells = am.memoryCells();
  for (const AmirModule::MemoryVar& mv : am.memory) {
    std::string full(c.strings.str(mv.name));
    size_t dot = full.rfind('.');
    std::string rel = dot == std::string::npos ? std::string() : full.substr(0, dot);
    std::string base = dot == std::string::npos ? full : full.substr(dot + 1);
    std::string path = rel.empty() ? top : top + "." + rel;
    uint32_t kind, obj;
    if (base.size() > 4 && base.ends_with("$mxd")) kind = 0, obj = lookup(path, base.substr(0, base.size() - 4));
    else if (startsWith(base, "mx$f")) kind = 1, obj = lookup(path, "mx$n" + base.substr(4));
    else if (startsWith(base, "mx$c")) kind = 4, obj = lookup(path, "mx$a" + base.substr(4));
    else if (startsWith(base, "mx$p")) kind = 3, obj = lookup(path, "mx$v" + base.substr(4));
    else {
      // An analog variable a digital process reads: kept when the digital program declares
      // it and an analog block assigns it (MixedDesign::outputs).
      kind = 2, obj = lookup(path, base);
      bool listed = false;
      for (const auto& [module, names] : md.outputs)
        for (const std::string& n : names) listed = listed || n == base;
      if (!listed || obj == kNone32) continue;
    }
    mx.kind.push_back(kind);
    mx.cell.push_back(mv.first);
    mx.obj.push_back(obj);
  }
  vd::Image image = halfImage(*sim, c, options, elaboration);
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return false;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  ObjectCode obj = be::compileDigitalProgram(image, codegen, *target, IrDump::None, "vd_mixed_program");
  if (!obj.error.empty()) {
    err += "vamsc: " + obj.error + "\n";
    return false;
  }
  objects.push_back(std::move(obj.object));
  return true;
}

// A split design without analog modules: the digital half alone, as a program. `prefix`:
// what `vamsc --run` prints about the compilation before the run's own diagnostics.
int buildMixedDigitalOnly(Compilation& c, const Options& options, const std::string& prefix, std::string& err) {
  DiagSink elaboration(&c.options.diag);
  std::string transcript;
  std::unique_ptr<Sim> sim = elaborateHalf(c, elaboration, transcript);
  if (!sim) {
    err += "vamsc: the digital half of `" + options.inputs[0] + "` does not elaborate\n";
    return 1;
  }
  vd::Image image = halfImage(*sim, c, options, elaboration);
  image.prefix = prefix;
  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  ObjectCode obj = be::compileDigitalProgram(image, codegen, *target, IrDump::None, nullptr);
  if (!obj.error.empty()) {
    err += "vamsc: " + obj.error + "\n";
    return 70;
  }
  std::string output = options.output.empty() ? defaultOutputName(EmitKind::Executable, options.inputs[0]) : options.output;
  std::vector<std::string> objects{std::move(obj.object)};
  if (auto linked = be::linkDigitalProgram(objects, output, codegen, *target); !linked) {
    err += "vamsc: " + linked.error() + "\n";
    return 1;
  }
  return 0;
}

}  // namespace vams
