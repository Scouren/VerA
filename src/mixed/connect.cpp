// Discipline resolution and connect module insertion (Verilog-AMS LRM 7.4, 7.7, 7.8,
// Annex F), as a rewrite of the source before the split (src/mixed/split.cpp). The steps, in the order of
// Insertion::run():
//   1. the connect rules are read and checked (VA1404);
//   2. the hierarchy is elaborated (the language-neutral elaborator, with paramsets);
//   3. every net without a discipline gets one from what its lower connections have
//      (basic mode: a continuous discipline wins; several disciplines of a domain need a
//      `resolveto` rule, exact list first, then a list that contains them), or, in
//      detail mode, also from above;
//   4. every port whose lower and upper connections are of different domains gets a
//      connect module, chosen by the connect statements (disciplines, directions),
//      merged (one per net and module) or split (one per port), named as 7.8.5 says;
//   5. the source is rewritten: resolved disciplines become declarations, each connect
//      module an instance in the module that holds the port's instance, on a new net
//      `<instance>$n` that takes the port's place.
#include <algorithm>
#include <functional>
#include <map>
#include <optional>

#include "../hier/hier_elab.h"
#include "../hier/token_extent.h"
#include "connect_rules.h"
#include "mixed_impl.h"
#include "rewriter.h"
#include "vams/driver/compilation.h"

namespace vams::mixed {
namespace {

// LRM 7.8.5.1: the names of a primitive's terminals, left to right, with their directions.
std::vector<std::pair<std::string, int>> gateRoles(TK k, size_t n) {
  std::vector<std::pair<std::string, int>> r;
  switch (k) {
    case TK::KwAnd:
    case TK::KwNand:
    case TK::KwOr:
    case TK::KwNor:
    case TK::KwXor:
    case TK::KwXnor:
      r.push_back({"out", DOut});
      for (size_t i = 1; i < n; ++i) r.push_back({"in" + std::to_string(i), DIn});
      break;
    case TK::KwBuf:
    case TK::KwNot:
      for (size_t i = 0; i + 1 < n; ++i) r.push_back({"out" + std::to_string(i + 1), DOut});
      r.push_back({"in", DIn});
      break;
    case TK::KwBufif0:
    case TK::KwBufif1:
    case TK::KwNotif0:
    case TK::KwNotif1: r = {{"out", DOut}, {"in", DIn}, {"en", DIn}}; break;
    case TK::KwNmos:
    case TK::KwPmos:
    case TK::KwRnmos:
    case TK::KwRpmos: r = {{"source", DOut}, {"drain", DIn}, {"gate", DIn}}; break;
    case TK::KwCmos:
    case TK::KwRcmos: r = {{"source", DOut}, {"drain", DIn}, {"ngate", DIn}, {"pgate", DIn}}; break;
    case TK::KwTran:
    case TK::KwRtran:
    case TK::KwTranif0:
    case TK::KwTranif1:
    case TK::KwRtranif0:
    case TK::KwRtranif1: r = {{"source", DInout}, {"drain", DInout}, {"gate", DIn}}; break;
    case TK::KwPullup:
    case TK::KwPulldown: r = {{"out", DOut}}; break;
    default: break;
  }
  return r;
}

class Insertion {
 public:
  explicit Insertion(Compilation& comp) : c(comp), rules(comp) {}
  void run();

 private:
  using Toks = std::vector<Rewriter::Tok>;
  Compilation& c;
  ConnectRules rules;
  bool detail = false;  // `//! discipline-resolution detail` (7.4.4.2), else basic

  // ---- the elaborated hierarchy, of a stream the elaborator takes ----
  std::string synth;
  // module -> name -> discipline
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> varDisc;
  std::vector<uint32_t> origin;  // per token of t1: the token of the source
  TokenStream t1;
  Ast a1;
  TokenValues values;
  std::optional<DiagSink> quiet;
  elab::Options options;
  std::optional<hier::HierElab> el;
  const elab::Design* design = nullptr;
  void readMode();
  std::unordered_set<std::string> scopeNames;
  void readScopeNames(NodeId n);
  bool namesInserted(uint32_t defparam);
  TokenStream elaborableTokens();
  bool elaborate();
  std::string moduleOf(uint32_t scope) const;
  uint32_t defNodeOf(uint32_t scope) const;
  uint32_t baseOf(uint32_t actual) const;  // the net an actual names, or the first it names bits of; 0: none

  // ---- nets, their disciplines, and what is connected to them ----
  struct Seg {
    std::string disc;  // declared or resolved
    bool declared = false;
    bool resolved = false;
    bool behavioral = false;  // used in digital behaviour of its module (F.2.1 step 4.a)
  };
  std::unordered_map<uint32_t, Seg> segs;  // object id -> segment
  struct Edge {
    uint32_t lower, upper;  // object ids (lower kNone32: a terminal of a primitive)
    uint32_t inst;          // the instance's scope (a primitive: the scope it is in)
    uint32_t actual;        // the actual's node
    std::string port;
    int dir;
    std::string gateName, gateDisc;  // a primitive: its instance name, the default discipline
    // an element of an array of instances or gates (0: none), counted from the left bound
    uint32_t arrayPos = 0, arrayCount = 0;
    bool part = false;  // the actual names bits of `upper`: a bit, a part-select, a concatenation
    uint32_t stmt = 0;  // the instance statement (Instance or GateInst node)
  };
  std::unordered_map<uint32_t, std::vector<std::string>> gateLower;  // net -> disciplines of primitive terminals on it
  std::vector<Edge> edges;
  std::unordered_map<uint32_t, std::vector<size_t>> lowerOf;  // upper object -> edges
  // the net -> where it was given its discipline from another module (LRM 3.10)
  std::map<uint32_t, uint32_t> outOfContext;
  std::string lowDisc(const Edge& e) { return e.lower == kNone32 ? e.gateDisc : segs[e.lower].disc; }
  void readSegments();
  void readOutOfContext();
  void readConnections();
  void findBehaviouralNets();
  void readPrimitives();
  void resolveScope(const elab::RowsByScope& objects, uint32_t scope);
  void resolveDownward();

