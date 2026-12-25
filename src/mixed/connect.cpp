// Discipline resolution and connect module insertion (Verilog-AMS LRM 7.4, 7.7, 7.8,
// Annex F), as a rewrite of the source before the split (src/mixed/split.cpp):
//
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

#include "../hier/hier_elab.h"
#include "mixed_impl.h"
#include "vams/driver/compilation.h"

namespace vams::mixed {
namespace {

enum class Dom : uint8_t { None, Cont, Disc };
enum Dir : int { DNone = 0, DIn = 1, DOut = 2, DInout = 3 };

struct DiscInfo {
  Dom dom = Dom::None;
  std::string pot, flow;
};
struct CmPort {
  std::string name;
  int dir = DNone;
  std::string disc;
};
struct ConnectModule {
  uint32_t node = 0;
  std::vector<CmPort> ports;
  std::unordered_set<std::string> params;
};
struct Rule {   // a connect_insertion, effective
  uint32_t node = 0;
  std::string module;
  bool split = false;
  uint32_t params = 0;          // ParamAssigns node (original tokens) or 0
  CmPort cont, disc;            // the module's continuous and discrete sides, directions and disciplines as the statement makes them
  bool ok = false;
};
struct Resolution {
  uint32_t node = 0;
  std::vector<std::string> discs;
  std::string result;
  bool exclude = false;
};

struct Inserter {
  Compilation& c;
  const Ast& ast;
  const TokenStream& ts;
  explicit Inserter(Compilation& comp) : c(comp), ast(comp.ast), ts(comp.tokens) {}

  std::unordered_map<std::string, DiscInfo> discs;
  std::unordered_map<std::string, std::pair<std::string, std::string>> natures;   // name -> (units, parent)
  std::string unitsOf(const std::string& nature, int depth = 0) const {
    auto it = natures.find(nature);
    if (it == natures.end() || depth > 16) return std::string();
    if (!it->second.first.empty()) return it->second.first;
    return unitsOf(it->second.second, depth + 1);
  }
  std::unordered_map<std::string, ConnectModule> cms;
  std::unordered_set<std::string> modules;   // ordinary modules
  std::vector<Rule> rules;
  std::vector<Resolution> resolutions;
  bool detail = false;
  bool any = false;   // connect rules or a hierarchy: worth elaborating

  // A name: an escaped identifier is the same name as the plain one (`\logic` is `logic`).
  std::string text(uint32_t tok) const {
    std::string_view t = tokenText(ts, c.sm, tok);
    if (t.size() > 1 && t[0] == '\\') t.remove_prefix(1);
    return std::string(t);
  }
  std::unordered_map<std::string, std::string> spelled;   // a discipline as its declaration spells it
  std::string spell(const std::string& disc) const {
    auto it = spelled.find(disc);
    return it == spelled.end() ? disc : it->second;
  }
  NodeKind kind(uint32_t n) const { return ast.kind(NodeId(n)); }
  uint32_t mainTok(uint32_t n) const { return ast.mainToken(NodeId(n)); }
  uint32_t lhs(uint32_t n) const { return ast.lhs(NodeId(n)); }
  std::span<const uint32_t> list(uint32_t n) const { return ast.list(NodeId(n)); }
  uint32_t unwrap(uint32_t n) const {
    while (n && kind(n) == NodeKind::Attributed) n = ast.rhs(NodeId(n));
    return n;
  }
  void error(uint32_t node, const std::string& msg) { c.diags.report(DiagId::ConnectRule, tokenSpan(ast, NodeId(node))).arg(msg); }
  void errorTok(uint32_t tok, const std::string& msg) { c.diags.report(DiagId::ConnectRule, DiagSpan::token(tok)).arg(msg); }
  Dom dom(const std::string& d) const {
    if (d == "$discrete") return Dom::Disc;
    auto it = discs.find(d);
    return it == discs.end() ? Dom::None : it->second.dom;
  }
  static const char* dirName(int d) { return d == DIn ? "input" : d == DOut ? "output" : d == DInout ? "inout" : "no direction"; }

