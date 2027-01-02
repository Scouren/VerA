// The split of a mixed-signal design into its analog and digital programs (vams/mixed/mixed.h,
// docs/mixed.md): whether a design is one, and the order of the work.
#include <cstdio>
#include <cstdlib>

#include "splitter.h"
#include "vams/run/digital.h"

namespace vams::mixed {

void appendRebased(DiagSink& to, const std::vector<Diagnostic>& ds, const SourceManager& sm, const TokenStream& ts) {
  DiagSink pinned;
  pinned.append(ds);
  pinned.pinSpans(DiagContext{sm, &ts});
  to.append(pinned.all());
}

namespace {
// Digital content: what only the digital half gives meaning to.
// A `wire q;` (or tri, ...) that a continuous `default_discipline makes an analog net
// (Verilog-AMS 10.2) is no digital content.
bool continuousByDefault(const Compilation& c, uint32_t wireDecl) {
  const Ast& ast = c.ast;
  uint32_t kw = ast.mainToken(NodeId(wireDecl));
  if (!isKeyword(c.tokens.kind(kw))) return false;
  std::string def = defaultDisciplineAt(c.tokens, kw, kTokenInfo[static_cast<size_t>(c.tokens.kind(kw))].spelling);
  if (def.empty()) return false;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) != NodeKind::DisciplineDecl || identName(tokenText(c.tokens, c.sm, ast.mainToken(n))) != def)
      continue;
    for (uint32_t a : ast.list(n))
      if (ast.kind(NodeId(a)) == NodeKind::DisciplineItem && c.tokens.kind(ast.mainToken(NodeId(a))) == TK::KwDomain)
        return c.tokens.kind(ast.lhs(NodeId(a))) != TK::KwDiscrete;
    return true;  // no domain: continuous (3.6.2)
  }
  return false;
}

bool digitalContent(const Compilation& c) {
  const Ast& ast = c.ast;
  for (uint32_t i = 1; i < ast.size(); ++i) {
    NodeKind k = ast.kind(NodeId(i));
    if (k == NodeKind::WireDecl && continuousByDefault(c, i)) continue;
    // `wreal x;` and `input wreal x;`: a real-valued net is a digital one (LRM 3.7), and
    // `wreal` is an identifier to the parser.
    if ((k == NodeKind::NetDecl || k == NodeKind::Modifier) &&
        tokenText(c.tokens, c.sm, ast.mainToken(NodeId(i))) == "wreal")
      return true;
    if (isDigitalBehaviour(k) || k == NodeKind::ConnectRules || k == NodeKind::Primitive || k == NodeKind::WireDecl ||
        k == NodeKind::EventDecl)
      return true;
    // `input signed [3:0] a;`, `output reg q;`, `output integer n;`; an automatic function, a task
    if (k == NodeKind::PortDecl)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Modifier && isKeyword(c.tokens.kind(ast.mainToken(NodeId(ch)))))
          return true;
    if (k == NodeKind::TaskDecl) return true;
    if (k == NodeKind::FunctionDecl)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Modifier && c.tokens.kind(ast.mainToken(NodeId(ch))) == TK::KwAutomatic)
          return true;
    if (k == NodeKind::Module && ast.mainToken(NodeId(i)) > 0 &&
        c.tokens.kind(ast.mainToken(NodeId(i)) - 1) == TK::KwConnectmodule)
      return true;
  }
  return false;
}
}  // namespace

// Digital content, or a hierarchy (whose nets may need discipline resolution, which can
// insert connect modules: then the design has digital content after all).
bool isMixed(const Compilation& c) {
  if (c.language != Language::VerilogAMS) return false;
  if (digitalContent(c)) return true;
  return c.ast.mayHave(NodeKind::Instance);
}

void check(Compilation& c) {
  if (c.language != Language::VerilogAMS || c.mixedWhole) return;
  Splitter s(c);
  s.analyseAll();
}

bool wantsSplit(Compilation& c) {
  if (c.mixedWhole || !isMixed(c)) return false;
  const Options& o = c.options;
  constexpr std::string_view kWhole[] = {
      "hir",      "amir",   "kernel", "llvm",
      "llvm-opt", "consts", "items"};  // these show a module as it is written, if they can
  if (o.run || o.emit != EmitKind::None || !std::ranges::contains(kWhole, o.dump)) return true;
  Options po = o;
  po.dump.clear();
  po.stopAfter = Stage::Opt;
  po.stopAfterSet = true;
  Compilation probe(po);
  probe.mixedWhole = true;
  runFrontEnd(probe, nullptr);
  return probe.diags.hasErrors();
}