  // ---- the connect modules ----
  struct Insert {
    const Rule* rule;
    std::string name, lowDisc;
    uint32_t parentScope, upper;
    std::vector<size_t> edges;
  };
  std::vector<Insert> inserts;
  // A connection to bits of a net: a connect module (one per bit) beside the instance, in the
  // block the instance is in (`q[i]` of a generate loop names the genvar).
  struct PartInsert {
    const Rule* rule;
    std::string name, lowDisc;
    uint32_t width;
  };
  std::map<uint32_t, PartInsert> partInserts;  // edge's actual (a1 node) -> what connects it
  std::map<uint32_t, uint32_t> partStmt;       // ... -> its instance statement (a1 node)
  void chooseConnectModules();
  void refuseHalfPlaced();

  // ---- the rewrite of the source ----
  std::string newText;
  std::optional<Rewriter> rewriter;
  struct ModEdits {
    std::vector<Rewriter::Tok> decls;  // after the header
    std::vector<Rewriter::Tok> items;  // before endmodule
  };
  std::map<uint32_t, ModEdits> byModule;       // original Module node -> edits
  std::map<uint32_t, std::string> actualRepl;  // original token of an actual -> new net
  // ... of a scalar net on an array of instances: the net of each element, from the left bound
  // (empty: the element keeps the original net).
  std::map<uint32_t, std::vector<std::string>> elementRepl;
  bool unsupported = false, anyInBlock = false;
  std::unordered_map<std::string, uint32_t> origModule;
  std::set<std::pair<uint32_t, std::string>> declared;  // (module, name)
  std::set<std::pair<uint32_t, std::string>> inBlocks;  // (the token it goes before, name)
  static void append(Toks& to, const Toks& with) { to.insert(to.end(), with.begin(), with.end()); }
  void appendWidth(Toks& to, uint32_t w);
  Toks lowNet(const std::string& lowDiscName, uint32_t w, const std::string& net);
  Toks connectInstance(const Rule& r, const std::string& name, uint32_t w, const std::string& lowDiscName,
                       const std::string& net, const Toks& up);
  Toks declaration(const std::string& disc, const elab::Decl& o, const std::string& name);
  uint32_t origOf(uint32_t a1Module) const;
  uint32_t blockPlace(uint32_t obj);
  void declareResolved();
  void placeInserts();
  bool nothingToWrite() const;
  void writeModules();
  void writeActuals();
  void writePartInserts();
};

void Insertion::run() {
  rules.read();
  if (c.diags.hasErrors()) return;
  readMode();
  if (!rules.any || !elaborate()) return;
  readSegments();
  readOutOfContext();
  readConnections();
  findBehaviouralNets();
  readPrimitives();
  const elab::RowsByScope objects(design->objects, design->scopes.size());
  for (uint32_t top : design->topScopes) resolveScope(objects, top);
  if (c.diags.hasErrors()) return;
  if (detail) resolveDownward();
  chooseConnectModules();
  refuseHalfPlaced();
  if (c.diags.hasErrors()) return;

  rewriter.emplace(c.tokens, c.sm, newText);
  declareResolved();
  placeInserts();
  if (nothingToWrite()) return;
  writeModules();
  writeActuals();
  if (!partInserts.empty()) writePartInserts();
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  c.tokens = rewriter->build("<mixed>");
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
}

void Insertion::readMode() {
  std::string_view src = c.sm.text(c.root);
  for (size_t at = src.find("discipline-resolution"); at != std::string_view::npos;
       at = src.find("discipline-resolution", at + 1)) {
    size_t line = src.rfind('\n', at);
    std::string_view head =
        src.substr(line == std::string_view::npos ? 0 : line + 1, at - (line == std::string_view::npos ? 0 : line + 1));
    if (head.find("//!") == std::string_view::npos) continue;
    if (src.substr(at, 40).find("detail") != std::string_view::npos) detail = true;
  }
}

// The names a hierarchical path can go through: instances, generate blocks, modules.
void Insertion::readScopeNames(NodeId n) {
  const NodeKind k = c.ast.kind(n);
  if (k == NodeKind::InstanceBody || k == NodeKind::Label || k == NodeKind::Module)
    scopeNames.insert(rules.text(c.ast.mainToken(n)));
  if (k == NodeKind::AnalogBlock || k == NodeKind::InitialBlock || k == NodeKind::AlwaysBlock) return;
  c.ast.forEachChild(n, [&](NodeId ch) { readScopeNames(ch); });
}

// Whether a defparam names an instance that this inserts (7.8.5): a path through a scope the source has not.
bool Insertion::namesInserted(uint32_t defparam) {
  if (scopeNames.empty()) {
    scopeNames.insert("$root");
    c.ast.forEachChild(NodeId(0), [&](NodeId ch) { readScopeNames(ch); });
  }
  auto unknown = [&](NodeId path) {
    for (bool last = true;; last = false) {  // from the parameter's name back
      while (c.ast.kind(path) == NodeKind::Index) path = c.ast.lhsNode(path);
      const std::string name = rules.text(c.ast.mainToken(path));
      const bool member = c.ast.kind(path) == NodeKind::Member;
      if (!last && !scopeNames.contains(name) && (member || !name.starts_with("genblk"))) return true;
      if (!member) return false;
      path = c.ast.lhsNode(path);
    }
  };
  return std::ranges::any_of(c.ast.list(NodeId(defparam)),
                             [&](uint32_t assign) { return unknown(c.ast.lhsNode(NodeId(assign))); });
}

// The source without connect rules, without the defparams of inserted instances, and with one declaration for
// `ddiscrete q; reg q;` (the discipline is kept in varDisc).
TokenStream Insertion::elaborableTokens() {
  Rewriter clean(c.tokens, c.sm, synth);
  const Ast& ast = c.ast;
  const hier::TokenExtents extents(ast, c.tokens);
  for (uint32_t item : ast.list(NodeId(0))) {
    const uint32_t n = rules.unwrap(item);
    if (rules.kind(n) == NodeKind::ConnectRules) {
      const uint32_t first = extents.backward(ast.mainToken(NodeId(n)), TK::KwConnectrules);
      clean.drop(first, extents.forward(first, TK::KwEndconnectrules));
    }
    if (rules.kind(n) != NodeKind::Module) continue;
    std::unordered_set<std::string> signals;
    auto declared = [&](uint32_t g) {
      return rules.kind(g) == NodeKind::Ident || rules.kind(g) == NodeKind::Declarator;
    };
    for (uint32_t ch : rules.list(n))
      if (const uint32_t u = rules.unwrap(ch);
          rules.kind(u) == NodeKind::WireDecl || rules.kind(u) == NodeKind::VarDecl)
        for (uint32_t g : rules.list(u))
          if (declared(g)) signals.insert(rules.text(rules.mainTok(g)));
    for (uint32_t ch : rules.list(n)) {
      const uint32_t u = rules.unwrap(ch);
      // The other defparams shape the hierarchy (6.9.3: insertion follows the selection of paramsets, 6.3).
      if (rules.kind(u) == NodeKind::Defparam && namesInserted(u)) {
        const uint32_t first = extents.backward(ast.firstToken(NodeId(ch)), TK::KwDefparam);
        clean.drop(first, extents.forward(first, TK::Semi));
      }
      if (rules.kind(u) != NodeKind::NetDecl) continue;
      std::vector<uint32_t> names;
      std::vector<bool> twice;
      for (uint32_t g : rules.list(u)) {
        if (!declared(g)) continue;
        const std::string name = rules.text(rules.mainTok(g));
        names.push_back(rules.mainTok(g));
        twice.push_back(signals.contains(name));
        if (twice.back()) varDisc[rules.text(rules.mainTok(n))][name] = rules.text(rules.mainTok(u));
      }
      clean.dropListItems(names, twice, rules.mainTok(u), extents.forward(rules.mainTok(u), TK::Semi), extents);
    }
  }
  return clean.build("<mixed>", &origin);
}

// False: the source has errors; the flattener reports them.
bool Insertion::elaborate() {
  t1 = elaborableTokens();
  quiet.emplace(&c.options.diag);
  parse(t1, c.sm, c.language, *quiet, a1);
  if (quiet->hasErrors()) return false;
  resolveTokens(t1, c.sm, c.strings, c.pool, values);
  options.top = c.options.top;
  options.analogMath = true;
  options.givenAtTop = &c.benchParams;
  el.emplace(a1, t1, c.sm, c.strings, values, options, *quiet);
  el->collectParamsets();
  el->elaborate();
  design = &el->design;
  return el->built && !quiet->hasErrors();
}

std::string Insertion::moduleOf(uint32_t scope) const {
  while (scope != kNone32 && design->scopes[scope].kind != elab::ScopeKind::Module)
    scope = design->scopes[scope].parent;
  return scope == kNone32 ? std::string() : std::string(el->symText(design->scopes[scope].moduleName));
}

uint32_t Insertion::defNodeOf(uint32_t scope) const {
  while (scope != kNone32 && design->scopes[scope].kind != elab::ScopeKind::Module)
    scope = design->scopes[scope].parent;
  return scope == kNone32 ? 0 : design->scopes[scope].defNode;
}

uint32_t Insertion::baseOf(uint32_t base) const {
  while (base && a1.kind(NodeId(base)) != NodeKind::Ident) {
    const NodeKind k = a1.kind(NodeId(base));
    if (k == NodeKind::Index || k == NodeKind::RangeSelect || k == NodeKind::Attributed)
      base = k == NodeKind::Attributed ? a1.rhs(NodeId(base)) : a1.lhs(NodeId(base));
    else if (k == NodeKind::Concat && !a1.list(NodeId(base)).empty())
      base = a1.list(NodeId(base))[0];
    else
      base = 0;
  }
  return base;
}

// Every net, and every variable a discipline is declared for.
void Insertion::readSegments() {
  for (uint32_t obj = 0; obj < design->objects.size(); ++obj) {
    const elab::Decl& o = design->objects[obj];
    Seg s;
    if (o.discipline.valid())
      s.disc = std::string(el->symText(o.discipline));
    else if (auto m = varDisc.find(moduleOf(o.scope));
             m != varDisc.end()) {  // `reg q; ddiscrete q;`, `wire q; ddiscrete q;`
      if (auto v = m->second.find(std::string(el->symText(o.name))); v != m->second.end()) s.disc = v->second;
    }
    // `output reg q;` without a discipline
    s.behavioral = o.kind != elab::ObjKind::Net && o.dir != elab::PortDir::None;
    if (o.kind != elab::ObjKind::Net && s.disc.empty() && !s.behavioral) continue;
    if (!s.disc.empty() && !rules.discs.count(s.disc)) s.disc.clear();  // `wreal` and the like
    s.declared = !s.disc.empty();
    segs[obj] = s;
  }
}

// Out-of-context declarations (LRM 3.10, F.2.1): `cuo_d l1.port;` gives an instance's net
// that discipline, as if declared there (the discipline resolution starts from it).
void Insertion::readOutOfContext() {
  for (uint32_t sc = 0; sc < design->scopes.size(); ++sc) {
    const elab::Scope& s = design->scopes[sc];
    if (s.kind != elab::ScopeKind::Module || !s.defNode) continue;
    for (uint32_t it : a1.list(NodeId(s.defNode))) {
      uint32_t u = it;
      while (u && a1.kind(NodeId(u)) == NodeKind::Attributed) u = a1.rhs(NodeId(u));
      if (a1.kind(NodeId(u)) != NodeKind::NetDecl) continue;
      const std::string disc(identName(tokenText(t1, c.sm, a1.mainToken(NodeId(u)))));
      if (!rules.discs.count(disc)) continue;
      for (uint32_t ch : a1.list(NodeId(u))) {
        NodeId x(ch);
        if (a1.kind(x) == NodeKind::Declarator && !a1.list(x).empty()) x = NodeId(a1.list(x)[0]);
        if (a1.kind(x) != NodeKind::Member) continue;
        std::vector<uint32_t> toks;  // inst, ..., net
        for (NodeId m = x;;) {
          toks.insert(toks.begin(), a1.mainToken(m));
          if (a1.kind(m) != NodeKind::Member) break;
          m = a1.lhsNode(m);
          if (a1.kind(m) != NodeKind::Member && a1.kind(m) != NodeKind::Ident) break;
        }
        uint32_t cur = sc;
        bool ok = true;
        for (size_t k = 0; ok && k < toks.size(); ++k) {
          elab::Entity e = design->member(cur, el->tokSym(toks[k]));
          if (k + 1 < toks.size()) {
            ok = e.kind == elab::Entity::Scope;
            if (ok) cur = e.id;
          } else if (e.kind == elab::Entity::Object && segs.count(e.id)) {
            Seg& sg = segs[e.id];
            sg.disc = disc;
            sg.declared = true;
            outOfContext[e.id] = toks.back();
          }
        }
      }
    }
  }
}

// Port connections whose actual is a net by name, or bits of one.
void Insertion::readConnections() {
  for (uint32_t sc = 0; sc < design->scopes.size(); ++sc) {
    const elab::Scope& s = design->scopes[sc];
    if (s.kind != elab::ScopeKind::Module || !s.instNode) continue;
    auto ports = design->modulePorts.find(sc);
    if (ports == design->modulePorts.end()) continue;
    for (const elab::PortBinding& b : s.bindings) {
      if (!b.actual || b.port >= ports->second.size()) continue;
      const elab::PortInfo& pi = ports->second[b.port];
      if (pi.obj == kNone32) continue;
      // The net the actual names; for `q[i]`, `q[3:0]` and `{q, r[1]}` the (first) one it names bits of.
      const uint32_t base = baseOf(b.actual);
      if (!base) continue;
      const bool part = base != b.actual;
      uint32_t found = 0;
      elab::Entity e = design->lookupLexical(s.parent, el->tokSym(a1.mainToken(NodeId(base))), &found);
      if (e.kind != elab::Entity::Object) continue;
      if (!segs.count(pi.obj) || !segs.count(e.id)) continue;
      const elab::Decl& po = design->objects[pi.obj];
      int dir = po.dir == elab::PortDir::Input ? DIn : po.dir == elab::PortDir::Output ? DOut : DInout;
      lowerOf[e.id].push_back(edges.size());
      edges.push_back(Edge{pi.obj,
                           e.id,
                           sc,
                           b.actual,
                           std::string(el->symText(pi.name)),
                           dir,
                           {},
                           {},
                           s.arrayPos,
                           s.arrayCount,
                           part,
                           s.instanceOf});
    }
  }
}

// Nets used in digital behaviour (processes, continuous assignments) of their module.
void Insertion::findBehaviouralNets() {
  std::unordered_map<std::string, std::unordered_set<std::string>> used;  // module -> names
  std::unordered_set<std::string> udps;
  for (uint32_t it : c.ast.list(NodeId(0)))
    if (const uint32_t n = rules.unwrap(it); c.ast.kind(NodeId(n)) == NodeKind::Primitive)
      udps.insert(rules.text(c.ast.mainToken(NodeId(n))));
  for (uint32_t it : c.ast.list(NodeId(0))) {
    uint32_t n = rules.unwrap(it);
    if (c.ast.kind(NodeId(n)) != NodeKind::Module) continue;
    std::unordered_set<std::string>& names = used[rules.text(c.ast.mainToken(NodeId(n)))];
    std::function<void(uint32_t)> collect = [&](uint32_t x) {
      if (!x) return;
      if (c.ast.kind(NodeId(x)) == NodeKind::Ident) names.insert(rules.text(c.ast.mainToken(NodeId(x))));
      c.ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
    };
    std::function<void(uint32_t)> item = [&](uint32_t ch) {
      if (!ch) return;
      uint32_t u = rules.unwrap(ch);
      NodeKind k = c.ast.kind(NodeId(u));
      if (k == NodeKind::InitialBlock || k == NodeKind::AlwaysBlock || k == NodeKind::ContinuousAssign ||
          k == NodeKind::AssignGroup || k == NodeKind::GateInst ||
          (k == NodeKind::Instance && udps.count(rules.text(c.ast.mainToken(NodeId(u))))))
        collect(u);
      else if (k == NodeKind::GenerateRegion || k == NodeKind::GenIf || k == NodeKind::GenFor ||
               k == NodeKind::GenCase || k == NodeKind::GenBlock || k == NodeKind::CaseItem ||
               k == NodeKind::CaseDefault)
        c.ast.forEachChild(NodeId(u), [&](NodeId in) { item(in.v); });
    };
    for (uint32_t ch : c.ast.list(NodeId(n))) item(ch);
  }
  for (auto& [obj, sg] : segs) {
    if (sg.declared) continue;
    const elab::Decl& o = design->objects[obj];
    auto mu = used.find(moduleOf(o.scope));
    if (mu != used.end() && mu->second.count(std::string(el->symText(o.name)))) sg.behavioral = true;
  }
}

// Terminals of primitives (7.8.5.1, 3.9): of the default discipline (`default_discipline),
// named and directed by the primitive's kind.
void Insertion::readPrimitives() {
  for (uint32_t sc = 0; sc < design->scopes.size(); ++sc) {
    const elab::Scope& s = design->scopes[sc];
    if ((s.kind != elab::ScopeKind::Module && s.kind != elab::ScopeKind::GenBlock) || !s.defNode) continue;
    std::optional<std::string> def;  // where there is a gate
    int unnamed = 0;
    std::vector<uint32_t> items{s.defNode};  // a generate block's body may be one item
    if (const NodeKind k = a1.kind(NodeId(s.defNode)); k == NodeKind::Module || k == NodeKind::GenBlock)
      items.assign(a1.list(NodeId(s.defNode)).begin(), a1.list(NodeId(s.defNode)).end());
    for (uint32_t it : items) {
      uint32_t g = it;
      while (g && a1.kind(NodeId(g)) == NodeKind::Attributed) g = a1.rhs(NodeId(g));
      if (a1.kind(NodeId(g)) != NodeKind::GateInst) continue;
      if (!def)
        def = defaultDisciplineAt(
            c.tokens,
            origin[std::min<uint32_t>(a1.mainToken(NodeId(s.defNode)), static_cast<uint32_t>(origin.size() - 1))], {});
      if (!rules.discs.count(*def)) break;
      TK gk = t1.kind(a1.mainToken(NodeId(g)));
      for (uint32_t body : a1.list(NodeId(g))) {
        if (a1.kind(NodeId(body)) != NodeKind::InstanceBody) continue;
        std::vector<uint32_t> terms;
        int64_t left = 0, right = 0;
        uint32_t count = 0;  // an array of gates (1364 7.1.5): each element's terminals are ports of their own
        for (uint32_t t : a1.list(NodeId(body)))
          if (a1.kind(NodeId(t)) != NodeKind::Range)
            terms.push_back(t);
          else if (el->constInt(sc, a1.lhs(NodeId(t)), left, "an instance array bound") &&
                   el->constInt(sc, a1.rhs(NodeId(t)), right, "an instance array bound"))
            count = static_cast<uint32_t>(std::min<int64_t>(std::abs(left - right) + 1, 1 << 20));
        std::string gname = t1.kind(a1.mainToken(NodeId(body))) == TK::Identifier
                                ? std::string(identName(tokenText(t1, c.sm, a1.mainToken(NodeId(body)))))
                                : "prim" + std::to_string(++unnamed);
        std::vector<std::pair<std::string, int>> roles = gateRoles(gk, terms.size());
        for (size_t k = 0; k < terms.size() && k < roles.size(); ++k) {
          const uint32_t base = baseOf(terms[k]);
          if (!base) continue;
          elab::Entity e = design->lookupLexical(sc, el->tokSym(a1.mainToken(NodeId(base))));
          if (e.kind != elab::Entity::Object || !segs.count(e.id)) continue;
          gateLower[e.id].push_back(*def);
          for (uint32_t pos = 0; pos < std::max(count, 1u); ++pos) {
            std::string name =
                count ? gname + "[" + std::to_string(left <= right ? left + pos : left - pos) + "]" : gname;
            lowerOf[e.id].push_back(edges.size());
            edges.push_back(Edge{kNone32, e.id, sc, terms[k], roles[k].first, roles[k].second, name, *def, pos, count,
                                 base != terms[k], g});
          }
        }
      }
    }
  }
}

void Insertion::resolveScope(const elab::RowsByScope& objects, uint32_t scope) {
  for (uint32_t ch : design->scopes[scope].children) resolveScope(objects, ch);
  for (uint32_t obj : objects.of(scope)) {
    const elab::Decl& d = design->objects[obj];
    auto it = segs.find(obj);
    if (it == segs.end() || it->second.declared) continue;
    auto lo = lowerOf.find(obj);
    auto gl = gateLower.find(obj);
    if (lo == lowerOf.end() && gl == gateLower.end() && !(it->second.behavioral && d.dir != elab::PortDir::None))
      continue;
    std::vector<std::string> cont, disc;
    if (lo != lowerOf.end())
      for (size_t e : lo->second) {
        if (edges[e].lower == kNone32) continue;
        const Seg& l = segs[edges[e].lower];
        if (l.disc.empty()) continue;
        (rules.dom(l.disc) == Dom::Cont ? cont : disc).push_back(l.disc);
      }
    if (gl != gateLower.end())
      for (const std::string& g : gl->second) (rules.dom(g) == Dom::Cont ? cont : disc).push_back(g);
    // F.2.1 4.a: a net used in digital behavioural code is digital, whatever its children;
    // with no discrete child it has the natureless discrete discipline `$discrete`.
    if (it->second.behavioral) {
      if (disc.empty()) {
        it->second.disc = "$discrete";
        it->second.resolved = true;
        continue;
      }
      cont.clear();
    }
    std::vector<std::string>& set = !cont.empty() ? cont : disc;
    if (set.empty()) continue;
    std::string out, why;
    bool excluded;
    if (rules.resolveSet(set, out, why, excluded)) {
      it->second.disc = out;
      it->second.resolved = true;
    } else if (excluded) {
      rules.errorTok(d.declTok, "net `" + std::string(el->symText(d.name)) +
                                    "` connects disciplines that a `resolveto exclude` rule keeps apart (LRM 7.7.2)");
    } else {
      rules.errorTok(d.declTok, "the disciplines of net `" + std::string(el->symText(d.name)) +
                                    "` cannot be resolved: it connects " + why +
                                    " and no `resolveto` rule names them (LRM 7.4, 7.7.2)");
    }
  }
}

// Detail mode (7.4.4.2): a continuous discipline goes down again into the undeclared
// nets below, where they are not driven by a declared discrete port.
void Insertion::resolveDownward() {
  for (bool changed = true; changed;) {
    changed = false;
    for (const Edge& e : edges) {
      if (e.lower == kNone32) continue;  // a primitive's terminal has its discipline
      Seg& up = segs[e.upper];
      Seg& low = segs[e.lower];
      if (low.declared || low.behavioral || up.disc.empty() || rules.dom(up.disc) != Dom::Cont || low.disc == up.disc)
        continue;
      if (!low.disc.empty() && rules.dom(low.disc) == Dom::Cont) continue;
      low.disc = up.disc;
      low.resolved = true;
      changed = true;
    }
  }
}

void Insertion::chooseConnectModules() {
  std::map<std::tuple<uint32_t, uint32_t, const Rule*>, size_t> merged;
  for (size_t ei = 0; ei < edges.size(); ++ei) {
    const Edge& e = edges[ei];
    Seg low;
    low.disc = lowDisc(e);
    const Seg& up = segs[e.upper];
    if (low.disc.empty() || up.disc.empty()) continue;
    Dom dl = rules.dom(low.disc), du = rules.dom(up.disc);
    if (dl == Dom::None || du == Dom::None || dl == du) continue;
    std::vector<const Rule*> cand = rules.candidates(low.disc, e.dir, up.disc, true);
    if (cand.empty()) cand = rules.candidates(low.disc, e.dir, up.disc, false);
    bool gate = e.lower == kNone32;
    std::string inst = gate ? e.gateName : std::string(el->symText(design->scopes[e.inst].name));
    uint32_t actualTok = origin[t1.size() > a1.mainToken(NodeId(e.actual)) ? a1.mainToken(NodeId(e.actual)) : 0];
    if (cand.empty()) {
      rules.errorTok(actualTok, std::string("port `") + e.port + "` of instance `" + inst + "` (" +
                                    ConnectRules::dirName(e.dir) + ", discipline `" + low.disc + "`) is on net `" +
                                    std::string(el->symText(design->objects[e.upper].name)) + "` of discipline `" +
                                    up.disc + "`: no connect statement names a connect module for them (LRM 7.8.4)");
      continue;
    }
    if (cand.size() > 1) {
      rules.errorTok(actualTok, "port `" + e.port + "` of instance `" + inst + "`: the connect statements of `" +
                                    cand[0]->module + "` and `" + cand[1]->module +
                                    "` both match it; the choice is ambiguous (LRM 7.8.4)");
      continue;
    }
    const Rule* r = cand[0];
    uint32_t parent = gate ? e.inst : design->scopes[e.inst].parent;
    // An instance inside a generate block, on a net its module declares: the connect
    // module goes into the module, whose names the generate block sees.
    while (design->scopes[parent].kind != elab::ScopeKind::Module && parent != design->objects[e.upper].scope &&
           design->scopes[parent].parent != kNone32)
      parent = design->scopes[parent].parent;
    std::string sig(el->symText(design->objects[e.upper].name));
    // Bits of a net; and with `split`, an instance in a generate block (one of its own for each).
    const uint32_t home = gate ? e.inst : design->scopes[e.inst].parent;
    if (e.part || (r->split && design->scopes[home].kind != elab::ScopeKind::Module)) {
      std::string plain = inst.substr(0, inst.find('['));
      const uint32_t width = (gate ? 1 : design->objects[e.lower].width) * std::max(e.arrayCount, 1u);
      partInserts.emplace(e.actual, PartInsert{r, sig + "__" + plain + "__" + e.port, low.disc, width});
      partStmt.emplace(e.actual, e.stmt);
      continue;
    }
    if (r->split) {
      std::string plain;  // an element's name `u[1]` as part of an identifier: `u_1`
      for (char ch : inst)
        if (ch != ']') plain += ch == '[' ? '_' : ch == '-' ? 'm' : ch;
      inserts.push_back(
          Insert{r, sig + "__" + (e.arrayCount ? plain : inst) + "__" + e.port, low.disc, parent, e.upper, {ei}});
      continue;
    }
    auto key = std::make_tuple(parent, e.upper, r);
    auto it = merged.find(key);
    if (it != merged.end()) {
      if (inserts[it->second].lowDisc == low.disc) {
        inserts[it->second].edges.push_back(ei);
        continue;
      }
    }
    merged[key] = inserts.size();
    inserts.push_back(
        Insert{r,
               sig + "__" + r->module + "__" + (low.disc == "$discrete" ? std::string("discrete") : low.disc),
               low.disc,
               parent,
               e.upper,
               {ei}});
  }
}

// A connect module is placed in the module's text, for all of its instances: refused if one of them needs none.
void Insertion::refuseHalfPlaced() {
  for (const auto& [obj, tok] : outOfContext) {
    if (std::ranges::none_of(inserts, [&](const Insert& in) { return in.upper == obj; })) continue;
    const elab::Decl& o = design->objects[obj];
    for (uint32_t other = 0; other < design->objects.size(); ++other)
      if (other != obj && design->objects[other].name == o.name && design->objects[other].declTok == o.declTok &&
          rules.dom(segs[other].disc) != rules.dom(segs[obj].disc)) {
        c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(origin[tok]))
            .arg("a connect module in one instance of `" + moduleOf(o.scope) + "` and not in another (its net `" +
                 std::string(el->symText(o.name)) + "` has a continuous discipline in this one only)");
        break;
      }
  }
}

// `[w-1:0]`, or nothing for one bit.
void Insertion::appendWidth(Toks& to, uint32_t w) {
  if (w > 1)
    append(to, {rewriter->punct(TK::LBracket), rewriter->intLit(w - 1), rewriter->punct(TK::Colon), rewriter->intLit(0),
                rewriter->punct(TK::RBracket)});
}

// `<discipline> [w-1:0] <net>;`
Insertion::Toks Insertion::lowNet(const std::string& lowDiscName, uint32_t w, const std::string& net) {
  Toks t{lowDiscName == "$discrete" ? rewriter->kw(TK::KwWire) : rewriter->ident(lowDiscName)};
  appendWidth(t, w);
  append(t, {rewriter->ident(net), rewriter->punct(TK::Semi)});
  return t;
}

// `CM #(...) name [w-1:0] (.low(net), .up(<up>));`: the side of the port's domain is `low`.
Insertion::Toks Insertion::connectInstance(const Rule& r, const std::string& name, uint32_t w,
                                           const std::string& lowDiscName, const std::string& net, const Toks& up) {
  const bool lowCont = rules.dom(lowDiscName) == Dom::Cont;
  const CmPort& lowSide = lowCont ? r.cont : r.disc;
  const CmPort& upSide = lowCont ? r.disc : r.cont;
  Toks t{rewriter->ident(r.module)};
  if (r.params) {  // the connect statement's `#(...)`, as written
    uint32_t open = c.ast.firstToken(NodeId(r.params));
    while (open > 0 && c.tokens.kind(open) != TK::Hash) --open;
    int depth = 0;
    for (uint32_t k = open; k < c.tokens.size(); ++k) {
      t.push_back(rewriter->orig(k));
      if (c.tokens.kind(k) == TK::LParen)
        ++depth;
      else if (c.tokens.kind(k) == TK::RParen && --depth == 0)
        break;
    }
  }
  t.push_back(rewriter->ident(name));
  appendWidth(t, w);
  append(t,
         {rewriter->punct(TK::LParen), rewriter->punct(TK::Dot), rewriter->ident(lowSide.name),
          rewriter->punct(TK::LParen), rewriter->ident(net), rewriter->punct(TK::RParen), rewriter->punct(TK::Comma)});
  append(t, {rewriter->punct(TK::Dot), rewriter->ident(upSide.name), rewriter->punct(TK::LParen)});
  append(t, up);
  append(t, {rewriter->punct(TK::RParen), rewriter->punct(TK::RParen), rewriter->punct(TK::Semi)});
  return t;
}

// `<discipline> [range] <name>;`: the range as the net's declaration has it.
Insertion::Toks Insertion::declaration(const std::string& disc, const elab::Decl& o, const std::string& name) {
  Toks t{rewriter->ident(disc)};
  uint32_t from = kNone32, to = kNone32;
  if (o.hasRange && o.declTok < t1.size()) {  // back from the name to the `[` of its declaration
    uint32_t k = o.declTok;
    while (k > 0 && t1.kind(k) != TK::RBracket && t1.kind(k) != TK::Semi) --k;
    if (t1.kind(k) == TK::RBracket) {
      to = origin[k];
      for (int depth = 0; k > 0; --k) {
        if (t1.kind(k) == TK::RBracket)
          ++depth;
        else if (t1.kind(k) == TK::LBracket && --depth == 0)
          break;
      }
      from = origin[k];
    }
  }
  if (from != kNone32 && to != kNone32)
    for (uint32_t k = from; k <= to; ++k) t.push_back(rewriter->orig(k));
  append(t, {rewriter->ident(name), rewriter->punct(TK::Semi)});
  return t;
}

// The module of the source that a module of the elaborated tree is, by its name.
uint32_t Insertion::origOf(uint32_t a1Module) const {
  auto it = origModule.find(std::string(identName(tokenText(t1, c.sm, a1.mainToken(NodeId(a1Module))))));
  return it == origModule.end() ? 0 : it->second;
}

// A net a generate block declares: what goes with it stands behind its declaration (an
// implicit net's: before the first instance on it). The token it goes before, kNone32: none.
uint32_t Insertion::blockPlace(uint32_t obj) {
  const elab::Decl& o = design->objects[obj];
  if (!o.implicit) {
    uint32_t t = o.declTok < origin.size() ? origin[o.declTok] : kNone32;
    while (t != kNone32 && t + 1 < c.tokens.size() && c.tokens.kind(t) != TK::Semi) ++t;
    return t == kNone32 ? t : t + 1;
  }
  uint32_t first = kNone32;
  for (size_t ei : lowerOf[obj])
    if (edges[ei].stmt) first = std::min(first, origin[a1.firstToken(NodeId(edges[ei].stmt))]);
  return first != kNone32 && first > 0 &&
                 (c.tokens.kind(first - 1) == TK::Semi || c.tokens.kind(first - 1) == TK::KwBegin ||
                  c.tokens.kind(first - 1) == TK::Identifier || c.tokens.kind(first - 1) == TK::KwEnd)
             ? first
             : kNone32;
}

// Resolved disciplines of nets that had none: declarations, per module definition.
void Insertion::declareResolved() {
  for (uint32_t it : c.ast.list(NodeId(0))) {
    uint32_t n = rules.unwrap(it);
    if (c.ast.kind(NodeId(n)) == NodeKind::Module) origModule[rules.text(c.ast.mainToken(NodeId(n)))] = n;
  }
  for (auto& [obj, s] : segs) {
    if (!s.resolved) continue;
    const elab::Decl& o = design->objects[obj];
    uint32_t mod = origOf(defNodeOf(o.scope));
    if (!mod) continue;
    std::string name(el->symText(o.name));
    if (s.disc != "$discrete")
      c.resolvedNets.insert(Compilation::netKey(
          c.strings.intern(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(mod))))), o.name));
    if (design->scopes[o.scope].kind != elab::ScopeKind::Module) {
      const uint32_t at = s.disc == "$discrete" ? kNone32 : blockPlace(obj);
      if (at != kNone32 && inBlocks.insert({at, name}).second) rewriter->insertBefore(at, declaration(s.disc, o, name));
      continue;
    }
    if (s.disc == "$discrete" || !declared.insert({mod, name}).second) continue;
    if (const uint32_t at = o.implicit || !o.hasRange ? kNone32 : blockPlace(obj); at != kNone32)
      rewriter->insertBefore(at, declaration(s.disc, o, name)), anyInBlock = true;  // its range may name parameters
    else
      append(byModule[mod].decls, declaration(s.disc, o, name));
  }
}

