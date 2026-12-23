// The split of a mixed-signal design into its analog and digital programs (see
// include/vams/mixed/mixed.h and docs/notes/mixed.md).
//
// Domains (LRM 7.2, 7.3): a net is continuous when its discipline has the continuous
// domain (or binds natures), discrete otherwise; a variable is continuous when an analog
// block assigns it, discrete when a digital process does (both: an error). An analog
// block reads a discrete object through a cell `<name>$mxd` of the analog program; a
// digital process reads a continuous variable directly (the runner writes it); a digital
// probe `V(a)` becomes the real `mx$v<k>` of the digital program, fed by the analog
// program's `mx$p<k>`; an analog event in a digital event control becomes the named event
// `mx$a<k>`, triggered by the count in `mx$c<k>`; a digital event in an analog event
// control is counted by `mx$n<k>` in the digital program and seen as the flag `mx$f<k>`.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>

#include "mixed_impl.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital.h"
#include "vams/sema/builtins.h"
#include "vams/sema/systasks.h"

namespace vams::mixed {

// ---- the rewriter ---------------------------------------------------------------------------------
TokenStream Rewriter::build(const std::string& name, std::vector<uint32_t>* origin) {
  struct Pending {
    uint32_t outIndex, offset;
  };
  std::vector<Pending> pending;
  TokenStream out;
  out.files = in_.files;
  std::vector<uint32_t> newIndex(in_.size() + 1, 0);
  auto emit = [&](const Tok& t) {
    if (t.synth) {
      pending.push_back(Pending{out.size(), t.v});
      out.toks.push(t.kind, 0u);
    } else {
      out.toks.push(in_.kind(t.v), in_.loc(t.v).raw);
    }
    if (origin) origin->push_back(t.synth ? kNone32 : t.v);
  };
  for (uint32_t t = 0; t < in_.size();) {
    newIndex[t] = out.size();
    if (auto it = ins_.find(t); it != ins_.end())
      for (const Tok& k : it->second) emit(k);
    if (auto it = repl_.find(t); it != repl_.end()) {
      for (const Tok& k : it->second.with) emit(k);
      uint32_t end = std::max(it->second.end, t);
      for (uint32_t u = t + 1; u <= end && u < in_.size(); ++u) newIndex[u] = out.size();
      t = end + 1;
      continue;
    }
    if (in_.kind(t) == TK::Eof && t + 1 == in_.size()) {
      // a trailing Eof stays last, after anything inserted before it
    }
    emit(orig(t));
    ++t;
  }
  newIndex[in_.size()] = out.size();
  if (!synth_.empty() || pending.empty()) {
    FileId f = sm_.addVirtualFile(name, synth_);
    for (const Pending& p : pending) out.toks.at<TokenStream::Loc>(p.outIndex) = sm_.loc(f, p.offset).raw;
  }
  for (TokenStream::Mark m : in_.marks) {
    m.token = newIndex[std::min<uint32_t>(m.token, in_.size())];
    out.marks.push_back(m);
  }
  out.markTexts = in_.markTexts;
  return out;
}

void appendRebased(DiagSink& to, const std::vector<Diagnostic>& ds, const SourceManager& sm, const TokenStream& ts) {
  DiagSink pinned;
  pinned.append(ds);
  pinned.pinSpans(DiagContext{sm, &ts});
  to.append(pinned.all());
}

namespace {

// ---- what the analysis knows of a module ---------------------------------------------------------
enum class Domain : uint8_t { None, Continuous, Discrete };

struct DeclInfo {
  enum Kind : uint8_t { Net, Var, Event, Param, Genvar, Branch } kind = Net;
  TK type = TK::KwWire;          // Var: reg, integer, real, time, realtime, string
  bool vector = false, array = false;
  std::string discipline;
  bool port = false;
  bool assignedA = false, assignedD = false, readA = false, readD = false;
  bool assignedAFree = false;    // assigned by an analog block outside any analog event statement
  bool digitalEvent = false;     // a digital event control waits on it (7.3.6.1: an A2D event per assignment)
  uint32_t wrealRange = 0;       // the Range of a vector of wreal, 0: none
  bool mergedWreal = false;      // a `wire` or `tri` joined to a wreal port: it is a wreal (LRM 3.7:1001)
  uint32_t node = 0;             // the declaration item
  uint32_t tok = 0;              // the name's token
  uint32_t assignTokA = 0, assignTokD = 0;   // the first assignment in each context (0: none, or in the declaration)
  uint32_t scope = 0;            // the generate block that declares it (ModuleInfo::Leaf::scope), 0: the module
  uint32_t netDeclTok = 0;       // the main token of its net declaration (`wire p;`), if any
};

struct DigitalEventUse {         // a digital event in an analog event control
  std::vector<uint32_t> items;   // EventExpr nodes (posedge d, d, named event)
};

struct ModuleInfo {
  uint32_t node = 0;
  std::string name;
  bool connectModule = false;
  std::vector<uint32_t> items;            // unwrapped module items
  std::vector<uint32_t> rawItems;         // as listed (Attributed kept)
  std::unordered_map<std::string, DeclInfo> decls;
  bool analog = false, digital = false;   // has analog blocks / digital behaviour
  bool relevantA = false;                 // kept in the analog program
  uint32_t headerSemi = 0, endTok = 0;
  std::vector<std::string> ports;          // in the order of the header
  std::unordered_set<std::string> analogFunctions, digitalFunctions;
  std::unordered_map<std::string, std::vector<bool>> writes;   // task or function -> which arguments it assigns (output, inout)
  struct Leaf {
    uint32_t node, a, b;   // an item inside a generate construct and its tokens
    uint32_t scope = 0;    // the generate block it is in (its node; the item itself where it is written without begin-end), 0: the module's own scope
    bool bare = false;     // the body of a generate construct without begin-end
  };
  std::vector<Leaf> genLeaves;
};

bool isDigitalBehaviour(NodeKind k) {
  switch (k) {
    case NodeKind::InitialBlock:
    case NodeKind::AlwaysBlock:
    case NodeKind::ContinuousAssign:
    case NodeKind::AssignGroup:
    case NodeKind::GateInst:
    case NodeKind::SpecifyBlock:
      return true;
    default:
      return false;
  }
}

struct Splitter {
  Compilation& c;
  const Ast& ast;
  const TokenStream& ts;
  std::shared_ptr<MixedDesign> md = std::make_shared<MixedDesign>();
  Splitter(Compilation& comp) : c(comp), ast(comp.ast), ts(comp.tokens) {}

  std::unordered_map<std::string, Domain> disciplines;
  std::unordered_set<std::string> access;          // access functions of the natures
  std::vector<ModuleInfo> modules;
  std::unordered_map<std::string, size_t> moduleIndex;
  std::unordered_set<std::string> udps, paramsets;
  std::vector<uint32_t> rootItems;

  std::string text(uint32_t tok) const { return std::string(tokenText(ts, c.sm, tok)); }
  NodeKind kind(uint32_t n) const { return ast.kind(NodeId(n)); }
  uint32_t mainTok(uint32_t n) const { return ast.mainToken(NodeId(n)); }
  uint32_t lhs(uint32_t n) const { return ast.lhs(NodeId(n)); }
  uint32_t rhs(uint32_t n) const { return ast.rhs(NodeId(n)); }
  std::span<const uint32_t> list(uint32_t n) const { return ast.list(NodeId(n)); }
  uint32_t unwrap(uint32_t n) const {
    while (n && kind(n) == NodeKind::Attributed) n = rhs(n);
    return n;
  }
  DiagSink::Builder report(DiagId id, uint32_t node) { return c.diags.report(id, tokenSpan(ast, NodeId(node))); }

  static bool opens(TK k) { return k == TK::LParen || k == TK::LBracket || k == TK::LBrace; }
  static bool closes(TK k) { return k == TK::RParen || k == TK::RBracket || k == TK::RBrace; }
  uint32_t matching(uint32_t t) const {   // t at an opener
    int depth = 0;
    for (; t + 1 < ts.size(); ++t) {
      if (opens(ts.kind(t))) ++depth;
      else if (closes(ts.kind(t)) && --depth == 0) return t;
    }
    return t;
  }
  // The first token of an expression (the size of a sized literal is a token, not a node).
  uint32_t exprStart(uint32_t n) const {
    uint32_t f = ast.firstToken(NodeId(n));
    if (kind(n) == NodeKind::SizedLit) f = std::min(f, lhs(n));
    if (kind(n) == NodeKind::Binary || kind(n) == NodeKind::Ternary) f = std::min(f, exprStart(lhs(n)));
    return f;
  }
  // The last token of an expression (closing brackets included).
  uint32_t exprEnd(uint32_t n) const {
    uint32_t first = ast.firstToken(NodeId(n)), last = ast.lastToken(NodeId(n));
    int depth = 0;
    for (uint32_t t = first; t + 1 < ts.size(); ++t) {
      if (opens(ts.kind(t))) ++depth;
      else if (closes(ts.kind(t))) --depth;
      if (t >= last && depth <= 0) return t;
    }
    return last;
  }

  // ---- globals ----
  void readGlobals() {
    for (uint32_t it : list(0)) {
      uint32_t n = unwrap(it);
      rootItems.push_back(it);
      switch (kind(n)) {
        case NodeKind::NatureDecl:
          for (uint32_t a : list(n)) {
            if (kind(a) != NodeKind::NatureAttr) continue;
            if (text(mainTok(a)) == "access" && lhs(a)) access.insert(text(mainTok(lhs(a))));
          }
          break;
        case NodeKind::DisciplineDecl: {
          Domain d = Domain::None;
          bool natures = false;
          for (uint32_t a : list(n)) {
            if (kind(a) != NodeKind::DisciplineItem) continue;
            TK k = ts.kind(mainTok(a));
            if (k == TK::KwDomain) d = ts.kind(lhs(a)) == TK::KwDiscrete ? Domain::Discrete : Domain::Continuous;
            else natures = true;
          }
          if (d == Domain::None && natures) d = Domain::Continuous;
          disciplines[text(mainTok(n))] = d;
          if (std::string t = text(mainTok(n)); t.size() > 1 && t[0] == '\\') disciplines[t.substr(1)] = d;   // `\logic` is `logic` (IEEE 1364 3.7.1)
          break;
        }
        case NodeKind::Module: {
          ModuleInfo m;
          m.node = n;
          m.name = text(mainTok(n));
          m.connectModule = mainTok(n) > 0 && ts.kind(mainTok(n) - 1) == TK::KwConnectmodule;
          moduleIndex[m.name] = modules.size();
          modules.push_back(std::move(m));
          break;
        }
        case NodeKind::Primitive:
          udps.insert(text(mainTok(n)));
          break;
        case NodeKind::Paramset:
          paramsets.insert(text(mainTok(n)));
          break;
        default:
          break;
      }
    }
  }
  Domain domainOf(const std::string& discipline) const {
    auto it = disciplines.find(discipline);
    return it == disciplines.end() ? Domain::None : it->second;
  }
  bool isAccess(uint32_t call) const {
    if (kind(call) != NodeKind::Call) return false;
    if (TK k = ts.kind(mainTok(call)); k == TK::KwPotential || k == TK::KwFlow) return true;   // the generic ones (LRM 5.4.1)
    else if (k != TK::Identifier) return false;
    std::string f = text(mainTok(call));
    return access.count(f) || ((f == "V" || f == "I") && access.empty());
  }
  static bool isAnalogEventFn(const std::string& f) { return f == "cross" || f == "above" || f == "timer" || f == "absdelta"; }