void split(Compilation& c) {
  insertConnectModules(c);
  if (c.diags.hasErrors()) return;
  if (!digitalContent(c)) {  // an analog hierarchy: the resolved disciplines were all it needed
    check(c);
    return;
  }
  Splitter s(c);
  s.analyseAll();  // the mixed-signal rules: what they report does not stop the digital checks
  // The analog program first: it numbers the links both programs share.
  std::string synth;
  Rewriter ra(c.tokens, c.sm, synth), rd(c.tokens, c.sm, synth);
  s.buildAnalog(ra);
  s.buildDigital(rd);
  std::shared_ptr<MixedDesign> md = s.md;
  md->top = c.options.top;
  md->tokens = rd.build("<mixed>");
  TokenStream analog = ra.build("<mixed>");
  if (std::getenv("VAMS_MIXED_DUMP")) {  // debugging aid: both programs as text
    for (const TokenStream* t : {&md->tokens, &analog}) {
      std::string text;
      for (uint32_t i = 0; i < t->size(); ++i) {
        text += tokenText(*t, c.sm, i);
        text += t->kind(i) == TK::Semi || t->kind(i) == TK::KwBegin || t->kind(i) == TK::KwEnd ? "\n" : " ";
      }
      std::fputs(((t == &analog ? "=== analog program\n" : "=== digital program\n") + text + "\n").c_str(), stderr);
    }
  }
  {
    DiagSink sink(&c.options.diag);
    reparse(md->tokens, c.sm, c.language, sink, md->ast);
    if (sink.hasErrors()) {
      appendRebased(c.diags, sink.all(), c.sm, md->tokens);
      return;
    }
  }
  resolveTokens(md->tokens, c.sm, c.strings, c.pool, md->values);
  {
    DigitalRunOptions ro;
    ro.top = c.options.top;
    ro.analogMath = true;
    ro.elaborateOnly = true;
    std::string out;
    DiagSink sink(&c.options.diag);
    simulateDigital(md->ast, md->tokens, c.sm, c.strings, md->values, ro, sink, out);
    // What the mixed-signal rules refused is not reported again by the digital elaborator
    // (an analog operator it does not know, a contribution it cannot execute).
    DiagSink rebased(&c.options.diag);
    appendRebased(rebased, sink.all(), c.sm, md->tokens);
    DiagContext ctx{c.sm, &c.tokens};
    std::unordered_set<uint64_t> refused;
    auto lineOf = [&](const DiagSpan& sp) -> uint64_t {
      ResolvedSpan r = resolveSpan(sp, ctx);
      if (!r.valid) return 0;
      LineCol lc = c.sm.lineCol(r.range.begin);
      return (uint64_t(c.sm.fileOf(r.range.begin).v) << 32) | lc.line;
    };
    for (const Diagnostic& d : c.diags.all())
      if (d.id == DiagId::MixedRule || d.id == DiagId::MixedBothContexts) refused.insert(lineOf(d.primary.span));
    std::vector<Diagnostic> keep;
    for (const Diagnostic& d : rebased.all()) {
      uint64_t line = lineOf(d.primary.span);
      if (line && refused.count(line)) continue;
      keep.push_back(d);
    }
    c.diags.append(keep);
  }
  if (c.diags.hasErrors()) return;
  for (const ModuleInfo& m : s.modules)
    if (m.relevantA) md->analogModules = true;
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  c.tokens = std::move(analog);
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
  c.mixed = md;
}

bool digitalOnly(Compilation& c) {
  if (!c.mixed || c.mixed->analogModules || c.diags.hasErrors()) return false;
  // An executable runs the digital half alone (src/backend/digital_exe.cpp, backend-digital hook).
  if (c.options.emit != EmitKind::None && c.options.emit != EmitKind::Executable &&
      c.options.emit != EmitKind::SharedLib && c.options.emit != EmitKind::StaticLib && !c.options.codegen.coreDigital)
    c.diags.report(DiagId::Unimplemented)
        .arg(c.options.emit == EmitKind::Core
                 ? "a device of a design without analog modules (--digital makes its digital file)"
                 : "compiled code for a Verilog-AMS design without analog modules (it runs with --run)");
  return true;
}

bool digitalHalfDropped(const Compilation& c, std::string& why) {
  if (!c.mixed || !c.mixed->digitalBehaviour) return false;
  if (c.options.emit == EmitKind::Executable || c.options.emit == EmitKind::SharedLib ||
      c.options.emit == EmitKind::StaticLib || (c.options.emit == EmitKind::Core && !c.options.codegen.testbenchDevice))
    return false;  // compiled by src/backend/digital_exe.cpp (backend-digital, backend-lib hooks)
  why = "the digital half of a mixed-signal design (it runs with --run)";
  return true;
}

}  // namespace vams::mixed