void Insertion::placeInserts() {
  for (const Insert& in : inserts) {
    std::string net = in.name + "$n";
    std::string sig(el->symText(design->objects[in.upper].name));
    const uint32_t w = design->objects[in.upper].width;                    // a vector: a connect module per bit
    if (design->scopes[in.parentScope].kind != elab::ScopeKind::Module) {  // a net of a generate block: beside it
      const uint32_t at = blockPlace(in.upper);
      if (at == kNone32) {
        unsupported = true;
        continue;
      }
      if (!inBlocks.insert({at, in.name}).second) continue;  // another iteration or instance made it already
      std::vector<Rewriter::Tok> with = lowNet(in.lowDisc, w, net);
      append(with, connectInstance(*in.rule, in.name, w, in.lowDisc, net, {rewriter->ident(sig)}));
      rewriter->insertBefore(at, with);
      anyInBlock = true;
    } else {
      uint32_t mod = origOf(design->scopes[in.parentScope].defNode);
      if (!mod) continue;
      if (!declared.insert({mod, in.name}).second) continue;  // another instance of the module made it already
      ModEdits& me = byModule[mod];
      append(me.decls, lowNet(in.lowDisc, w, net));
      append(me.items, connectInstance(*in.rule, in.name, w, in.lowDisc, net, {rewriter->ident(sig)}));
    }
    for (size_t ei : in.edges) {
      uint32_t tok = origin[a1.mainToken(NodeId(edges[ei].actual))];
      if (tok == kNone32) continue;
      const Edge& e = edges[ei];
      if (e.arrayCount && !design->objects[e.upper].hasRange) {
        std::vector<std::string>& parts = elementRepl[tok];
        parts.resize(e.arrayCount);
        parts[e.arrayPos] = net;
      } else {
        actualRepl[tok] = net;
      }
    }
  }
  if (unsupported)
    c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(0))
        .arg("connect module insertion for a port of an instance in a generate block");
  for (auto it = elementRepl.begin(); it != elementRepl.end();) {  // one net for every element: as a scalar instance's
    bool one = std::ranges::all_of(it->second, [&](const std::string& s) { return s == it->second[0]; });
    if (one) actualRepl[it->first] = it->second[0];
    it = one ? elementRepl.erase(it) : std::next(it);
  }
}