  // ---- declarations of a module ----
  uint32_t declScope = 0;   // the generate block being read (ModuleInfo::Leaf::scope)
  void declare(ModuleInfo& m, uint32_t nameTok, DeclInfo d) {
    std::string name = text(nameTok);
    if (d.node && (kind(d.node) == NodeKind::NetDecl || kind(d.node) == NodeKind::WireDecl)) d.netDeclTok = mainTok(d.node);
    auto it = m.decls.find(name);
    if (it == m.decls.end()) {
      d.scope = declScope;
      d.tok = nameTok;
      m.decls[name] = d;
      return;
    }
    DeclInfo& e = it->second;   // `input d; wire d; ddiscrete d;` and `output q; reg q;`
    if (d.kind != DeclInfo::Param && e.scope == declScope && !e.port && !d.port && d.node != e.node) {
      auto range = [&](const DeclInfo& x, int64_t& left, int64_t& right) {   // -1: not constant, 0: none
        if (!x.node || (kind(x.node) != NodeKind::NetDecl && kind(x.node) != NodeKind::WireDecl)) return -1;
        for (uint32_t ch : list(x.node))
          if (kind(ch) == NodeKind::Range) return boundValue(nullptr, lhs(ch), left) && boundValue(nullptr, rhs(ch), right) ? 1 : -1;
        return 0;
      };
      int64_t l1 = 0, r1 = 0, l2 = 0, r2 = 0;
      const int one = range(e, l1, r1), two = range(d, l2, r2);
      if (one >= 0 && two >= 0 && (one != two || l1 != l2 || r1 != r2))
        c.diags.report(DiagId::SemaRedefinition, DiagSpan::token(nameTok)).arg("net").arg(name).label("declared with another range before").secondary(DiagSpan::token(e.tok), "previous declaration");
    }
    if (d.kind == DeclInfo::Var) {
      e.kind = DeclInfo::Var;
      e.type = d.type;
      e.node = d.node;
    }
    if (!d.discipline.empty()) e.discipline = d.discipline;
    if (d.netDeclTok) e.netDeclTok = d.netDeclTok;
    e.port = e.port || d.port;
    e.vector = e.vector || d.vector;
    e.array = e.array || d.array;
    e.assignedD = e.assignedD || d.assignedD;
    if (d.kind == DeclInfo::Net && e.kind == DeclInfo::Net && d.type != TK::KwWire) e.type = d.type;
  }
  void declareList(ModuleInfo& m, uint32_t n, DeclInfo proto) {
    for (uint32_t ch : list(n)) {
      NodeKind k = kind(ch);
      if (k == NodeKind::Range) proto.vector = true;
      else if (k == NodeKind::Modifier && proto.kind == DeclInfo::Var) {
        TK mk = ts.kind(mainTok(ch));
        if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime || mk == TK::KwRealtime) proto.type = mk;
      }
    }
    for (uint32_t ch : list(n)) {
      NodeKind k = kind(ch);
      if (k == NodeKind::Ident) declare(m, mainTok(ch), proto);
      else if (k == NodeKind::Declarator) {
        DeclInfo d = proto;
        for (uint32_t g : list(ch))
          if (kind(g) == NodeKind::Range) d.array = true;
          else if (proto.kind == DeclInfo::Var && proto.type == TK::KwReg) d.assignedD = true;   // `reg r = v;`: assigned by the digital half (IEEE 1364 6.2.1)
        declare(m, mainTok(ch), d);
      }
    }
  }
  void readDecl(ModuleInfo& m, uint32_t n) {
    DeclInfo d;
    d.node = n;
    switch (kind(n)) {
      case NodeKind::PortDecl: {
        d.kind = DeclInfo::Net;
        d.port = true;
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::Modifier) {
            TK mk = ts.kind(mainTok(ch));
            if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime || mk == TK::KwRealtime) {
              d.kind = DeclInfo::Var;
              d.type = mk;
            } else if (mk == TK::Identifier) {
              d.discipline = text(mainTok(ch));
            }
          }
        declareList(m, n, d);
        break;
      }
      case NodeKind::NetDecl:
        d.kind = DeclInfo::Net;
        d.discipline = text(mainTok(n));
        declareList(m, n, d);
        break;
      case NodeKind::WireDecl: {
        TK k = ts.kind(mainTok(n));
        if (k == TK::KwReg) {
          d.kind = DeclInfo::Var;
          d.type = TK::KwReg;
        } else {
          d.kind = DeclInfo::Net;
          d.type = k;
        }
        for (uint32_t ch : list(n))   // `reg logic r;`, `wire electrical w;` (A.2.1.3)
          if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier) d.discipline = text(mainTok(ch));
        declareList(m, n, d);
        break;
      }
      case NodeKind::VarDecl:
        d.kind = DeclInfo::Var;
        d.type = ts.kind(mainTok(n));
        declareList(m, n, d);
        break;
      case NodeKind::EventDecl:
        d.kind = DeclInfo::Event;
        declareList(m, n, d);
        break;
      case NodeKind::GenvarDecl:
        d.kind = DeclInfo::Genvar;
        declareList(m, n, d);
        break;
      case NodeKind::BranchDecl:
      case NodeKind::BranchArray:
        d.kind = DeclInfo::Branch;
        declare(m, mainTok(n), d);
        break;
      case NodeKind::ParamGroup:
        d.kind = DeclInfo::Param;
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::ParamDecl) declare(m, mainTok(ch), d);
        break;
      default:
        break;
    }
  }

  // ---- walking behaviour ----
  // Local declarations of named blocks shadow module-level names.
  std::vector<std::unordered_set<std::string>> locals;
  bool local(const std::string& name) const {
    for (const auto& s : locals)
      if (s.count(name)) return true;
    return false;
  }
  DeclInfo* find(ModuleInfo& m, uint32_t nameTok) {
    std::string name = text(nameTok);
    if (local(name)) return nullptr;
    auto it = m.decls.find(name);
    return it == m.decls.end() ? nullptr : &it->second;
  }
  // The variable an lvalue names.
  uint32_t lvalueName(uint32_t n) const {
    while (n) {
      switch (kind(n)) {
        case NodeKind::Ident:
          return mainTok(n);
        case NodeKind::Index:
        case NodeKind::RangeSelect:
          n = lhs(n);
          continue;
        default:
          return kNone32;
      }
    }
    return kNone32;
  }
  void lvalues(uint32_t n, std::vector<uint32_t>& out) const {
    if (!n) return;
    if (kind(n) == NodeKind::Concat) {
      for (uint32_t ch : list(n)) lvalues(ch, out);
      return;
    }
    uint32_t t = lvalueName(n);
    if (t != kNone32) out.push_back(t);
  }

  int eventDepth = 0;   // inside an event statement (walk)
  // Inside the statement of an explicit D2A event (`@(posedge d) s` of an analog block):
  // its discrete reads have cells of their own, which hold the values after region 1 of
  // the cycle the event happened in (LRM 8.5.3.6; mixedLinkPlan, sim/mixed_runner.cpp).
  int explicitDepth = 0;
  static constexpr std::string_view kAtEvent = "$1b";
  std::string atEvent() const { return explicitDepth ? std::string(kAtEvent) : std::string(); }
  std::string readName(uint32_t t) const { return text(t) + atEvent(); }
  // A read's name into its declaration's and the suffix of its cells.
  static std::pair<std::string, std::string> splitRead(const std::string& name) {
    return name.ends_with(kAtEvent) ? std::pair(name.substr(0, name.size() - kAtEvent.size()), std::string(kAtEvent)) : std::pair(name, std::string());
  }
  void markAssigned(DeclInfo* d, char ctx, uint32_t tok) {
    if (!d) return;
    (ctx == 'A' ? d->assignedA : d->assignedD) = true;
    if (uint32_t& first = ctx == 'A' ? d->assignTokA : d->assignTokD; first == 0) first = tok;
    if (ctx == 'A' && eventDepth == 0) d->assignedAFree = true;
  }
  // A call assigns its output and inout arguments (LRM 4.7.2.3, IEEE 1364-2005 10.2.2), a
  // system function its seed or its target.
  static bool assignsArgument(const ModuleInfo& m, const std::string& callee, uint32_t index) {
    if (auto w = m.writes.find(callee); w != m.writes.end()) return index < w->second.size() && w->second[index];
    auto is = [&](std::initializer_list<std::string_view> names) { return std::ranges::any_of(names, [&](std::string_view n) { return callee.starts_with(n); }); };
    if (is({"$random", "$arandom", "$dist_", "$rdist_", "$fgets", "$fread", "$swrite", "$sformat"})) return index == 0;
    if (is({"$ferror", "$value$plusargs", "$readmem"})) return index == 1;
    return is({"$fscanf", "$sscanf"}) && index >= 2;
  }
  // Analog context (`ctx` 'A') or digital ('D'): records reads and writes.
  using Visit = std::function<void(uint32_t node)>;
  void walk(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr = nullptr) {
    if (!n) return;
    NodeKind k = kind(n);
    switch (k) {
      case NodeKind::Block:
      case NodeKind::ParBlock: {
        bool named = false;
        std::unordered_set<std::string> names;
        for (uint32_t ch : list(n)) {
          NodeKind ck = kind(unwrap(ch));
          if (ck == NodeKind::Label) named = true;
          if (ck == NodeKind::VarDecl || ck == NodeKind::WireDecl || ck == NodeKind::ParamGroup || ck == NodeKind::EventDecl) {
            for (uint32_t g : list(unwrap(ch)))
              if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator || kind(g) == NodeKind::ParamDecl) names.insert(text(mainTok(g)));
          }
        }
        (void)named;
        locals.push_back(std::move(names));
        for (uint32_t ch : list(n)) {
          uint32_t u = unwrap(ch);
          NodeKind ck = kind(u);
          if (ck == NodeKind::Label || ck == NodeKind::VarDecl || ck == NodeKind::WireDecl || ck == NodeKind::ParamGroup || ck == NodeKind::EventDecl) continue;
          walk(m, u, ctx, onExpr);
        }
        locals.pop_back();
        return;
      }
      case NodeKind::Assign:
      case NodeKind::NonBlockingAssign:
      case NodeKind::ProcAssign:
      case NodeKind::Force: {
        std::vector<uint32_t> targets;
        lvalues(lhs(n), targets);
        for (uint32_t t : targets)
          if (DeclInfo* d = find(m, t)) {
            markAssigned(d, ctx, t);
            if (onExpr && ctx == 'A') (*onExpr)(n);
          }
        // indices of the target are reads
        walkLvalueIndices(m, lhs(n), ctx, onExpr);
        walk(m, rhs(n), ctx, onExpr);
        return;
      }
      case NodeKind::TaskEnable:
        if (onExpr && ctx == 'A') (*onExpr)(n);
        break;
      case NodeKind::Contribution:
        if (ctx == 'A') walk(m, lhs(n), ctx, onExpr);   // in a digital process it is an error (checkDigital), not a probe
        walk(m, rhs(n), ctx, onExpr);
        return;
      case NodeKind::Ident: {
        if (DeclInfo* d = find(m, mainTok(n))) (ctx == 'A' ? d->readA : d->readD) = true;
        if (onExpr) (*onExpr)(n);
        return;
      }
      case NodeKind::Call: {
        if (onExpr) (*onExpr)(n);
        if (isAccess(n)) return;   // the arguments name nets and branches
        uint32_t index = 0;
        for (uint32_t ch : list(n)) {
          if (assignsArgument(m, text(mainTok(n)), index++)) {
            std::vector<uint32_t> targets;
            lvalues(ch, targets);
            for (uint32_t t : targets) markAssigned(find(m, t), ctx, t);
          }
          walk(m, ch, ctx, onExpr);
        }
        return;
      }
      case NodeKind::EventControl:
      case NodeKind::EventExpr:
        if (onExpr) (*onExpr)(n);
        // `@(ev[k])` of a named event array in an analog block waits in the digital half:
        // the digital program reads the index (an A2D value).
        if (ctx == 'A' && kind(n) == NodeKind::EventExpr && lhs(n) && kind(lhs(n)) == NodeKind::Index && kind(lhs(lhs(n))) == NodeKind::Ident)
          if (DeclInfo* d = find(m, mainTok(lhs(lhs(n)))); d && d->kind == DeclInfo::Event) walk(m, rhs(lhs(n)), 'D', nullptr);
        break;
      case NodeKind::EventTrigger:
        if (onExpr) (*onExpr)(n);
        return;
      case NodeKind::Member:
        if (onExpr) (*onExpr)(n);
        return;
      case NodeKind::Binary:
      case NodeKind::Case:
      case NodeKind::Index:
      case NodeKind::RangeSelect:
      case NodeKind::Concat:
        if (onExpr) (*onExpr)(n);
        break;
      case NodeKind::EventStmt: {
        walk(m, lhs(n), ctx, onExpr);
        const bool d2a = ctx == 'A' && lhs(n) && kind(lhs(n)) == NodeKind::EventControl && std::ranges::any_of(list(lhs(n)), [&](uint32_t item) { return digitalEventItem(m, item); });
        ++eventDepth;
        explicitDepth += d2a;
        walk(m, rhs(n), ctx, onExpr);
        explicitDepth -= d2a;
        --eventDepth;
        return;
      }
      default:
        break;
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { walk(m, ch.v, ctx, onExpr); });
  }
  void walkLvalueIndices(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr) {
    if (!n) return;
    switch (kind(n)) {
      case NodeKind::Concat:
        for (uint32_t ch : list(n)) walkLvalueIndices(m, ch, ctx, onExpr);
        return;
      case NodeKind::Index:
        walkLvalueIndices(m, lhs(n), ctx, onExpr);
        walk(m, rhs(n), ctx, onExpr);
        return;
      case NodeKind::RangeSelect:
        walkLvalueIndices(m, lhs(n), ctx, onExpr);
        walk(m, ast.pairFirst(rhs(n)).v, ctx, onExpr);
        walk(m, ast.pairSecond(rhs(n)).v, ctx, onExpr);
        return;
      default:
        return;
    }
  }
  void walkDigitalItem(ModuleInfo& m, uint32_t n, const Visit* onExpr = nullptr) {
    switch (kind(n)) {
      case NodeKind::ContinuousAssign: {
        std::vector<uint32_t> targets;
        lvalues(lhs(n), targets);
        for (uint32_t t : targets)
          if (DeclInfo* d = find(m, t)) d->assignedD = true;
        walk(m, rhs(n), 'D', onExpr);
        return;
      }
      case NodeKind::AssignGroup:
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::ContinuousAssign) walkDigitalItem(m, ch, onExpr);
        return;
      default:
        walk(m, n, 'D', onExpr);
        return;
    }
  }

  bool isDigitalRoutine(uint32_t u) const {   // a task, or a function that is not `analog`
    if (kind(u) != NodeKind::TaskDecl && kind(u) != NodeKind::FunctionDecl) return false;
    for (uint32_t g : list(u))
      if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) return false;
    return true;
  }
  // The body of a digital task or function; its arguments and locals hide the module's names.
  void walkRoutine(ModuleInfo& m, uint32_t u, const Visit* onExpr = nullptr) {
    if (list(u).empty()) return;
    std::unordered_set<std::string> names{text(mainTok(u))};
    for (uint32_t ch : list(u)) {
      const uint32_t g = unwrap(ch);
      if (kind(g) != NodeKind::PortDecl && kind(g) != NodeKind::VarDecl && kind(g) != NodeKind::WireDecl && kind(g) != NodeKind::ParamGroup && kind(g) != NodeKind::EventDecl) continue;
      for (uint32_t x : list(g))
        if (kind(x) == NodeKind::Ident || kind(x) == NodeKind::Declarator || kind(x) == NodeKind::ParamDecl) names.insert(text(mainTok(x)));
    }
    locals.push_back(std::move(names));
    walk(m, list(u).back(), 'D', onExpr);
    locals.pop_back();
  }

  // ---- generate constructs (IEEE 1364 12.4): the items inside them, with their tokens ----
  static bool isGenerate(NodeKind k) {
    return k == NodeKind::GenerateRegion || k == NodeKind::GenIf || k == NodeKind::GenFor || k == NodeKind::GenCase || k == NodeKind::GenBlock;
  }
  void genChildren(std::span<const uint32_t> kids, uint32_t lastB, std::vector<ModuleInfo::Leaf>& out, uint32_t scope) {
    std::vector<uint32_t> items;
    for (uint32_t ch : kids)
      if (kind(unwrap(ch)) != NodeKind::Label) items.push_back(ch);
    for (size_t i = 0; i < items.size(); ++i) {
      uint32_t a = itemFirst(items[i]);
      uint32_t b = i + 1 < items.size() ? itemFirst(items[i + 1]) - 1 : lastB;
      genLeaves(items[i], a, b, out, scope, false);
    }
  }
  // `scope`: the generate block the item is in; `body`: it is the body of a construct.
  void genLeaves(uint32_t n, uint32_t a, uint32_t b, std::vector<ModuleInfo::Leaf>& out, uint32_t scope, bool body) {
    uint32_t u = unwrap(n);
    auto back = [&](TK k) {
      uint32_t t = b;
      while (t > a && ts.kind(t) != k) --t;
      return t;
    };
    switch (kind(u)) {
      case NodeKind::GenerateRegion: genChildren(list(u), back(TK::KwEndgenerate) - 1, out, scope); return;
      case NodeKind::GenBlock: genChildren(list(u), back(TK::KwEnd) - 1, out, u); return;
      case NodeKind::GenIf: {
        uint32_t th = ast.pairFirst(rhs(u)).v, el = ast.pairSecond(rhs(u)).v;
        if (th && th != kNone32) {
          uint32_t tb = b;
          if (el && el != kNone32) {
            tb = ast.firstToken(NodeId(el)) - 1;
            while (tb > a && ts.kind(tb) != TK::KwElse) --tb;
            --tb;
          }
          genLeaves(th, ast.firstToken(NodeId(th)), tb, out, scope, true);
        }
        if (el && el != kNone32) genLeaves(el, ast.firstToken(NodeId(el)), b, out, scope, true);
        return;
      }
      case NodeKind::GenFor: {
        std::span<const uint32_t> kids = list(u);
        if (!kids.empty()) genLeaves(kids.back(), ast.firstToken(NodeId(kids.back())), b, out, scope, true);
        return;
      }
      case NodeKind::GenCase: {
        std::span<const uint32_t> kids = list(u);
        uint32_t endcase = back(TK::KwEndcase);
        for (size_t i = 1; i < kids.size(); ++i) {
          uint32_t ci = kids[i];
          uint32_t cbody = kind(ci) == NodeKind::CaseDefault ? lhs(ci) : (list(ci).empty() ? 0 : list(ci).back());
          if (!cbody) continue;
          uint32_t cb = i + 1 < kids.size() ? ast.firstToken(NodeId(kids[i + 1])) - 1 : endcase - 1;
          genLeaves(cbody, ast.firstToken(NodeId(cbody)), cb, out, scope, true);
        }
        return;
      }
      default:
        out.push_back(ModuleInfo::Leaf{u, a, b, body ? u : scope, body});
        return;
    }
  }

  // ---- the analysis ----
  void analyse(ModuleInfo& m) {
    for (uint32_t ch : list(m.node)) {
      uint32_t u = unwrap(ch);
      NodeKind k = kind(u);
      if (k == NodeKind::ParamPortList) {
        for (uint32_t g : list(u)) readDecl(m, unwrap(g));
        continue;
      }
      if (k == NodeKind::PortList) {
        for (uint32_t p : list(u)) {
          uint32_t pu = unwrap(p);
          if (kind(pu) == NodeKind::PortDecl) {
            readDecl(m, pu);
            for (uint32_t ch : list(pu))
              if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) m.ports.push_back(text(mainTok(ch)));
          } else if (kind(pu) == NodeKind::Ident) {
            m.ports.push_back(text(mainTok(pu)));
          } else if (kind(pu) == NodeKind::NamedPort) {
            m.ports.push_back(text(mainTok(pu)));
          } else {
            m.ports.push_back(std::string());
          }
        }
        continue;
      }
      m.rawItems.push_back(ch);
      m.items.push_back(u);
    }
    for (size_t i = 0; i < m.items.size(); ++i)
      if (isGenerate(kind(m.items[i]))) genLeaves(m.rawItems[i], itemFirst(m.rawItems[i]), itemEndRaw(m, i), m.genLeaves, 0, false);
    std::vector<uint32_t> all = m.items;
    std::unordered_map<uint32_t, uint32_t> scopeOf;
    for (const ModuleInfo::Leaf& l : m.genLeaves) {
      all.push_back(l.node);
      scopeOf[l.node] = l.scope;
    }
    for (uint32_t u : all) {
      auto in = scopeOf.find(u);
      declScope = in == scopeOf.end() ? 0 : in->second;
      readDecl(m, u);
      declScope = 0;
      NodeKind k = kind(u);
      if (k == NodeKind::AnalogBlock) m.analog = true;
      if (isDigitalBehaviour(k)) m.digital = true;
      if (k == NodeKind::Instance && udps.count(text(mainTok(u)))) m.digital = true;
      if (k == NodeKind::FunctionDecl || k == NodeKind::TaskDecl) {
        bool analogFn = false;
        for (uint32_t g : list(u))
          if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) analogFn = true;
        if (!analogFn && k == NodeKind::TaskDecl) m.digital = true;
        std::vector<bool>& outs = m.writes[text(mainTok(u))];
        for (uint32_t g : list(u))
          if (kind(unwrap(g)) == NodeKind::PortDecl)
            for (uint32_t arg : list(unwrap(g)))
              if (kind(arg) == NodeKind::Ident || kind(arg) == NodeKind::Declarator) outs.push_back(ts.kind(mainTok(unwrap(g))) != TK::KwInput);
        if (analogFn) m.analogFunctions.insert(text(mainTok(u)));
        else if (k == NodeKind::FunctionDecl) m.digitalFunctions.insert(text(mainTok(u)));
      }
    }
    for (uint32_t u : all) {
      if (kind(u) == NodeKind::AnalogBlock) walk(m, lhs(u), 'A');
      else if (isDigitalBehaviour(kind(u))) walkDigitalItem(m, u);
      else if ((kind(u) == NodeKind::TaskDecl || kind(u) == NodeKind::FunctionDecl) && !list(u).empty()) {
        bool analogFn = false;   // a digital task or function: what its body assigns, the digital half assigns
        for (uint32_t g : list(u))
          if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) analogFn = true;
        if (!analogFn) walkRoutine(m, u);
      }
    }
    // The header ends at its `;`; the module at `endmodule`.
    uint32_t t = mainTok(m.node);
    int depth = 0;
    for (; t + 1 < ts.size(); ++t) {
      if (opens(ts.kind(t))) ++depth;
      else if (closes(ts.kind(t))) --depth;
      else if (ts.kind(t) == TK::Semi && depth == 0) break;
    }
    m.headerSemi = t;
    uint32_t from = m.items.empty() ? t : std::max(t, exprEnd(m.items.back()));
    if (!m.items.empty()) from = std::max(from, ast.lastToken(NodeId(m.items.back())));
    for (t = from; t + 1 < ts.size() && ts.kind(t) != TK::KwEndmodule; ++t) {
    }
    m.endTok = t;
  }
  // `wreal [1:0] v;` (A.2.1.3): for the analog half an array of real values, for the digital
  // one a net of 64 bits for each.
  void wrealVector(DeclInfo& d) const {
    if (!d.vector || !isWreal(d)) return;
    d.wrealRange = rangeOf(d);
    d.array = true;
    d.vector = false;
  }
  // The tokens of the dimension an analog cell array of `d` has: of an array `x[1:0]`, of a vector of wreal.
  uint32_t dimensionOf(const DeclInfo& d) const {
    if (const uint32_t r = d.wrealRange) {
      uint32_t t = ast.firstToken(NodeId(r));
      while (t > 0 && ts.kind(t) != TK::LBracket) --t;
      return t;
    }
    return d.array && d.tok ? d.tok + 1 : 0;
  }
  // The first token of a module item: a task, function, branch or alias declaration starts at
  // its keyword (`task`, `analog function`, `branch`, ...), which its node's tokens may not include.
  uint32_t itemFirst(uint32_t raw) const {
    uint32_t first = ast.firstToken(NodeId(raw));
    NodeKind k = kind(raw);
    if (k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl) {
      uint32_t t = first;
      while (t > 0 && first - t < 4 && ts.kind(t) != TK::KwTask && ts.kind(t) != TK::KwFunction) --t;
      if (ts.kind(t) == TK::KwTask || ts.kind(t) == TK::KwFunction) first = t > 0 && ts.kind(t - 1) == TK::KwAnalog ? t - 1 : t;
    }
    if (k == NodeKind::BranchDecl || k == NodeKind::BranchArray || k == NodeKind::AliasParam) {
      if (const uint32_t name = mainTok(raw); name > 0 && ts.kind(name - 1) == TK::Comma) return name - 1;   // a later name of `branch (p, n) a, b;`
      const TK keyword = k == NodeKind::AliasParam ? TK::KwAliasparam : TK::KwBranch;
      for (uint32_t t = first; t > 0 && ts.kind(t) != TK::Semi; --t)
        if (ts.kind(t) == keyword) return t;
    }
    return first;
  }
  uint32_t itemEndRaw(const ModuleInfo& m, size_t i) const {   // before m.endTok is known
    if (i + 1 < m.rawItems.size()) return itemFirst(m.rawItems[i + 1]) - 1;
    uint32_t t = ast.lastToken(NodeId(m.rawItems[i]));
    while (t + 1 < ts.size() && ts.kind(t) != TK::KwEndmodule) ++t;
    return t - 1;
  }
  uint32_t itemEnd(const ModuleInfo& m, size_t i) const {
    if (i + 1 < m.rawItems.size()) return itemFirst(m.rawItems[i + 1]) - 1;
    return m.endTok - 1;
  }

  // A real-valued net (LRM 3.7): `wreal` is no discipline of the design.
  bool isWreal(const DeclInfo& d) const { return d.kind == DeclInfo::Net && d.discipline == "wreal" && !disciplines.count("wreal"); }
  // A net declared without a discipline takes the `default_discipline in force (Verilog-AMS 10.2).
  Domain netDomain(const DeclInfo& d) const {
    if (!d.discipline.empty()) return domainOf(d.discipline);
    if (d.kind != DeclInfo::Net || d.tok == 0) return Domain::None;
    std::string_view netType;   // the keyword of its net declaration (`wire p;`, `tri q;`), if any
    if (d.netDeclTok && isKeyword(ts.kind(d.netDeclTok))) netType = kTokenInfo[static_cast<size_t>(ts.kind(d.netDeclTok))].spelling;
    std::string def = defaultDisciplineAt(ts, d.tok, netType);
    return def.empty() ? Domain::None : domainOf(def);
  }
  // A variable that a digital process assigns, or a net that is not continuous: what an
  // analog block reads of it is a digital value.
  bool discreteRead(const DeclInfo& d) const {
    // A reg is a variable of the digital half also where no process assigns it (x, read 0).
    if (d.kind == DeclInfo::Var) return d.assignedD || (d.type == TK::KwReg && !d.assignedA);
    if (d.kind == DeclInfo::Net) return netDomain(d) != Domain::Continuous;
    return false;
  }

  // ---- legality (VA14xx) ----
  void rule(uint32_t node, const std::string& msg, const std::string& label = "") {
    if (label.empty()) report(DiagId::MixedRule, node).arg(msg);
    else report(DiagId::MixedRule, node).arg(msg).label(label);
  }
  bool continuousNet(ModuleInfo& m, uint32_t n) {
    uint32_t t = lvalueName(n);
    if (t == kNone32) return false;
    DeclInfo* d = find(m, t);
    return d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous;
  }
  static bool scaled(std::string_view t) {
    if (t.empty()) return false;
    char last = t.back();
    return std::string_view("TGMKkmunpfa").find(last) != std::string_view::npos && t.find('\'') == std::string_view::npos && t[0] >= '0' && t[0] <= '9';
  }
  // A delay of the digital context: a number with a scale factor is a real of the analog
  // context (LRM 2.6.2).
  void checkDelay(uint32_t n) {
    if (!n) return;
    for (uint32_t t = ast.firstToken(NodeId(n)), e = exprEnd(n); t <= e && t < ts.size(); ++t)
      if ((ts.kind(t) == TK::RealLiteral || ts.kind(t) == TK::IntLiteral) && scaled(text(t)))
        c.diags.report(DiagId::MixedRule, DiagSpan::token(t)).arg("a number with a scale factor (`" + text(t) + "`) is a real of the analog context; a delay of the digital context takes a plain number (LRM 2.6.2)");
  }
  void checkDigital(ModuleInfo& m, uint32_t n, bool inEvent) {
    if (!n) return;
    NodeKind k = kind(n);
    switch (k) {
      case NodeKind::Contribution:
        rule(n, "a contribution statement belongs to an analog block, not to a digital process (LRM 7.3)");
        return;
      case NodeKind::Delay:
        checkDelay(n);
        return;
      case NodeKind::DelayStmt:
        checkDelay(lhs(n));
        checkDigital(m, rhs(n), false);
        return;
      case NodeKind::EventControl:
        for (uint32_t item : list(n)) checkDigital(m, item, true);
        return;
      case NodeKind::EventExpr: {
        uint32_t ex = lhs(n);
        if (ex && kind(ex) == NodeKind::Call && isAnalogEventFn(text(mainTok(ex)))) return;   // an analog event: its own rules
        checkDigital(m, ex, true);
        return;
      }
      case NodeKind::Ident:
        if (inEvent) {
          DeclInfo* d = find(m, mainTok(n));
          if (d && d->kind == DeclInfo::Var && d->assignedA && !d->assignedAFree) d->digitalEvent = true;
          if (d && d->kind == DeclInfo::Var && d->assignedA && d->assignedAFree)
            rule(n, "a digital event control cannot wait on `" + text(mainTok(n)) + "`, a variable the analog block assigns outside an analog event statement (LRM 7.3.6.1, 8.5.1): use an analog event such as `cross` or `above`");
          else if (d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous)
            rule(n, "a digital event control cannot wait on `" + text(mainTok(n)) + "`, a net of a continuous discipline (LRM 7.3.5): use an analog event such as `cross` or `above`");
        }
        return;
      case NodeKind::Call: {
        std::string f = text(mainTok(n));
        if (inEvent && isAccess(n)) {
          rule(n, "a digital event control cannot wait on the probe `" + f + "(...)` (LRM 7.3.5): use an analog event such as `cross` or `above`");
          return;
        }
        if (isAccess(n)) return;
        if (m.analogFunctions.count(f)) {
          rule(n, "the analog function `" + f + "` can be called only from the analog context (LRM 4.7)");
          return;
        }
        if (ts.kind(mainTok(n)) == TK::Identifier) {
          uint32_t b = findBuiltin(f);
          if (b != kNone32 && (kBuiltins[b].cls == BuiltinClass::AnalogOp || kBuiltins[b].cls == BuiltinClass::Event || kBuiltins[b].cls == BuiltinClass::Noise)) {
            rule(n, "the analog operator `" + f + "` is not allowed in a digital process (LRM 4.5, 7.3)");
            return;
          }
        }
        break;
      }
      case NodeKind::TaskEnable: {
        uint32_t call = lhs(n);
        if (call && kind(call) == NodeKind::Call && ts.kind(mainTok(call)) == TK::SystemIdentifier) {
          checkFormat(call);
          uint32_t t = findSysTask(text(mainTok(call)));
          if (t != kNone32 && kSysTasks[t].context == SysTaskContext::Analog) {
            rule(call, "the system task `" + text(mainTok(call)) + "` is not allowed in a digital process (LRM 9.2, Table 9-1 to 9-17)");
            return;
          }
        }
        break;
      }
      default:
        break;
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { checkDigital(m, ch.v, inEvent); });
  }
  void checkAnalogEventBody(ModuleInfo& m, uint32_t n) {
    if (!n) return;
    if (kind(n) == NodeKind::Contribution) {
      rule(n, "a contribution statement cannot be under an event control (LRM 5.10)");
      return;
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalogEventBody(m, ch.v); });
  }
  int underEvent = 0;
  bool inInitial = false;   // in an analog initial block
  void checkAnalog(ModuleInfo& m, uint32_t n) {
    if (!n) return;
    NodeKind k = kind(n);
    if (k == NodeKind::Block) {   // a named block's declarations hide the module's (as in walk)
      std::unordered_set<std::string> names;
      for (uint32_t ch : list(n)) {
        NodeKind ck = kind(unwrap(ch));
        if (ck == NodeKind::VarDecl || ck == NodeKind::ParamGroup)
          for (uint32_t g : list(unwrap(ch)))
            if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator || kind(g) == NodeKind::ParamDecl) names.insert(text(mainTok(g)));
      }
      locals.push_back(std::move(names));
      ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalog(m, ch.v); });
      locals.pop_back();
      return;
    }
    // LRM 7.3.2: x and z exist in the analog context only as operands of === and !== and
    // as case labels.
    if (k == NodeKind::Binary && (ts.kind(mainTok(n)) == TK::CaseEq || ts.kind(mainTok(n)) == TK::CaseNe)) {
      for (uint32_t op : {lhs(n), rhs(n)})
        if (!fourStateLiteral(op)) checkAnalog(m, op);
      return;
    }
    if (k == NodeKind::CaseItem) {
      std::span<const uint32_t> it = list(n);
      for (size_t j = 0; j < it.size(); ++j)
        if (j + 1 == it.size() || !fourStateLiteral(it[j])) checkAnalog(m, it[j]);
      return;
    }
    if ((k == NodeKind::SizedLit || k == NodeKind::BasedLit) && fourStateLiteral(n)) {
      rule(n, "an x or z value in the analog context is an operand of `===` or `!==` or a case label only (LRM 7.3.2)");
      return;
    }
    if (k == NodeKind::EventTrigger && underEvent == 0)
      rule(n, "an analog block triggers a named event only under an analog event control (LRM 5.10.4)");
    if (k == NodeKind::EventStmt) {
      ++underEvent;
      checkAnalog(m, rhs(n));
      --underEvent;
      bool digitalEvent = false;
      for (uint32_t item : list(lhs(n)))
        if (digitalEventItem(m, item)) digitalEvent = true;
      if (digitalEvent) checkAnalogEventBody(m, rhs(n));
      return;
    }
    if (k == NodeKind::EventStmt) {
      bool digitalEvent = false;
      for (uint32_t item : list(lhs(n)))
        if (digitalEventItem(m, item)) digitalEvent = true;
      if (digitalEvent) checkAnalogEventBody(m, rhs(n));
    }
    if (k == NodeKind::Ident) {
      DeclInfo* d = find(m, mainTok(n));
      if (d && discreteRead(*d) && inInitial)
        rule(n, "an analog initial block reads `" + text(mainTok(n)) + "`, a digital value (LRM 5.2.1: digital values cannot be accessed from the analog initial block)");
      if (d && discreteRead(*d) && d->vector && vectorWidth(*d, &m) > 31)
        rule(n, "the analog context reads `" + text(mainTok(n)) + "`, a discrete bit grouping wider than 31 bits (LRM 7.3.2): select at most 31 bits");
    }
    if (k == NodeKind::Index && kind(lhs(n)) == NodeKind::Ident) {
      DeclInfo* d = find(m, mainTok(lhs(n)));
      if (d && discreteRead(*d)) {
        checkAnalog(m, rhs(n));
        return;   // one bit
      }
    }
    if (k == NodeKind::RangeSelect) {
      uint32_t t = lvalueName(lhs(n));
      DeclInfo* d = t == kNone32 ? nullptr : find(m, t);
      if (d && discreteRead(*d)) {
        int64_t a = 0, b = 0;
        if (constInt(ast.pairFirst(rhs(n)).v, a) && constInt(ast.pairSecond(rhs(n)).v, b)) {
          TK op = ts.kind(mainTok(n));
          int64_t w = op == TK::Colon ? (a > b ? a - b : b - a) + 1 : b;
          if (w > 31) rule(n, "the analog context reads a discrete bit grouping of " + std::to_string(w) + " bits, wider than 31 bits (LRM 7.3.2)");
        }
        return;   // the select itself is checked; its base is read through it
      }
    }
    if (k == NodeKind::Call && isAccess(n)) return;
    switch (k) {
      case NodeKind::ParBlock:
      case NodeKind::Wait:
      case NodeKind::Forever:
      case NodeKind::DelayStmt:
      case NodeKind::ProcAssign:
      case NodeKind::Deassign:
      case NodeKind::Force:
      case NodeKind::Release:   // `disable` is an analog event statement (LRM A.6.4): sema's rule
        rule(n, std::string("a digital statement (`") + std::string(info(k).dumpName) + "`) is not allowed in an analog block (LRM 5.2, Annex C)");
        return;
      case NodeKind::Call:
        if (ts.kind(mainTok(n)) == TK::Identifier && m.digitalFunctions.count(text(mainTok(n)))) {
          rule(n, "the digital function `" + text(mainTok(n)) + "` can be called only from the digital context (LRM 7.3, 10.4)");
          return;
        }
        break;
      case NodeKind::Assign: {
        uint32_t t = lvalueName(lhs(n));
        DeclInfo* d = t == kNone32 ? nullptr : find(m, t);
        if (d && (d->kind == DeclInfo::Net || (d->kind == DeclInfo::Var && (d->type == TK::KwReg || d->type == TK::KwTime))))
          rule(lhs(n), "an analog procedural assignment targets an integer, real or string variable, not `" + text(t) + "` (LRM 5.8, 7.3)");
        break;
      }
      default:
        break;
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalog(m, ch.v); });
  }
  bool constInt(uint32_t n, int64_t& v) const {
    if (!n || kind(n) != NodeKind::IntLit) return false;
    std::string t = text(mainTok(n));
    v = std::strtoll(t.c_str(), nullptr, 10);
    return true;
  }
  // A bound of literals, + - * and parameters of `m` that nothing can override (no instance
  // of the module sets parameters, and the design has no defparam): their defaults.
  bool paramsFixed(const ModuleInfo& m) const {
    for (uint32_t i = 1; i < ast.size(); ++i) {
      NodeKind k = kind(i);
      if (k == NodeKind::Defparam) return false;
      if (k == NodeKind::Instance && text(mainTok(i)) == m.name && lhs(i) && kind(lhs(i)) == NodeKind::ParamAssigns) return false;
    }
    return true;
  }
  bool boundValue(const ModuleInfo* m, uint32_t n, int64_t& v, int depth = 0, bool defaults = false) const {
    if (!n || depth > 32) return false;
    if (constInt(n, v)) return true;
    switch (kind(n)) {
      case NodeKind::Unary:
        if (ts.kind(mainTok(n)) != TK::Minus || !boundValue(m, lhs(n), v, depth + 1, defaults)) return false;
        v = -v;
        return true;
      case NodeKind::Binary: {
        int64_t a = 0, b = 0;
        if (!boundValue(m, lhs(n), a, depth + 1, defaults) || !boundValue(m, rhs(n), b, depth + 1, defaults)) return false;
        TK op = ts.kind(mainTok(n));
        if (op == TK::Plus) v = a + b;
        else if (op == TK::Minus) v = a - b;
        else if (op == TK::Star) v = a * b;
        else return false;
        return true;
      }
      case NodeKind::Ident: {
        if (!m) return false;
        auto it = m->decls.find(text(mainTok(n)));
        if (it == m->decls.end() || it->second.kind != DeclInfo::Param || !it->second.node || (!defaults && !paramsFixed(*m))) return false;
        for (uint32_t ch : list(it->second.node))
          if (kind(ch) == NodeKind::ParamDecl && text(mainTok(ch)) == text(mainTok(n))) return boundValue(m, lhs(ch), v, depth + 1, defaults);
        return false;
      }
      default:
        return false;
    }
  }
  int64_t vectorWidth(const DeclInfo& d, const ModuleInfo* m = nullptr) const {
    // the declaration's first Range with two constant bounds
    if (!d.node) return 0;
    for (uint32_t ch : list(d.node))
      if (kind(ch) == NodeKind::Range) {
        int64_t a = 0, b = 0;
        if (boundValue(m, lhs(ch), a) && boundValue(m, rhs(ch), b)) return (a > b ? a - b : b - a) + 1;
        return 0;
      }
    return d.type == TK::KwInteger ? 32 : 0;
  }
  // IEEE 1364-2005 A.3.2: a pullup takes a 1-side strength, a pulldown a 0-side one.
  // EXTEND: these three are rules of the digital elaborator (src/elab); checked here until it has them.
  void checkPullStrength(uint32_t gate) {
    TK g = ts.kind(mainTok(gate));
    if (g != TK::KwPullup && g != TK::KwPulldown) return;
    for (uint32_t ch : list(gate)) {
      if (kind(ch) != NodeKind::Strength || lhs(ch) != rhs(ch)) continue;
      TK st = ts.kind(lhs(ch));
      bool zero = st == TK::KwSupply0 || st == TK::KwStrong0 || st == TK::KwPull0 || st == TK::KwWeak0 || st == TK::KwHighz0;
      bool one = st == TK::KwSupply1 || st == TK::KwStrong1 || st == TK::KwPull1 || st == TK::KwWeak1 || st == TK::KwHighz1;
      if ((g == TK::KwPullup && zero) || (g == TK::KwPulldown && one))
        c.diags.report(DiagId::MixedRule, DiagSpan::token(lhs(ch))).arg(std::string("a ") + (g == TK::KwPullup ? "pullup" : "pulldown") + " with a single strength takes a " + (g == TK::KwPullup ? "1" : "0") + "-side strength (IEEE 1364-2005 A.3.2: pullup_strength)");
    }
  }
  // IEEE 1364-2005 14.2.2, 14.3.1: a parallel path (=>) has one source and one destination;
  // a path delay has 1, 2, 3, 6 or 12 values.
  void checkSpecify(uint32_t blk) {
    std::function<void(uint32_t)> visit = [&](uint32_t n) {
      if (!n) return;
      if (kind(n) == NodeKind::PathDecl) {
        if (ts.kind(mainTok(n)) == TK::EqGt) {
          for (uint32_t ch : list(n))
            if (kind(ch) == NodeKind::PathTerms && list(ch).size() > 1)
              rule(ch, "a parallel path (`=>`) connects one source to one destination (IEEE 1364-2005 14.2.2): use `*>` for a full connection");
        }
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::Delay) {
            size_t k = list(ch).size();
            if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12)
              rule(ch, "a path delay has 1, 2, 3, 6 or 12 values, not " + std::to_string(k) + " (IEEE 1364-2005 14.3.1)");
          }
      }
      ast.forEachChild(NodeId(n), [&](NodeId ch) { visit(ch.v); });
    };
    visit(blk);
  }
  void checkInstance(ModuleInfo& m, uint32_t inst) {
    auto mi = moduleIndex.find(text(mainTok(inst)));
    if (mi == moduleIndex.end()) return;
    ModuleInfo& child = modules[mi->second];
    std::vector<uint32_t> bodies;
    uint32_t r = rhs(inst);
    if (r && kind(r) == NodeKind::InstanceBodies) {
      for (uint32_t b : list(r)) bodies.push_back(b);
    } else if (r) {
      bodies.push_back(r);
    }
    for (uint32_t body : bodies) {
      size_t pos = 0;
      for (uint32_t conn : list(body)) {
        if (kind(conn) == NodeKind::Range) continue;
        std::string port;
        uint32_t e = conn;
        if (kind(conn) == NodeKind::PortConn) {
          port = text(mainTok(conn));
          e = lhs(conn);
        } else if (pos < child.ports.size()) {
          port = child.ports[pos];
        }
        ++pos;
        if (!e || kind(e) == NodeKind::EmptyArg || port.empty()) continue;
        auto pd = child.decls.find(port);
        // LRM 3.7: a wreal connects to wreal, wire and tri only.
        if (pd != child.decls.end() && pd->second.discipline == "wreal") {
          uint32_t nameTok = lvalueName(e);
          DeclInfo* up = nameTok == kNone32 ? nullptr : find(m, nameTok);
          if (up && up->kind == DeclInfo::Net && up->discipline != "wreal" && up->type != TK::KwWire && up->type != TK::KwTri)
            rule(e, "port `" + port + "` of instance `" + text(mainTok(body)) + "` is a `wreal`; it connects to a `wreal`, `wire` or `tri` net only, not to `" + text(nameTok) + "` (LRM 3.7)");
          else if (up && up->kind == DeclInfo::Net && up->discipline.empty() && up->vector == (pd->second.wrealRange != 0) && !up->port && isWreal(pd->second)) {
            up->discipline = "wreal";   // "the resulting single net will be assigned as wreal"
            up->mergedWreal = true;
            wrealVector(*up);
          }
        }
        if (pd == child.decls.end() || pd->second.kind != DeclInfo::Net || netDomain(pd->second) != Domain::Continuous) continue;
        if (lvalueName(e) != kNone32 || kind(e) == NodeKind::Concat) continue;
        rule(e, "port `" + port + "` of instance `" + text(mainTok(body)) + "` has a continuous discipline: its actual must be a net, not an expression (LRM 6.5.4, 7.3)");
      }
    }
  }
  std::unordered_map<std::string, int> wrealDrivers;   // of a net, or an element of a vector by its index as written
  std::string spelled(uint32_t n) const {
    std::string s;
    for (uint32_t t = ast.firstToken(NodeId(n)), e = exprEnd(n); t <= e; ++t) s += text(t);
    return s;
  }
  // A format string of the digital context with `%r` (LRM 9.4.7, a Verilog-AMS
  // conversion): each consuming conversion needs an argument.
  void checkFormat(uint32_t call) {
    std::span<const uint32_t> args = list(call);
    std::string f = text(mainTok(call));
    size_t first = (f.rfind("$f", 0) == 0 || f.rfind("$s", 0) == 0) ? 1 : 0;   // $fwrite(fd, ...), $swrite(s, ...)
    if (args.size() <= first || kind(args[first]) != NodeKind::StringLit) return;
    std::string fmt = text(mainTok(args[first]));
    size_t consuming = 0;
    bool r = false;
    for (size_t i = 0; i + 1 < fmt.size(); ++i) {
      if (fmt[i] != '%') continue;
      size_t j = i + 1;
      while (j < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[j])) || fmt[j] == '.' || fmt[j] == '-')) ++j;
      if (j >= fmt.size()) break;
      char k = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt[j])));
      if (k == 'r') r = true;
      if (k != '%' && k != 'm' && k != 'l') ++consuming;
      i = j;
    }
    size_t given = args.size() - first - 1;
    if (r && consuming > given)
      rule(call, "the format of `" + f + "` has " + std::to_string(consuming) + " consuming format specifiers but " + std::to_string(given) + " arguments follow it (LRM 9.4.7)");
  }
  void checkPortTypes(uint32_t pd) {
    TK dir = ts.kind(mainTok(pd));
    if (dir == TK::KwOutput) {   // output_variable_type ::= integer | time (A.2.2.1): not real
      for (uint32_t ch : list(pd))
        if (kind(ch) == NodeKind::Modifier && (ts.kind(mainTok(ch)) == TK::KwReal || ts.kind(mainTok(ch)) == TK::KwRealtime))
          c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(ch))).arg("an output port variable is an `integer` or a `time`, not a `" + text(mainTok(ch)) + "` (IEEE 1364-2005 A.2.2.1, LRM A.2.2.1)");
      return;
    }
    for (uint32_t ch : list(pd))
      if (kind(ch) == NodeKind::Modifier) {
        TK mk = ts.kind(mainTok(ch));
        if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime || mk == TK::KwRealtime)
          c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(ch))).arg(std::string("an ") + (dir == TK::KwInput ? "input" : "inout") + " port is a net, not a `" + text(mainTok(ch)) + "` variable (IEEE 1364-2005 12.3.3, LRM 6.5.3)");
      }
  }
  void checkModule(ModuleInfo& m) {
    for (uint32_t ch : list(m.node)) {
      uint32_t u = unwrap(ch);
      if (kind(u) == NodeKind::PortList)
        for (uint32_t p : list(u))
          if (kind(unwrap(p)) == NodeKind::PortDecl) checkPortTypes(unwrap(p));
      if (kind(u) == NodeKind::PortDecl) checkPortTypes(u);
    }
    for (auto& [name, d] : m.decls) {
      if (d.kind == DeclInfo::Var && d.assignedA && d.assignedD)
        c.diags.report(DiagId::MixedBothContexts, DiagSpan::token(d.assignTokA)).arg(name).label("assigned in the analog context here")
            .secondary(DiagSpan::token(d.assignTokD ? d.assignTokD : d.tok), "and in the digital context here");
    }
    std::vector<uint32_t> all = m.items;   // with the items inside generate constructs
    for (const ModuleInfo::Leaf& l : m.genLeaves) all.push_back(l.node);
    for (uint32_t u : all) {
      NodeKind k = kind(u);
      if (k == NodeKind::AnalogBlock) {
        inInitial = ts.kind(mainTok(u) + 1) == TK::KwInitial;
        checkAnalog(m, lhs(u));
        inInitial = false;
      } else if (k == NodeKind::ContinuousAssign || k == NodeKind::AssignGroup) {
        std::vector<uint32_t> assigns;
        if (k == NodeKind::ContinuousAssign) assigns.push_back(u);
        for (uint32_t ch : k == NodeKind::AssignGroup ? list(u) : std::span<const uint32_t>{}) {
          if (kind(ch) == NodeKind::ContinuousAssign) assigns.push_back(ch);
          else if (kind(ch) == NodeKind::Delay) checkDelay(ch);
        }
        for (uint32_t a : assigns) {
          std::vector<uint32_t> targets;
          lvalues(lhs(a), targets);
          for (uint32_t t : targets)
            if (DeclInfo* d = find(m, t); d && d->discipline == "wreal" && ++wrealDrivers[m.name + "." + text(t) + (d->wrealRange && kind(lhs(a)) == NodeKind::Index ? "[" + spelled(rhs(lhs(a))) + "]" : "")] == 2)
              c.diags.report(DiagId::MixedRule, DiagSpan::token(t)).arg("`" + text(t) + "` is a real-valued net (`wreal`): it has at most one driver (LRM 6.5.3)");
          for (uint32_t t : targets) {
            DeclInfo* d = find(m, t);
            if (d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous)
              c.diags.report(DiagId::MixedRule, DiagSpan::token(t)).arg("a continuous assignment drives `" + text(t) + "`, a net of the continuous discipline `" + d->discipline + "` (LRM 7.3): an analog block drives it with a contribution");
          }
          checkDigital(m, rhs(a), false);
        }
      } else if (k == NodeKind::GateInst) {
        checkPullStrength(u);
        for (uint32_t ch : list(u)) {
          if (kind(ch) == NodeKind::Delay) checkDelay(ch);
          if (kind(ch) != NodeKind::InstanceBody) continue;
          for (uint32_t conn : list(ch))
            if (continuousNet(m, conn) && defaultDisciplineAt(c, mainTok(m.node)).empty())
              rule(conn, "a terminal of the primitive `" + text(mainTok(u)) + "` is connected to `" + text(lvalueName(conn)) + "`, a net of a continuous discipline: a primitive's terminals are discrete, and without a `default_discipline no connect module can be placed (LRM 3.9, 7.8)");
        }
      } else if (k == NodeKind::SpecifyBlock) {
        checkSpecify(u);
        checkDigital(m, u, false);
      } else if (isDigitalBehaviour(k)) {
        checkDigital(m, u, false);
      } else if (k == NodeKind::WireDecl) {
        for (uint32_t ch : list(u))
          if (kind(ch) == NodeKind::Delay) checkDelay(ch);
      } else if (k == NodeKind::Instance) {
        if (lhs(u) && (kind(lhs(u)) == NodeKind::Delay || udps.count(text(mainTok(u))))) checkDelay(lhs(u));
        checkInstance(m, u);
      }
    }
  }

  void analyseAll() {
    readGlobals();
    for (ModuleInfo& m : modules) {
      analyse(m);
      for (auto& [name, d] : m.decls) wrealVector(d);
    }
    for (ModuleInfo& m : modules) {
      checkModule(m);
      if (m.digital) md->digitalBehaviour = true;
    }
    // LRM 7.6, 6.2: a connect module is placed by the insertion phase; a source whose only
    // design elements are connect modules has no module to elaborate.
    bool ordinary = false;
    for (const ModuleInfo& m : modules)
      if (!m.connectModule) ordinary = true;
    if (!modules.empty() && !ordinary)
      c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(modules[0].node))).arg("the source has no module to elaborate: a connect module is instantiated by the connect module insertion phase, never on its own (LRM 7.6, 6.2)");
    // Modules the analog program keeps: analog behaviour or continuous nets, or an instance of one.
    // a module a paramset leads to stays (the flattener selects among the paramsets)
    for (uint32_t it : rootItems) {
      uint32_t n = unwrap(it);
      if (kind(n) != NodeKind::Paramset) continue;
      for (uint32_t ch : list(n))
        if (kind(ch) == NodeKind::Ident) {
          auto mi = moduleIndex.find(text(mainTok(ch)));
          if (mi != moduleIndex.end()) modules[mi->second].relevantA = true;
          break;
        }
    }
    for (ModuleInfo& m : modules) {
      if (m.analog) m.relevantA = true;
      for (auto& [name, d] : m.decls)
        if (d.kind == DeclInfo::Net && netDomain(d) == Domain::Continuous) m.relevantA = true;
    }
    for (bool changed = true; changed;) {
      changed = false;
      for (ModuleInfo& m : modules) {
        if (m.relevantA) continue;
        std::vector<uint32_t> all = m.items;
        for (const ModuleInfo::Leaf& l : m.genLeaves) all.push_back(l.node);
        for (uint32_t u : all)
          if (kind(u) == NodeKind::Instance) {
            std::string target = text(mainTok(u));
            auto it = moduleIndex.find(target);
            if (paramsets.count(target) || (it != moduleIndex.end() && modules[it->second].relevantA)) {
              m.relevantA = changed = true;
              break;
            }
          }
      }
    }
  }

  // ---- the two programs ----
  struct ModuleEdits {
    std::vector<Rewriter::Tok> declsA, declsD;   // declarations after the header
    std::vector<Rewriter::Tok> preA, postA;      // statements at the start / end of the analog behaviour
    std::vector<Rewriter::Tok> processesD;       // items added to the digital program
  };
  // The edits of one scope: the module's own, or a generate block's, whose declarations and
  // statements go into that block (each of its instances has its own cells).
  struct ScopeEdits : ModuleEdits {
    std::unordered_set<std::string> inputs;      // names read through `$mxd`
    std::unordered_set<std::string> events;      // the `$mxe` counters declared
    std::unordered_set<std::string> planeCells;  // the discrete reads compared as four-state values (`$mxa`, `$mxb`)
    std::unordered_set<std::string> unknownCells;   // ... and those whose x and z bits a read checks (`$mxb`)
    std::unordered_set<std::string> selectCells; // the `$mxs` cells of constant selects, and their planes (`$mxsa`, `$mxsb`)
  };
  int linkCounter = 0;   // the k of `mx$p<k>`, `mx$f<k>`, ...
  struct Item {
    uint32_t u, a, b, scope;   // an item, its tokens, the generate block it is in (0: none)
    bool bare;
  };
  std::vector<Item> itemsOf(const ModuleInfo& m) const {   // the items of the module and those inside its generate constructs
    std::vector<Item> out;
    for (size_t i = 0; i < m.items.size(); ++i)
      if (!isGenerate(kind(m.items[i]))) out.push_back(Item{m.items[i], itemFirst(m.rawItems[i]), itemEnd(m, i), 0, false});
    for (const ModuleInfo::Leaf& l : m.genLeaves) out.push_back(Item{l.node, l.a, l.b, l.scope, l.bare});
    return out;
  }
  // `head` at the start of a generate block, `tail` at its end; a body written without
  // begin-end gets them (it may lose its only item).
  void insertInScope(Rewriter& rw, const std::vector<Item>& items, uint32_t scope, const std::vector<Rewriter::Tok>& head, const std::vector<Rewriter::Tok>& tail) {
    uint32_t first = kNone32, last = 0;
    bool bare = false;
    for (const Item& it : items)
      if (it.scope == scope) first = std::min(first, it.a), last = std::max(last, it.b), bare = it.bare;
    if (first == kNone32) return;
    if (bare) rw.insertBefore(first, {rw.kw(TK::KwBegin)});
    rw.insertBefore(first, head);
    rw.insertBefore(last + 1, tail);
    if (bare) rw.insertBefore(last + 1, {rw.kw(TK::KwEnd)});
  }
  std::vector<Rewriter::Tok> analogBlock(Rewriter& rw, const std::vector<Rewriter::Tok>& body) {
    std::vector<Rewriter::Tok> t;
    if (body.empty()) return t;
    t = {rw.kw(TK::KwAnalog), rw.kw(TK::KwBegin)};
    t.insert(t.end(), body.begin(), body.end());
    t.push_back(rw.kw(TK::KwEnd));
    return t;
  }

  void addDecl(Rewriter& rw, std::vector<Rewriter::Tok>& to, TK type, const std::string& name, const char* init = nullptr) {
    to.push_back(rw.kw(type));
    to.push_back(rw.ident(name));
    if (init) {
      to.push_back(rw.punct(TK::Assign));
      to.push_back(rw.intLit(std::atoi(init)));
    }
    to.push_back(rw.punct(TK::Semi));
  }
  // `x = x;` first in the analog behaviour: x is read before it is assigned, so it keeps
  // its value from point to point (a memory variable the runner can read).
  void keep(Rewriter& rw, ModuleEdits& e, const std::string& name) {
    e.preA.push_back(rw.ident(name));
    e.preA.push_back(rw.punct(TK::Assign));
    e.preA.push_back(rw.ident(name));
    e.preA.push_back(rw.punct(TK::Semi));
  }
  // The constant range `[left:right]` of a vector's declaration.
  bool declRange(const DeclInfo& d, int64_t& left, int64_t& right) const {
    if (!d.node) return false;
    for (uint32_t ch : list(unwrap(d.node)))
      if (kind(ch) == NodeKind::Range) return boundValue(nullptr, lhs(ch), left) && boundValue(nullptr, rhs(ch), right);
    return false;
  }
  uint32_t rangeOf(const DeclInfo& d) const {   // the Range of a vector's declaration, 0: none
    if (!d.node || !d.vector) return 0;
    for (uint32_t ch : list(unwrap(d.node)))
      if (kind(ch) == NodeKind::Range) return ch;
    return 0;
  }
  // Whether a range that depends on parameters runs downward with their defaults (mixedLinks checks every instance).
  bool declaredDown(const ModuleInfo& m, uint32_t range) const {
    int64_t left = 0, right = 0;
    const bool known = boundValue(&m, lhs(range), left, 0, true) && boundValue(&m, rhs(range), right, 0, true);
    return !known || left >= right;
  }
  // A vector, an integer or a time whose bits an index can name, with its bounds.
  bool isWord(const DeclInfo& d, int64_t& left, int64_t& right) const {
    if (declRange(d, left, right)) return true;
    if (d.kind != DeclInfo::Var || (d.type != TK::KwInteger && d.type != TK::KwTime)) return false;
    left = d.type == TK::KwTime ? 63 : 31, right = 0;
    return true;
  }
  // The bits of a net or a reg; 0: not known here, or a variable of 32 bits or more.
  int64_t declWidth(const DeclInfo& d) const {
    if (d.array || isWreal(d) || (d.kind == DeclInfo::Var && d.type != TK::KwReg)) return 0;
    if (!d.vector) return 1;
    int64_t left = 0, right = 0;
    return declRange(d, left, right) ? (left > right ? left - right : right - left) + 1 : 0;
  }
  // A cell as a value of `w` bits: `cell[w-1:0]`.
  std::vector<Rewriter::Tok> withWidth(Rewriter& rw, const std::string& cell, int64_t w) {
    std::vector<Rewriter::Tok> t{rw.ident(cell)};
    if (w < 32) t.insert(t.end(), {rw.punct(TK::LBracket), rw.intLit(w - 1), rw.punct(TK::Colon), rw.intLit(0), rw.punct(TK::RBracket)});
    return t;
  }
  void copyRange(Rewriter& rw, std::vector<Rewriter::Tok>& to, uint32_t a, uint32_t b) {
    for (uint32_t t = a; t <= b; ++t) to.push_back(rw.orig(t));
  }
  // The same, for an expression the analog program evaluates for the digital one: a
  // discrete value it reads becomes its D2A cell `name$mxd`.
  void copyRangeD2A(Rewriter& rw, ModuleInfo& m, std::unordered_set<std::string>& inputs, std::vector<Rewriter::Tok>& to, uint32_t a, uint32_t b) {
    for (uint32_t t = a; t <= b; ++t) {
      DeclInfo* d = ts.kind(t) == TK::Identifier && ts.kind(t + 1) != TK::LParen ? find(m, t) : nullptr;
      if (d && discreteRead(*d)) {
        inputs.insert(text(t));
        to.push_back(rw.ident(text(t) + "$mxd"));
      } else {
        to.push_back(rw.orig(t));
      }
    }
  }
  TK varTypeFor(const DeclInfo& d) const {
    if (d.kind == DeclInfo::Var && (d.type == TK::KwReal || d.type == TK::KwRealtime)) return TK::KwReal;
    if (isWreal(d)) return TK::KwReal;
    if (d.kind == DeclInfo::Var && d.type == TK::KwString) return TK::KwString;
    return TK::KwInteger;
  }

  void buildAnalog(Rewriter& rw) {
    for (uint32_t it : rootItems) {
      uint32_t n = unwrap(it);
      if (kind(n) == NodeKind::Primitive) drop(rw, it);
    }
    for (ModuleInfo& m : modules) {
      if (!m.relevantA) {
        dropModule(rw, m);
        continue;
      }
      const std::vector<Item> items = itemsOf(m);
      std::map<uint32_t, ScopeEdits> scopes;
      ScopeEdits& e = scopes[0];
      const Item* firstAnalog = nullptr;   // of the module's own scope
      for (const Item& it : items) {
        const uint32_t u = it.u, a = it.a, b = it.b;
        ScopeEdits& in = scopes[it.scope];
        NodeKind k = kind(u);
        if (isDigitalBehaviour(k) || k == NodeKind::EventDecl || k == NodeKind::TaskDecl) {
          rw.drop(a, b);
          continue;
        }
        if (k == NodeKind::FunctionDecl) {
          bool analogFn = false;
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) analogFn = true;
          if (!analogFn) rw.drop(a, b);
          continue;
        }
        if (k == NodeKind::Instance) {
          std::string target = text(mainTok(u));
          auto mi = moduleIndex.find(target);
          if (udps.count(target) || (mi != moduleIndex.end() && !modules[mi->second].relevantA)) {
            rw.drop(a, b);
            continue;
          }
          blankDigitalConnections(rw, m, u);
          continue;
        }
        if (k == NodeKind::NetDecl && text(mainTok(u)) == "wreal" && !disciplines.count("wreal")) {
          rw.drop(a, b);   // a real-valued net: the analog half reads it through its cell
          continue;
        }
        if (k == NodeKind::WireDecl && ts.kind(mainTok(u)) != TK::KwReg) {
          // `wire y; ddiscrete y;`: for the analog program the discipline declaration is the net
          std::unordered_set<std::string> withDiscipline;
          for (const Item& v : items)
            if (kind(v.u) == NodeKind::NetDecl)
              for (uint32_t g : list(v.u))
                if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) withDiscipline.insert(text(mainTok(g)));
          // The rest becomes `wire names;`: the analog program needs a net for what it
          // connects, not its net type, strength, delay or digital vector.
          uint32_t ownDisc = 0;   // `reg logic r;`: for the analog program the net `logic r;`
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::Identifier) ownDisc = mainTok(g);
          std::vector<Rewriter::Tok> plain{ownDisc ? rw.orig(ownDisc) : rw.kw(TK::KwWire)};
          for (uint32_t g : list(u))
            if ((kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) && !withDiscipline.count(text(mainTok(g)))) {
              if (plain.size() > 1) plain.push_back(rw.punct(TK::Comma));
              plain.push_back(rw.orig(mainTok(g)));
            }
          plain.push_back(rw.punct(TK::Semi));
          rw.replace(a, b, plain.size() > 2 ? plain : std::vector<Rewriter::Tok>{});
          continue;
        }
        if (k == NodeKind::ParamGroup && ts.kind(mainTok(u)) == TK::KwSpecparam) {
          rw.drop(a, b);
          continue;
        }
        if (k == NodeKind::PortDecl) {
          // `output integer o;`, `output reg [3:0] r;` of variables the digital half assigns:
          // for the analog program a port net (what it reads goes through the cells).
          bool variable = false, digitalOnly = true;
          for (uint32_t ch : list(u)) {
            if (kind(ch) == NodeKind::Modifier) {
              TK mk = ts.kind(mainTok(ch));
              if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwTime || mk == TK::KwReal || mk == TK::KwRealtime) variable = true;
            } else if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
              auto d = m.decls.find(text(mainTok(ch)));
              if (d == m.decls.end() || !d->second.assignedD) digitalOnly = false;
            }
          }
          if (variable && digitalOnly) {
            std::vector<Rewriter::Tok> plain{rw.kw(ts.kind(mainTok(u)))};
            for (uint32_t ch : list(u))
              if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
                if (plain.size() > 1) plain.push_back(rw.punct(TK::Comma));
                plain.push_back(rw.orig(mainTok(ch)));
              }
            plain.push_back(rw.punct(TK::Semi));
            rw.replace(a, b, plain);
          }
          continue;
        }
        if (k == NodeKind::VarDecl || (k == NodeKind::WireDecl && ts.kind(mainTok(u)) == TK::KwReg)) {
          // (`output q; reg q;`: q is then an implicit net of the port; `output reg q` stays)
          bool ansi = false;
          for (uint32_t ch : list(u))
            if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::KwOutput) ansi = true;
          dropNames(rw, u, a, b, [&](const std::string& name) {
            auto d = m.decls.find(name);
            return !ansi && d != m.decls.end() && d->second.assignedD;
          });
          continue;
        }
        if (k == NodeKind::AnalogBlock) {
          if (!firstAnalog && it.scope == 0 && ts.kind(mainTok(u) + 1) != TK::KwInitial) firstAnalog = &it;   // not an analog initial block
          rewriteAnalog(rw, m, in, u);
        }
      }
      // Digital probes and analog events of digital processes: evaluated by the analog program.
      for (const Item& it : items)
        if (isDigitalBehaviour(kind(it.u)) || isDigitalRoutine(it.u)) linkDigitalItem(rw, m, scopes[it.scope], it.u);
      for (auto& [scope, in] : scopes) declareCells(rw, m, in);
      // Analog variables read by the digital half are made to keep their value (cells).
      for (auto& [name, d] : m.decls)
        if (d.kind == DeclInfo::Var && d.assignedA && (d.readD || !c.options.vpi.empty())) {   // with a VPI application: any, it may wait for a change
          keep(rw, scopes[d.scope], name);
          md->outputs[m.name].push_back(name);
        }
      // The cells behind the parameters their dimensions may use, before the first analog block.
      uint32_t cellsAt = m.headerSemi + 1;
      for (const Item& it : items) {
        if (it.scope != 0) continue;
        const uint32_t u = unwrap(it.u);
        if (kind(u) == NodeKind::AnalogBlock) break;
        if (kind(u) != NodeKind::ParamGroup) continue;
        uint32_t t = std::max(cellsAt, ast.firstToken(NodeId(u)));
        while (ts.kind(t) != TK::Semi && t + 1 < ts.size()) ++t;
        cellsAt = t + 1;
      }
      rw.insertBefore(cellsAt, e.declsA);
      for (auto& [scope, in] : scopes) {
        digitalAdds[m.name][scope] = {in.declsD, in.processesD};
        if (scope == 0) continue;
        std::vector<Rewriter::Tok> head = in.declsA, pre = analogBlock(rw, in.preA);
        head.insert(head.end(), pre.begin(), pre.end());
        insertInScope(rw, items, scope, head, analogBlock(rw, in.postA));
      }
      if (e.preA.empty() && e.postA.empty()) continue;
      if (!firstAnalog) {   // no analog block: one of its own
        std::vector<Rewriter::Tok> body = e.preA;
        body.insert(body.end(), e.postA.begin(), e.postA.end());
        rw.insertBefore(m.endTok, analogBlock(rw, body));
        continue;
      }
      uint32_t analogTok = ast.firstToken(NodeId(firstAnalog->u));
      while (ts.kind(analogTok) != TK::KwAnalog) ++analogTok;
      std::vector<Rewriter::Tok> pre{rw.kw(TK::KwBegin)};
      pre.insert(pre.end(), e.preA.begin(), e.preA.end());
      rw.insertBefore(analogTok + 1, pre);
      std::vector<Rewriter::Tok> post = e.postA;
      post.push_back(rw.kw(TK::KwEnd));
      rw.insertBefore(firstAnalog->b + 1, post);
    }
  }
  void declareCells(Rewriter& rw, ModuleInfo& m, ScopeEdits& e) {
    for (const std::string& read : e.planeCells) {
      auto [name, at] = splitRead(read);
      addDecl(rw, e.declsA, TK::KwInteger, name + "$mxa" + at);
      e.unknownCells.insert(read);
    }
    for (const std::string& read : e.unknownCells) {
      auto [name, at] = splitRead(read);
      addDecl(rw, e.declsA, TK::KwInteger, name + "$mxb" + at);
    }
    for (const std::string& read : e.inputs) {
      auto [name, at] = splitRead(read);
      // A one-dimensional array: the cell array `name$mxd` with the array's dimension.
      const DeclInfo& di = m.decls[name];
      const uint32_t dimOpen = dimensionOf(di);
      if (dimOpen && ts.kind(dimOpen) == TK::LBracket && ts.kind(matching(dimOpen) + 1) != TK::LBracket) {
        e.declsA.push_back(rw.kw(varTypeFor(di)));
        e.declsA.push_back(rw.ident(name + "$mxd" + at));
        copyRange(rw, e.declsA, dimOpen, matching(dimOpen));
        e.declsA.push_back(rw.punct(TK::Semi));
      } else {
        addDecl(rw, e.declsA, varTypeFor(di), name + "$mxd" + at);
      }
      if (isWreal(m.decls[name])) md->wreals.insert(m.name + "." + name);
    }
  }

  // The first token of a root item: its keyword precedes the name (the main token).
  uint32_t rootStart(uint32_t item) const {
    uint32_t a = ast.firstToken(NodeId(item));
    if (a > 0) switch (ts.kind(a - 1)) {
        case TK::KwModule:
        case TK::KwMacromodule:
        case TK::KwConnectmodule:
        case TK::KwPrimitive:
        case TK::KwNature:
        case TK::KwDiscipline:
        case TK::KwConnectrules:
        case TK::KwParamset:
        case TK::KwConfig:
          --a;
          break;
        default:
          break;
      }
    return a;
  }
  // Drops the names of declaration `u` (tokens a..b) for which `gone` holds, with their
  // commas; the whole declaration when every name goes.
  template <class F>
  void dropNames(Rewriter& rw, uint32_t u, uint32_t a, uint32_t b, F&& goneFn) {
    std::vector<uint32_t> names;
    for (uint32_t ch : list(u))
      if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) names.push_back(ch);
    std::vector<uint8_t> gone(names.size(), 0);
    bool all = !names.empty(), any = false;
    for (size_t j = 0; j < names.size(); ++j) {
      gone[j] = goneFn(text(mainTok(names[j])));
      all = all && gone[j];
      any = any || gone[j];
    }
    if (all) {
      rw.drop(a, b);
      return;
    }
    if (!any) return;
    for (size_t j = 0; j < names.size(); ++j) {
      if (!gone[j]) continue;
      uint32_t from = ast.firstToken(NodeId(names[j])), to = exprEnd(names[j]);
      size_t next = j + 1;
      if (next < names.size()) to = ast.firstToken(NodeId(names[next])) - 1;   // the comma after it
      else {
        size_t prev = j;
        while (prev > 0 && gone[prev - 1]) --prev;
        if (prev > 0) from = exprEnd(names[prev - 1]) + 1;   // the comma before it
      }
      rw.drop(from, to);
    }
  }

  void drop(Rewriter& rw, uint32_t rootItem) {
    size_t i = std::find(rootItems.begin(), rootItems.end(), rootItem) - rootItems.begin();
    uint32_t a = rootStart(rootItem);
    uint32_t b = i + 1 < rootItems.size() ? rootStart(rootItems[i + 1]) - 1 : ts.size() - 2;
    rw.drop(a, b);
  }
  void dropModule(Rewriter& rw, const ModuleInfo& m) {
    for (uint32_t it : rootItems)
      if (unwrap(it) == m.node) {
        uint32_t a = mainTok(m.node) - 1;
        rw.drop(a, m.endTok);
        (void)it;
        return;
      }
  }

  // A net, its bits or a concatenation of such (LRM 6.5.7): what the analog program can connect.
  bool namesNets(const ModuleInfo& m, uint32_t e) const {
    if (kind(e) == NodeKind::Concat) return std::ranges::all_of(list(e), [&](uint32_t part) { return namesNets(m, part); });
    const uint32_t name = lvalueName(e);
    if (name == kNone32) return false;
    auto d = m.decls.find(text(name));
    return d == m.decls.end() || d->second.kind == DeclInfo::Net;   // undeclared: an implicit net
  }

  // In the analog program an instance connects only nets: an expression or a variable
  // there is digital, and the port it connects is read through the digital half.
  void blankDigitalConnections(Rewriter& rw, ModuleInfo& m, uint32_t inst) {
    std::vector<uint32_t> bodies;
    uint32_t r = rhs(inst);
    if (kind(r) == NodeKind::InstanceBodies) {
      for (uint32_t b : list(r)) bodies.push_back(b);
    } else {
      bodies.push_back(r);
    }
    const auto child = moduleIndex.find(text(mainTok(inst)));
    for (uint32_t body : bodies)
      for (size_t pos = 0; uint32_t conn : list(body)) {
        if (kind(conn) == NodeKind::Range) continue;
        const uint32_t e = kind(conn) == NodeKind::PortConn ? lhs(conn) : conn;
        const size_t at = pos++;
        if (!e || kind(e) == NodeKind::EmptyArg) continue;
        bool real = false;   // a real-valued port is no net of the analog program
        if (child != moduleIndex.end()) {
          const ModuleInfo& cm = modules[child->second];
          const std::string port = kind(conn) == NodeKind::PortConn ? text(mainTok(conn)) : at < cm.ports.size() ? cm.ports[at] : std::string();
          if (auto d = cm.decls.find(port); d != cm.decls.end()) real = isWreal(d->second);
        }
        if (!real && namesNets(m, e)) continue;
        rw.drop(ast.firstToken(NodeId(e)), exprEnd(e));
      }
  }

  std::map<std::string, std::string> hierIds;   // reading module and path -> the name of its cells
  std::unordered_set<uint32_t> hierSelected;
  std::unordered_set<uint32_t> countedAssigns;   // statements with their event counters written
  std::unordered_map<std::string, std::unordered_set<std::string>> blockLabels;   // per module: its generate blocks
  // Whether the hierarchical name `n`, read in module m, is a digital object: through
  // instances and generate blocks, from here or from a module above (LRM 6.7). `path` as the
  // digital program spells it.
  bool hierDigital(ModuleInfo& m, uint32_t n, const DeclInfo*& found, std::string& path) {
    std::vector<std::pair<std::string, std::string>> comps;   // name, `[k]`
    for (uint32_t x = n; x;) {
      std::string index;
      if (kind(x) == NodeKind::Index) {
        int64_t k = 0;
        if (!constInt(rhs(x), k)) return false;
        index = "[" + std::to_string(k) + "]";
        x = lhs(x);
      }
      if (kind(x) != NodeKind::Member && kind(x) != NodeKind::Ident && !(kind(x) == NodeKind::Call && text(mainTok(x)) == "$root")) return false;
      comps.insert(comps.begin(), {text(mainTok(x)), index});
      x = kind(x) == NodeKind::Member ? lhs(x) : 0;
    }
    auto labels = [&](const ModuleInfo& of) -> const std::unordered_set<std::string>& {
      auto [it, fresh] = blockLabels.try_emplace(of.name);
      if (fresh) {
        std::function<void(uint32_t)> collect = [&](uint32_t x) {
          if (!x) return;
          if (kind(x) == NodeKind::Label) it->second.insert(text(mainTok(x)));
          if (const NodeKind k = kind(x); k == NodeKind::AnalogBlock || isDigitalBehaviour(k) || k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl) return;
          ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
        };
        for (uint32_t u : of.items) collect(u);
      }
      return it->second;
    };
    auto instanceOf = [&](const ModuleInfo& of, const std::string& name) -> ModuleInfo* {
      ModuleInfo* target = nullptr;
      auto look = [&](uint32_t u) {
        if (kind(u) != NodeKind::Instance) return;
        const uint32_t r = rhs(u);
        auto body = [&](uint32_t b) {
          if (text(mainTok(b)) != name) return;
          if (auto mi = moduleIndex.find(text(mainTok(u))); mi != moduleIndex.end()) target = &modules[mi->second];
        };
        if (kind(r) == NodeKind::InstanceBodies)
          for (uint32_t b : list(r)) body(b);
        else body(r);
      };
      for (uint32_t u : of.items) look(u);
      for (const ModuleInfo::Leaf& l : of.genLeaves) look(l.node);
      return target;
    };
    ModuleInfo* cur = &m;
    const bool rooted = comps.size() > 2 && comps[0].first == "$root";   // `$root.top.u.q` (LRM 6.2.1)
    if (rooted) {
      comps.erase(comps.begin());
      auto top = moduleIndex.find(comps[0].first);
      if (top == moduleIndex.end()) return false;
      cur = &modules[top->second];
      path = "$root." + comps[0].first + ".";
    }
    for (size_t k = rooted ? 1 : 0; k + 1 < comps.size(); ++k) {
      if (labels(*cur).contains(comps[k].first)) {
      } else if (ModuleInfo* below = instanceOf(*cur, comps[k].first)) {
        cur = below;
      } else if (auto top = moduleIndex.find(comps[k].first); k == 0 && top != moduleIndex.end()) {
        cur = &modules[top->second];
      } else {
        return false;
      }
      path += comps[k].first + comps[k].second + ".";
    }
    if (!comps.back().second.empty()) return false;
    path += comps.back().first;
    auto d = cur->decls.find(comps.back().first);
    if (d == cur->decls.end() || !discreteRead(d->second) || d->second.array) return false;
    found = &d->second;
    return true;
  }

  // A read of a discrete value: `$mx$known(<value>, <its x and z bits>)`, an error where a
  // solution uses it with any (LRM 7.3.2).
  std::vector<Rewriter::Tok> known(Rewriter& rw, const std::vector<Rewriter::Tok>& value, const std::string& unknownBits) {
    std::vector<Rewriter::Tok> t{rw.tok(TK::SystemIdentifier, "$mx$known"), rw.punct(TK::LParen)};
    t.insert(t.end(), value.begin(), value.end());
    t.insert(t.end(), {rw.punct(TK::Comma), rw.ident(unknownBits), rw.punct(TK::RParen)});
    return t;
  }
  std::vector<Rewriter::Tok> knownRead(Rewriter& rw, const DeclInfo& d, const std::string& name, std::vector<Rewriter::Tok> value) {
    if (d.array || varTypeFor(d) == TK::KwReal || d.type == TK::KwString) return value;   // a real has no x
    cur->unknownCells.insert(name + atEvent());
    return known(rw, value, name + "$mxb" + atEvent());
  }

  // ---- words of discrete arrays: `r[i]`, `u[i][j]`, `r[i][7:4]`, `r[i][j +: 3]` ----
  struct WordRead {
    DeclInfo* d = nullptr;
    std::string name;
    std::vector<uint32_t> index;   // per dimension of the array
    uint32_t bits = 0;             // the select of the word, if any: an Index or a RangeSelect
  };
  uint32_t dimensions(const DeclInfo& d) const {
    uint32_t n = 0;
    for (uint32_t t = d.tok + 1; ts.kind(t) == TK::LBracket; t = matching(t) + 1) ++n;
    return n;
  }
  bool wordRead(ModuleInfo& m, uint32_t n, WordRead& w) {
    std::vector<uint32_t> chain;   // outermost first
    for (uint32_t x = n; kind(x) == NodeKind::Index || kind(x) == NodeKind::RangeSelect; x = lhs(x)) chain.insert(chain.begin(), x);
    if (chain.empty() || kind(lhs(chain[0])) != NodeKind::Ident) return false;
    w.d = find(m, mainTok(lhs(chain[0])));
    if (!w.d || !w.d->array || !w.d->tok || !discreteRead(*w.d)) return false;
    w.name = text(mainTok(lhs(chain[0])));
    const uint32_t dims = dimensions(*w.d);
    if (!dims || chain.size() < dims || chain.size() > dims + 1) return false;
    for (uint32_t k = 0; k < dims; ++k) {
      if (kind(chain[k]) != NodeKind::Index) return false;
      w.index.push_back(rhs(chain[k]));
    }
    w.bits = chain.size() > dims ? chain[dims] : 0;
    return true;
  }
  // A cell array with the dimensions of the array itself.
  std::string wordCells(Rewriter& rw, const DeclInfo& d, const std::string& cell) {
    const std::string full = cell + atEvent();
    if (cur->selectCells.insert(full).second) {
      const TK type = cell.ends_with("$mxd") ? varTypeFor(d) : TK::KwInteger;
      cur->declsA.insert(cur->declsA.end(), {rw.kw(type), rw.ident(full)});
      uint32_t last = d.tok + 1;
      while (ts.kind(matching(last) + 1) == TK::LBracket) last = matching(last) + 1;
      copyRange(rw, cur->declsA, d.tok + 1, matching(last));
      cur->declsA.push_back(rw.punct(TK::Semi));
    }
    return full;
  }
  // The word becomes `$mx$word(<bits, 0: all>, <value cells>, <their x and z bits>, ..., index...[, offset])`
  // (sema.cpp, mixedWord); the index expressions stay where they are.
  bool rewriteWord(Rewriter& rw, ModuleInfo& m, uint32_t n) {
    WordRead w;
    if (rw.covered(exprStart(n)) || !wordRead(m, n, w)) return false;
    const TK type = varTypeFor(*w.d);
    int64_t left = 0, right = 0, count = 0;
    std::vector<std::string> cells;
    if (type != TK::KwInteger && w.bits) return false;   // no bits in a real or a string: sema reports it
    const bool ranged = w.d->vector || w.d->type == TK::KwTime, known = isWord(*w.d, left, right);
    const int64_t width = !ranged && !(w.d->kind == DeclInfo::Var && w.d->type == TK::KwInteger) ? 1 : known ? (left > right ? left - right : right - left) + 1 : 0;
    const bool down = left >= right;
    std::vector<Rewriter::Tok> before, after;
    if (!w.bits) {
      if (type == TK::KwInteger && width > (w.d->type == TK::KwInteger ? 32 : 31) && w.d->type != TK::KwTime)
        rule(n, "the analog context reads a word of `" + w.name + "`, a discrete bit grouping wider than 31 bits (LRM 7.3.2): select at most 31 bits");
      cells.push_back(wordCells(rw, *w.d, w.name + "$mxd"));
      if (type != TK::KwInteger) {   // a real, a string: the element of the cell array
        for (uint32_t t = exprStart(n); t < exprStart(w.index[0]); ++t)
          if (t == exprStart(n)) rw.replace(t, t, {rw.ident(cells[0])});
        return true;
      }
      cells.push_back(wordCells(rw, *w.d, w.name + "$mxb"));
    } else {
      if (!known && ranged) {
        rule(w.bits, "bits of a word of `" + w.name + "`, whose range depends on a parameter, in an analog block: not supported");
        return true;
      }
      const bool part = kind(w.bits) == NodeKind::RangeSelect;
      int64_t a = 0, b = 0;
      after.push_back(rw.punct(TK::RParen));
      if (part && ts.kind(mainTok(w.bits)) == TK::Colon) {
        if (!constInt(ast.pairFirst(rhs(w.bits)).v, a) || !constInt(ast.pairSecond(rhs(w.bits)).v, b)) return false;
        count = (a > b ? a - b : b - a) + 1;
      } else if (part) {
        if (!constInt(ast.pairSecond(rhs(w.bits)).v, count)) return false;
      } else {
        count = 1;
      }
      if (count < 1 || count > 31) {
        rule(w.bits, "the analog context reads a discrete bit grouping of " + std::to_string(count) + " bits, wider than 31 bits (LRM 7.3.2)");
        return true;
      }
      for (int64_t low = 0; low < width; low += width <= 32 ? 32 : 31) {
        if (width <= 32) {
          cells = {wordCells(rw, *w.d, w.name + "$mxa"), wordCells(rw, *w.d, w.name + "$mxb")};
          break;
        }
        const int64_t high = std::min(low + 30, width - 1);
        const std::string bits = down ? std::to_string(right + high) + "_" + std::to_string(right + low) : std::to_string(right - high) + "_" + std::to_string(right - low);
        cells.push_back(wordCells(rw, *w.d, w.name + "$mxs" + bits));
        cells.push_back(wordCells(rw, *w.d, w.name + "$mxsb" + bits));
      }
      // The offset of the lowest bit: (declared index - right) downward, (right - index) upward.
      const bool upward = !part || ts.kind(mainTok(w.bits)) == TK::PlusColon;
      after.clear();
      if (part && ts.kind(mainTok(w.bits)) == TK::Colon) {
        const int64_t offset = down ? std::min(a, b) - right : right - std::max(a, b);
        after = offset < 0 ? std::vector<Rewriter::Tok>{rw.punct(TK::Minus), rw.intLit(-offset)} : std::vector<Rewriter::Tok>{rw.intLit(offset)};
      } else {
        const int64_t shift = (down ? -right : right) - (down == upward ? 0 : count - 1);
        after = {rw.punct(TK::RParen), rw.punct(shift < 0 ? TK::Minus : TK::Plus), rw.intLit(std::abs(shift))};
      }
    }
    before = {rw.tok(TK::SystemIdentifier, "$mx$word"), rw.punct(TK::LParen), rw.intLit(count)};
    for (const std::string& c2 : cells) before.insert(before.end(), {rw.punct(TK::Comma), rw.ident(c2)});
    before.insert(before.end(), {rw.punct(TK::Comma), rw.punct(TK::LParen)});
    rw.replace(exprStart(n), exprStart(w.index[0]) - 1, before);
    for (size_t k = 0; k + 1 < w.index.size(); ++k) rw.replace(exprEnd(w.index[k]) + 1, exprStart(w.index[k + 1]) - 1, {rw.punct(TK::RParen), rw.punct(TK::Comma), rw.punct(TK::LParen)});
    const uint32_t lastEnd = exprEnd(w.index.back());
    if (!w.bits) {
      rw.replace(lastEnd + 1, exprEnd(n), {rw.punct(TK::RParen), rw.punct(TK::RParen)});
    } else if (kind(w.bits) == NodeKind::RangeSelect && ts.kind(mainTok(w.bits)) == TK::Colon) {
      std::vector<Rewriter::Tok> with{rw.punct(TK::RParen), rw.punct(TK::Comma)};
      with.insert(with.end(), after.begin(), after.end());
      with.push_back(rw.punct(TK::RParen));
      rw.replace(lastEnd + 1, exprEnd(n), with);
    } else {
      const uint32_t at = kind(w.bits) == NodeKind::RangeSelect ? ast.pairFirst(rhs(w.bits)).v : rhs(w.bits);
      rw.replace(lastEnd + 1, exprStart(at) - 1, {rw.punct(TK::RParen), rw.punct(TK::Comma), rw.punct(down ? TK::Plus : TK::Minus), rw.punct(TK::LParen)});
      after.push_back(rw.punct(TK::RParen));
      rw.replace(exprEnd(at) + 1, exprEnd(n), after);
    }
    return true;
  }

  // An analog block: discrete reads become cells; digital events become flags.
  void rewriteAnalog(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t block) {
    cur = &e;
    Visit visit = [&](uint32_t n) {
      NodeKind k = kind(n);
      if ((k == NodeKind::Index || k == NodeKind::RangeSelect) && rewriteWord(rw, m, n)) return;
      if (k == NodeKind::Ident) {
        if (rw.covered(mainTok(n))) return;
        DeclInfo* d = find(m, mainTok(n));
        if (!d || !discreteRead(*d)) return;
        e.inputs.insert(readName(mainTok(n)));
        rw.replace(mainTok(n), mainTok(n), knownRead(rw, *d, text(mainTok(n)), {rw.ident(text(mainTok(n)) + "$mxd" + atEvent())}));
        return;
      }
      if (k == NodeKind::Member) {   // a digital object of another scope
        const DeclInfo* d = nullptr;
        std::string path;
        if (rw.covered(ast.firstToken(NodeId(n))) || !hierDigital(m, n, d, path)) return;
        std::string& id = hierIds[m.name + ":" + path];
        if (id.empty()) {
          id = "mx$h" + std::to_string(md->hierReads.size());
          md->hierReads[id] = path;
        }
        const std::string cell = id + "$mxd" + atEvent(), xz = id + "$mxb" + atEvent();
        const TK type = varTypeFor(*d);
        if (e.selectCells.insert(cell).second) addDecl(rw, e.declsA, type, cell);
        std::vector<Rewriter::Tok> with{rw.ident(cell)};
        if (type != TK::KwReal && !hierSelected.contains(n)) {
          if (e.selectCells.insert(xz).second) addDecl(rw, e.declsA, TK::KwInteger, xz);
          with = known(rw, with, xz);
        }
        rw.replace(exprStart(n), exprEnd(n), with);
        return;
      }
      if ((k == NodeKind::Index || k == NodeKind::RangeSelect) && kind(lhs(n)) == NodeKind::Member) hierSelected.insert(lhs(n));   // bits of the cell itself
      if (k == NodeKind::Assign || k == NodeKind::TaskEnable) {   // 7.3.6.1: each assignment of a variable a digital event control waits on is an event
        std::vector<uint32_t> names;
        if (k == NodeKind::Assign) lvalues(lhs(n), names);
        std::function<void(uint32_t)> arguments = [&](uint32_t x) {   // the variables a call assigns
          if (!x) return;
          if (kind(x) == NodeKind::Call) {
            uint32_t index = 0;
            for (uint32_t ch : list(x))
              if (assignsArgument(m, text(mainTok(x)), index++)) lvalues(ch, names);
          }
          ast.forEachChild(NodeId(x), [&](NodeId ch) { arguments(ch.v); });
        };
        arguments(k == NodeKind::Assign ? rhs(n) : n);
        std::vector<Rewriter::Tok> count;
        for (uint32_t t : names) {
          DeclInfo* d = find(m, t);
          if (d && explicitDepth) md->latched.insert(text(t));
          if (!d || !d->digitalEvent) continue;
          std::string cnt = text(t) + "$ev$mxe";
          if (e.events.insert(cnt).second) addDecl(rw, e.declsA, TK::KwInteger, cnt);
          count.insert(count.end(), {rw.ident(cnt), rw.punct(TK::Assign), rw.ident(cnt), rw.punct(TK::Plus), rw.intLit(1), rw.punct(TK::Semi)});
        }
        const uint32_t from = k == NodeKind::Assign ? exprStart(lhs(n)) : ast.firstToken(NodeId(n));
        uint32_t semi = k == NodeKind::Assign ? exprEnd(rhs(n)) + 1 : from;
        while (k == NodeKind::TaskEnable && semi + 1 < ts.size() && ts.kind(semi) != TK::Semi) ++semi;
        if (!count.empty() && ts.kind(semi) == TK::Semi && countedAssigns.insert(n).second) {
          count.push_back(rw.kw(TK::KwEnd));
          rw.insertBefore(from, {rw.kw(TK::KwBegin)});
          rw.insertBefore(semi + 1, count);
        }
        return;
      }
      if (k == NodeKind::EventControl) rewriteAnalogEvent(rw, m, e, n);
      if (k == NodeKind::Concat)   // an operand is as wide as its declaration: `d$mxd[7:0]`
        for (uint32_t op : list(n)) {
          if (kind(op) != NodeKind::Ident || rw.covered(mainTok(op))) continue;
          DeclInfo* d = find(m, mainTok(op));
          const int64_t w = d && discreteRead(*d) ? declWidth(*d) : 0;
          if (w <= 0 || w >= 32) continue;
          e.inputs.insert(readName(mainTok(op)));
          rw.replace(mainTok(op), mainTok(op), knownRead(rw, *d, text(mainTok(op)), withWidth(rw, text(mainTok(op)) + "$mxd" + atEvent(), w)));
        }
      if ((k == NodeKind::Index || k == NodeKind::RangeSelect) && kind(lhs(n)) == NodeKind::Ident && !rw.covered(mainTok(lhs(n)))) {
        // `r[7:4]`, `r[3]` of a discrete vector: the cell `r$mxs7_4` holds those bits (LRM 7.3.2)
        DeclInfo* d = find(m, mainTok(lhs(n)));
        int64_t a = 0, b = 0;
        bool ok = d && discreteRead(*d) && !d->array;   // an array element: `name$mxd[i]` (buildAnalog)
        if (ok && k == NodeKind::Index) ok = constInt(rhs(n), a), b = a;
        if (ok && k == NodeKind::RangeSelect) ok = ts.kind(mainTok(n)) == TK::Colon && constInt(ast.pairFirst(rhs(n)).v, a) && constInt(ast.pairSecond(rhs(n)).v, b);
        if (ok) {
          std::string cell = text(mainTok(lhs(n))) + "$mxs" + std::to_string(a) + "_" + std::to_string(b) + atEvent();
          if (e.selectCells.insert(cell).second) addDecl(rw, e.declsA, TK::KwInteger, cell);
          const std::string xz = text(mainTok(lhs(n))) + "$mxsb" + std::to_string(a) + "_" + std::to_string(b) + atEvent();
          if (e.selectCells.insert(xz).second) addDecl(rw, e.declsA, TK::KwInteger, xz);
          rw.replace(exprStart(n), exprEnd(n), known(rw, withWidth(rw, cell, (a > b ? a - b : b - a) + 1), xz));
          return;
        }
        // Bits a run-time index names: `$mx$bit(<offset of the lowest from the right bound>, <how
        // many>, <cell>, <its x and z bits>, ...)`, a pair of cells per 31 bits from the right.
        int64_t left = 0, right = 0, count = 1;
        const bool part = k == NodeKind::RangeSelect, fixed = part && ts.kind(mainTok(n)) == TK::Colon;
        const uint32_t range = d ? rangeOf(*d) : 0;
        if (d && discreteRead(*d) && !d->array && range && !declRange(*d, left, right)) {   // a range that depends on a parameter: cells by offset
          const std::string name = text(mainTok(lhs(n)));
          const bool down = declaredDown(m, range);
          const uint32_t first = part ? ast.pairFirst(rhs(n)).v : rhs(n), second = part ? ast.pairSecond(rhs(n)).v : 0;
          std::vector<Rewriter::Tok> head{rw.tok(TK::SystemIdentifier, "$mx$bit"), rw.punct(TK::LParen)}, tail;
          auto copy = [&](std::vector<Rewriter::Tok>& to, uint32_t e) {
            to.push_back(rw.punct(TK::LParen));
            copyRange(rw, to, exprStart(e), exprEnd(e));
            to.push_back(rw.punct(TK::RParen));
          };
          const uint32_t idx = fixed ? second : first;   // stays where it is: it may read discrete values
          if (!down) {   // right - idx
            copy(head, rhs(range));
            head.push_back(rw.punct(TK::Minus));
          }
          head.push_back(rw.punct(TK::LParen));
          tail.push_back(rw.punct(TK::RParen));
          if (down) {   // idx - right
            tail.push_back(rw.punct(TK::Minus));
            copy(tail, rhs(range));
          }
          if (part && !fixed && down != (ts.kind(mainTok(n)) == TK::PlusColon)) {   // the other end of an indexed select: less count - 1
            tail.push_back(rw.punct(TK::Minus));
            copy(tail, second);
            tail.insert(tail.end(), {rw.punct(TK::Plus), rw.intLit(1)});
          }
          tail.push_back(rw.punct(TK::Comma));
          if (!part) tail.push_back(rw.intLit(1));
          else if (!fixed) copy(tail, second);
          else {
            copy(tail, down ? first : second);
            tail.push_back(rw.punct(TK::Minus));
            copy(tail, down ? second : first);
            tail.insert(tail.end(), {rw.punct(TK::Plus), rw.intLit(1)});
          }
          for (const char* plane : {"", "b"}) {   // arrays of cells, 31 bits each: `integer d$mxod[0:(left - right)/31];`
            const std::string cell = name + "$mxo" + plane + (down ? "d" : "u") + atEvent();
            if (e.selectCells.insert(cell).second) {
              e.declsA.insert(e.declsA.end(), {rw.kw(TK::KwInteger), rw.ident(cell), rw.punct(TK::LBracket), rw.intLit(0), rw.punct(TK::Colon), rw.punct(TK::LParen)});
              copy(e.declsA, down ? lhs(range) : rhs(range));
              e.declsA.push_back(rw.punct(TK::Minus));
              copy(e.declsA, down ? rhs(range) : lhs(range));
              e.declsA.insert(e.declsA.end(), {rw.punct(TK::RParen), rw.punct(TK::Slash), rw.intLit(31), rw.punct(TK::RBracket), rw.punct(TK::Semi)});
            }
            tail.insert(tail.end(), {rw.punct(TK::Comma), rw.ident(cell)});
          }
          tail.push_back(rw.punct(TK::RParen));
          rw.replace(mainTok(lhs(n)), exprStart(idx) - 1, head);
          rw.replace(exprEnd(idx) + 1, exprEnd(n), tail);
          return;
        }
        if (d && discreteRead(*d) && !d->array && isWord(*d, left, right) && (!part || (ts.kind(mainTok(n)) != TK::Colon && constInt(ast.pairSecond(rhs(n)).v, count) && count > 0 && count < 32))) {
          const uint32_t idx = part ? ast.pairFirst(rhs(n)).v : rhs(n);
          const std::string name = text(mainTok(lhs(n)));
          const bool down = left >= right, upward = !part || ts.kind(mainTok(n)) == TK::PlusColon;
          const int64_t width = (down ? left - right : right - left) + 1;
          // [left:right] downward: idx - right, less count - 1 for `-:`; upward: right - idx, less count - 1 for `+:`.
          const int64_t shift = (down ? -right : right) - (down == upward ? 0 : count - 1);
          rw.replace(mainTok(lhs(n)), exprStart(idx) - 1, {rw.tok(TK::SystemIdentifier, "$mx$bit"), rw.punct(TK::LParen), rw.punct(down ? TK::Plus : TK::Minus), rw.punct(TK::LParen)});
          std::vector<Rewriter::Tok> with{rw.punct(TK::RParen), rw.punct(shift < 0 ? TK::Minus : TK::Plus), rw.intLit(std::abs(shift)), rw.punct(TK::Comma), rw.intLit(count)};
          auto cells = [&](const std::string& value, const std::string& xz) { with.insert(with.end(), {rw.punct(TK::Comma), rw.ident(value), rw.punct(TK::Comma), rw.ident(xz)}); };
          if (width <= 32) {
            e.planeCells.insert(name + atEvent());   // `$mxa`: right in each bit, whatever the others are
            cells(name + "$mxa" + atEvent(), name + "$mxb" + atEvent());
          } else {
            for (int64_t low = 0; low < width; low += 31) {
              const int64_t high = std::min(low + 30, width - 1);
              const std::string bits = down ? std::to_string(right + high) + "_" + std::to_string(right + low) : std::to_string(right - high) + "_" + std::to_string(right - low);
              const std::string value = name + "$mxs" + bits + atEvent(), xz = name + "$mxsb" + bits + atEvent();
              for (const std::string& cell : {value, xz})
                if (e.selectCells.insert(cell).second) addDecl(rw, e.declsA, TK::KwInteger, cell);
              cells(value, xz);
            }
          }
          with.push_back(rw.punct(TK::RParen));
          rw.replace(exprEnd(idx) + 1, exprEnd(n), with);
        } else if (d && discreteRead(*d) && !d->array) {   // bits of the cell itself
          e.inputs.insert(readName(mainTok(lhs(n))));
          rw.replace(mainTok(lhs(n)), mainTok(lhs(n)), {rw.ident(text(mainTok(lhs(n))) + "$mxd" + atEvent())});
        }
      }
      if (k == NodeKind::Binary) rewriteCaseEquality(rw, m, n);
      if (k == NodeKind::Case) rewriteFourStateCase(rw, m, n);
      if (k == NodeKind::EventTrigger) {   // `-> ev;`: counted in `ev$mxe`, a named event of the digital half (A2D)
        uint32_t name = lvalueName(lhs(n));
        if (name == kNone32 || rw.covered(ast.firstToken(NodeId(n)))) return;
        std::string cnt = text(name) + "$mxe";
        uint32_t a = ast.firstToken(NodeId(n));
        while (a > 0 && ts.kind(a) != TK::Arrow) --a;
        uint32_t b = exprEnd(lhs(n));
        // `-> ev[i];` of an event array (LRM 5.10.4): a counter per element, `ev$mxe[i]`,
        // declared with the event's dimension; the runner triggers that element.
        DeclInfo* d = find(m, name);
        uint32_t tgt = lhs(n);
        uint32_t dimOpen = d && d->array ? d->tok + 1 : 0;
        if (d && d->array && kind(tgt) == NodeKind::Index && kind(lhs(tgt)) == NodeKind::Ident && ts.kind(dimOpen) == TK::LBracket &&
            ts.kind(matching(dimOpen) + 1) != TK::LBracket) {
          if (e.events.insert(cnt).second) {
            e.declsA.push_back(rw.kw(TK::KwInteger));
            e.declsA.push_back(rw.ident(cnt));
            copyRange(rw, e.declsA, dimOpen, matching(dimOpen));
            e.declsA.push_back(rw.punct(TK::Semi));
          }
          std::vector<Rewriter::Tok> idx{rw.punct(TK::LBracket)};
          copyRange(rw, idx, exprStart(rhs(tgt)), exprEnd(rhs(tgt)));
          idx.push_back(rw.punct(TK::RBracket));
          std::vector<Rewriter::Tok> with{rw.ident(cnt)};
          with.insert(with.end(), idx.begin(), idx.end());
          with.push_back(rw.punct(TK::Assign));
          with.push_back(rw.ident(cnt));
          with.insert(with.end(), idx.begin(), idx.end());
          with.push_back(rw.punct(TK::Plus));
          with.push_back(rw.intLit(1));
          rw.replace(a, b, with);
          return;
        }
        if (e.events.insert(cnt).second) addDecl(rw, e.declsA, TK::KwInteger, cnt);
        rw.replace(a, b, {rw.ident(cnt), rw.punct(TK::Assign), rw.ident(cnt), rw.punct(TK::Plus), rw.intLit(1)});
      }
    };
    walk(m, lhs(block), 'A', &visit);
  }
  // ---- four-state values in an analog block (LRM 7.3.2) ----
  // A literal with x or z digits: its two planes (a: 1 or x; b: x or z), or false.
  bool literalPlanes(uint32_t n, int64_t& a, int64_t& b) const {
    if (!n || (kind(n) != NodeKind::SizedLit && kind(n) != NodeKind::BasedLit && kind(n) != NodeKind::IntLit)) return false;
    a = b = 0;
    if (kind(n) == NodeKind::IntLit) {
      a = std::strtoll(text(mainTok(n)).c_str(), nullptr, 10);
      return true;
    }
    std::string t = text(mainTok(n));
    size_t q = t.find('\'');
    if (q == std::string::npos || q + 1 >= t.size()) return false;
    size_t i = q + 1;
    if (i < t.size() && (t[i] == 's' || t[i] == 'S')) ++i;
    char base = static_cast<char>(std::tolower(static_cast<unsigned char>(t[i++])));
    int bits = base == 'b' ? 1 : base == 'o' ? 3 : base == 'h' ? 4 : 0;
    if (bits == 0) {   // decimal: one x or z digit, or a number
      std::string digits = t.substr(i);
      digits.erase(std::remove(digits.begin(), digits.end(), '_'), digits.end());
      while (!digits.empty() && digits[0] == ' ') digits.erase(0, 1);
      if (digits == "x" || digits == "X") return a = b = 0xffffffff, true;
      if (digits == "z" || digits == "Z" || digits == "?") return b = 0xffffffff, true;
      a = std::strtoll(digits.c_str(), nullptr, 10);
      return true;
    }
    for (; i < t.size(); ++i) {
      char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(t[i])));
      if (ch == '_' || ch == ' ') continue;
      int64_t da = 0, db = 0, all = (int64_t(1) << bits) - 1;
      if (ch == 'x') da = db = all;
      else if (ch == 'z' || ch == '?') db = all;
      else da = std::isdigit(static_cast<unsigned char>(ch)) ? ch - '0' : ch - 'a' + 10;
      a = (a << bits) | da;
      b = (b << bits) | db;
    }
    if (kind(n) == NodeKind::SizedLit) {   // the size cuts; an x or z leftmost digit fills up
      int64_t w = std::strtoll(text(lhs(n)).c_str(), nullptr, 10);
      if (w > 0 && w < 63) {
        int64_t mask = (int64_t(1) << w) - 1;
        a &= mask;
        b &= mask;
      }
    }
    return true;
  }
  bool fourStateLiteral(uint32_t n) const {
    int64_t a, b;
    return n && kind(n) != NodeKind::IntLit && literalPlanes(n, a, b) && b != 0;
  }
  // The planes of an operand as tokens: a discrete read is its two cells, a literal two
  // numbers, anything else (copied) its value with a zero b plane.
  void planes(Rewriter& rw, ModuleInfo& m, uint32_t n, std::vector<Rewriter::Tok>& a, std::vector<Rewriter::Tok>& b) {
    int64_t la, lb;
    if (kind(n) == NodeKind::Ident) {
      DeclInfo* d = find(m, mainTok(n));
      if (d && discreteRead(*d)) {
        std::string name = text(mainTok(n)), at = atEvent();
        cur->planeCells.insert(name + at);
        a = {rw.ident(name + "$mxa" + at)};
        b = {rw.ident(name + "$mxb" + at)};
        return;
      }
    }
    if (int64_t first = 0, last = 0; constSelect(m, n, first, last)) {
      const std::string name = text(mainTok(lhs(n))) + "$mxs", at = std::to_string(first) + "_" + std::to_string(last) + atEvent();
      for (const char* plane : {"a", "b"})
        if (cur->selectCells.insert(name + plane + at).second) addDecl(rw, cur->declsA, TK::KwInteger, name + plane + at);
      a = {rw.ident(name + "a" + at)};
      b = {rw.ident(name + "b" + at)};
      return;
    }
    if (WordRead w; wordRead(m, n, w) && varTypeFor(*w.d) == TK::KwInteger) {   // a word of an array, or constant bits of one
      std::string plane = "$mx";
      int64_t first = 0, last = 0;
      bool ok = !w.bits;
      if (w.bits && kind(w.bits) == NodeKind::Index) ok = constInt(rhs(w.bits), first) && (last = first, true);
      else if (w.bits) ok = ts.kind(mainTok(w.bits)) == TK::Colon && constInt(ast.pairFirst(rhs(w.bits)).v, first) && constInt(ast.pairSecond(rhs(w.bits)).v, last);
      if (ok) {
        const std::string bits = w.bits ? std::to_string(first) + "_" + std::to_string(last) : std::string();
        for (const char* which : {"a", "b"}) {
          std::vector<Rewriter::Tok>& to = which[0] == 'a' ? a : b;
          to = {rw.ident(wordCells(rw, *w.d, w.name + (w.bits ? "$mxs" : "$mx") + which + bits))};
          for (uint32_t ix : w.index) {
            to.push_back(rw.punct(TK::LBracket));
            copyWithReads(rw, m, ix, to);
            to.push_back(rw.punct(TK::RBracket));
          }
        }
        return;
      }
      rule(n, "run-time bits of an array word compared as four-state values in an analog block: not supported");
    }
    if (literalPlanes(n, la, lb)) {
      a = {rw.intLit(la)};
      b = {rw.intLit(lb)};
      return;
    }
    a = {rw.punct(TK::LParen)};
    copyWithReads(rw, m, n, a);
    a.push_back(rw.punct(TK::RParen));
    b = {rw.intLit(0)};
  }
  // `n` copied, with the discrete reads inside as their cells.
  void copyWithReads(Rewriter& rw, ModuleInfo& m, uint32_t n, std::vector<Rewriter::Tok>& a) {
    std::unordered_set<uint32_t> reads;
    std::map<uint32_t, std::pair<uint32_t, std::vector<Rewriter::Tok>>> selects;   // first token -> last token, what stands for it
    std::function<void(uint32_t)> collect = [&](uint32_t x) {
      if (!x) return;
      if (kind(x) == NodeKind::Ident) {
        DeclInfo* d = find(m, mainTok(x));
        if (d && discreteRead(*d)) reads.insert(mainTok(x));
        return;
      }
      if (kind(x) == NodeKind::Index || kind(x) == NodeKind::RangeSelect) {
        uint32_t base = x;
        while (kind(base) == NodeKind::Index || kind(base) == NodeKind::RangeSelect) base = lhs(base);
        DeclInfo* d = kind(base) == NodeKind::Ident ? find(m, mainTok(base)) : nullptr;
        if (d && discreteRead(*d)) {   // bits by their declared index: a cell of their own
          if (int64_t first = 0, last = 0; constSelect(m, x, first, last)) {
            const std::string cell = text(mainTok(base)) + "$mxs" + std::to_string(first) + "_" + std::to_string(last) + atEvent();
            if (cur->selectCells.insert(cell).second) addDecl(rw, cur->declsA, TK::KwInteger, cell);
            selects[exprStart(x)] = {exprEnd(x), {rw.ident(cell)}};
          } else {
            rule(x, "a run-time select or an array word inside an operand of `===`, `!==` or `case` in an analog block: not supported; assign it to a variable first");
          }
          return;
        }
      }
      if (kind(x) == NodeKind::Call && isAccess(x)) return;
      ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
    };
    collect(n);
    for (uint32_t t = exprStart(n), e = exprEnd(n); t <= e; ++t) {
      if (auto it = selects.find(t); it != selects.end()) {
        a.insert(a.end(), it->second.second.begin(), it->second.second.end());
        t = it->second.first;
      } else if (reads.count(t)) {
        a.push_back(rw.ident(text(t) + "$mxd" + atEvent()));
        cur->inputs.insert(readName(t));
      } else {
        a.push_back(rw.orig(t));
      }
    }
  }
  // `r[7:4]`, `r[3]` of a discrete vector, with constant bounds.
  bool constSelect(ModuleInfo& m, uint32_t n, int64_t& first, int64_t& last) {
    const NodeKind k = kind(n);
    if ((k != NodeKind::Index && k != NodeKind::RangeSelect) || kind(lhs(n)) != NodeKind::Ident) return false;
    DeclInfo* d = find(m, mainTok(lhs(n)));
    if (!d || !discreteRead(*d) || d->array) return false;
    if (k == NodeKind::Index) return constInt(rhs(n), first) && (last = first, true);
    return ts.kind(mainTok(n)) == TK::Colon && constInt(ast.pairFirst(rhs(n)).v, first) && constInt(ast.pairSecond(rhs(n)).v, last);
  }
  ScopeEdits* cur = nullptr;   // of the analog block being rewritten
  bool fourStateOperand(ModuleInfo& m, uint32_t n) {
    if (fourStateLiteral(n)) return true;
    if (WordRead w; wordRead(m, n, w)) return varTypeFor(*w.d) == TK::KwInteger;
    if (int64_t first = 0, last = 0; constSelect(m, n, first, last)) return true;
    if (kind(n) != NodeKind::Ident) return false;
    DeclInfo* d = find(m, mainTok(n));
    return d && discreteRead(*d);
  }
  // `x === y`: `(xa == ya && xb == yb)`.
  void rewriteCaseEquality(Rewriter& rw, ModuleInfo& m, uint32_t n) {
    TK op = ts.kind(mainTok(n));
    if (op != TK::CaseEq && op != TK::CaseNe) return;
    if (!fourStateOperand(m, lhs(n)) && !fourStateOperand(m, rhs(n))) return;
    uint32_t a0 = exprStart(n), a1 = exprEnd(n);
    if (rw.covered(a0)) return;
    std::vector<Rewriter::Tok> xa, xb, ya, yb, out;
    planes(rw, m, lhs(n), xa, xb);
    planes(rw, m, rhs(n), ya, yb);
    out.push_back(rw.punct(TK::LParen));
    if (op == TK::CaseNe) out.push_back(rw.punct(TK::Bang));
    out.push_back(rw.punct(TK::LParen));
    auto cmp = [&](std::vector<Rewriter::Tok>& l, std::vector<Rewriter::Tok>& r) {
      out.push_back(rw.punct(TK::LParen));
      out.insert(out.end(), l.begin(), l.end());
      out.push_back(rw.punct(TK::EqEq));
      out.insert(out.end(), r.begin(), r.end());
      out.push_back(rw.punct(TK::RParen));
    };
    cmp(xa, ya);
    out.push_back(rw.punct(TK::AndAnd));
    cmp(xb, yb);
    out.push_back(rw.punct(TK::RParen));
    out.push_back(rw.punct(TK::RParen));
    rw.replace(a0, a1, out);
  }
  // `case`, `casez`, `casex` over four-state values: `case (1)` with one condition per label.
  void rewriteFourStateCase(Rewriter& rw, ModuleInfo& m, uint32_t n) {
    std::span<const uint32_t> ch = list(n);
    if (ch.empty()) return;
    uint32_t sel = ch[0];
    bool four = fourStateOperand(m, sel);
    for (size_t i = 1; i < ch.size() && !four; ++i)
      if (kind(ch[i]) == NodeKind::CaseItem) {
        std::span<const uint32_t> it = list(ch[i]);
        for (size_t j = 0; j + 1 < it.size(); ++j) four = four || fourStateLiteral(it[j]);
      }
    if (!four) return;
    TK kw = ts.kind(mainTok(n));
    uint32_t open = mainTok(n) + 1;
    if (ts.kind(open) != TK::LParen || rw.covered(mainTok(n))) return;
    std::vector<Rewriter::Tok> sa, sb;
    planes(rw, m, sel, sa, sb);
    rw.replace(mainTok(n), matching(open), {rw.kw(TK::KwCase), rw.punct(TK::LParen), rw.intLit(1), rw.punct(TK::RParen)});
    for (size_t i = 1; i < ch.size(); ++i) {
      if (kind(ch[i]) != NodeKind::CaseItem) continue;
      std::span<const uint32_t> it = list(ch[i]);
      for (size_t j = 0; j + 1 < it.size(); ++j) {
        std::vector<Rewriter::Tok> la, lb, out;
        planes(rw, m, it[j], la, lb);
        auto app = [&](const std::vector<Rewriter::Tok>& v) { out.insert(out.end(), v.begin(), v.end()); };
        // the bits compared: all (case), not z on either side (casez), neither x nor z (casex)
        std::vector<Rewriter::Tok> mask;
        if (kw == TK::KwCasez) {   // ~((sb & ~sa) | (lb & ~la))
          mask = {rw.punct(TK::Tilde), rw.punct(TK::LParen), rw.punct(TK::LParen)};
          mask.insert(mask.end(), sb.begin(), sb.end());
          mask.push_back(rw.punct(TK::Amp));
          mask.push_back(rw.punct(TK::Tilde));
          mask.insert(mask.end(), sa.begin(), sa.end());
          mask.push_back(rw.punct(TK::RParen));
          mask.push_back(rw.punct(TK::Pipe));
          mask.push_back(rw.punct(TK::LParen));
          mask.insert(mask.end(), lb.begin(), lb.end());
          mask.push_back(rw.punct(TK::Amp));
          mask.push_back(rw.punct(TK::Tilde));
          mask.insert(mask.end(), la.begin(), la.end());
          mask.push_back(rw.punct(TK::RParen));
          mask.push_back(rw.punct(TK::RParen));
        } else if (kw == TK::KwCasex) {   // ~(sb | lb)
          mask = {rw.punct(TK::Tilde), rw.punct(TK::LParen)};
          mask.insert(mask.end(), sb.begin(), sb.end());
          mask.push_back(rw.punct(TK::Pipe));
          mask.insert(mask.end(), lb.begin(), lb.end());
          mask.push_back(rw.punct(TK::RParen));
        }
        auto masked = [&](const std::vector<Rewriter::Tok>& v) {
          if (mask.empty()) return app(v);
          out.push_back(rw.punct(TK::LParen));
          app(v);
          out.push_back(rw.punct(TK::Amp));
          out.push_back(rw.punct(TK::LParen));
          app(mask);
          out.push_back(rw.punct(TK::RParen));
          out.push_back(rw.punct(TK::RParen));
        };
        out.push_back(rw.punct(TK::LParen));
        masked(sa);
        out.push_back(rw.punct(TK::EqEq));
        masked(la);
        out.push_back(rw.punct(TK::AndAnd));
        masked(sb);
        out.push_back(rw.punct(TK::EqEq));
        masked(lb);
        out.push_back(rw.punct(TK::RParen));
        rw.replace(exprStart(it[j]), exprEnd(it[j]), out);
      }
    }
  }

  // `@(posedge d) s` in an analog block is `if (mx$f<k>) s`, the digital program counting
  // the event; `@(posedge d or cross(...)) s` keeps the analog part.
  bool digitalEventItem(ModuleInfo& m, uint32_t item) {
    TK mk = ts.kind(mainTok(item));
    if (mk == TK::KwPosedge || mk == TK::KwNegedge) return true;
    if (mk == TK::KwDriverUpdate) return false;   // not an analog event: sema refuses it (LRM 9.22.5)
    uint32_t ex = lhs(item);
    if (!ex) return false;
    if (kind(ex) == NodeKind::Call) return false;   // cross, above, timer, initial_step, ...
    uint32_t name = lvalueName(ex);
    if (name == kNone32) return false;
    DeclInfo* d = find(m, name);
    return d && (d->kind == DeclInfo::Event || discreteRead(*d) || d->kind == DeclInfo::Var);
  }
  void rewriteAnalogEvent(Rewriter& rw, ModuleInfo& m, ModuleEdits& e, uint32_t ctl) {
    std::vector<uint32_t> digitalItems, analogItems;
    for (uint32_t item : list(ctl)) (digitalEventItem(m, item) ? digitalItems : analogItems).push_back(item);
    if (digitalItems.empty()) return;
    uint32_t at = ast.firstToken(NodeId(ctl));
    while (at > 0 && ts.kind(at) != TK::At) --at;
    uint32_t close = ts.kind(at + 1) == TK::LParen ? matching(at + 1) : exprEnd(lhs(list(ctl)[0]));   // `@e`
    if (rw.covered(at)) return;
    std::vector<Rewriter::Tok> cond;
    for (uint32_t item : digitalItems) {
      int k = ++linkCounter;
      std::string flag = "mx$f" + std::to_string(k), count = "mx$n" + std::to_string(k);
      addDecl(rw, e.declsA, TK::KwInteger, flag);
      // digital program: integer mx$n<k> = 0; always @(<item>) mx$n<k> = mx$n<k> + 1;
      addDecl(rw, e.declsD, TK::KwInteger, count, "0");
      e.processesD.push_back(rw.kw(TK::KwAlways));
      e.processesD.push_back(rw.punct(TK::At));
      e.processesD.push_back(rw.punct(TK::LParen));
      copyRange(rw, e.processesD, mainTok(item) < ast.firstToken(NodeId(item)) ? mainTok(item) : ast.firstToken(NodeId(item)), lhs(item) ? exprEnd(lhs(item)) : mainTok(item));
      e.processesD.push_back(rw.punct(TK::RParen));
      e.processesD.push_back(rw.ident(count));
      e.processesD.push_back(rw.punct(TK::Assign));
      e.processesD.push_back(rw.ident(count));
      e.processesD.push_back(rw.punct(TK::Plus));
      e.processesD.push_back(rw.intLit(1));
      e.processesD.push_back(rw.punct(TK::Semi));
      if (!cond.empty()) cond.push_back(rw.punct(TK::OrOr));
      cond.push_back(rw.ident(flag));
    }
    if (!analogItems.empty()) {
      int k = ++linkCounter;
      std::string t = "mx$t" + std::to_string(k);
      addDecl(rw, e.declsA, TK::KwInteger, t);
      e.preA.push_back(rw.ident(t));
      e.preA.push_back(rw.punct(TK::Assign));
      e.preA.push_back(rw.intLit(0));
      e.preA.push_back(rw.punct(TK::Semi));
      e.preA.push_back(rw.punct(TK::At));
      e.preA.push_back(rw.punct(TK::LParen));
      bool firstItem = true;
      for (uint32_t item : analogItems) {
        if (!firstItem) e.preA.push_back(rw.kw(TK::KwOr));
        firstItem = false;
        copyRange(rw, e.preA, ast.firstToken(NodeId(item)), lhs(item) ? exprEnd(lhs(item)) : mainTok(item));
      }
      e.preA.push_back(rw.punct(TK::RParen));
      e.preA.push_back(rw.ident(t));
      e.preA.push_back(rw.punct(TK::Assign));
      e.preA.push_back(rw.intLit(1));
      e.preA.push_back(rw.punct(TK::Semi));
      cond.push_back(rw.punct(TK::OrOr));
      cond.push_back(rw.ident(t));
    }
    std::vector<Rewriter::Tok> with{rw.kw(TK::KwIf), rw.punct(TK::LParen)};
    with.insert(with.end(), cond.begin(), cond.end());
    with.push_back(rw.punct(TK::RParen));
    rw.replace(at, close, with);
  }

  // A digital process: probes and analog events (both programs' halves).
  std::vector<std::pair<uint32_t, int>> probeIds, eventIds;   // node -> k (filled while building the analog program)
  void linkDigitalItem(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t item) {
    std::unordered_set<std::string>& inputs = e.inputs;
    Visit visit = [&](uint32_t n) {
      NodeKind k = kind(n);
      if (k == NodeKind::Call && isAccess(n)) {
        int id = ++linkCounter;
        probeIds.emplace_back(n, id);
        std::string p = "mx$p" + std::to_string(id);
        addDecl(rw, e.declsA, TK::KwReal, p);
        keep(rw, e, p);
        e.postA.push_back(rw.ident(p));
        e.postA.push_back(rw.punct(TK::Assign));
        copyRange(rw, e.postA, mainTok(n), exprEnd(n));
        e.postA.push_back(rw.punct(TK::Semi));
        return;
      }
      if (k == NodeKind::EventExpr) {
        uint32_t ex = lhs(n);
        if (!ex || kind(ex) != NodeKind::Call || !isAnalogEventFn(text(mainTok(ex)))) return;
        int id = ++linkCounter;
        eventIds.emplace_back(n, id);
        std::string cnt = (text(mainTok(ex)) == "absdelta" ? "mx$e" : "mx$c") + std::to_string(id);
        addDecl(rw, e.declsA, TK::KwInteger, cnt);
        e.postA.push_back(rw.punct(TK::At));
        e.postA.push_back(rw.punct(TK::LParen));
        // A crossing a digital process waits for is located to within a time tolerance
        // the tool chooses when the source gives none (5.10.3.1): 1 ps.
        std::string fn = text(mainTok(ex));
        size_t nargs = list(ex).size();
        uint32_t close = exprEnd(ex);
        if ((fn == "cross" && nargs < 3) || (fn == "above" && nargs < 2)) {
          copyRangeD2A(rw, m, inputs, e.postA, mainTok(ex), close - 1);
          if (fn == "cross" && nargs < 2) {
            e.postA.push_back(rw.punct(TK::Comma));
            e.postA.push_back(rw.intLit(0));
          }
          e.postA.push_back(rw.punct(TK::Comma));
          e.postA.push_back(rw.tok(TK::RealLiteral, "1.0e-12"));
          e.postA.push_back(rw.orig(close));
        } else if (fn == "absdelta") {   // allowed in the analog program only under this name (sema: LRM 5.10.3.4)
          e.postA.push_back(rw.ident("absdelta$a2d"));
          // A time_tol below the time precision is the precision (5.10.3.4:1002).
          std::span<const uint32_t> args = list(ex);
          double precision = 0.0;
          for (const TokenStream::Mark& mk : ts.marks)
            if (mk.kind == TokenStream::Mark::Timescale && mk.token <= mainTok(ex)) precision = std::pow(10.0, mk.b);
          if (args.size() >= 3 && precision > 0.0) {
            uint32_t a2 = exprStart(args[2]), e2 = exprEnd(args[2]);
            copyRangeD2A(rw, m, inputs, e.postA, mainTok(ex) + 1, a2 - 1);
            e.postA.push_back(rw.ident("max"));
            e.postA.push_back(rw.punct(TK::LParen));
            copyRangeD2A(rw, m, inputs, e.postA, a2, e2);
            e.postA.push_back(rw.punct(TK::Comma));
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.17g", precision);
            e.postA.push_back(rw.tok(TK::RealLiteral, buf));
            e.postA.push_back(rw.punct(TK::RParen));
            copyRangeD2A(rw, m, inputs, e.postA, e2 + 1, close);
          } else {
            copyRangeD2A(rw, m, inputs, e.postA, mainTok(ex) + 1, close);
          }
        } else {
          copyRangeD2A(rw, m, inputs, e.postA, mainTok(ex), close);
        }
        e.postA.push_back(rw.punct(TK::RParen));
        e.postA.push_back(rw.ident(cnt));
        e.postA.push_back(rw.punct(TK::Assign));
        e.postA.push_back(rw.ident(cnt));
        e.postA.push_back(rw.punct(TK::Plus));
        e.postA.push_back(rw.intLit(1));
        e.postA.push_back(rw.punct(TK::Semi));
      }
    };
    if (isDigitalRoutine(item)) walkRoutine(m, item, &visit);
    else walkDigitalItem(m, item, &visit);
  }

  std::string paramsetModule(std::string name) const {
    for (int depth = 0; depth < 16; ++depth) {
      if (moduleIndex.count(name)) return name;
      bool found = false;
      for (uint32_t it : rootItems) {
        uint32_t n = unwrap(it);
        if (kind(n) != NodeKind::Paramset || text(mainTok(n)) != name) continue;
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::Ident) {
            name = text(mainTok(ch));
            found = true;
            break;
          }
        break;
      }
      if (!found) return std::string();
    }
    return std::string();
  }
  // The 64 bits of a real, or of each element of a vector [L:R] of them: `[63:0]`, `[(L-R)*64+63:0]`.
  std::vector<Rewriter::Tok> wrealBits(Rewriter& rw, uint32_t range) {
    std::vector<Rewriter::Tok> t{rw.punct(TK::LBracket)};
    if (range) {
      wrealSpan(rw, t, range, [&] { copyRange(rw, t, ast.firstToken(NodeId(lhs(range))), exprEnd(lhs(range))); });
      t.insert(t.end(), {rw.punct(TK::Star), rw.intLit(64), rw.punct(TK::Plus)});
    }
    t.insert(t.end(), {rw.intLit(63), rw.punct(TK::Colon), rw.intLit(0), rw.punct(TK::RBracket)});
    return t;
  }
  // How far an index is from the right bound, whichever way the range runs: `(L>=R?i-R:R-i)`.
  template <class F>
  void wrealSpan(Rewriter& rw, std::vector<Rewriter::Tok>& t, uint32_t range, F&& index) {
    auto bound = [&](uint32_t n) {
      t.push_back(rw.punct(TK::LParen));
      copyRange(rw, t, ast.firstToken(NodeId(n)), exprEnd(n));
      t.push_back(rw.punct(TK::RParen));
    };
    auto at = [&] {
      t.push_back(rw.punct(TK::LParen));
      index();
      t.push_back(rw.punct(TK::RParen));
    };
    t.push_back(rw.punct(TK::LParen));
    bound(lhs(range)), t.push_back(rw.punct(TK::Ge)), bound(rhs(range)), t.push_back(rw.punct(TK::Question));
    at(), t.push_back(rw.punct(TK::Minus)), bound(rhs(range)), t.push_back(rw.punct(TK::Colon));
    bound(rhs(range)), t.push_back(rw.punct(TK::Minus)), at(), t.push_back(rw.punct(TK::RParen));
  }
  // `v[i]` of a vector of wreal: `v[(offset)*64+:64]`.
  std::vector<Rewriter::Tok> wrealElement(Rewriter& rw, uint32_t index, uint32_t range) {
    std::vector<Rewriter::Tok> t{rw.orig(mainTok(lhs(index))), rw.punct(TK::LBracket)};
    wrealSpan(rw, t, range, [&] { copyRange(rw, t, ast.firstToken(NodeId(rhs(index))), exprEnd(rhs(index))); });
    t.insert(t.end(), {rw.punct(TK::Star), rw.intLit(64), rw.punct(TK::PlusColon), rw.intLit(64), rw.punct(TK::RBracket)});
    return t;
  }
  // A read of the bits of a real: `((^b)===1'bx?0.0:$bitstoreal(b))`.
  std::vector<Rewriter::Tok> wrealValue(Rewriter& rw, const std::vector<Rewriter::Tok>& b) {
    std::vector<Rewriter::Tok> t{rw.punct(TK::LParen), rw.punct(TK::LParen), rw.punct(TK::Caret)};
    t.insert(t.end(), b.begin(), b.end());
    t.insert(t.end(), {rw.punct(TK::RParen), rw.punct(TK::CaseEq), rw.tok(TK::IntLiteral, "1"), rw.tok(TK::BasedLiteral, "'bx"), rw.punct(TK::Question), rw.tok(TK::RealLiteral, "0.0"),
                       rw.punct(TK::Colon), rw.tok(TK::SystemIdentifier, "$bitstoreal"), rw.punct(TK::LParen)});
    t.insert(t.end(), b.begin(), b.end());
    t.insert(t.end(), {rw.punct(TK::RParen), rw.punct(TK::RParen)});
    return t;
  }
  // The connection of an expression to a real-valued port (LRM 3.7): a net or an element
  // of one connects its bits, any other real expression is driven onto the port.
  void wrealConnection(Rewriter& rw, ModuleInfo& m, uint32_t e) {
    if (!e || kind(e) == NodeKind::EmptyArg) return;
    if (kind(e) == NodeKind::Index && lhs(e) && kind(lhs(e)) == NodeKind::Ident)
      if (DeclInfo* d = find(m, mainTok(lhs(e))); d && d->wrealRange) {
        rw.replace(ast.firstToken(NodeId(e)), exprEnd(e), wrealElement(rw, e, d->wrealRange));
        return;
      }
    if (kind(e) == NodeKind::Concat || (lvalueName(e) != kNone32 && [&] { DeclInfo* d = find(m, lvalueName(e)); return !d || d->kind == DeclInfo::Net; }())) return;
    rw.insertBefore(ast.firstToken(NodeId(e)), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
    rw.insertBefore(exprEnd(e) + 1, {rw.punct(TK::RParen)});
  }
  // `input a; wreal a;`: the port declaration takes the 64 bits of the net.
  void wrealPortRange(Rewriter& rw, ModuleInfo& m, uint32_t pd) {
    bool any = false, all = true;
    uint32_t range = 0;
    for (uint32_t ch : list(pd)) {
      if (kind(ch) == NodeKind::Range) range = ch;
      if (kind(ch) != NodeKind::Ident && kind(ch) != NodeKind::Declarator) continue;
      auto d = m.decls.find(text(mainTok(ch)));
      bool w = d != m.decls.end() && isWreal(d->second);
      any = any || w;
      all = all && w;
    }
    if (!any) return;
    if (!all) {
      report(DiagId::MixedUnsupported, pd).arg("one port declaration of `wreal` and other nets");
      return;
    }
    // `input wreal a`: the discipline goes (the net declaration says it), the range comes
    uint32_t at = mainTok(pd) + 1;
    for (uint32_t ch : list(pd))
      if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier) rw.drop(mainTok(ch), mainTok(ch));
    if (range) replaceRange(rw, range);
    else rw.insertBefore(at, wrealBits(rw, 0));
  }
  void replaceRange(Rewriter& rw, uint32_t range) {
    uint32_t open = ast.firstToken(NodeId(range));
    while (open > 0 && ts.kind(open) != TK::LBracket) --open;
    std::vector<Rewriter::Tok> bits = wrealBits(rw, range);
    rw.replace(open, matching(open), bits);
  }
  void buildDigital(Rewriter& rw) {
    for (uint32_t it : rootItems) {
      NodeKind k = kind(unwrap(it));
      if (k == NodeKind::NatureDecl || k == NodeKind::DisciplineDecl || k == NodeKind::ConnectRules || k == NodeKind::Paramset) drop(rw, it);
    }
    std::unordered_map<uint32_t, int> probe(probeIds.begin(), probeIds.end()), event(eventIds.begin(), eventIds.end());
    for (ModuleInfo& m : modules) {
      for (uint32_t ch : list(m.node))
        if (kind(unwrap(ch)) == NodeKind::PortList)
          for (uint32_t p : list(unwrap(ch)))
            if (kind(unwrap(p)) == NodeKind::PortDecl) wrealPortRange(rw, m, unwrap(p));
      const std::vector<Item> items = itemsOf(m);
      std::map<uint32_t, std::vector<Rewriter::Tok>> scopeDecls;   // by generate block (0: the module)
      std::unordered_set<std::string> evDecls;
      std::unordered_set<std::string> signals;   // names a reg, wire or variable declaration declares
      for (const Item& it : items)
        if (kind(it.u) == NodeKind::WireDecl || kind(it.u) == NodeKind::VarDecl)
          for (uint32_t ch : list(it.u))
            if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) signals.insert(text(mainTok(ch)));
      for (const Item& it : items) {
        const uint32_t u = it.u, a = it.a, b = it.b;
        if (kind(u) == NodeKind::AnalogBlock) rw.drop(a, b);
        // A real-valued net is a 64-bit net of the digital program: its value is the
        // real's bits ($realtobits on every continuous assignment to it, $bitstoreal on
        // every read; undriven, it reads 0.0).
        if (kind(u) == NodeKind::NetDecl && text(mainTok(u)) == "wreal" && !disciplines.count("wreal")) {
          std::vector<Rewriter::Tok> net{rw.kw(TK::KwWire)};
          uint32_t range = 0;
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Range) range = g;
          if (!range) for (const Rewriter::Tok& t : wrealBits(rw, 0)) net.push_back(t);
          rw.replace(mainTok(u), mainTok(u), net);
          if (range) replaceRange(rw, range);
          for (uint32_t g : list(u))   // `wreal w = 2.5;`: a net declaration assignment of the real's bits
            if (kind(g) == NodeKind::Declarator && !list(g).empty() && kind(list(g).back()) != NodeKind::Range) {
              uint32_t v = list(g).back();
              rw.insertBefore(ast.firstToken(NodeId(v)), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
              rw.insertBefore(exprEnd(v) + 1, {rw.punct(TK::RParen)});
            }
          continue;
        }
        if (kind(u) == NodeKind::PortDecl) wrealPortRange(rw, m, u);
        if (kind(u) == NodeKind::WireDecl)   // `reg logic r;`: the discipline is no part of the digital program
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::Identifier) {
              if (!disciplines.count(text(mainTok(g))))
                report(DiagId::SemaUnknownName, g).arg("discipline").arg(text(mainTok(g))).label("no discipline with this name");
              rw.drop(mainTok(g), mainTok(g));
            }
        // An instance of a paramset is, for the digital half, an instance of the module
        // the paramset leads to (its parameters only matter to the analog half).
        if (kind(u) == NodeKind::Instance && paramsets.count(text(mainTok(u)))) {
          std::string target = paramsetModule(text(mainTok(u)));
          if (!target.empty()) {
            rw.replace(mainTok(u), mainTok(u), {rw.ident(target)});
            if (lhs(u) && kind(lhs(u)) == NodeKind::ParamAssigns) {
              uint32_t h = mainTok(u) + 1;
              if (ts.kind(h) == TK::Hash) rw.drop(h, matching(h + 1));
            }
          }
        }
        // `ddiscrete q; reg q;`: the discipline of a variable is no second declaration for the digital elaborator
        if (kind(u) == NodeKind::NetDecl) dropNames(rw, u, a, b, [&](const std::string& name) { return signals.count(name) != 0; });
      }
      for (auto& [name, d] : m.decls)   // a wire joined to a wreal port carries the real's 64 bits too
        if (d.mergedWreal && !rw.covered(d.tok)) {
          if (const uint32_t r = d.wrealRange) replaceRange(rw, r);
          else rw.insertBefore(d.tok, wrealBits(rw, 0));
        }
      for (const Item& it : items) {   // what an instance connects to a real-valued port
        const uint32_t u = it.u;
        auto child = kind(u) == NodeKind::Instance ? moduleIndex.find(text(mainTok(u))) : moduleIndex.end();
        if (child == moduleIndex.end()) continue;
        ModuleInfo& cm = modules[child->second];
        std::vector<uint32_t> bodies;
        if (const uint32_t r = rhs(u); r && kind(r) == NodeKind::InstanceBodies) bodies.assign(list(r).begin(), list(r).end());
        else if (r) bodies.push_back(r);
        for (uint32_t body : bodies) {
          size_t pos = 0;
          for (uint32_t conn : list(body)) {
            if (kind(conn) == NodeKind::Range) continue;
            const bool named = kind(conn) == NodeKind::PortConn;
            const std::string port = named ? text(mainTok(conn)) : pos < cm.ports.size() ? cm.ports[pos] : std::string();
            ++pos;
            auto pd = cm.decls.find(port);
            if (pd != cm.decls.end() && isWreal(pd->second)) wrealConnection(rw, m, unwrap(named ? lhs(conn) : conn));
          }
        }
      }
      for (const Item& it : items) {
        const uint32_t u = it.u;
        const bool routine = isDigitalRoutine(u);
        if (!isDigitalBehaviour(kind(u)) && !routine) continue;
        std::vector<Rewriter::Tok>& decls = scopeDecls[it.scope];
        // continuous assignments to a real-valued net
        std::vector<uint32_t> assigns;
        if (kind(u) == NodeKind::ContinuousAssign) assigns.push_back(u);
        if (kind(u) == NodeKind::AssignGroup)
          for (uint32_t ch : list(u))
            if (kind(ch) == NodeKind::ContinuousAssign) assigns.push_back(ch);
        for (uint32_t ca : assigns) {
          uint32_t t = lvalueName(lhs(ca));
          DeclInfo* d = t == kNone32 ? nullptr : find(m, t);
          if (!d || !isWreal(*d)) continue;
          const uint32_t range = d->wrealRange, to = lhs(ca), from = rhs(ca);
          if (range && kind(to) == NodeKind::Ident) {   // all of it: from a vector of the same kind
            DeclInfo* v = kind(from) == NodeKind::Ident ? find(m, mainTok(from)) : nullptr;
            if (v && v->wrealRange) rw.replace(mainTok(from), mainTok(from), {rw.orig(mainTok(from))});
            else report(DiagId::MixedRule, from).arg("a vector of real-valued nets (`wreal`) is assigned element by element, or from another one (LRM 3.7)");
            continue;
          }
          if (range && kind(to) == NodeKind::Index && kind(lhs(to)) == NodeKind::Ident) rw.replace(ast.firstToken(NodeId(to)), exprEnd(to), wrealElement(rw, to, range));
          rw.insertBefore(ast.firstToken(NodeId(rhs(ca))), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
          rw.insertBefore(exprEnd(rhs(ca)) + 1, {rw.punct(TK::RParen)});
        }
        Visit visit = [&](uint32_t n) {
          if (kind(n) == NodeKind::EventExpr && lhs(n) && kind(lhs(n)) == NodeKind::Ident && ts.kind(mainTok(n)) != TK::KwPosedge && ts.kind(mainTok(n)) != TK::KwNegedge) {
            DeclInfo* d = find(m, mainTok(lhs(n)));
            if (d && d->digitalEvent) {
              std::string ev = text(mainTok(lhs(n))) + "$ev";
              if (evDecls.insert(ev).second) {
                std::vector<Rewriter::Tok>& at = scopeDecls[d->scope];
                at.push_back(rw.kw(TK::KwEvent));
                at.push_back(rw.ident(ev));
                at.push_back(rw.punct(TK::Semi));
              }
              rw.replace(mainTok(lhs(n)), mainTok(lhs(n)), {rw.ident(ev)});
            }
            return;
          }
          if (kind(n) == NodeKind::Ident && !rw.covered(mainTok(n))) {
            DeclInfo* d = find(m, mainTok(n));
            if (d && d->wrealRange) report(DiagId::MixedRule, n).arg("`" + text(mainTok(n)) + "` is a vector of real-valued nets (`wreal`): an expression reads one element of it (LRM 3.7)");
            else if (d && isWreal(*d)) rw.replace(mainTok(n), mainTok(n), wrealValue(rw, {rw.orig(mainTok(n))}));
            return;
          }
          if (kind(n) == NodeKind::Index && lhs(n) && kind(lhs(n)) == NodeKind::Ident && !rw.covered(mainTok(lhs(n)))) {
            DeclInfo* d = find(m, mainTok(lhs(n)));
            if (d && d->wrealRange) rw.replace(ast.firstToken(NodeId(n)), exprEnd(n), wrealValue(rw, wrealElement(rw, n, d->wrealRange)));
            return;
          }
          if (auto p = probe.find(n); p != probe.end()) {
            std::string v = "mx$v" + std::to_string(p->second);
            addDecl(rw, decls, TK::KwReal, v);
            rw.replace(mainTok(n), exprEnd(n), {rw.ident(v)});
          } else if (auto ev = event.find(n); ev != event.end()) {
            std::string a = "mx$a" + std::to_string(ev->second);
            decls.push_back(rw.kw(TK::KwEvent));
            decls.push_back(rw.ident(a));
            decls.push_back(rw.punct(TK::Semi));
            rw.replace(ast.firstToken(NodeId(n)), exprEnd(lhs(n)), {rw.ident(a)});
          }
        };
        if (routine) walkRoutine(m, u, &visit);
        else walkDigitalItem(m, u, &visit);
      }
      std::map<uint32_t, std::vector<Rewriter::Tok>> processes;
      if (auto pd = digitalAdds.find(m.name); pd != digitalAdds.end())
        for (auto& [scope, adds] : pd->second) {
          std::vector<Rewriter::Tok>& decls = scopeDecls[scope];
          decls.insert(decls.end(), adds.first.begin(), adds.first.end());
          processes[scope] = adds.second;
        }
      for (const Item& it : items) scopeDecls[it.scope];   // every bare body keeps its begin-end
      for (auto& [scope, decls] : scopeDecls)
        if (scope != 0) insertInScope(rw, items, scope, decls, processes[scope]);
      rw.insertBefore(m.endTok, processes[0]);
      rw.insertBefore(m.headerSemi + 1, scopeDecls[0]);
    }
  }
  // What the analog program's rewrite asks of the digital program, per module and generate block: declarations, processes.
  std::unordered_map<std::string, std::map<uint32_t, std::pair<std::vector<Rewriter::Tok>, std::vector<Rewriter::Tok>>>> digitalAdds;
};

}  // namespace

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
    if (ast.kind(n) != NodeKind::DisciplineDecl || identName(tokenText(c.tokens, c.sm, ast.mainToken(n))) != def) continue;
    for (uint32_t a : ast.list(n))
      if (ast.kind(NodeId(a)) == NodeKind::DisciplineItem && c.tokens.kind(ast.mainToken(NodeId(a))) == TK::KwDomain) return c.tokens.kind(ast.lhs(NodeId(a))) != TK::KwDiscrete;
    return true;   // no domain: continuous (3.6.2)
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
    if ((k == NodeKind::NetDecl || k == NodeKind::Modifier) && tokenText(c.tokens, c.sm, ast.mainToken(NodeId(i))) == "wreal") return true;
    if (isDigitalBehaviour(k) || k == NodeKind::ConnectRules || k == NodeKind::Primitive || k == NodeKind::WireDecl || k == NodeKind::EventDecl) return true;
    // `input signed [3:0] a;`, `output reg q;`, `output integer n;`; an automatic function, a task
    if (k == NodeKind::PortDecl)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Modifier && isKeyword(c.tokens.kind(ast.mainToken(NodeId(ch))))) return true;
    if (k == NodeKind::TaskDecl) return true;
    if (k == NodeKind::FunctionDecl)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Modifier && c.tokens.kind(ast.mainToken(NodeId(ch))) == TK::KwAutomatic) return true;
    if (k == NodeKind::Module && ast.mainToken(NodeId(i)) > 0 && c.tokens.kind(ast.mainToken(NodeId(i)) - 1) == TK::KwConnectmodule) return true;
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