  // ---- reading the globals ----
  void readGlobals() {
    for (uint32_t it : list(0)) {
      uint32_t n = unwrap(it);
      switch (kind(n)) {
        case NodeKind::NatureDecl: {
          std::string units, parent;
          uint32_t nameTok = mainTok(n);
          if (nameTok + 2 < ts.size() && ts.kind(nameTok + 1) == TK::Colon) parent = text(nameTok + 2);
          for (uint32_t a : list(n))
            if (kind(a) == NodeKind::NatureAttr && text(mainTok(a)) == "units" && lhs(a)) {
              std::string u = text(mainTok(lhs(a)));
              if (u.size() >= 2 && u.front() == '"') u = u.substr(1, u.size() - 2);
              units = u;
            }
          natures[text(nameTok)] = {units, parent};
          break;
        }
        case NodeKind::DisciplineDecl: {
          DiscInfo d;
          bool natures = false;
          for (uint32_t a : list(n)) {
            if (kind(a) != NodeKind::DisciplineItem) continue;
            TK k = ts.kind(mainTok(a));
            if (k == TK::KwDomain) d.dom = ts.kind(lhs(a)) == TK::KwDiscrete ? Dom::Disc : Dom::Cont;
            else if (k == TK::KwPotential) d.pot = text(lhs(a)), natures = true;
            else if (k == TK::KwFlow) d.flow = text(lhs(a)), natures = true;
          }
          if (d.dom == Dom::None && natures) d.dom = Dom::Cont;
          discs[text(mainTok(n))] = d;
          spelled[text(mainTok(n))] = std::string(tokenText(ts, c.sm, mainTok(n)));
          break;
        }
        case NodeKind::Module: {
          bool connect = mainTok(n) > 0 && ts.kind(mainTok(n) - 1) == TK::KwConnectmodule;
          if (!connect) {
            modules.insert(text(mainTok(n)));
            for (uint32_t ch : list(n))
              if (kind(unwrap(ch)) == NodeKind::Instance) any = true;
            break;
          }
          readConnectModule(n);
          break;
        }
        case NodeKind::ConnectRules:
          any = true;
          break;
        default:
          break;
      }
    }
    for (uint32_t it : list(0)) {
      uint32_t n = unwrap(it);
      if (kind(n) != NodeKind::ConnectRules) continue;
      for (uint32_t item : list(n)) {
        if (kind(item) == NodeKind::ConnectInsert) readInsert(item);
        else if (kind(item) == NodeKind::ConnectResolve) readResolve(item);
      }
    }
    checkResolutions();
  }
  void readConnectModule(uint32_t n) {
    ConnectModule cm;
    cm.node = n;
    std::vector<std::string> order;
    std::unordered_map<std::string, CmPort> info;
    auto note = [&](const std::string& name) -> CmPort& {
      CmPort& p = info[name];
      p.name = name;
      return p;
    };
    auto readPortDecl = [&](uint32_t d) {
      TK k = ts.kind(mainTok(d));
      int dir = k == TK::KwInput ? DIn : k == TK::KwOutput ? DOut : DInout;
      std::string disc;
      for (uint32_t ch : list(d))
        if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier) disc = text(mainTok(ch));
      for (uint32_t ch : list(d))
        if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
          CmPort& p = note(text(mainTok(ch)));
          p.dir = dir;
          if (!disc.empty()) p.disc = disc;
        }
    };
    for (uint32_t ch0 : list(n)) {
      uint32_t ch = unwrap(ch0);
      switch (kind(ch)) {
        case NodeKind::PortList:
          for (uint32_t p : list(ch)) {
            uint32_t pu = unwrap(p);
            if (kind(pu) == NodeKind::PortDecl) {
              readPortDecl(pu);
              for (uint32_t g : list(pu))
                if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) order.push_back(text(mainTok(g)));
            } else if (kind(pu) == NodeKind::Ident) {
              order.push_back(text(mainTok(pu)));
            }
          }
          break;
        case NodeKind::PortDecl:
          readPortDecl(ch);
          break;
        case NodeKind::NetDecl:
          for (uint32_t g : list(ch))
            if ((kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) && info.count(text(mainTok(g)))) info[text(mainTok(g))].disc = text(mainTok(ch));
          break;
        case NodeKind::ParamGroup:
        case NodeKind::ParamPortList:
          for (uint32_t g : list(ch)) {
            uint32_t gu = unwrap(g);
            if (kind(gu) == NodeKind::ParamDecl) cm.params.insert(text(mainTok(gu)));
            if (kind(gu) == NodeKind::ParamGroup)
              for (uint32_t pd : list(gu))
                if (kind(pd) == NodeKind::ParamDecl) cm.params.insert(text(mainTok(pd)));
          }
          break;
        default:
          break;
      }
    }
    for (const std::string& p : order) cm.ports.push_back(info[p]);
    cms[text(mainTok(n))] = std::move(cm);
  }

  static bool tableDirs(int a, int b) { return (a == DIn && b == DOut) || (a == DOut && b == DIn) || (a == DInout && b == DInout); }

  void readInsert(uint32_t item) {
    Rule r;
    r.node = item;
    std::vector<uint32_t> ports;
    uint32_t nameTok = 0;
    for (uint32_t ch : list(item)) {
      switch (kind(ch)) {
        case NodeKind::Ident:
          nameTok = mainTok(ch);
          break;
        case NodeKind::Modifier:
          r.split = ts.kind(mainTok(ch)) == TK::KwSplit;
          break;
        case NodeKind::ParamAssigns:
          r.params = ch;
          break;
        case NodeKind::ConnectPort:
          ports.push_back(ch);
          break;
        default:
          break;
      }
    }
    r.module = text(nameTok);
    auto it = cms.find(r.module);
    if (it == cms.end()) {
      if (modules.count(r.module)) errorTok(nameTok, "the connect statement names `" + r.module + "`, an ordinary module: a connect statement inserts a `connectmodule` (LRM 7.7.1)");
      else errorTok(nameTok, "the connect statement names `" + r.module + "`, which is no connect module of the design (LRM 7.7.1)");
      return;
    }
    const ConnectModule& cm = it->second;
    if (cm.ports.size() != 2) {
      errorTok(nameTok, "connect module `" + r.module + "` has " + std::to_string(cm.ports.size()) + " ports; a connect module has two (LRM 7.6)");
      return;
    }
    const CmPort* contP = nullptr;
    const CmPort* discP = nullptr;
    for (const CmPort& p : cm.ports) {
      if (dom(p.disc) == Dom::Cont) contP = &p;
      else if (dom(p.disc) == Dom::Disc) discP = &p;
    }
    if ((contP && discP && contP == discP) || (cm.ports[0].disc == cm.ports[1].disc && !cm.ports[0].disc.empty())) {
      errorTok(nameTok, "connect module `" + r.module + "` needs one port of a continuous and one of a discrete discipline (LRM 7.6)");
      return;
    }
    // A port without a discipline is the other side (the statement may name its discipline).
    if (!contP && discP) contP = &cm.ports[&cm.ports[0] == discP ? 1 : 0];
    if (!discP && contP) discP = &cm.ports[&cm.ports[0] == contP ? 1 : 0];
    if (!contP || !discP) return;   // no disciplines: a statement that never matches
    r.cont = *contP;
    r.disc = *discP;
    if (ports.size() == 2) {
      for (uint32_t pn : ports) {
        std::string d = text(mainTok(pn));
        int dir = static_cast<int>(lhs(pn));
        if (!discs.count(d)) {
          errorTok(mainTok(pn), "`" + d + "` in the connect statement is no discipline (LRM 7.7.1)");
          return;
        }
        CmPort& side = dom(d) == Dom::Cont ? r.cont : r.disc;
        const CmPort& own = dom(d) == Dom::Cont ? *contP : *discP;
        if (dom(d) == Dom::None || (!own.disc.empty() && !compatible(d, own.disc))) {
          errorTok(mainTok(pn), "discipline `" + d + "` in the connect statement is not compatible with discipline `" + own.disc + "` of port `" + own.name + "` of connect module `" + r.module + "` (LRM 7.7.1)");
          return;
        }
        side.disc = d;
        if (dir != DNone) side.dir = dir;
      }
      if (dom(text(mainTok(ports[0]))) == dom(text(mainTok(ports[1])))) {
        errorTok(mainTok(ports[1]), "the two disciplines of a connect statement are one discrete and one continuous (LRM 7.8)");
        return;
      }
    }
    if (!tableDirs(r.cont.dir, r.disc.dir)) {
      errorTok(nameTok, std::string("connect module `") + r.module + "` has the port directions " + dirName(r.cont.dir) + " and " + dirName(r.disc.dir) +
                            ": Table 7-2 allows input/output, output/input and inout/inout (LRM 7.6)");
      return;
    }
    if (r.params)
      for (uint32_t pa : list(r.params))
        if (kind(pa) == NodeKind::ParamAssign && !cm.params.count(text(mainTok(pa)))) {
          errorTok(mainTok(pa), "`" + text(mainTok(pa)) + "` is not a parameter of connect module `" + r.module + "` (LRM 7.7.3)");
          return;
        }
    r.ok = !r.cont.disc.empty() && !r.disc.disc.empty() && dom(r.cont.disc) == Dom::Cont && dom(r.disc.disc) == Dom::Disc;
    rules.push_back(r);
  }
  void readResolve(uint32_t item) {
    Resolution r;
    r.node = item;
    for (uint32_t ch : list(item)) {
      std::string d = text(mainTok(ch));
      if (!discs.count(d)) {
        errorTok(mainTok(ch), "`" + d + "` in the connect statement is no discipline (LRM 7.7.2)");
        return;
      }
      r.discs.push_back(d);
    }
    if (ts.kind(mainTok(item)) == TK::KwExclude) {
      r.exclude = true;
    } else {
      r.result = text(mainTok(item));
      if (!discs.count(r.result)) {
        errorTok(mainTok(item), "`" + r.result + "` (the result of resolveto) is no discipline (LRM 7.7.2)");
        return;
      }
    }
    std::sort(r.discs.begin(), r.discs.end());
    r.discs.erase(std::unique(r.discs.begin(), r.discs.end()), r.discs.end());
    resolutions.push_back(r);
  }
  void checkResolutions() {
    for (size_t i = 0; i < resolutions.size(); ++i)
      for (size_t j = 0; j < i; ++j)
        if (resolutions[i].discs == resolutions[j].discs)
          c.diags.report(DiagId::MixedWarning, tokenSpan(ast, NodeId(resolutions[i].node)))
              .arg("a second `resolveto` rule for the same disciplines; the first one decides (LRM 7.7.2)");
  }

  // LRM 3.11.1: disciplines of one domain; continuous ones with the same natures (or none).
  bool compatible(const std::string& a, const std::string& b) const {
    if (a == b) return true;
    if (a == "$discrete" || b == "$discrete") return dom(a) == Dom::Disc && dom(b) == Dom::Disc;   // 3.11.1 Natureless Discipline Rule
    auto ia = discs.find(a), ib = discs.find(b);
    if (ia == discs.end() || ib == discs.end()) return false;
    if (ia->second.dom != ib->second.dom) return ia->second.dom == Dom::None || ib->second.dom == Dom::None;
    if (ia->second.dom == Dom::Disc) return true;
    // continuous: the Units Value Rule, for the natures both bind
    auto same = [&](const std::string& x, const std::string& y) { return x.empty() || y.empty() || x == y || unitsOf(x) == unitsOf(y); };
    return same(ia->second.pot, ib->second.pot) && same(ia->second.flow, ib->second.flow);
  }

  // ---- the elaborated hierarchy ----
  struct Seg {
    std::string disc;    // declared or resolved
    bool declared = false;
    bool resolved = false;
    bool behavioral = false;   // used in digital behaviour of its module (F.2.1 step 4.a)
  };
  std::unordered_map<uint32_t, Seg> segs;   // object id -> segment
  struct Edge {
    uint32_t lower, upper;   // object ids (lower kNone32: a terminal of a primitive)
    uint32_t inst;           // the instance's scope (a primitive: the scope it is in)
    uint32_t actual;         // the actual's node
    std::string port;
    int dir;
    std::string gateName, gateDisc;   // a primitive: its instance name, the default discipline
    uint32_t arrayPos = 0, arrayCount = 0;   // an element of an array of instances or gates (0: none), counted from the left bound
    bool part = false;       // the actual names bits of `upper`: a bit, a part-select, a concatenation
    uint32_t stmt = 0;       // the instance statement (Instance or GateInst node)
  };
  std::unordered_map<uint32_t, std::vector<std::string>> gateLower;   // net -> disciplines of primitive terminals on it
  std::string lowDisc(const Edge& e) { return e.lower == kNone32 ? e.gateDisc : segs[e.lower].disc; }
  std::vector<Edge> edges;
  std::unordered_map<uint32_t, std::vector<size_t>> lowerOf;   // upper object -> edges

  // Resolve a set of disciplines of one domain: one, or a resolveto rule (exact, then one
  // that contains them all). `why` gets the reason when there is none.
  bool resolveSet(std::vector<std::string> set, std::string& out, std::string& why, bool& excluded) {
    excluded = false;
    std::sort(set.begin(), set.end());
    set.erase(std::unique(set.begin(), set.end()), set.end());
    if (set.size() == 1) return out = set[0], true;
    for (const Resolution& r : resolutions)
      if (r.discs == set) {
        if (r.exclude) return excluded = true, false;
        return out = r.result, true;
      }
    for (const Resolution& r : resolutions)
      if (std::includes(r.discs.begin(), r.discs.end(), set.begin(), set.end())) {
        if (r.exclude) return excluded = true, false;
        return out = r.result, true;
      }
    if (dom(set[0]) == Dom::Disc) return out = set[0], true;   // discrete disciplines join without a rule
    why = "";
    for (const std::string& d : set) why += (why.empty() ? "`" : ", `") + d + "`";
    return false;
  }

  void resolveScope(hier::HierElab& el, const elab::ObjectsByScope& objects, uint32_t scope) {
    for (uint32_t ch : el.design.scopes[scope].children) resolveScope(el, objects, ch);
    for (uint32_t obj : objects.of(scope)) {
      const elab::Decl& d = el.design.objects[obj];
      auto it = segs.find(obj);
      if (it == segs.end() || it->second.declared) continue;
      auto lo = lowerOf.find(obj);
      auto gl = gateLower.find(obj);
      if (lo == lowerOf.end() && gl == gateLower.end() && !(it->second.behavioral && d.dir != elab::PortDir::None)) continue;
      std::vector<std::string> cont, disc;
      if (lo != lowerOf.end())
        for (size_t e : lo->second) {
          if (edges[e].lower == kNone32) continue;
          const Seg& l = segs[edges[e].lower];
          if (l.disc.empty()) continue;
          (dom(l.disc) == Dom::Cont ? cont : disc).push_back(l.disc);
        }
      if (gl != gateLower.end())
        for (const std::string& g : gl->second) (dom(g) == Dom::Cont ? cont : disc).push_back(g);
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
      if (resolveSet(set, out, why, excluded)) {
        it->second.disc = out;
        it->second.resolved = true;
      } else if (excluded) {
        errorTok(d.declTok, "net `" + std::string(el.symText(d.name)) + "` connects disciplines that a `resolveto exclude` rule keeps apart (LRM 7.7.2)");
      } else {
        errorTok(d.declTok, "the disciplines of net `" + std::string(el.symText(d.name)) + "` cannot be resolved: it connects " + why + " and no `resolveto` rule names them (LRM 7.4, 7.7.2)");
      }
    }
  }

  // The rules that bridge a port of discipline `low` (direction `dir`) on a net of `up`.
  std::vector<const Rule*> candidates(const std::string& low, int dir, const std::string& up, bool exact) {
    std::vector<const Rule*> out;
    for (const Rule& r : rules) {
      if (!r.ok) continue;
      const CmPort& lowSide = dom(low) == Dom::Cont ? r.cont : r.disc;
      const CmPort& upSide = dom(low) == Dom::Cont ? r.disc : r.cont;
      bool discOk = exact ? (lowSide.disc == low && upSide.disc == up) : (compatible(lowSide.disc, low) && compatible(upSide.disc, up));
      if (!discOk) continue;
      // An output port drives the connect module: its side of the module is an input.
      int want = dir == DOut ? DIn : dir == DIn ? DOut : DInout;
      if (lowSide.dir != want && !(lowSide.dir == DInout && upSide.dir == DInout)) continue;
      out.push_back(&r);
    }
    return out;
  }
};