bool Insertion::nothingToWrite() const {
  return byModule.empty() && !anyInBlock && inBlocks.empty() && actualRepl.empty() && elementRepl.empty() &&
         partInserts.empty();
}

void Insertion::writeModules() {
  for (auto& [mod, me] : byModule) {
    // header `;` and `endmodule` of the original module
    uint32_t t = c.ast.mainToken(NodeId(mod));
    int depth = 0;
    for (; t + 1 < c.tokens.size(); ++t) {
      TK k = c.tokens.kind(t);
      if (k == TK::LParen || k == TK::LBracket)
        ++depth;
      else if (k == TK::RParen || k == TK::RBracket)
        --depth;
      else if (k == TK::Semi && depth == 0)
        break;
    }
    uint32_t endTok = t;
    while (endTok + 1 < c.tokens.size() && c.tokens.kind(endTok) != TK::KwEndmodule) ++endTok;
    // the endmodule that closes this module: the first after its last item
    uint32_t last = c.ast.lastToken(NodeId(mod));
    if (last > endTok) {
      endTok = last;
      while (endTok + 1 < c.tokens.size() && c.tokens.kind(endTok) != TK::KwEndmodule) ++endTok;
    }
    rewriter->insertBefore(t + 1, me.decls);
    rewriter->insertBefore(endTok, me.items);
  }
}