bool wantsSplit(Compilation& c, ThreadPool*) {
  if (c.mixedWhole || !isMixed(c)) return false;
  const Options& o = c.options;
  bool compiled = o.emit != EmitKind::None || o.dump == "hir" || o.dump == "amir" || o.dump == "dmir" || o.dump == "kernel" || o.dump == "llvm" ||
                  o.dump == "llvm-opt" || o.dump == "consts" || o.dump == "items";
  // An executable runs what `--run` runs: always split (backend-digital hook); so does a
  // library built as the testbench sees the source (--testbench-device, backend-lib hook).
  if (!compiled || o.run || o.emit == EmitKind::Executable || ((o.emit == EmitKind::SharedLib || o.emit == EmitKind::StaticLib || o.emit == EmitKind::Osdi) && o.codegen.testbenchDevice)) return true;
  Options po = o;
  po.dump.clear();
  po.emit = EmitKind::None;
  po.stopAfter = Stage::Opt;
  po.stopAfterSet = true;
  Compilation probe(po);
  probe.mixedWhole = true;
  runPipeline(probe, nullptr);
  return probe.diags.hasErrors();
}

void split(Compilation& c) {
  insertConnectModules(c);
  if (c.diags.hasErrors()) return;
  if (!digitalContent(c)) {   // an analog hierarchy: the resolved disciplines were all it needed
    check(c);
    return;
  }
  Splitter s(c);
  s.analyseAll();   // the mixed-signal rules: what they report does not stop the digital checks
  // The analog program first: it numbers the links both programs share.
  std::string synth;
  Rewriter ra(c.tokens, c.sm, synth), rd(c.tokens, c.sm, synth);
  s.buildAnalog(ra);
  s.buildDigital(rd);
  std::shared_ptr<MixedDesign> md = s.md;
  md->top = c.options.top;
  md->tokens = rd.build("<mixed>");
  TokenStream analog = ra.build("<mixed>");
  if (std::getenv("VAMS_MIXED_DUMP")) {   // debugging aid: both programs as text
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
  if (c.options.emit != EmitKind::None && c.options.emit != EmitKind::Executable && c.options.emit != EmitKind::SharedLib && c.options.emit != EmitKind::StaticLib)
    c.diags.report(DiagId::Unimplemented).arg("compiled code for a Verilog-AMS design without analog modules (it runs with --run)");
  return true;
}

bool digitalHalfDropped(const Compilation& c, std::string& why) {
  if (!c.mixed || !c.mixed->digitalBehaviour) return false;
  if (c.options.emit == EmitKind::Executable || c.options.emit == EmitKind::SharedLib || c.options.emit == EmitKind::StaticLib) return false;   // compiled by src/backend/digital_exe.cpp (backend-digital, backend-lib hooks)
  why = "the digital half of a mixed-signal design (it runs with --run)";
  return true;
}

}  // namespace vams::mixed