// LRM 7.8.5.1: the names of a primitive's terminals, left to right, with their directions.
std::vector<std::pair<std::string, int>> gateRoles(TK k, size_t n) {
  std::vector<std::pair<std::string, int>> r;
  switch (k) {
    case TK::KwAnd: case TK::KwNand: case TK::KwOr: case TK::KwNor: case TK::KwXor: case TK::KwXnor:
      r.push_back({"out", DOut});
      for (size_t i = 1; i < n; ++i) r.push_back({"in" + std::to_string(i), DIn});
      break;
    case TK::KwBuf: case TK::KwNot:
      for (size_t i = 0; i + 1 < n; ++i) r.push_back({"out" + std::to_string(i + 1), DOut});
      r.push_back({"in", DIn});
      break;
    case TK::KwBufif0: case TK::KwBufif1: case TK::KwNotif0: case TK::KwNotif1:
      r = {{"out", DOut}, {"in", DIn}, {"en", DIn}};
      break;
    case TK::KwNmos: case TK::KwPmos: case TK::KwRnmos: case TK::KwRpmos:
      r = {{"source", DOut}, {"drain", DIn}, {"gate", DIn}};
      break;
    case TK::KwCmos: case TK::KwRcmos:
      r = {{"source", DOut}, {"drain", DIn}, {"ngate", DIn}, {"pgate", DIn}};
      break;
    case TK::KwTran: case TK::KwRtran: case TK::KwTranif0: case TK::KwTranif1: case TK::KwRtranif0: case TK::KwRtranif1:
      r = {{"source", DInout}, {"drain", DInout}, {"gate", DIn}};
      break;
    case TK::KwPullup: case TK::KwPulldown:
      r = {{"out", DOut}};
      break;
    default:
      break;
  }
  return r;
}

}  // namespace

std::string defaultDisciplineAt(const Compilation& c, uint32_t tok) {
  if (tok == kNone32 || tok >= c.tokens.size()) return std::string();
  SourceLoc loc = c.sm.spelling(c.tokens.loc(tok));
  if (c.sm.fileOf(loc).v != c.root.v) return std::string();
  std::string_view src = c.sm.text(c.root).substr(0, c.sm.offsetOf(loc));
  // the last directive at the start of a line (not one quoted in a comment)
  size_t at = src.size();
  for (;;) {
    at = at == 0 ? std::string_view::npos : src.rfind("`default_discipline", at - 1);
    if (at == std::string_view::npos) return std::string();
    size_t ls = src.rfind('\n', at);
    ls = ls == std::string_view::npos ? 0 : ls + 1;
    if (src.substr(ls, at - ls).find_first_not_of(" \t") == std::string_view::npos) break;
  }
  size_t i = at + 19, e = src.find('\n', i);
  std::string_view rest = src.substr(i, e == std::string_view::npos ? std::string_view::npos : e - i);
  size_t b = rest.find_first_not_of(" \t");
  if (b == std::string_view::npos || rest.substr(b, 2) == "//") return std::string();
  size_t f = rest.find_first_of(" \t\r/", b);
  return std::string(rest.substr(b, f == std::string_view::npos ? std::string_view::npos : f - b));
}