void Insertion::writeActuals() {
  for (auto& [tok, net] : actualRepl) rewriter->replace(tok, tok, {rewriter->ident(net)});
  // a concatenation gives each element its bit, the left bound the leftmost (1364 7.1.6)
  for (auto& [tok, parts] : elementRepl) {
    std::vector<Rewriter::Tok> with;
    for (const std::string& net : parts) {
      with.push_back(rewriter->punct(with.empty() ? TK::LBrace : TK::Comma));
      with.push_back(net.empty() ? rewriter->orig(tok) : rewriter->ident(net));
    }
    with.push_back(rewriter->punct(TK::RBrace));
    rewriter->replace(tok, tok, with);
  }
}

void Insertion::writePartInserts() {
  std::set<uint32_t> bare;  // instances (original nodes) that are the whole body of a generate construct
  auto body = [&](uint32_t n) {
    if (n && n != kNone32 &&
        (c.ast.kind(NodeId(rules.unwrap(n))) == NodeKind::Instance ||
         c.ast.kind(NodeId(rules.unwrap(n))) == NodeKind::GateInst))
      bare.insert(rules.unwrap(n));
  };
  std::unordered_map<uint32_t, uint32_t> byTok;  // main token -> Instance node
  for (uint32_t i = 1; i < c.ast.size(); ++i) {
    const NodeId n(i);
    switch (c.ast.kind(n)) {
      case NodeKind::Instance:
      case NodeKind::GateInst: byTok[c.ast.mainToken(n)] = i; break;
      case NodeKind::GenIf:
        body(c.ast.pairFirst(c.ast.rhs(n)).v);
        body(c.ast.pairSecond(c.ast.rhs(n)).v);
        break;
      case NodeKind::GenFor:
        if (!c.ast.list(n).empty()) body(c.ast.list(n).back());
        break;
      case NodeKind::CaseItem:
        if (!c.ast.list(n).empty()) body(c.ast.list(n).back());
        break;
      case NodeKind::CaseDefault: body(c.ast.lhs(n)); break;
      default: break;
    }
  }
  std::map<uint32_t, std::vector<Rewriter::Tok>> before;  // Instance (original node) -> what precedes it
  std::set<std::pair<uint32_t, std::string>> made;
  for (auto& [actual, pi] : partInserts) {
    auto stmt = byTok.find(origin[a1.mainToken(NodeId(partStmt[actual]))]);
    uint32_t from = origin[a1.firstToken(NodeId(actual))], to = origin[a1.lastToken(NodeId(actual))];
    if (stmt == byTok.end() || from == kNone32 || to == kNone32) continue;
    int depth = 0;  // the actual ends at the `,` or `)` that closes it
    for (to = from; to + 1 < c.tokens.size(); ++to) {
      const TK k = c.tokens.kind(to);
      if (k == TK::LParen || k == TK::LBracket || k == TK::LBrace)
        ++depth;
      else if (depth > 0 && (k == TK::RParen || k == TK::RBracket || k == TK::RBrace))
        --depth;
      if (depth == 0 && (c.tokens.kind(to + 1) == TK::Comma || c.tokens.kind(to + 1) == TK::RParen)) break;
    }
    std::vector<Rewriter::Tok> up;
    for (uint32_t t = from; t <= to; ++t) up.push_back(rewriter->orig(t));
    const std::string net = pi.name + "$n";
    rewriter->replace(from, to, {rewriter->ident(net)});
    if (!made.insert({stmt->second, net}).second) continue;
    append(before[stmt->second], lowNet(pi.lowDisc, pi.width, net));
    append(before[stmt->second], connectInstance(*pi.rule, pi.name, pi.width, pi.lowDisc, net, up));
  }
  for (auto& [node, toks] : before) {
    uint32_t first = c.ast.firstToken(NodeId(node));
    if (c.ast.kind(NodeId(node)) == NodeKind::GateInst) first = c.ast.mainToken(NodeId(node));
    if (bare.count(node)) {
      rewriter->insertBefore(first, {rewriter->kw(TK::KwBegin)});
      uint32_t end = c.ast.mainToken(NodeId(node));
      while (end + 1 < c.tokens.size() && c.tokens.kind(end) != TK::Semi) ++end;
      rewriter->insertBefore(end + 1, {rewriter->kw(TK::KwEnd)});
    }
    rewriter->insertBefore(first, toks);
  }
}

}  // namespace

void insertConnectModules(Compilation& c) {
  if (c.language == Language::VerilogAMS) Insertion(c).run();
}

}  // namespace vams::mixed
