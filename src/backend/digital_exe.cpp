// `vamsc --emit=exe design.v`: a Verilog design compiled to a native program that prints
// what `vamsc --run design.v` prints (docs/notes/backend-digital.md).
//
//   source -> parse -> dig::Sim::elaborate (src/run: every compile-time check, the
//   statements bound as instructions) -> the image (runtime/vams_dig.h) + machine code
//   for every body (digital_codegen.cpp) -> linked with libvamsdig.a and libvamssim.a.
#include <filesystem>
#include <format>

#include "../run/digital_sim.h"
#include "digital_gen.h"
#include "vams/backend/codegen.h"
#include "vams/diag/render.h"
#include "vams/driver/compilation.h"
#include "vams/sema/sema.h"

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
std::string renderAt(Sim& sim, const DiagContext& ctx, DiagId id, uint32_t node, std::initializer_list<std::string> args) {
  DiagSink scratch;
  {
    auto b = node ? scratch.report(id, sim.span(node)) : scratch.report(id);
    for (const std::string& a : args) b.arg(a);
  }
  std::string text;
  RenderOptions render;
  renderDiagnostics(scratch.all(), ctx, render, text);
  return text;
}

vd::DiagSite siteAt(Sim& sim, const DiagContext& ctx, uint32_t node, bool noProgress) {
  vd::DiagSite s;
  if (node) {
    ResolvedSpan r = resolveSpan(sim.span(node), ctx);
    if (r.valid) s.file = ctx.sm.fileOf(r.range.begin).v + 1, s.offset = ctx.sm.offsetOf(r.range.begin);
  }
  s.error = renderAt(sim, ctx, DiagId::RunError, node, {"\x01"});
  s.warning = renderAt(sim, ctx, DiagId::RunWarning, node, {"\x01"});
  if (noProgress) s.noProgress = renderAt(sim, ctx, DiagId::RunNoProgress, node, {"\x01", "\x02"});
  return s;
}

// What the reference simulator bound, as the run time's image.
vd::Image makeImage(Sim& sim, Compilation& c, const Options& options) {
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
  DiagContext ctx{c.sm, &c.tokens};
  auto site = [&](uint32_t node, bool noProgress) {
    if (!node) return;
    auto it = m.diagSites.find(node);
    if (it != m.diagSites.end() && (!noProgress || !it->second.noProgress.empty())) return;
    m.diagSites[node] = siteAt(sim, ctx, node, noProgress);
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
  m.noSite = siteAt(sim, ctx, 0, true);

  std::vector<Diagnostic> ds = c.diags.all();
  for (const Diagnostic& dg : ds) {
    vd::CompiledDiag x;
    ResolvedSpan r = resolveSpan(dg.primary.span, ctx);
    if (r.valid) x.file = c.sm.fileOf(r.range.begin).v + 1, x.offset = c.sm.offsetOf(r.range.begin);
    x.seq = dg.seq;
    x.severity = dg.severity >= Severity::Error ? 2 : dg.severity == Severity::Warning ? 1 : 0;
    RenderOptions render;
    renderDiagnostic(dg, ctx, render, x.text);
    m.compiled.push_back(std::move(x));
  }
  m.compiledErrors = c.diags.errorCount();
  m.compiledWarnings = c.diags.warningCount();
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
  Sim sim(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript);
  if (!sim.elaborate() || c.diags.hasErrors()) {
    renderCompilationDiagnostics(c, render, true, err);
    return 1;
  }
  vd::Image image = makeImage(sim, c, options);

  auto target = resolveTarget(options.codegen);
  if (!target) {
    err += "vamsc: " + target.error() + "\n";
    return 2;
  }
  CodegenOptions codegen = options.codegen;
  codegen.emit = EmitKind::Executable;
  IrDump dump = options.dump == "llvm" ? IrDump::Emitted : options.dump == "llvm-opt" ? IrDump::Optimized : IrDump::None;
  ObjectCode obj = be::compileDigitalProgram(image, codegen, *target, dump);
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

}  // namespace vams