void insertConnectModules(Compilation& c) {
  if (c.language != Language::VerilogAMS) return;
  Inserter ins(c);
  ins.readGlobals();
  if (c.diags.hasErrors()) return;
  {
    std::string_view src = c.sm.text(c.root);
    for (size_t at = src.find("discipline-resolution"); at != std::string_view::npos; at = src.find("discipline-resolution", at + 1)) {
      size_t line = src.rfind('\n', at);
      std::string_view head = src.substr(line == std::string_view::npos ? 0 : line + 1, at - (line == std::string_view::npos ? 0 : line + 1));
      if (head.find("//!") == std::string_view::npos) continue;
      if (src.substr(at, 40).find("detail") != std::string_view::npos) ins.detail = true;
    }
  }
  if (!ins.any) return;

  // A stream the elaborator takes: `ddiscrete q; reg q;` declares q once (the discipline
  // is kept aside), connect rules go.
  std::string synth;
  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> varDisc;   // module -> name -> discipline
  Rewriter clean(c.tokens, c.sm, synth);
  {
    const Ast& ast = c.ast;
    auto kind = [&](uint32_t n) { return ast.kind(NodeId(n)); };
    auto text = [&](uint32_t t) { return ins.text(t); };
    std::vector<uint32_t> root(ast.list(NodeId(0)).begin(), ast.list(NodeId(0)).end());
    // The names a hierarchical path can go through: instances, generate blocks, modules.
    std::unordered_set<std::string> scopeNames{"$root"};
    std::function<void(uint32_t)> collectScopes = [&](uint32_t x) {
      if (!x) return;
      NodeKind k = kind(x);
      if (k == NodeKind::InstanceBody || k == NodeKind::Label || k == NodeKind::Module) scopeNames.insert(text(ast.mainToken(NodeId(x))));
      if (k == NodeKind::AnalogBlock || k == NodeKind::InitialBlock || k == NodeKind::AlwaysBlock) return;
      ast.forEachChild(NodeId(x), [&](NodeId ch) { collectScopes(ch.v); });
    };
    bool scopesKnown = false;
    auto namesInserted = [&](uint32_t defparam) {
      if (!scopesKnown) {
        for (uint32_t r : root) collectScopes(r);
        scopesKnown = true;
      }
      std::function<bool(uint32_t, bool)> unknown = [&](uint32_t x, bool last) {   // a path component, right to left
        NodeKind k = kind(x);
        if (k == NodeKind::Member) return (!last && !scopeNames.count(text(ast.mainToken(NodeId(x))))) || unknown(ast.lhs(NodeId(x)), false);
        if (k == NodeKind::Index) return unknown(ast.lhs(NodeId(x)), last);
        return !last && !scopeNames.count(text(ast.mainToken(NodeId(x)))) && text(ast.mainToken(NodeId(x))).substr(0, 7) != "genblk";
      };
      for (uint32_t a : ast.list(NodeId(defparam)))
        if (unknown(ast.lhs(NodeId(a)), true)) return true;
      return false;
    };
    for (size_t i = 0; i < root.size(); ++i) {
      uint32_t n = ins.unwrap(root[i]);
      if (kind(n) == NodeKind::ConnectRules) {
        uint32_t a = ast.firstToken(NodeId(root[i]));
        if (a > 0 && c.tokens.kind(a - 1) == TK::KwConnectrules) --a;
        uint32_t b = a;
        while (b + 1 < c.tokens.size() && c.tokens.kind(b) != TK::KwEndconnectrules) ++b;
        clean.drop(a, b);
        continue;
      }
      if (kind(n) != NodeKind::Module) continue;
      std::string mod = text(ast.mainToken(NodeId(n)));
      // A defparam may name an instance this inserts (7.8.5): it does not shape the hierarchy
      // here. The others do (6.9.3: insertion follows the selection of paramsets, 6.3).
      for (uint32_t ch : ast.list(NodeId(n))) {
        uint32_t u = ins.unwrap(ch);
        if (kind(u) != NodeKind::Defparam || !namesInserted(u)) continue;
        uint32_t a = ast.firstToken(NodeId(ch));
        while (a > 0 && c.tokens.kind(a) != TK::KwDefparam) --a;
        uint32_t b = a;
        while (b + 1 < c.tokens.size() && c.tokens.kind(b) != TK::Semi) ++b;
        clean.drop(a, b);
      }
      std::unordered_set<std::string> signals;
      for (uint32_t ch : ast.list(NodeId(n))) {
        uint32_t u = ins.unwrap(ch);
        if (kind(u) == NodeKind::WireDecl || kind(u) == NodeKind::VarDecl)
          for (uint32_t g : ast.list(NodeId(u)))
            if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) signals.insert(text(ast.mainToken(NodeId(g))));
      }
      for (uint32_t ch : ast.list(NodeId(n))) {
        uint32_t u = ins.unwrap(ch);
        if (kind(u) != NodeKind::NetDecl) continue;
        std::string disc = text(ast.mainToken(NodeId(u)));
        std::vector<uint32_t> names;
        for (uint32_t g : ast.list(NodeId(u)))
          if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) names.push_back(g);
        bool all = true;
        for (uint32_t g : names) {
          std::string nm = text(ast.mainToken(NodeId(g)));
          if (signals.count(nm)) varDisc[mod][nm] = disc;
          else all = false;
        }
        if (all && !names.empty()) {
          uint32_t a = ast.mainToken(NodeId(u)), b = a;
          while (b + 1 < c.tokens.size() && c.tokens.kind(b) != TK::Semi) ++b;
          clean.drop(a, b);
        } else {
          for (uint32_t g : names)
            if (signals.count(text(ast.mainToken(NodeId(g))))) {
              // drop the name and the comma beside it
              uint32_t t = ast.mainToken(NodeId(g));
              if (c.tokens.kind(t + 1) == TK::Comma) clean.drop(t, t + 1);
              else if (c.tokens.kind(t - 1) == TK::Comma) clean.drop(t - 1, t);
            }
        }
      }
    }
  }
  std::vector<uint32_t> origin;
  TokenStream t1 = clean.build("<mixed>", &origin);
  Ast a1;
  DiagSink quiet(&c.options.diag);
  parse(t1, c.sm, c.language, quiet, a1);
  if (quiet.hasErrors()) return;
  TokenValues values;
  resolveTokens(t1, c.sm, c.strings, c.pool, values);
  elab::Options eo{c.options.top};
  eo.analogMath = true;
  hier::HierElab el(a1, t1, c.sm, c.strings, values, eo, quiet);
  el.collectParamsets();
  el.elaborate();
  if (!el.built || quiet.hasErrors()) return;   // the flattener reports what is wrong
  const elab::Design& d = el.design;

  auto moduleOf = [&](uint32_t scope) -> std::string {
    while (scope != kNone32 && d.scopes[scope].kind != elab::ScopeKind::Module) scope = d.scopes[scope].parent;
    return scope == kNone32 ? std::string() : std::string(el.symText(d.scopes[scope].moduleName));
  };
  std::map<uint32_t, uint32_t> outOfContext;   // the net -> where it was given its discipline from another module (LRM 3.10)
  // Segments: every net (and every variable a discipline is declared for).
  for (uint32_t obj = 0; obj < d.objects.size(); ++obj) {
    const elab::Decl& o = d.objects[obj];
    Inserter::Seg s;
    if (o.discipline.valid()) {
      s.disc = std::string(el.symText(o.discipline));
      if (s.disc.size() > 1 && s.disc[0] == '\\') s.disc.erase(0, 1);
    }
    else if (auto m = varDisc.find(moduleOf(o.scope)); m != varDisc.end()) {   // `reg q; ddiscrete q;`, `wire q; ddiscrete q;`
      if (auto v = m->second.find(std::string(el.symText(o.name))); v != m->second.end()) s.disc = v->second;
    }
    s.behavioral = o.kind != elab::ObjKind::Net && o.dir != elab::PortDir::None;   // `output reg q;` without a discipline
    if (o.kind != elab::ObjKind::Net && s.disc.empty() && !s.behavioral) continue;
    if (!s.disc.empty() && !ins.discs.count(s.disc)) s.disc.clear();   // `wreal` and the like
    s.declared = !s.disc.empty();
    ins.segs[obj] = s;
  }
  // Out-of-context declarations (LRM 3.10, F.2.1): `cuo_d l1.port;` gives an instance's net
  // that discipline, as if declared there (the discipline resolution starts from it).
  for (uint32_t sc = 0; sc < d.scopes.size(); ++sc) {
    const elab::Scope& s = d.scopes[sc];
    if (s.kind != elab::ScopeKind::Module || !s.defNode) continue;
    for (uint32_t it : a1.list(NodeId(s.defNode))) {
      uint32_t u = it;
      while (u && a1.kind(NodeId(u)) == NodeKind::Attributed) u = a1.rhs(NodeId(u));
      if (a1.kind(NodeId(u)) != NodeKind::NetDecl) continue;
      std::string disc(tokenText(t1, c.sm, a1.mainToken(NodeId(u))));
      if (disc.size() > 1 && disc[0] == '\\') disc.erase(0, 1);
      if (!ins.discs.count(disc)) continue;
      for (uint32_t ch : a1.list(NodeId(u))) {
        NodeId x(ch);
        if (a1.kind(x) == NodeKind::Declarator && !a1.list(x).empty()) x = NodeId(a1.list(x)[0]);
        if (a1.kind(x) != NodeKind::Member) continue;
        std::vector<uint32_t> toks;   // inst, ..., net
        for (NodeId m = x;;) {
          toks.insert(toks.begin(), a1.mainToken(m));
          if (a1.kind(m) != NodeKind::Member) break;
          m = a1.lhsNode(m);
          if (a1.kind(m) != NodeKind::Member && a1.kind(m) != NodeKind::Ident) break;
        }
        uint32_t cur = sc;
        bool ok = true;
        for (size_t k = 0; ok && k < toks.size(); ++k) {
          elab::Entity e = d.member(cur, el.tokSym(toks[k]));
          if (k + 1 < toks.size()) {
            ok = e.kind == elab::Entity::Scope;
            if (ok) cur = e.id;
          } else if (e.kind == elab::Entity::Object && ins.segs.count(e.id)) {
            Inserter::Seg& sg = ins.segs[e.id];
            sg.disc = disc;
            sg.declared = true;
            outOfContext[e.id] = toks.back();
          }
        }
      }
    }
  }
  auto baseOf = [&](uint32_t base) {
    while (base && a1.kind(NodeId(base)) != NodeKind::Ident) {
      const NodeKind k = a1.kind(NodeId(base));
      if (k == NodeKind::Index || k == NodeKind::RangeSelect || k == NodeKind::Attributed) base = k == NodeKind::Attributed ? a1.rhs(NodeId(base)) : a1.lhs(NodeId(base));
      else if (k == NodeKind::Concat && !a1.list(NodeId(base)).empty()) base = a1.list(NodeId(base))[0];
      else base = 0;
    }
    return base;
  };
  // Edges: port connections whose actual is a net by name, or bits of one.
  for (uint32_t sc = 0; sc < d.scopes.size(); ++sc) {
    const elab::Scope& s = d.scopes[sc];
    if (s.kind != elab::ScopeKind::Module || !s.instNode) continue;
    auto ports = d.modulePorts.find(sc);
    if (ports == d.modulePorts.end()) continue;
    for (const elab::PortBinding& b : s.bindings) {
      if (!b.actual || b.port >= ports->second.size()) continue;
      const elab::PortInfo& pi = ports->second[b.port];
      if (pi.obj == kNone32) continue;
      // The net the actual names; for `q[i]`, `q[3:0]` and `{q, r[1]}` the (first) one it names bits of.
      const uint32_t base = baseOf(b.actual);
      if (!base) continue;
      const bool part = base != b.actual;
      uint32_t found = 0;
      elab::Entity e = d.lookupLexical(s.parent, el.tokSym(a1.mainToken(NodeId(base))), &found);
      if (e.kind != elab::Entity::Object) continue;
      if (!ins.segs.count(pi.obj) || !ins.segs.count(e.id)) continue;
      const elab::Decl& po = d.objects[pi.obj];
      int dir = po.dir == elab::PortDir::Input ? DIn : po.dir == elab::PortDir::Output ? DOut : DInout;
      ins.lowerOf[e.id].push_back(ins.edges.size());
      ins.edges.push_back(Inserter::Edge{pi.obj, e.id, sc, b.actual, std::string(el.symText(pi.name)), dir, {}, {}, s.arrayPos, s.arrayCount, part, s.instanceOf});
    }
  }
  // Nets used in digital behaviour (processes, continuous assignments) of their module.
  {
    std::unordered_map<std::string, std::unordered_set<std::string>> used;   // module -> names
    std::unordered_set<std::string> udps;
    for (uint32_t it : c.ast.list(NodeId(0)))
      if (const uint32_t n = ins.unwrap(it); c.ast.kind(NodeId(n)) == NodeKind::Primitive) udps.insert(ins.text(c.ast.mainToken(NodeId(n))));
    for (uint32_t it : c.ast.list(NodeId(0))) {
      uint32_t n = ins.unwrap(it);
      if (c.ast.kind(NodeId(n)) != NodeKind::Module) continue;
      std::unordered_set<std::string>& names = used[ins.text(c.ast.mainToken(NodeId(n)))];
      std::function<void(uint32_t)> collect = [&](uint32_t x) {
        if (!x) return;
        if (c.ast.kind(NodeId(x)) == NodeKind::Ident) names.insert(ins.text(c.ast.mainToken(NodeId(x))));
        c.ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
      };
      std::function<void(uint32_t)> item = [&](uint32_t ch) {
        if (!ch) return;
        uint32_t u = ins.unwrap(ch);
        NodeKind k = c.ast.kind(NodeId(u));
        if (k == NodeKind::InitialBlock || k == NodeKind::AlwaysBlock || k == NodeKind::ContinuousAssign || k == NodeKind::AssignGroup || k == NodeKind::GateInst ||
            (k == NodeKind::Instance && udps.count(ins.text(c.ast.mainToken(NodeId(u))))))
          collect(u);
        else if (k == NodeKind::GenerateRegion || k == NodeKind::GenIf || k == NodeKind::GenFor || k == NodeKind::GenCase || k == NodeKind::GenBlock || k == NodeKind::CaseItem || k == NodeKind::CaseDefault)
          c.ast.forEachChild(NodeId(u), [&](NodeId in) { item(in.v); });
      };
      for (uint32_t ch : c.ast.list(NodeId(n))) item(ch);
    }
    for (auto& [obj, sg] : ins.segs) {
      if (sg.declared) continue;
      const elab::Decl& o = d.objects[obj];
      auto mu = used.find(moduleOf(o.scope));
      if (mu != used.end() && mu->second.count(std::string(el.symText(o.name)))) sg.behavioral = true;
    }
  }
  // Terminals of primitives (7.8.5.1, 3.9): of the default discipline (`default_discipline),
  // named and directed by the primitive's kind.
  for (uint32_t sc = 0; sc < d.scopes.size(); ++sc) {
    const elab::Scope& s = d.scopes[sc];
    if ((s.kind != elab::ScopeKind::Module && s.kind != elab::ScopeKind::GenBlock) || !s.defNode) continue;
    std::string def = defaultDisciplineAt(c, origin[std::min<uint32_t>(a1.mainToken(NodeId(s.defNode)), static_cast<uint32_t>(origin.size() - 1))]);
    if (def.size() > 1 && def[0] == '\\') def.erase(0, 1);
    if (def.empty() || !ins.discs.count(def)) continue;
    int unnamed = 0;
    std::vector<uint32_t> items{s.defNode};   // a generate block's body may be one item
    if (const NodeKind k = a1.kind(NodeId(s.defNode)); k == NodeKind::Module || k == NodeKind::GenBlock) items.assign(a1.list(NodeId(s.defNode)).begin(), a1.list(NodeId(s.defNode)).end());
    for (uint32_t it : items) {
      uint32_t g = it;
      while (g && a1.kind(NodeId(g)) == NodeKind::Attributed) g = a1.rhs(NodeId(g));
      if (a1.kind(NodeId(g)) != NodeKind::GateInst) continue;
      TK gk = t1.kind(a1.mainToken(NodeId(g)));
      for (uint32_t body : a1.list(NodeId(g))) {
        if (a1.kind(NodeId(body)) != NodeKind::InstanceBody) continue;
        std::vector<uint32_t> terms;
        int64_t left = 0, right = 0;
        uint32_t count = 0;   // an array of gates (1364 7.1.5): each element's terminals are ports of their own
        for (uint32_t t : a1.list(NodeId(body)))
          if (a1.kind(NodeId(t)) != NodeKind::Range) terms.push_back(t);
          else if (el.constInt(sc, a1.lhs(NodeId(t)), left, "an instance array bound") && el.constInt(sc, a1.rhs(NodeId(t)), right, "an instance array bound"))
            count = static_cast<uint32_t>(std::min<int64_t>(std::abs(left - right) + 1, 1 << 20));
        std::string gname = t1.kind(a1.mainToken(NodeId(body))) == TK::Identifier ? std::string(tokenText(t1, c.sm, a1.mainToken(NodeId(body)))) : "prim" + std::to_string(++unnamed);
        std::vector<std::pair<std::string, int>> roles = gateRoles(gk, terms.size());
        for (size_t k = 0; k < terms.size() && k < roles.size(); ++k) {
          const uint32_t base = baseOf(terms[k]);
          if (!base) continue;
          elab::Entity e = d.lookupLexical(sc, el.tokSym(a1.mainToken(NodeId(base))));
          if (e.kind != elab::Entity::Object || !ins.segs.count(e.id)) continue;
          ins.gateLower[e.id].push_back(def);
          for (uint32_t pos = 0; pos < std::max(count, 1u); ++pos) {
            std::string name = count ? gname + "[" + std::to_string(left <= right ? left + pos : left - pos) + "]" : gname;
            ins.lowerOf[e.id].push_back(ins.edges.size());
            ins.edges.push_back(Inserter::Edge{kNone32, e.id, sc, terms[k], roles[k].first, roles[k].second, name, def, pos, count, base != terms[k], g});
          }
        }
      }
    }
  }
  const elab::ObjectsByScope objectsOf(d);
  for (uint32_t top : d.topScopes) ins.resolveScope(el, objectsOf, top);
  if (c.diags.hasErrors()) return;
  // Detail mode (7.4.4.2): a continuous discipline goes down again into the undeclared
  // nets below, where they are not driven by a declared discrete port.
  if (ins.detail) {
    for (bool changed = true; changed;) {
      changed = false;
      for (const Inserter::Edge& e : ins.edges) {
        Inserter::Seg& up = ins.segs[e.upper];
        Inserter::Seg& low = ins.segs[e.lower];
        if (low.declared || low.behavioral || up.disc.empty() || ins.dom(up.disc) != Dom::Cont || low.disc == up.disc) continue;
        if (!low.disc.empty() && ins.dom(low.disc) == Dom::Cont) continue;
        low.disc = up.disc;
        low.resolved = true;
        changed = true;
      }
    }
  }

  // ---- insertion ----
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
  std::map<uint32_t, PartInsert> partInserts;   // edge's actual (a1 node) -> what connects it
  std::map<uint32_t, uint32_t> partStmt;         // ... -> its instance statement (a1 node)
  std::map<std::tuple<uint32_t, uint32_t, const Rule*>, size_t> merged;
  for (size_t ei = 0; ei < ins.edges.size(); ++ei) {
    const Inserter::Edge& e = ins.edges[ei];
    Inserter::Seg low;
    low.disc = ins.lowDisc(e);
    const Inserter::Seg& up = ins.segs[e.upper];
    if (low.disc.empty() || up.disc.empty()) continue;
    Dom dl = ins.dom(low.disc), du = ins.dom(up.disc);
    if (dl == Dom::None || du == Dom::None || dl == du) continue;
    std::vector<const Rule*> cand = ins.candidates(low.disc, e.dir, up.disc, true);
    if (cand.empty()) cand = ins.candidates(low.disc, e.dir, up.disc, false);
    bool gate = e.lower == kNone32;
    std::string inst = gate ? e.gateName : std::string(el.symText(d.scopes[e.inst].name));
    uint32_t actualTok = origin[t1.size() > a1.mainToken(NodeId(e.actual)) ? a1.mainToken(NodeId(e.actual)) : 0];
    if (cand.empty()) {
      ins.errorTok(actualTok, std::string("port `") + e.port + "` of instance `" + inst + "` (" + Inserter::dirName(e.dir) + ", discipline `" + low.disc + "`) is on net `" +
                                  std::string(el.symText(d.objects[e.upper].name)) + "` of discipline `" + up.disc + "`: no connect statement names a connect module for them (LRM 7.8.4)");
      continue;
    }
    if (cand.size() > 1) {
      ins.errorTok(actualTok, "port `" + e.port + "` of instance `" + inst + "`: the connect statements of `" + cand[0]->module + "` and `" + cand[1]->module +
                                  "` both match it; the choice is ambiguous (LRM 7.8.4)");
      continue;
    }
    const Rule* r = cand[0];
    uint32_t parent = gate ? e.inst : d.scopes[e.inst].parent;
    // An instance inside a generate block, on a net its module declares: the connect
    // module goes into the module, whose names the generate block sees.
    while (d.scopes[parent].kind != elab::ScopeKind::Module && parent != d.objects[e.upper].scope && d.scopes[parent].parent != kNone32) parent = d.scopes[parent].parent;
    std::string sig(el.symText(d.objects[e.upper].name));
    // Bits of a net; and with `split`, an instance in a generate block (one of its own for each).
    const uint32_t home = gate ? e.inst : d.scopes[e.inst].parent;
    if (e.part || (r->split && d.scopes[home].kind != elab::ScopeKind::Module)) {
      std::string plain = inst.substr(0, inst.find('['));
      const uint32_t width = (gate ? 1 : d.objects[e.lower].width) * std::max(e.arrayCount, 1u);
      partInserts.emplace(e.actual, PartInsert{r, sig + "__" + plain + "__" + e.port, low.disc, width});
      partStmt.emplace(e.actual, e.stmt);
      continue;
    }
    if (r->split) {
      std::string plain;   // an element's name `u[1]` as part of an identifier: `u_1`
      for (char ch : inst)
        if (ch != ']') plain += ch == '[' ? '_' : ch == '-' ? 'm' : ch;
      inserts.push_back(Insert{r, sig + "__" + (e.arrayCount ? plain : inst) + "__" + e.port, low.disc, parent, e.upper, {ei}});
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
    inserts.push_back(Insert{r, sig + "__" + r->module + "__" + (low.disc == "$discrete" ? std::string("discrete") : low.disc), low.disc, parent, e.upper, {ei}});
  }
  // A connect module is placed in the module's text, for all of its instances.
  for (const auto& [obj, tok] : outOfContext) {
    if (std::ranges::none_of(inserts, [&](const Insert& in) { return in.upper == obj; })) continue;
    const elab::Decl& o = d.objects[obj];
    for (uint32_t other = 0; other < d.objects.size(); ++other)
      if (other != obj && d.objects[other].name == o.name && d.objects[other].declTok == o.declTok && ins.dom(ins.segs[other].disc) != ins.dom(ins.segs[obj].disc)) {
        c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(origin[tok])).arg("a connect module in one instance of `" + moduleOf(o.scope) + "` and not in another (its net `" + std::string(el.symText(o.name)) + "` has a continuous discipline in this one only)");
        break;
      }
  }
  if (c.diags.hasErrors()) return;

  // Resolved disciplines of nets that had none: declarations, per module definition.
  std::string synth2;
  Rewriter rw(c.tokens, c.sm, synth2);
  auto lexAll = [&](const std::string& textIn) {   // a few tokens of plain text
    std::vector<Rewriter::Tok> out;
    size_t i = 0;
    while (i < textIn.size()) {
      char ch = textIn[i];
      if (ch == ' ') {
        ++i;
        continue;
      }
      size_t j = i;
      if (ch == '\\') {   // escaped identifier: up to white space
        while (j < textIn.size() && textIn[j] != ' ') ++j;
        out.push_back(rw.ident(textIn.substr(i, j - i)));
      } else if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
        while (j < textIn.size() && (std::isalnum(static_cast<unsigned char>(textIn[j])) || textIn[j] == '_' || textIn[j] == '$')) ++j;
        std::string w = textIn.substr(i, j - i);
        out.push_back(w == "wire" ? rw.kw(TK::KwWire) : rw.ident(w));
      } else if (std::isdigit(static_cast<unsigned char>(ch)) || ch == '"') {
        // parameter values: copied as the original text, re-lexed by kind
        if (ch == '"') {
          ++j;
          while (j < textIn.size() && textIn[j] != '"') ++j;
          ++j;
          out.push_back(rw.tok(TK::StringLiteral, textIn.substr(i, j - i)));
        } else {
          bool real = false;
          while (j < textIn.size() && (std::isalnum(static_cast<unsigned char>(textIn[j])) || textIn[j] == '.' ||
                                       ((textIn[j] == '-' || textIn[j] == '+') && (textIn[j - 1] == 'e' || textIn[j - 1] == 'E')))) {
            if (!std::isdigit(static_cast<unsigned char>(textIn[j]))) real = true;
            ++j;
          }
          out.push_back(rw.tok(real ? TK::RealLiteral : TK::IntLiteral, textIn.substr(i, j - i)));
        }
      } else {
        TK k = ch == '(' ? TK::LParen : ch == ')' ? TK::RParen : ch == ';' ? TK::Semi : ch == ',' ? TK::Comma : ch == '.' ? TK::Dot : ch == '#' ? TK::Hash : ch == '[' ? TK::LBracket : ch == ']' ? TK::RBracket : ch == ':' ? TK::Colon : ch == '-' ? TK::Minus : TK::Plus;
        out.push_back(rw.punct(k));
        j = i + 1;
      }
      i = j;
    }
    return out;
  };
  auto append = [](std::vector<Rewriter::Tok>& to, const std::vector<Rewriter::Tok>& with) { to.insert(to.end(), with.begin(), with.end()); };
  // `[w-1:0] `, or nothing for one bit.
  auto widthText = [](uint32_t w) { return w > 1 ? "[" + std::to_string(w - 1) + ":0] " : std::string(); };
  auto lowNet = [&](const std::string& lowDiscName, uint32_t w, const std::string& net) {
    return lexAll((lowDiscName == "$discrete" ? std::string("wire") : ins.spell(lowDiscName)) + " " + widthText(w) + net + ";");
  };
  // `CM #(...) name [w-1:0] (.low(net), .up(<up>));`: the side of the port's domain is `low`.
  auto connectInstance = [&](const Rule& r, const std::string& name, uint32_t w, const std::string& lowDiscName, const std::string& net, const std::vector<Rewriter::Tok>& up) {
    const bool lowCont = ins.dom(lowDiscName) == Dom::Cont;
    const CmPort& lowSide = lowCont ? r.cont : r.disc;
    const CmPort& upSide = lowCont ? r.disc : r.cont;
    std::vector<Rewriter::Tok> t = lexAll(r.module + " ");
    if (r.params) {   // the connect statement's `#(...)`, as written
      uint32_t open = c.ast.firstToken(NodeId(r.params));
      while (open > 0 && c.tokens.kind(open) != TK::Hash) --open;
      int depth = 0;
      for (uint32_t k = open; k < c.tokens.size(); ++k) {
        t.push_back(rw.orig(k));
        if (c.tokens.kind(k) == TK::LParen) ++depth;
        else if (c.tokens.kind(k) == TK::RParen && --depth == 0) break;
      }
    }
    append(t, lexAll(name + " " + widthText(w) + "(." + lowSide.name + "(" + net + "), ." + upSide.name + "("));
    append(t, up);
    append(t, lexAll("));"));
    return t;
  };
  struct ModEdits {
    std::vector<Rewriter::Tok> decls;     // after the header
    std::vector<Rewriter::Tok> items;     // before endmodule
  };
  std::map<uint32_t, ModEdits> byModule;   // original Module node -> edits
  std::map<uint32_t, std::string> actualRepl;   // original token of an actual -> new net
  // ... of a scalar net on an array of instances: the net of each element, from the left bound
  // (empty: the element keeps the original net).
  std::map<uint32_t, std::vector<std::string>> elementRepl;
  bool unsupported = false, anyInBlock = false;
  auto defNodeOf = [&](uint32_t scope) -> uint32_t {
    while (scope != kNone32 && d.scopes[scope].kind != elab::ScopeKind::Module) scope = d.scopes[scope].parent;
    return scope == kNone32 ? 0 : d.scopes[scope].defNode;
  };
  // A1 module node -> original module node: by name.
  std::unordered_map<std::string, uint32_t> origModule;
  for (uint32_t it : c.ast.list(NodeId(0))) {
    uint32_t n = ins.unwrap(it);
    if (c.ast.kind(NodeId(n)) == NodeKind::Module) origModule[ins.text(c.ast.mainToken(NodeId(n)))] = n;
  }
  auto origOf = [&](uint32_t a1Module) -> uint32_t {
    auto it = origModule.find(std::string(tokenText(t1, c.sm, a1.mainToken(NodeId(a1Module)))));
    return it == origModule.end() ? 0 : it->second;
  };
  std::set<std::pair<uint32_t, std::string>> declared;   // (module, name)
  // A net a generate block declares: what goes with it stands behind its declaration (an
  // implicit net's: before the first instance on it). The token it goes before, kNone32: none.
  std::set<std::pair<uint32_t, std::string>> inBlocks;   // (that token, name)
  auto blockPlace = [&](uint32_t obj) -> uint32_t {
    const elab::Decl& o = d.objects[obj];
    if (!o.implicit) {
      uint32_t t = o.declTok < origin.size() ? origin[o.declTok] : kNone32;
      while (t != kNone32 && t + 1 < c.tokens.size() && c.tokens.kind(t) != TK::Semi) ++t;
      return t == kNone32 ? t : t + 1;
    }
    uint32_t first = kNone32;
    for (size_t ei : ins.lowerOf[obj])
      if (ins.edges[ei].stmt) first = std::min(first, origin[a1.firstToken(NodeId(ins.edges[ei].stmt))]);
    return first != kNone32 && first > 0 && (c.tokens.kind(first - 1) == TK::Semi || c.tokens.kind(first - 1) == TK::KwBegin || c.tokens.kind(first - 1) == TK::Identifier || c.tokens.kind(first - 1) == TK::KwEnd) ? first : kNone32;
  };
  // `<discipline> [range] <name>;`: the range as the net's declaration has it.
  auto declaration = [&](const std::string& disc, const elab::Decl& o, const std::string& name) {
    std::vector<Rewriter::Tok> t = lexAll(ins.spell(disc) + " ");
    uint32_t from = kNone32, to = kNone32;
    if (o.hasRange && o.declTok < t1.size()) {   // back from the name to the `[` of its declaration
      uint32_t k = o.declTok;
      while (k > 0 && t1.kind(k) != TK::RBracket && t1.kind(k) != TK::Semi) --k;
      if (t1.kind(k) == TK::RBracket) {
        to = origin[k];
        for (int depth = 0; k > 0; --k) {
          if (t1.kind(k) == TK::RBracket) ++depth;
          else if (t1.kind(k) == TK::LBracket && --depth == 0) break;
        }
        from = origin[k];
      }
    }
    if (from != kNone32 && to != kNone32)
      for (uint32_t k = from; k <= to; ++k) t.push_back(rw.orig(k));
    append(t, lexAll(name + ";"));
    return t;
  };
  for (auto& [obj, s] : ins.segs) {
    if (!s.resolved) continue;
    const elab::Decl& o = d.objects[obj];
    uint32_t mod = origOf(defNodeOf(o.scope));
    if (!mod) continue;
    std::string name(el.symText(o.name));
    if (s.disc != "$discrete") c.resolvedNets.insert(Compilation::netKey(c.strings.intern(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(mod)))), o.name));
    if (d.scopes[o.scope].kind != elab::ScopeKind::Module) {
      const uint32_t at = s.disc == "$discrete" ? kNone32 : blockPlace(obj);
      if (at != kNone32 && inBlocks.insert({at, name}).second) rw.insertBefore(at, declaration(s.disc, o, name));
      continue;
    }
    if (s.disc == "$discrete" || !declared.insert({mod, name}).second) continue;
    if (const uint32_t at = o.implicit || !o.hasRange ? kNone32 : blockPlace(obj); at != kNone32) rw.insertBefore(at, declaration(s.disc, o, name)), anyInBlock = true;   // its range may name parameters
    else append(byModule[mod].decls, declaration(s.disc, o, name));
  }
  for (const Insert& in : inserts) {
    std::string net = in.name + "$n";
    std::string sig(el.symText(d.objects[in.upper].name));
    const uint32_t w = d.objects[in.upper].width;   // a vector: a connect module per bit
    if (d.scopes[in.parentScope].kind != elab::ScopeKind::Module) {   // a net of a generate block: beside it
      const uint32_t at = blockPlace(in.upper);
      if (at == kNone32) {
        unsupported = true;
        continue;
      }
      if (!inBlocks.insert({at, in.name}).second) continue;   // another iteration or instance made it already
      std::vector<Rewriter::Tok> with = lowNet(in.lowDisc, w, net);
      append(with, connectInstance(*in.rule, in.name, w, in.lowDisc, net, lexAll(sig)));
      rw.insertBefore(at, with);
      anyInBlock = true;
    } else {
      uint32_t mod = origOf(d.scopes[in.parentScope].defNode);
      if (!mod) continue;
      if (!declared.insert({mod, in.name}).second) continue;   // another instance of the module made it already
      ModEdits& me = byModule[mod];
      append(me.decls, lowNet(in.lowDisc, w, net));
      append(me.items, connectInstance(*in.rule, in.name, w, in.lowDisc, net, lexAll(sig)));
    }
    for (size_t ei : in.edges) {
      uint32_t tok = origin[a1.mainToken(NodeId(ins.edges[ei].actual))];
      if (tok == kNone32) continue;
      const Inserter::Edge& e = ins.edges[ei];
      if (e.arrayCount && !d.objects[e.upper].hasRange) {
        std::vector<std::string>& parts = elementRepl[tok];
        parts.resize(e.arrayCount);
        parts[e.arrayPos] = net;
      } else {
        actualRepl[tok] = net;
      }
    }
  }
  if (unsupported) c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(0)).arg("connect module insertion for a port of an instance in a generate block");
  for (auto it = elementRepl.begin(); it != elementRepl.end();) {   // one net for every element: as a scalar instance's
    bool one = std::ranges::all_of(it->second, [&](const std::string& s) { return s == it->second[0]; });
    if (one) actualRepl[it->first] = it->second[0];
    it = one ? elementRepl.erase(it) : std::next(it);
  }
  if (byModule.empty() && !anyInBlock && inBlocks.empty() && actualRepl.empty() && elementRepl.empty() && partInserts.empty()) return;

  // ---- the rewrite ----
  for (auto& [mod, me] : byModule) {
    // header `;` and `endmodule` of the original module
    uint32_t t = c.ast.mainToken(NodeId(mod));
    int depth = 0;
    for (; t + 1 < c.tokens.size(); ++t) {
      TK k = c.tokens.kind(t);
      if (k == TK::LParen || k == TK::LBracket) ++depth;
      else if (k == TK::RParen || k == TK::RBracket) --depth;
      else if (k == TK::Semi && depth == 0) break;
    }
    uint32_t endTok = t;
    while (endTok + 1 < c.tokens.size() && c.tokens.kind(endTok) != TK::KwEndmodule) ++endTok;
    // the endmodule that closes this module: the first after its last item
    uint32_t last = c.ast.lastToken(NodeId(mod));
    if (last > endTok) {
      endTok = last;
      while (endTok + 1 < c.tokens.size() && c.tokens.kind(endTok) != TK::KwEndmodule) ++endTok;
    }
    rw.insertBefore(t + 1, me.decls);
    rw.insertBefore(endTok, me.items);
  }
  for (auto& [tok, net] : actualRepl) rw.replace(tok, tok, {rw.ident(net)});
  for (auto& [tok, parts] : elementRepl) {   // a concatenation gives each element its bit, the left bound the leftmost (1364 7.1.6)
    std::vector<Rewriter::Tok> with;
    for (const std::string& net : parts) {
      with.push_back(rw.punct(with.empty() ? TK::LBrace : TK::Comma));
      with.push_back(net.empty() ? rw.orig(tok) : rw.ident(net));
    }
    with.push_back(rw.punct(TK::RBrace));
    rw.replace(tok, tok, with);
  }
  if (!partInserts.empty()) {
    std::set<uint32_t> bare;   // instances (original nodes) that are the whole body of a generate construct
    auto body = [&](uint32_t n) {
      if (n && n != kNone32 && (c.ast.kind(NodeId(ins.unwrap(n))) == NodeKind::Instance || c.ast.kind(NodeId(ins.unwrap(n))) == NodeKind::GateInst)) bare.insert(ins.unwrap(n));
    };
    std::unordered_map<uint32_t, uint32_t> byTok;   // main token -> Instance node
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
    std::map<uint32_t, std::vector<Rewriter::Tok>> before;   // Instance (original node) -> what precedes it
    std::set<std::pair<uint32_t, std::string>> made;
    for (auto& [actual, pi] : partInserts) {
      auto stmt = byTok.find(origin[a1.mainToken(NodeId(partStmt[actual]))]);
      uint32_t from = origin[a1.firstToken(NodeId(actual))], to = origin[a1.lastToken(NodeId(actual))];
      if (stmt == byTok.end() || from == kNone32 || to == kNone32) continue;
      int depth = 0;   // the actual ends at the `,` or `)` that closes it
      for (to = from; to + 1 < c.tokens.size(); ++to) {
        const TK k = c.tokens.kind(to);
        if (k == TK::LParen || k == TK::LBracket || k == TK::LBrace) ++depth;
        else if (depth > 0 && (k == TK::RParen || k == TK::RBracket || k == TK::RBrace)) --depth;
        if (depth == 0 && (c.tokens.kind(to + 1) == TK::Comma || c.tokens.kind(to + 1) == TK::RParen)) break;
      }
      std::vector<Rewriter::Tok> up;
      for (uint32_t t = from; t <= to; ++t) up.push_back(rw.orig(t));
      const std::string net = pi.name + "$n";
      rw.replace(from, to, {rw.ident(net)});
      if (!made.insert({stmt->second, net}).second) continue;
      append(before[stmt->second], lowNet(pi.lowDisc, pi.width, net));
      append(before[stmt->second], connectInstance(*pi.rule, pi.name, pi.width, pi.lowDisc, net, up));
    }
    for (auto& [node, toks] : before) {
      uint32_t first = c.ast.firstToken(NodeId(node));
      if (c.ast.kind(NodeId(node)) == NodeKind::GateInst) first = c.ast.mainToken(NodeId(node));
      if (bare.count(node)) {
        rw.insertBefore(first, {rw.kw(TK::KwBegin)});
        uint32_t end = c.ast.mainToken(NodeId(node));
        while (end + 1 < c.tokens.size() && c.tokens.kind(end) != TK::Semi) ++end;
        rw.insertBefore(end + 1, {rw.kw(TK::KwEnd)});
      }
      rw.insertBefore(first, toks);
    }
  }
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  c.tokens = rw.build("<mixed>");
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
}

}  // namespace vams::mixed
