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

#include "../hier/token_extent.h"
#include "mixed_impl.h"
#include "vams/driver/compilation.h"
#include "vams/run/digital.h"
#include "vams/sema/builtins.h"
#include "vams/sema/systasks.h"

namespace vams::mixed {

// ---- the rewriter ---------------------------------------------------------------------------------
Rewriter::Tok Rewriter::ident(std::string_view name) {
  if (std::ranges::all_of(name, [](char ch) { return isIdentChar(ch); })) return tok(TK::Identifier, name);
  return tok(TK::Identifier, "\\" + std::string(name));  // (tok() ends it with a line)
}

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
  TK type = TK::KwWire;  // Var: reg, integer, real, time, realtime, string
  bool vector = false, array = false;
  std::string discipline;
  bool port = false;
  bool assignedA = false, assignedD = false, readA = false, readD = false;
  bool assignedAFree = false;  // assigned by an analog block outside any analog event statement
  bool digitalEvent = false;   // a digital event control waits on it (7.3.6.1: an A2D event per assignment)
  uint32_t wrealRange = 0;     // the Range of a vector of wreal, 0: none
  bool mergedWreal = false;    // a `wire` or `tri` joined to a wreal port: it is a wreal (LRM 3.7:1001)
  uint32_t node = 0;           // the declaration item
  uint32_t tok = 0;            // the name's token
  uint32_t assignTokA = 0, assignTokD = 0;  // the first assignment in each context (0: none, or in the declaration)
  uint32_t scope = 0;       // the generate block that declares it (ModuleInfo::Leaf::scope), 0: the module
  uint32_t netDeclTok = 0;  // the main token of its net declaration (`wire p;`), if any
};

struct ModuleInfo {
  uint32_t node = 0;
  std::string name;
  bool connectModule = false;
  std::vector<uint32_t> items;     // unwrapped module items
  std::vector<uint32_t> rawItems;  // as listed (Attributed kept)
  std::unordered_map<std::string, DeclInfo> decls;
  bool analog = false, digital = false;  // has analog blocks / digital behaviour
  bool relevantA = false;                // kept in the analog program
  uint32_t headerSemi = 0, endTok = 0;
  std::vector<std::string> ports;  // in the order of the header
  std::unordered_set<std::string> analogFunctions, digitalFunctions;
  std::unordered_map<std::string, std::vector<bool>>
      writes;  // task or function -> which arguments it assigns (output, inout)
  struct Leaf {
    uint32_t node, a, b;  // an item inside a generate construct and its tokens
    uint32_t scope =
        0;  // the generate block it is in (its node; the item itself where it is written without begin-end), 0: the module's own scope
    bool bare = false;  // the body of a generate construct without begin-end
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
    case NodeKind::SpecifyBlock: return true;
    default: return false;
  }
}

struct Splitter {
  Compilation& c;
  const Ast& ast;
  const TokenStream& ts;
  std::shared_ptr<MixedDesign> md = std::make_shared<MixedDesign>();
  Splitter(Compilation& comp) : c(comp), ast(comp.ast), ts(comp.tokens) {}

  std::unordered_map<std::string, Domain> disciplines;
  std::unordered_set<std::string> access;  // access functions of the natures
  std::vector<ModuleInfo> modules;
  std::unordered_map<std::string, size_t> moduleIndex;
  std::unordered_set<std::string> udps, paramsets;
  std::vector<uint32_t> rootItems;

  std::string text(uint32_t tok) const {
    return std::string(identName(tokenText(ts, c.sm, tok)));
  }  // `\q ` is the name q (IEEE 1364 3.7.1)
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

  hier::TokenExtents extents{ast, ts};
  uint32_t matching(uint32_t t) const { return extents.matching(t); }
  uint32_t exprStart(uint32_t n) const { return extents.expression(n).first; }
  uint32_t exprEnd(uint32_t n) const { return extents.expression(n).last; }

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
            if (k == TK::KwDomain)
              d = ts.kind(lhs(a)) == TK::KwDiscrete ? Domain::Discrete : Domain::Continuous;
            else
              natures = true;
          }
          if (d == Domain::None && natures) d = Domain::Continuous;
          disciplines[text(mainTok(n))] = d;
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
        case NodeKind::Primitive: udps.insert(text(mainTok(n))); break;
        case NodeKind::Paramset: paramsets.insert(text(mainTok(n))); break;
        default: break;
      }
    }
  }
  Domain domainOf(const std::string& discipline) const {
    auto it = disciplines.find(discipline);
    return it == disciplines.end() ? Domain::None : it->second;
  }
  bool isAccess(uint32_t call) const {
    if (kind(call) != NodeKind::Call) return false;
    if (TK k = ts.kind(mainTok(call)); k == TK::KwPotential || k == TK::KwFlow)
      return true;  // the generic ones (LRM 5.4.1)
    else if (k != TK::Identifier)
      return false;
    std::string f = text(mainTok(call));
    return access.count(f) || ((f == "V" || f == "I") && access.empty());
  }
  static bool isAnalogEventFn(const std::string& f) {
    return f == "cross" || f == "above" || f == "timer" || f == "absdelta";
  }

  // ---- declarations of a module ----
  uint32_t declScope = 0;  // the generate block being read (ModuleInfo::Leaf::scope)
  void declare(ModuleInfo& m, uint32_t nameTok, DeclInfo d) {
    std::string name = text(nameTok);
    if (d.node && (kind(d.node) == NodeKind::NetDecl || kind(d.node) == NodeKind::WireDecl))
      d.netDeclTok = mainTok(d.node);
    auto it = m.decls.find(name);
    if (it == m.decls.end()) {
      d.scope = declScope;
      d.tok = nameTok;
      m.decls[name] = d;
      return;
    }
    DeclInfo& e = it->second;  // `input d; wire d; ddiscrete d;` and `output q; reg q;`
    if (d.kind != DeclInfo::Param && e.scope == declScope && !e.port && !d.port && d.node != e.node) {
      auto range = [&](const DeclInfo& x, int64_t& left, int64_t& right) {  // -1: not constant, 0: none
        if (!x.node || (kind(x.node) != NodeKind::NetDecl && kind(x.node) != NodeKind::WireDecl)) return -1;
        for (uint32_t ch : list(x.node))
          if (kind(ch) == NodeKind::Range)
            return boundValue(nullptr, lhs(ch), left) && boundValue(nullptr, rhs(ch), right) ? 1 : -1;
        return ts.kind(mainTok(x.node)) == TK::KwGround
                   ? -1
                   : 0;  // `ground g;` names a net declared before, a vector or not (LRM 3.6.4)
      };
      int64_t l1 = 0, r1 = 0, l2 = 0, r2 = 0;
      const int one = range(e, l1, r1), two = range(d, l2, r2);
      if (one >= 0 && two >= 0 && (one != two || l1 != l2 || r1 != r2))
        c.diags.report(DiagId::SemaRedefinition, DiagSpan::token(nameTok))
            .arg("net")
            .arg(name)
            .label("declared with another range before")
            .secondary(DiagSpan::token(e.tok), "previous declaration");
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
      if (k == NodeKind::Range)
        proto.vector = true;
      else if (k == NodeKind::Modifier && proto.kind == DeclInfo::Var) {
        TK mk = ts.kind(mainTok(ch));
        if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime || mk == TK::KwRealtime)
          proto.type = mk;
      }
    }
    for (uint32_t ch : list(n)) {
      NodeKind k = kind(ch);
      if (k == NodeKind::Ident)
        declare(m, mainTok(ch), proto);
      else if (k == NodeKind::Declarator) {
        DeclInfo d = proto;
        for (uint32_t g : list(ch))
          if (kind(g) == NodeKind::Range)
            d.array = true;
          else if (proto.kind == DeclInfo::Var && proto.type == TK::KwReg)
            d.assignedD = true;  // `reg r = v;`: assigned by the digital half (IEEE 1364 6.2.1)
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
            if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime ||
                mk == TK::KwRealtime) {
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
        for (uint32_t ch : list(n))  // `reg logic r;`, `wire electrical w;` (A.2.1.3)
          if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier)
            d.discipline = text(mainTok(ch));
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
      default: break;
    }
  }

  // The names that a primitive's terminals or the target of a continuous assignment declare: scalar nets of
  // the default type (IEEE 1364-2005 4.5). (What only an instance names, discipline resolution declares.)
  void declareImplicit(ModuleInfo& m, uint32_t item) {
    std::vector<uint32_t> names;
    switch (kind(item)) {
      case NodeKind::ContinuousAssign: lvalues(lhs(item), names); break;
      case NodeKind::AssignGroup:
        for (uint32_t ch : list(item))
          if (kind(ch) == NodeKind::ContinuousAssign) lvalues(lhs(ch), names);
        break;
      case NodeKind::Instance:
        if (!udps.count(text(mainTok(item)))) return;
        if (const uint32_t body = rhs(item); kind(body) == NodeKind::InstanceBodies)
          for (uint32_t b : list(body))
            for (uint32_t terminal : list(b)) lvalues(terminal, names);
        else
          for (uint32_t terminal : list(body)) lvalues(terminal, names);
        break;
      case NodeKind::GateInst:
        for (uint32_t body : list(item))
          if (kind(body) == NodeKind::InstanceBody)
            for (uint32_t terminal : list(body)) lvalues(terminal, names);
        break;
      default: return;
    }
    for (uint32_t name : names)
      if (!m.decls.contains(text(name))) declare(m, name, DeclInfo{});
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
        case NodeKind::Ident: return mainTok(n);
        case NodeKind::Index:
        case NodeKind::RangeSelect: n = lhs(n); continue;
        default: return kNone32;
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

  int eventDepth = 0;  // inside an event statement (walk)
  // Inside the statement of an explicit D2A event (`@(posedge d) s` of an analog block):
  // its discrete reads have cells of their own, which hold the values after region 1 of
  // the cycle the event happened in (LRM 8.5.3.6; mixedLinkPlan, sim/mixed_runner.cpp).
  int explicitDepth = 0;
  static constexpr std::string_view kAtEvent = "$1b";
  std::string atEvent() const { return explicitDepth ? std::string(kAtEvent) : std::string(); }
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
    auto is = [&](std::initializer_list<std::string_view> names) {
      return std::ranges::any_of(names, [&](std::string_view n) { return callee.starts_with(n); });
    };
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
          if (ck == NodeKind::VarDecl || ck == NodeKind::WireDecl || ck == NodeKind::ParamGroup ||
              ck == NodeKind::EventDecl) {
            for (uint32_t g : list(unwrap(ch)))
              if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator || kind(g) == NodeKind::ParamDecl)
                names.insert(text(mainTok(g)));
          }
        }
        (void)named;
        locals.push_back(std::move(names));
        for (uint32_t ch : list(n)) {
          uint32_t u = unwrap(ch);
          NodeKind ck = kind(u);
          if (ck == NodeKind::Label || ck == NodeKind::VarDecl || ck == NodeKind::WireDecl ||
              ck == NodeKind::ParamGroup || ck == NodeKind::EventDecl)
            continue;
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
        if (ctx == 'A')
          walk(m, lhs(n), ctx, onExpr);  // in a digital process it is an error (checkDigital), not a probe
        walk(m, rhs(n), ctx, onExpr);
        return;
      case NodeKind::Ident: {
        if (DeclInfo* d = find(m, mainTok(n))) (ctx == 'A' ? d->readA : d->readD) = true;
        if (onExpr) (*onExpr)(n);
        return;
      }
      case NodeKind::Call: {
        if (onExpr) (*onExpr)(n);
        if (isAccess(n)) return;  // the arguments name nets and branches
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
        if (ctx == 'A' && kind(n) == NodeKind::EventExpr && lhs(n) && kind(lhs(n)) == NodeKind::Index &&
            kind(lhs(lhs(n))) == NodeKind::Ident)
          if (DeclInfo* d = find(m, mainTok(lhs(lhs(n)))); d && d->kind == DeclInfo::Event)
            walk(m, rhs(lhs(n)), 'D', nullptr);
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
        const bool d2a = ctx == 'A' && lhs(n) && kind(lhs(n)) == NodeKind::EventControl &&
                         std::ranges::any_of(list(lhs(n)), [&](uint32_t item) { return digitalEventItem(m, item); });
        ++eventDepth;
        explicitDepth += d2a;
        walk(m, rhs(n), ctx, onExpr);
        explicitDepth -= d2a;
        --eventDepth;
        return;
      }
      default: break;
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
      default: return;
    }
  }
  // The value of a net declaration assignment, `wire w = a & b;`, `wreal y = 2.0 * x;`: a continuous assignment
  // (IEEE 1364-2005 6.1.1). `ch`: a child of the declaration; 0: it assigns none.
  uint32_t netAssignment(uint32_t decl, uint32_t ch) const {
    const bool net = (kind(decl) == NodeKind::WireDecl && ts.kind(mainTok(decl)) != TK::KwReg) ||
                     (kind(decl) == NodeKind::NetDecl && isWrealDecl(decl));
    if (!net || kind(ch) != NodeKind::Declarator || list(ch).empty() || kind(list(ch).back()) == NodeKind::Range)
      return 0;
    return list(ch).back();
  }
  bool isWrealDecl(uint32_t u) const { return text(mainTok(u)) == "wreal" && !disciplines.count("wreal"); }
  bool assignsNets(uint32_t decl) const {
    return (kind(decl) == NodeKind::WireDecl || kind(decl) == NodeKind::NetDecl) &&
           std::ranges::any_of(list(decl), [&](uint32_t ch) { return netAssignment(decl, ch) != 0; });
  }
  void walkDigitalItem(ModuleInfo& m, uint32_t n, const Visit* onExpr = nullptr) {
    switch (kind(n)) {
      case NodeKind::WireDecl:
      case NodeKind::NetDecl:
        for (uint32_t ch : list(n)) walk(m, netAssignment(n, ch), 'D', onExpr);
        return;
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
      default: walk(m, n, 'D', onExpr); return;
    }
  }

  bool isDigitalRoutine(uint32_t u) const {  // a task, or a function that is not `analog`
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
      if (kind(g) != NodeKind::PortDecl && kind(g) != NodeKind::VarDecl && kind(g) != NodeKind::WireDecl &&
          kind(g) != NodeKind::ParamGroup && kind(g) != NodeKind::EventDecl)
        continue;
      for (uint32_t x : list(g))
        if (kind(x) == NodeKind::Ident || kind(x) == NodeKind::Declarator || kind(x) == NodeKind::ParamDecl)
          names.insert(text(mainTok(x)));
    }
    locals.push_back(std::move(names));
    walk(m, list(u).back(), 'D', onExpr);
    locals.pop_back();
  }

  // ---- generate constructs (IEEE 1364 12.4): the items inside them, with their tokens ----
  static bool isGenerate(NodeKind k) {
    return k == NodeKind::GenerateRegion || k == NodeKind::GenIf || k == NodeKind::GenFor || k == NodeKind::GenCase ||
           k == NodeKind::GenBlock;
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
      default: out.push_back(ModuleInfo::Leaf{u, a, b, body ? u : scope, body}); return;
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
      if (isGenerate(kind(m.items[i])))
        genLeaves(m.rawItems[i], itemFirst(m.rawItems[i]), itemEndRaw(m, i), m.genLeaves, 0, false);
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
      if (isDigitalBehaviour(k) || assignsNets(u)) m.digital = true;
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
              if (kind(arg) == NodeKind::Ident || kind(arg) == NodeKind::Declarator)
                outs.push_back(ts.kind(mainTok(unwrap(g))) != TK::KwInput);
        if (analogFn)
          m.analogFunctions.insert(text(mainTok(u)));
        else if (k == NodeKind::FunctionDecl)
          m.digitalFunctions.insert(text(mainTok(u)));
      }
    }
    for (uint32_t u : all) declareImplicit(m, u);
    for (uint32_t u : all) {
      if (kind(u) == NodeKind::AnalogBlock)
        walk(m, lhs(u), 'A');
      else if (isDigitalBehaviour(kind(u)) || assignsNets(u))
        walkDigitalItem(m, u);
      else if ((kind(u) == NodeKind::TaskDecl || kind(u) == NodeKind::FunctionDecl) && !list(u).empty()) {
        bool analogFn = false;  // a digital task or function: what its body assigns, the digital half assigns
        for (uint32_t g : list(u))
          if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) analogFn = true;
        if (!analogFn) walkRoutine(m, u);
      }
    }
    // The header ends at its `;`; the module at `endmodule`.
    uint32_t t = mainTok(m.node);
    int depth = 0;
    for (; t + 1 < ts.size(); ++t) {
      if (hier::TokenExtents::opens(ts.kind(t)))
        ++depth;
      else if (hier::TokenExtents::closes(ts.kind(t)))
        --depth;
      else if (ts.kind(t) == TK::Semi && depth == 0)
        break;
    }
    m.headerSemi = t;
    if (!m.items.empty()) t = std::max(t, ast.lastToken(NodeId(m.items.back())));
    for (; t + 1 < ts.size() && ts.kind(t) != TK::KwEndmodule; ++t) {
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
  // The first token of a module item: a task, function, branch or alias declaration starts at
  // its keyword (`task`, `analog function`, `branch`, ...), which its node's tokens may not include.
  uint32_t itemFirst(uint32_t raw) const {
    uint32_t first = ast.firstToken(NodeId(raw));
    NodeKind k = kind(raw);
    if (k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl) {
      uint32_t t = first;
      while (t > 0 && first - t < 4 && ts.kind(t) != TK::KwTask && ts.kind(t) != TK::KwFunction) --t;
      if (ts.kind(t) == TK::KwTask || ts.kind(t) == TK::KwFunction)
        first = t > 0 && ts.kind(t - 1) == TK::KwAnalog ? t - 1 : t;
    }
    if (k == NodeKind::BranchDecl || k == NodeKind::BranchArray || k == NodeKind::AliasParam) {
      if (const uint32_t name = mainTok(raw); name > 0 && ts.kind(name - 1) == TK::Comma)
        return name - 1;  // a later name of `branch (p, n) a, b;`
      const TK keyword = k == NodeKind::AliasParam ? TK::KwAliasparam : TK::KwBranch;
      for (uint32_t t = first; t > 0 && ts.kind(t) != TK::Semi; --t)
        if (ts.kind(t) == keyword) return t;
    }
    return first;
  }
  uint32_t itemEndRaw(const ModuleInfo& m, size_t i) const {  // before m.endTok is known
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
  bool isWreal(const DeclInfo& d) const {
    return d.kind == DeclInfo::Net && d.discipline == "wreal" && !disciplines.count("wreal");
  }
  // A net declared without a discipline takes the `default_discipline in force (Verilog-AMS 10.2).
  Domain netDomain(const DeclInfo& d) const {
    if (!d.discipline.empty()) return domainOf(d.discipline);
    if (d.kind != DeclInfo::Net || d.tok == 0) return Domain::None;
    std::string_view netType;  // the keyword of its net declaration (`wire p;`, `tri q;`), if any
    if (d.netDeclTok && isKeyword(ts.kind(d.netDeclTok)))
      netType = kTokenInfo[static_cast<size_t>(ts.kind(d.netDeclTok))].spelling;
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
  // Whether the module's own digital behaviour names `net`, other than in an access function.
  bool usesDigitally(const ModuleInfo& m, const std::string& net) {
    std::function<bool(uint32_t)> names = [&](uint32_t n) {
      if (!n || (kind(n) == NodeKind::Call && isAccess(n))) return false;
      if (kind(n) == NodeKind::Ident && text(mainTok(n)) == net) return true;
      bool any = false;
      ast.forEachChild(NodeId(n), [&](NodeId ch) { any = any || names(ch.v); });
      return any;
    };
    auto behaviour = [&](uint32_t u) {
      return (isDigitalBehaviour(kind(u)) || (kind(u) == NodeKind::Instance && udps.count(text(mainTok(u))))) &&
             names(u);
    };
    return std::ranges::any_of(m.items, [&](uint32_t it) { return behaviour(unwrap(it)); }) ||
           std::ranges::any_of(m.genLeaves, [&](const ModuleInfo::Leaf& l) { return behaviour(l.node); });
  }
  void rule(uint32_t node, const std::string& msg, const std::string& label = "") {
    if (label.empty())
      report(DiagId::MixedRule, node).arg(msg);
    else
      report(DiagId::MixedRule, node).arg(msg).label(label);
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
    return std::string_view("TGMKkmunpfa").find(last) != std::string_view::npos &&
           t.find('\'') == std::string_view::npos && t[0] >= '0' && t[0] <= '9';
  }
  // A delay of the digital context: a number with a scale factor is a real of the analog
  // context (LRM 2.6.2).
  void checkDelay(uint32_t n) {
    if (!n) return;
    for (uint32_t t = ast.firstToken(NodeId(n)), e = exprEnd(n); t <= e && t < ts.size(); ++t)
      if ((ts.kind(t) == TK::RealLiteral || ts.kind(t) == TK::IntLiteral) && scaled(text(t)))
        c.diags.report(DiagId::MixedRule, DiagSpan::token(t))
            .arg("a number with a scale factor (`" + text(t) +
                 "`) is a real of the analog context; a delay of the digital context takes a plain number (LRM 2.6.2)");
  }
  void checkDigital(ModuleInfo& m, uint32_t n, bool inEvent) {
    if (!n) return;
    NodeKind k = kind(n);
    switch (k) {
      case NodeKind::Contribution:
        rule(n, "a contribution statement belongs to an analog block, not to a digital process (LRM 7.3)");
        return;
      case NodeKind::Delay: checkDelay(n); return;
      case NodeKind::DelayStmt:
        checkDelay(lhs(n));
        checkDigital(m, rhs(n), false);
        return;
      case NodeKind::EventControl:
        for (uint32_t item : list(n)) checkDigital(m, item, true);
        return;
      case NodeKind::EventExpr: {
        uint32_t ex = lhs(n);
        if (ex && kind(ex) == NodeKind::Call && isAnalogEventFn(text(mainTok(ex))))
          return;  // an analog event: its own rules
        checkDigital(m, ex, true);
        return;
      }
      case NodeKind::Ident:
        if (inEvent) {
          DeclInfo* d = find(m, mainTok(n));
          if (d && d->kind == DeclInfo::Var && d->assignedA && !d->assignedAFree) d->digitalEvent = true;
          if (d && d->kind == DeclInfo::Var && d->assignedA && d->assignedAFree)
            rule(n, "a digital event control cannot wait on `" + text(mainTok(n)) +
                        "`, a variable the analog block assigns outside an analog event statement (LRM 7.3.6.1, "
                        "8.5.1): use an analog event such as `cross` or `above`");
          else if (d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous)
            rule(n,
                 "a digital event control cannot wait on `" + text(mainTok(n)) +
                     "`, a net of a continuous discipline (LRM 7.3.5): use an analog event such as `cross` or `above`");
        }
        return;
      case NodeKind::Call: {
        std::string f = text(mainTok(n));
        if (inEvent && isAccess(n)) {
          rule(n, "a digital event control cannot wait on the probe `" + f +
                      "(...)` (LRM 7.3.5): use an analog event such as `cross` or `above`");
          return;
        }
        if (isAccess(n)) return;
        if (m.analogFunctions.count(f)) {
          rule(n, "the analog function `" + f + "` can be called only from the analog context (LRM 4.7)");
          return;
        }
        if (ts.kind(mainTok(n)) == TK::Identifier) {
          uint32_t b = findBuiltin(f);
          if (b != kNone32 && (kBuiltins[b].cls == BuiltinClass::AnalogOp || kBuiltins[b].cls == BuiltinClass::Event ||
                               kBuiltins[b].cls == BuiltinClass::Noise)) {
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
            rule(call, "the system task `" + text(mainTok(call)) +
                           "` is not allowed in a digital process (LRM 9.2, Table 9-1 to 9-17)");
            return;
          }
        }
        break;
      }
      default: break;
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
  bool inInitial = false;  // in an analog initial block
  // An operand of `===`, `!==` or a case label: x and z digits may stand in it, in a concatenation too.
  void checkFourState(ModuleInfo& m, uint32_t n) {
    if (!n || fourStateLiteral(n)) return;
    if (kind(n) == NodeKind::Concat) {
      for (uint32_t ch : list(n)) checkFourState(m, ch);
    } else if (kind(n) == NodeKind::Replicate) {
      checkAnalog(m, lhs(n));
      checkFourState(m, rhs(n));
    } else {
      checkAnalog(m, n);
    }
  }
  void checkAnalog(ModuleInfo& m, uint32_t n) {
    if (!n) return;
    NodeKind k = kind(n);
    if (k == NodeKind::Block) {  // a named block's declarations hide the module's (as in walk)
      std::unordered_set<std::string> names;
      for (uint32_t ch : list(n)) {
        NodeKind ck = kind(unwrap(ch));
        if (ck == NodeKind::VarDecl || ck == NodeKind::ParamGroup)
          for (uint32_t g : list(unwrap(ch)))
            if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator || kind(g) == NodeKind::ParamDecl)
              names.insert(text(mainTok(g)));
      }
      locals.push_back(std::move(names));
      ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalog(m, ch.v); });
      locals.pop_back();
      return;
    }
    if (k == NodeKind::Case && !list(n).empty()) {
      checkFourState(m, list(n)[0]);
      for (uint32_t ch : list(n).subspan(1)) checkAnalog(m, ch);
      return;
    }
    // LRM 7.3.2: x and z exist in the analog context only as operands of === and !== and
    // as case labels.
    if (k == NodeKind::Binary && (ts.kind(mainTok(n)) == TK::CaseEq || ts.kind(mainTok(n)) == TK::CaseNe)) {
      for (uint32_t op : {lhs(n), rhs(n)}) checkFourState(m, op);
      return;
    }
    if (k == NodeKind::CaseItem) {
      std::span<const uint32_t> it = list(n);
      for (size_t j = 0; j < it.size(); ++j) j + 1 == it.size() ? checkAnalog(m, it[j]) : checkFourState(m, it[j]);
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
        rule(n, "an analog initial block reads `" + text(mainTok(n)) +
                    "`, a digital value (LRM 5.2.1: digital values cannot be accessed from the analog initial block)");
      if (d && discreteRead(*d) && d->vector && vectorWidth(*d, &m) > 31)
        rule(n, "the analog context reads `" + text(mainTok(n)) +
                    "`, a discrete bit grouping wider than 31 bits (LRM 7.3.2): select at most 31 bits");
    }
    if ((k == NodeKind::Index || k == NodeKind::RangeSelect) && inInitial) {
      uint32_t base = lhs(n);
      while (kind(base) == NodeKind::Index || kind(base) == NodeKind::RangeSelect) base = lhs(base);
      if (DeclInfo* d = kind(base) == NodeKind::Ident ? find(m, mainTok(base)) : nullptr; d && discreteRead(*d))
        return checkAnalog(m, base);
    }
    if (k == NodeKind::Index && kind(lhs(n)) == NodeKind::Ident) {
      DeclInfo* d = find(m, mainTok(lhs(n)));
      if (d && discreteRead(*d)) {
        checkAnalog(m, rhs(n));
        return;  // one bit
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
          if (w > 31)
            rule(n, "the analog context reads a discrete bit grouping of " + std::to_string(w) +
                        " bits, wider than 31 bits (LRM 7.3.2)");
        }
        return;  // the select itself is checked; its base is read through it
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
      case NodeKind::Release:  // `disable` is an analog event statement (LRM A.6.4): sema's rule
        rule(n, std::string("a digital statement (`") + std::string(info(k).dumpName) +
                    "`) is not allowed in an analog block (LRM 5.2, Annex C)");
        return;
      case NodeKind::Call:
        if (ts.kind(mainTok(n)) == TK::Identifier && m.digitalFunctions.count(text(mainTok(n)))) {
          rule(n, "the digital function `" + text(mainTok(n)) +
                      "` can be called only from the digital context (LRM 7.3, 10.4)");
          return;
        }
        break;
      case NodeKind::Assign: {
        uint32_t t = lvalueName(lhs(n));
        DeclInfo* d = t == kNone32 ? nullptr : find(m, t);
        if (d &&
            (d->kind == DeclInfo::Net || (d->kind == DeclInfo::Var && (d->type == TK::KwReg || d->type == TK::KwTime))))
          rule(lhs(n), "an analog procedural assignment targets an integer, real or string variable, not `" + text(t) +
                           "` (LRM 5.8, 7.3)");
        break;
      }
      default: break;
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
      if (k == NodeKind::Instance && text(mainTok(i)) == m.name && lhs(i) && kind(lhs(i)) == NodeKind::ParamAssigns)
        return false;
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
        if (!boundValue(m, lhs(n), a, depth + 1, defaults) || !boundValue(m, rhs(n), b, depth + 1, defaults))
          return false;
        TK op = ts.kind(mainTok(n));
        if (op == TK::Plus)
          v = a + b;
        else if (op == TK::Minus)
          v = a - b;
        else if (op == TK::Star)
          v = a * b;
        else
          return false;
        return true;
      }
      case NodeKind::Ident: {
        if (!m) return false;
        auto it = m->decls.find(text(mainTok(n)));
        if (it == m->decls.end() || it->second.kind != DeclInfo::Param || !it->second.node ||
            (!defaults && !paramsFixed(*m)))
          return false;
        for (uint32_t ch : list(it->second.node))
          if (kind(ch) == NodeKind::ParamDecl && text(mainTok(ch)) == text(mainTok(n)))
            return boundValue(m, lhs(ch), v, depth + 1, defaults);
        return false;
      }
      default: return false;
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
      bool zero =
          st == TK::KwSupply0 || st == TK::KwStrong0 || st == TK::KwPull0 || st == TK::KwWeak0 || st == TK::KwHighz0;
      bool one =
          st == TK::KwSupply1 || st == TK::KwStrong1 || st == TK::KwPull1 || st == TK::KwWeak1 || st == TK::KwHighz1;
      if ((g == TK::KwPullup && zero) || (g == TK::KwPulldown && one))
        c.diags.report(DiagId::MixedRule, DiagSpan::token(lhs(ch)))
            .arg(std::string("a ") + (g == TK::KwPullup ? "pullup" : "pulldown") + " with a single strength takes a " +
                 (g == TK::KwPullup ? "1" : "0") + "-side strength (IEEE 1364-2005 A.3.2: pullup_strength)");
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
              rule(ch,
                   "a parallel path (`=>`) connects one source to one destination (IEEE 1364-2005 14.2.2): use `*>` "
                   "for a full connection");
        }
        for (uint32_t ch : list(n))
          if (kind(ch) == NodeKind::Delay) {
            size_t k = list(ch).size();
            if (k != 1 && k != 2 && k != 3 && k != 6 && k != 12)
              rule(ch,
                   "a path delay has 1, 2, 3, 6 or 12 values, not " + std::to_string(k) + " (IEEE 1364-2005 14.3.1)");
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
          if (up && up->kind == DeclInfo::Net && up->discipline != "wreal" && up->type != TK::KwWire &&
              up->type != TK::KwTri)
            rule(e, "port `" + port + "` of instance `" + text(mainTok(body)) +
                        "` is a `wreal`; it connects to a `wreal`, `wire` or `tri` net only, not to `" + text(nameTok) +
                        "` (LRM 3.7)");
          else if (up && up->kind == DeclInfo::Net && up->discipline.empty() &&
                   up->vector == (pd->second.wrealRange != 0) && !up->port && isWreal(pd->second)) {
            up->discipline = "wreal";  // "the resulting single net will be assigned as wreal"
            up->mergedWreal = true;
            wrealVector(*up);
          }
        }
        if (pd == child.decls.end() || pd->second.kind != DeclInfo::Net || netDomain(pd->second) != Domain::Continuous)
          continue;
        if (lvalueName(e) != kNone32 || kind(e) == NodeKind::Concat) continue;
        rule(e, "port `" + port + "` of instance `" + text(mainTok(body)) +
                    "` has a continuous discipline: its actual must be a net, not an expression (LRM 6.5.4, 7.3)");
      }
    }
  }
  std::unordered_map<std::string, int> wrealDrivers;  // of a net, or an element of a vector by its index as written
  std::string spelled(uint32_t n) const {
    std::string s;
    for (uint32_t t = exprStart(n), e = exprEnd(n); t <= e; ++t) s += text(t);
    return s;
  }
  // A format string of the digital context with `%r` (LRM 9.4.7, a Verilog-AMS
  // conversion): each consuming conversion needs an argument.
  void checkFormat(uint32_t call) {
    std::span<const uint32_t> args = list(call);
    std::string f = text(mainTok(call));
    size_t first = (f.rfind("$f", 0) == 0 || f.rfind("$s", 0) == 0) ? 1 : 0;  // $fwrite(fd, ...), $swrite(s, ...)
    if (args.size() <= first || kind(args[first]) != NodeKind::StringLit) return;
    std::string fmt = text(mainTok(args[first]));
    size_t consuming = 0;
    bool r = false;
    for (size_t i = 0; i + 1 < fmt.size(); ++i) {
      if (fmt[i] != '%') continue;
      size_t j = i + 1;
      while (j < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[j])) || fmt[j] == '.' || fmt[j] == '-'))
        ++j;
      if (j >= fmt.size()) break;
      char k = static_cast<char>(std::tolower(static_cast<unsigned char>(fmt[j])));
      if (k == 'r') r = true;
      if (k != '%' && k != 'm' && k != 'l') ++consuming;
      i = j;
    }
    size_t given = args.size() - first - 1;
    if (r && consuming > given)
      rule(call, "the format of `" + f + "` has " + std::to_string(consuming) + " consuming format specifiers but " +
                     std::to_string(given) + " arguments follow it (LRM 9.4.7)");
  }
  void checkPortTypes(uint32_t pd) {
    TK dir = ts.kind(mainTok(pd));
    if (dir == TK::KwOutput) {  // output_variable_type ::= integer | time (A.2.2.1): not real
      for (uint32_t ch : list(pd))
        if (kind(ch) == NodeKind::Modifier &&
            (ts.kind(mainTok(ch)) == TK::KwReal || ts.kind(mainTok(ch)) == TK::KwRealtime))
          c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(ch)))
              .arg("an output port variable is an `integer` or a `time`, not a `" + text(mainTok(ch)) +
                   "` (IEEE 1364-2005 A.2.2.1, LRM A.2.2.1)");
      return;
    }
    for (uint32_t ch : list(pd))
      if (kind(ch) == NodeKind::Modifier) {
        TK mk = ts.kind(mainTok(ch));
        if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwReal || mk == TK::KwTime || mk == TK::KwRealtime)
          c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(ch)))
              .arg(std::string("an ") + (dir == TK::KwInput ? "input" : "inout") + " port is a net, not a `" +
                   text(mainTok(ch)) + "` variable (IEEE 1364-2005 12.3.3, LRM 6.5.3)");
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
        c.diags.report(DiagId::MixedBothContexts, DiagSpan::token(d.assignTokA))
            .arg(name)
            .label("assigned in the analog context here")
            .secondary(DiagSpan::token(d.assignTokD ? d.assignTokD : d.tok), "and in the digital context here");
    }
    std::vector<uint32_t> all = m.items;  // with the items inside generate constructs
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
          if (kind(ch) == NodeKind::ContinuousAssign)
            assigns.push_back(ch);
          else if (kind(ch) == NodeKind::Delay)
            checkDelay(ch);
        }
        for (uint32_t a : assigns) {
          std::vector<uint32_t> targets;
          lvalues(lhs(a), targets);
          for (uint32_t t : targets)
            if (DeclInfo* d = find(m, t);
                d && d->discipline == "wreal" &&
                ++wrealDrivers[m.name + "." + text(t) +
                               (d->wrealRange && kind(lhs(a)) == NodeKind::Index ? "[" + spelled(rhs(lhs(a))) + "]"
                                                                                 : "")] == 2)
              c.diags.report(DiagId::MixedRule, DiagSpan::token(t))
                  .arg("`" + text(t) + "` is a real-valued net (`wreal`): it has at most one driver (LRM 6.5.3)");
          for (uint32_t t : targets) {
            DeclInfo* d = find(m, t);
            if (d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous)
              c.diags.report(DiagId::MixedRule, DiagSpan::token(t))
                  .arg("a continuous assignment drives `" + text(t) + "`, a net of the continuous discipline `" +
                       d->discipline + "` (LRM 7.3): an analog block drives it with a contribution");
          }
          checkDigital(m, rhs(a), false);
        }
      } else if (k == NodeKind::GateInst) {
        checkPullStrength(u);
        for (uint32_t ch : list(u)) {
          if (kind(ch) == NodeKind::Delay) checkDelay(ch);
          if (kind(ch) != NodeKind::InstanceBody) continue;
          for (uint32_t conn : list(ch))
            if (continuousNet(m, conn) && defaultDisciplineAt(c.tokens, mainTok(m.node), {}).empty())
              rule(conn, "a terminal of the primitive `" + text(mainTok(u)) + "` is connected to `" +
                             text(lvalueName(conn)) +
                             "`, a net of a continuous discipline: a primitive's terminals are discrete, and without a "
                             "`default_discipline no connect module can be placed (LRM 3.9, 7.8)");
        }
      } else if (k == NodeKind::SpecifyBlock) {
        checkSpecify(u);
        checkDigital(m, u, false);
      } else if (isDigitalBehaviour(k)) {
        checkDigital(m, u, false);
      } else if (k == NodeKind::WireDecl) {
        for (uint32_t ch : list(u))
          if (kind(ch) == NodeKind::Delay)
            checkDelay(ch);
          else
            checkDigital(m, netAssignment(u, ch), false);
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
      c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(modules[0].node)))
          .arg(
              "the source has no module to elaborate: a connect module is instantiated by the connect module insertion "
              "phase, never on its own (LRM 7.6, 6.2)");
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
      for (uint32_t it : m.items) {  // `electrical u.l.a;` (LRM 3.10): a continuous net of that instance's module
        const uint32_t u = unwrap(it);
        if (kind(u) != NodeKind::NetDecl || domainOf(text(mainTok(u))) != Domain::Continuous) continue;
        for (uint32_t ch : list(u)) {
          const uint32_t name = kind(ch) == NodeKind::Declarator && !list(ch).empty() ? list(ch)[0] : ch;
          const DeclInfo* d = nullptr;
          ModuleInfo* of = nullptr;
          std::string path;
          bool element = false;
          if (kind(name) != NodeKind::Member || !hierDecl(m, name, d, of, path, element)) continue;
          of->relevantA = true;
          const std::string net = text(
              d->tok);  // as if it were declared so there: its value is no digital one, and no connect module stands inside a module's own behaviour (7.8)
          if (d->kind == DeclInfo::Net && !d->discipline.starts_with("wreal") && usesDigitally(*of, net))
            rule(name, "digital behaviour of module `" + of->name + "` uses `" + net +
                           "`, which this declaration gives the continuous discipline `" + text(mainTok(u)) +
                           "` as if it stood in the module (LRM 3.10, 7.3)");
        }
      }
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
    for (bool changed = true; changed;) {
      changed = false;
      for (const ModuleInfo& m : modules) {
        if (md->digitalModules.contains(m.name)) continue;
        std::vector<uint32_t> all = m.items;
        for (const ModuleInfo::Leaf& l : m.genLeaves) all.push_back(l.node);
        const bool below = std::any_of(all.begin(), all.end(), [&](uint32_t u) {
          return kind(u) == NodeKind::Instance && md->digitalModules.contains(text(mainTok(u)));
        });
        if (m.digital || below) md->digitalModules.insert(m.name), changed = true;
      }
    }
  }

  // ---- the two programs ----
  struct ModuleEdits {
    std::vector<Rewriter::Tok> declsA, declsD;  // declarations after the header
    std::vector<Rewriter::Tok> preA, postA;     // statements at the start / end of the analog behaviour
    std::vector<Rewriter::Tok> processesD;      // items added to the digital program
  };
  // The edits of one scope: the module's own, or a generate block's, whose declarations and
  // statements go into that block (each of its instances has its own cells).
  struct ScopeEdits : ModuleEdits {
    std::unordered_set<std::string> cells;   // the cells of discrete values it declares (Read, below)
    std::unordered_set<std::string> events;  // the `$mxe` counters declared
  };
  int linkCounter = 0;  // the k of `mx$p<k>`, `mx$f<k>`, ...
  struct Item {
    uint32_t u, a, b, scope;  // an item, its tokens, the generate block it is in (0: none)
    bool bare;
  };
  std::vector<Item> itemsOf(
      const ModuleInfo& m) const {  // the items of the module and those inside its generate constructs
    std::vector<Item> out;
    for (size_t i = 0; i < m.items.size(); ++i)
      if (!isGenerate(kind(m.items[i])))
        out.push_back(Item{m.items[i], itemFirst(m.rawItems[i]), itemEnd(m, i), 0, false});
    for (const ModuleInfo::Leaf& l : m.genLeaves) out.push_back(Item{l.node, l.a, l.b, l.scope, l.bare});
    return out;
  }
  // `head` at the start of a generate block, `tail` at its end; a body written without
  // begin-end gets them (it may lose its only item).
  void insertInScope(Rewriter& rw, const std::vector<Item>& items, uint32_t scope,
                     const std::vector<Rewriter::Tok>& head, const std::vector<Rewriter::Tok>& tail) {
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

  void addDecl(Rewriter& rw, std::vector<Rewriter::Tok>& to, TK type, const std::string& name,
               const char* init = nullptr) {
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
  uint32_t rangeOf(const DeclInfo& d) const {  // the Range of a vector's declaration, 0: none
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
  void copyRange(Rewriter& rw, std::vector<Rewriter::Tok>& to, uint32_t a, uint32_t b) {
    for (uint32_t t = a; t <= b; ++t) to.push_back(rw.orig(t));
  }
  void appendRange(Rewriter& rw, std::vector<Rewriter::Tok>& to, uint32_t range) {  // `[l:r]`, as written
    uint32_t open = ast.firstToken(NodeId(range));
    while (ts.kind(open) != TK::LBracket) --open;
    copyRange(rw, to, open, matching(open));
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
      const Item* firstAnalog = nullptr;               // of the module's own scope
      std::unordered_set<std::string> withDiscipline;  // the nets that a discipline declaration declares
      for (const Item& v : items)
        if (kind(v.u) == NodeKind::NetDecl)
          for (uint32_t g : list(v.u))
            if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) withDiscipline.insert(text(mainTok(g)));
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
        if (k == NodeKind::NetDecl && isWrealDecl(u)) {
          rw.drop(a, b);  // a real-valued net: the analog half reads it through its cell
          continue;
        }
        if (k == NodeKind::WireDecl && ts.kind(mainTok(u)) != TK::KwReg) {
          // `wire y; ddiscrete y;`: for the analog program the discipline declaration is the net
          // The rest becomes `wire names;`: the analog program needs a net for what it
          // connects and its range, not its net type, strength or delay.
          uint32_t ownDisc = 0;  // `reg logic r;`: for the analog program the net `logic r;`
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::Identifier) ownDisc = mainTok(g);
          std::vector<Rewriter::Tok> plain{ownDisc ? rw.orig(ownDisc) : rw.kw(TK::KwWire)};
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Range) appendRange(rw, plain, g);
          const size_t head = plain.size();
          for (uint32_t g : list(u))
            if ((kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator) &&
                !withDiscipline.count(text(mainTok(g)))) {
              if (plain.size() > head) plain.push_back(rw.punct(TK::Comma));
              plain.push_back(rw.orig(mainTok(g)));
            }
          plain.push_back(rw.punct(TK::Semi));
          rw.replace(a, b, plain.size() > head + 1 ? plain : std::vector<Rewriter::Tok>{});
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
              if (mk == TK::KwReg || mk == TK::KwInteger || mk == TK::KwTime || mk == TK::KwReal ||
                  mk == TK::KwRealtime)
                variable = true;
            } else if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
              auto d = m.decls.find(text(mainTok(ch)));
              if (d == m.decls.end() || !d->second.assignedD) digitalOnly = false;
            }
          }
          if (variable && digitalOnly) {
            std::vector<Rewriter::Tok> plain{rw.kw(ts.kind(mainTok(u)))};
            for (uint32_t ch : list(u))
              if (kind(ch) == NodeKind::Range) appendRange(rw, plain, ch);
            const size_t head = plain.size();
            for (uint32_t ch : list(u))
              if (kind(ch) == NodeKind::Ident || kind(ch) == NodeKind::Declarator) {
                if (plain.size() > head) plain.push_back(rw.punct(TK::Comma));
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
          if (!firstAnalog && it.scope == 0 && ts.kind(mainTok(u) + 1) != TK::KwInitial)
            firstAnalog = &it;  // not an analog initial block
          rewriteAnalog(rw, m, in, u);
        }
      }
      // Digital probes and analog events of digital processes: evaluated by the analog program.
      for (const Item& it : items)
        if (isDigitalBehaviour(kind(it.u)) || isDigitalRoutine(it.u) || assignsNets(it.u))
          linkDigitalItem(rw, m, scopes[it.scope], it.u);
      // Analog variables read by the digital half are made to keep their value (cells).
      for (auto& [name, d] : m.decls)
        if (d.kind == DeclInfo::Var && d.assignedA &&
            (d.readD || c.options.vpiAccess)) {  // with a VPI application: any, it may wait for a change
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
      if (!firstAnalog) {  // no analog block: one of its own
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
        case TK::KwConfig: --a; break;
        default: break;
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
      uint32_t from = ast.firstToken(NodeId(names[j])), to = extents.operandEnd(from);
      size_t next = j + 1;
      if (next < names.size())
        to = ast.firstToken(NodeId(names[next])) - 1;  // the comma after it
      else {
        size_t prev = j;
        while (prev > 0 && gone[prev - 1]) --prev;
        if (prev > 0) from = extents.operandEnd(ast.firstToken(NodeId(names[prev - 1]))) + 1;  // the comma before it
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
    if (kind(e) == NodeKind::Concat)
      return std::ranges::all_of(list(e), [&](uint32_t part) { return namesNets(m, part); });
    const uint32_t name = lvalueName(e);
    if (name == kNone32) return false;
    auto d = m.decls.find(text(name));
    return d == m.decls.end() || d->second.kind == DeclInfo::Net;  // undeclared: an implicit net
  }

  // The tokens of each connection in the list of an instance (`last < first`: an empty one).
  std::vector<hier::TokenExtent> connections(uint32_t body) const {
    std::vector<hier::TokenExtent> all;
    uint32_t t = mainTok(body) + 1;
    while (ts.kind(t) == TK::LBracket) t = matching(t) + 1;  // `u[3:0] (...)`
    do {
      all.push_back({t + 1, extents.operandEnd(t + 1)});
      t = all.back().last + 1;
    } while (ts.kind(t) == TK::Comma);
    return all;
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
    for (uint32_t body : bodies) {
      const std::vector<hier::TokenExtent> written = connections(body);
      for (size_t pos = 0; uint32_t conn : list(body)) {
        if (kind(conn) == NodeKind::Range) continue;
        const uint32_t e = kind(conn) == NodeKind::PortConn ? lhs(conn) : conn;
        const size_t at = pos++;
        if (!e || kind(e) == NodeKind::EmptyArg) continue;
        bool real = false;  // a real-valued port is no net of the analog program
        if (child != moduleIndex.end()) {
          const ModuleInfo& cm = modules[child->second];
          const std::string port = kind(conn) == NodeKind::PortConn ? text(mainTok(conn))
                                   : at < cm.ports.size()           ? cm.ports[at]
                                                                    : std::string();
          if (auto d = cm.decls.find(port); d != cm.decls.end()) real = isWreal(d->second);
        }
        if (!real && namesNets(m, e)) continue;
        if (kind(conn) == NodeKind::PortConn)
          rw.drop(mainTok(conn) + 2, matching(mainTok(conn) + 1) - 1);  // `.p(` stays
        else if (at < written.size() && written[at].first <= written[at].last)
          rw.drop(written[at].first, written[at].last);
      }
    }
  }

  std::map<std::string, std::string> hierIds;   // reading module and path -> the name of its cells
  std::unordered_set<uint32_t> countedAssigns;  // statements with their event counters written
  std::unordered_map<std::string, std::unordered_set<std::string>> blockLabels;  // per module: its generate blocks
  // Whether the hierarchical name `n`, read in module m, is a digital object: through
  // instances and generate blocks, from here or from a module above (LRM 6.7). `path` as the
  // digital program spells it.
  bool hierDecl(ModuleInfo& m, uint32_t n, const DeclInfo*& found, ModuleInfo*& of, std::string& path, bool& element) {
    std::vector<std::pair<std::string, std::string>> comps;  // name, `[k]`
    for (uint32_t x = n; x;) {
      std::string index;
      if (kind(x) == NodeKind::Index) {
        int64_t k = 0;
        if (!constInt(rhs(x), k)) return false;
        index = "[" + std::to_string(k) + "]";
        x = lhs(x);
      }
      if (kind(x) != NodeKind::Member && kind(x) != NodeKind::Ident &&
          !(kind(x) == NodeKind::Call && text(mainTok(x)) == "$root"))
        return false;
      comps.insert(comps.begin(), {text(mainTok(x)), index});
      x = kind(x) == NodeKind::Member ? lhs(x) : 0;
    }
    auto labels = [&](const ModuleInfo& of) -> const std::unordered_set<std::string>& {
      auto [it, fresh] = blockLabels.try_emplace(of.name);
      if (fresh) {
        std::function<void(uint32_t)> collect = [&](uint32_t x) {
          if (!x) return;
          if (kind(x) == NodeKind::Label) it->second.insert(text(mainTok(x)));
          if (const NodeKind k = kind(x); k == NodeKind::AnalogBlock || isDigitalBehaviour(k) ||
                                          k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl)
            return;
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
        else
          body(r);
      };
      for (uint32_t u : of.items) look(u);
      for (const ModuleInfo::Leaf& l : of.genLeaves) look(l.node);
      return target;
    };
    ModuleInfo* cur = &m;
    const bool rooted = comps.size() > 2 && comps[0].first == "$root";  // `$root.top.u.q` (LRM 6.2.1)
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
    path += comps.back().first;
    auto d = cur->decls.find(comps.back().first);
    if (d == cur->decls.end()) return false;
    found = &d->second;
    of = cur;
    element = !comps.back().second.empty();
    return true;
  }
  // ... a discrete one, whole; `event`: or a named event, or one of an array of them.
  bool hierDigital(ModuleInfo& m, uint32_t n, const DeclInfo*& found, const ModuleInfo*& of, std::string& path,
                   bool event = false) {
    ModuleInfo* in = nullptr;
    bool element = false;
    if (!hierDecl(m, n, found, in, path, element)) return false;
    of = in;
    return (event && found->kind == DeclInfo::Event) || (!element && discreteRead(*found));
  }

  // ---- reads of discrete objects in the analog program (LRM 7.3.1, 7.3.2) ----
  // A read becomes a call that sema knows (src/sema/four_state.cpp), of the value's two planes (a: 1 or x, b: x or z),
  // cells the runner fills: `d` is `$mx$known(d$mxa, d$mxb, <left>, <right>)`, `r[i]` of an array
  // `$mx$word(0, r$mxa, r$mxb, i, <left>, <right>)`, and bits at a run-time place are `$mx$bit(<lowest>,
  // <how many>, <width>, <cells>...)` and `$mx$word(<how many>, <width>, <cells>..., i, <lowest>)`. x or z
  // in it is an error where a solution uses the value; `===`, `!==` and `case` compare the planes.
  // A `time` (Table 7-1 does not have it) is read as its value; one beyond 31 bits is an error of the run.
  // The cells' names (mixedLinkPlan, run.cpp): `$mxa`, `$mxb` the whole value; `$mxsa7_4`, `$mxsb7_4`
  // the bits [7:4]; `$mxoad[k]`, `$mxobd[k]` 31 bits from the offset 31*k of a range that depends on a
  // parameter (`d` or `u`: which way it runs); `$mxd` a real or a string.
  struct Read {
    const DeclInfo* d = nullptr;
    const ModuleInfo* of = nullptr;  // the module that declares it
    std::string base, name;          // what its cells' names start with; its own name
    bool here = true;                // declared in the reading module: a parameter in its ranges means the same here
    std::vector<uint32_t> chain;     // the selects written, innermost first
    std::vector<uint32_t> index;     // the word of an array: an expression per dimension; empty: no word is selected
    uint32_t bits = 0;               // the select of the vector or the word: an Index or a RangeSelect, 0: none
  };
  // The dimensions of an array, or of a vector of wreal: Range nodes.
  std::vector<uint32_t> dimensionsOf(const DeclInfo& d) const {
    std::vector<uint32_t> dims;
    if (d.wrealRange) return {d.wrealRange};
    if (!d.array || !d.node || !d.tok) return dims;
    for (uint32_t ch : list(unwrap(d.node)))
      if (kind(ch) == NodeKind::Declarator && text(mainTok(ch)) == text(d.tok))
        for (uint32_t g : list(ch))
          if (kind(g) == NodeKind::Range) dims.push_back(g);
    return dims;
  }
  bool readOf(ModuleInfo& m, uint32_t n, Read& r) {
    uint32_t x = n;
    for (; kind(x) == NodeKind::Index || kind(x) == NodeKind::RangeSelect; x = lhs(x))
      r.chain.insert(r.chain.begin(), x);
    if (kind(x) == NodeKind::Ident) {
      r.d = find(m, mainTok(x));
      if (!r.d || !discreteRead(*r.d)) return false;
      r.of = &m;
      r.base = r.name = text(mainTok(x));
      if (r.name.contains('.')) {  // the halves find each other's names by their paths (mixedLinkPlan)
        report(DiagId::MixedUnsupported, x)
            .arg("an analog block's read of the discrete object `\\" + r.name + " `, whose name has a period,");
        return false;
      }
    } else if (kind(x) == NodeKind::Member) {  // a digital object of another scope
      std::string path;
      if (!hierDigital(m, x, r.d, r.of, path)) return false;
      std::string& id = hierIds[m.name + ":" + path];
      if (id.empty()) {
        id = "mx$h" + std::to_string(md->hierReads.size());
        md->hierReads[id] = path;
      }
      r.base = id;
      r.name = path.substr(path.rfind('.') + 1);
      r.here = false;
    } else {
      return false;
    }
    const size_t dims = dimensionsOf(*r.d).size();
    if (r.chain.size() >= dims && std::all_of(r.chain.begin(), r.chain.begin() + static_cast<std::ptrdiff_t>(dims),
                                              [&](uint32_t s) { return kind(s) == NodeKind::Index; })) {
      for (size_t k = 0; k < dims; ++k) r.index.push_back(rhs(r.chain[k]));
      if (r.chain.size() > dims) r.bits = r.chain[dims];
    }
    return true;
  }
  // A bound of a range of the object read: its value, or its tokens if a parameter is in it. False: a
  // parameter of another module.
  bool boundTokens(Rewriter& rw, const Read& r, uint32_t bound, std::vector<Rewriter::Tok>& to) {
    int64_t v = 0;
    if (boundValue(nullptr, bound, v)) {
      if (v < 0)
        to.insert(to.end(), {rw.punct(TK::LParen), rw.punct(TK::Minus), rw.intLit(-v), rw.punct(TK::RParen)});
      else
        to.push_back(rw.intLit(v));
      return true;
    }
    if (!r.here) return false;
    to.push_back(rw.punct(TK::LParen));
    copyRange(rw, to, exprStart(bound), exprEnd(bound));
    to.push_back(rw.punct(TK::RParen));
    return true;
  }
  // The name of the cell `<base><suffix>`, declared once in the scope being rewritten, with the array's
  // dimensions; `chunks`: and one for the 31-bit pieces of a word.
  std::string cell(Rewriter& rw, const Read& r, const std::string& suffix, TK type, bool chunks = false,
                   bool down = true) {
    const std::string full = r.base + suffix + atEvent();
    if (isWreal(*r.d)) md->wreals.insert(r.of->name + "." + r.name);
    if (!cur->cells.insert(full).second) return full;
    std::vector<Rewriter::Tok> decl{rw.kw(type), rw.ident(full)};
    bool ok = true;
    for (uint32_t dim : dimensionsOf(*r.d)) {
      decl.push_back(rw.punct(TK::LBracket));
      ok = boundTokens(rw, r, lhs(dim), decl) && ok;
      decl.push_back(rw.punct(TK::Colon));
      ok = boundTokens(rw, r, rhs(dim), decl) && ok;
      decl.push_back(rw.punct(TK::RBracket));
    }
    if (chunks) {
      const uint32_t range = rangeOf(*r.d);
      decl.insert(decl.end(), {rw.punct(TK::LBracket), rw.intLit(0), rw.punct(TK::Colon), rw.punct(TK::LParen)});
      ok = boundTokens(rw, r, down ? lhs(range) : rhs(range), decl) && ok;
      decl.push_back(rw.punct(TK::Minus));
      ok = boundTokens(rw, r, down ? rhs(range) : lhs(range), decl) && ok;
      decl.insert(decl.end(), {rw.punct(TK::RParen), rw.punct(TK::Slash), rw.intLit(31), rw.punct(TK::RBracket)});
    }
    decl.push_back(rw.punct(TK::Semi));
    if (!ok)
      c.diags.report(DiagId::MixedUnsupported, DiagSpan::token(r.d->tok))
          .arg("a hierarchical name, in an analog block, for a word or for run-time bits of `" + r.name +
               "`, whose range depends on a parameter,");
    else
      cur->declsA.insert(cur->declsA.end(), decl.begin(), decl.end());
    return full;
  }
  // What the read `n` is in the analog program; false: `n` is none.
  bool readTokens(Rewriter& rw, ModuleInfo& m, uint32_t n, std::vector<Rewriter::Tok>& out) {
    Read r;
    if (!readOf(m, n, r)) return false;
    using Toks = std::vector<Rewriter::Tok>;
    const DeclInfo& d = *r.d;
    const TK type = varTypeFor(d);
    auto add = [](Toks& to, const Toks& from) {
      to.insert(to.end(), from.begin(), from.end());
    };
    const bool array = !dimensionsOf(d).empty();
    if (type != TK::KwInteger ||
        (array &&
         r.index.empty())) {  // a real, a string, a whole array or a part of one: the cells under the selects written
      out = {rw.ident(cell(rw, r, type == TK::KwInteger ? "$mxa" : "$mxd", type))};
      if (type == TK::KwInteger) cell(rw, r, "$mxb", type);  // sema finds it by its name (cellElement)
      for (uint32_t s : r.chain) {
        out.push_back(rw.punct(TK::LBracket));
        copyReads(rw, m, kind(s) == NodeKind::RangeSelect ? ast.pairFirst(rhs(s)).v : rhs(s), out);
        if (kind(s) == NodeKind::RangeSelect) {
          out.push_back(rw.orig(mainTok(s)));
          copyReads(rw, m, ast.pairSecond(rhs(s)).v, out);
        }
        out.push_back(rw.punct(TK::RBracket));
      }
      return true;
    }
    auto comma = [&](Toks& to) {
      to.push_back(rw.punct(TK::Comma));
    };
    const bool word = array;
    const bool integer = d.kind == DeclInfo::Var && d.type == TK::KwInteger,
               time = d.kind == DeclInfo::Var && d.type == TK::KwTime;
    const uint32_t range = rangeOf(d);
    Toks left, right;  // the declared bounds
    bool sized = true;
    int64_t L = 0, R = 0;
    bool known = true;
    if (range) {
      sized = boundTokens(rw, r, lhs(range), left) && boundTokens(rw, r, rhs(range), right);
      known = boundValue(nullptr, lhs(range), L) && boundValue(nullptr, rhs(range), R);
    } else {
      L = integer ? 31 : time ? 63 : 0;
      left = {rw.intLit(L)};
      right = {rw.intLit(0)};
    }
    // `$mx$known(a, b, ...` or `$mx$word(0, a, b, index..., ...`, then how wide the value is.
    auto wholeCells = [&](const std::string& suffixA, const std::string& suffixB, const Toks& l, const Toks& rt,
                          bool haveWidth) {
      out = {rw.tok(TK::SystemIdentifier, word ? "$mx$word" : "$mx$known"), rw.punct(TK::LParen)};
      if (word) out.insert(out.end(), {rw.intLit(0), rw.punct(TK::Comma)});
      out.insert(out.end(), {rw.ident(cell(rw, r, suffixA, TK::KwInteger)), rw.punct(TK::Comma),
                             rw.ident(cell(rw, r, suffixB, TK::KwInteger))});
      for (uint32_t ix : r.index) {
        out.insert(out.end(), {rw.punct(TK::Comma), rw.punct(TK::LParen)});
        copyReads(rw, m, ix, out);
        out.push_back(rw.punct(TK::RParen));
      }
      comma(out);
      if (haveWidth)
        add(out, l), comma(out), add(out, rt);
      else
        out.push_back(rw.intLit(0));
      out.push_back(rw.punct(TK::RParen));
    };
    auto tooWide = [&](uint32_t at, int64_t bits) {
      if (bits <= 31) return false;
      rule(at, "the analog context reads a discrete bit grouping of " + std::to_string(bits) +
                   " bits, wider than 31 bits (LRM 7.3.2)");
      return true;
    };
    out = {rw.intLit(0)};  // after an error
    if (!r.bits) {
      if (!integer && !time && known && (word || !r.here) && tooWide(n, (L > R ? L - R : R - L) + 1))
        return true;  // (a vector of this module: checkAnalog)
      wholeCells("$mxa", "$mxb", left, right, sized);
      return true;
    }
    if (!range && !integer && !time) {
      rule(r.bits, "`" + r.name + "` is one bit, no vector: nothing of it can be selected (IEEE 1364-2005 5.2.1)");
      return true;
    }
    const bool down = known ? L >= R : declaredDown(*r.of, range);
    const bool part = kind(r.bits) == NodeKind::RangeSelect, fixed = part && ts.kind(mainTok(r.bits)) == TK::Colon;
    const uint32_t first = part ? ast.pairFirst(rhs(r.bits)).v : rhs(r.bits),
                   second = part ? ast.pairSecond(rhs(r.bits)).v : 0;
    int64_t a = 0, b = 0;
    if (boundValue(nullptr, first, a) &&
        (part ? fixed && boundValue(nullptr, second, b) : (b = a, true))) {  // bits known here: cells of their own
      if (tooWide(r.bits, (a > b ? a - b : b - a) + 1)) return true;
      if (a != b && known && (a > b) != down) {
        rule(r.bits, "the part-select [" + std::to_string(a) + ":" + std::to_string(b) + "] of `" + r.name +
                         "` runs against its declared range (IEEE 1364-2005 5.2.1)");
        return true;
      }
      const std::string bits = std::to_string(a) + "_" + std::to_string(b),
                        width = std::to_string(a > b ? a - b : b - a);
      wholeCells("$mxsa" + bits, "$mxsb" + bits, {rw.tok(TK::IntLiteral, width)}, {rw.intLit(0)}, true);
      return true;
    }
    if (!sized) {
      rule(r.bits, "a run-time select, by a hierarchical name, of `" + r.name +
                       "`, whose range depends on a parameter of its module, in an analog block: not supported");
      return true;
    }
    auto paren = [&](Toks& to, uint32_t e) {
      to.push_back(rw.punct(TK::LParen));
      copyReads(rw, m, e, to);
      to.push_back(rw.punct(TK::RParen));
    };
    // How far the lowest bit is from the right bound.
    auto offset = [&](uint32_t e) {
      Toks t{rw.punct(TK::LParen)};
      if (!down) add(t, right), t.push_back(rw.punct(TK::Minus));
      paren(t, e);
      if (down) t.push_back(rw.punct(TK::Minus)), add(t, right);
      t.push_back(rw.punct(TK::RParen));
      return t;
    };
    Toks low = offset(fixed ? second : first), count;
    if (part && !fixed && down != (ts.kind(mainTok(r.bits)) == TK::PlusColon)) {  // the other end of an indexed select
      low.push_back(rw.punct(TK::Minus));
      paren(low, second);
      low.insert(low.end(), {rw.punct(TK::Plus), rw.intLit(1)});
    }
    if (!part)
      count = {rw.intLit(1)};
    else if (!fixed)
      paren(count, second);
    else {
      paren(count, down ? first : second);
      count.push_back(rw.punct(TK::Minus));
      paren(count, down ? second : first);
      count.insert(count.end(), {rw.punct(TK::Plus), rw.intLit(1)});
    }
    Toks cells;
    auto pair = [&](const std::string& sa, const std::string& sb, bool chunks) {
      cells.insert(cells.end(), {rw.punct(TK::Comma), rw.ident(cell(rw, r, sa, TK::KwInteger, chunks, down)),
                                 rw.punct(TK::Comma), rw.ident(cell(rw, r, sb, TK::KwInteger, chunks, down))});
    };
    if (!known) {
      pair(down ? "$mxoad" : "$mxoau", down ? "$mxobd" : "$mxobu", true);
    } else {
      const int64_t width = (down ? L - R : R - L) + 1, step = width <= 32 ? 32 : 31;
      for (int64_t at = 0; at < width; at += step) {
        const int64_t high = std::min(at + step, width) - 1;
        const std::string bits = down ? std::to_string(R + high) + "_" + std::to_string(R + at)
                                      : std::to_string(R - high) + "_" + std::to_string(R - at);
        pair("$mxsa" + bits, "$mxsb" + bits, false);
      }
    }
    out = {rw.tok(TK::SystemIdentifier, word ? "$mx$word" : "$mx$bit"), rw.punct(TK::LParen)};
    if (!word) add(out, low), comma(out);
    add(out, count), comma(out);
    add(out, down ? left : right), out.push_back(rw.punct(TK::Minus)), add(out, down ? right : left);
    out.insert(out.end(), {rw.punct(TK::Plus), rw.intLit(1)});
    add(out, cells);
    if (word) {
      for (uint32_t ix : r.index) comma(out), paren(out, ix);
      comma(out), add(out, low);
    }
    out.push_back(rw.punct(TK::RParen));
    return true;
  }
  // Tokens from..to of the expression `e`, or all of it, with the discrete reads inside replaced.
  void copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, uint32_t from, uint32_t to, std::vector<Rewriter::Tok>& out) {
    std::map<uint32_t, std::pair<uint32_t, std::vector<Rewriter::Tok>>>
        reads;  // first token -> last token, what stands for it
    std::function<void(uint32_t)> collect = [&](uint32_t x) {
      if (!x || (kind(x) == NodeKind::Call && isAccess(x))) return;  // (the arguments name nets and branches)
      if (const NodeKind k = kind(x);
          k == NodeKind::Ident || k == NodeKind::Member || k == NodeKind::Index || k == NodeKind::RangeSelect)
        if (std::vector<Rewriter::Tok> with; readTokens(rw, m, x, with)) {
          reads[exprStart(x)] = {exprEnd(x), std::move(with)};
          return;
        }
      ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
    };
    collect(e);
    for (uint32_t t = from; t <= to; ++t) {
      if (auto it = reads.find(t); it != reads.end()) {
        out.insert(out.end(), it->second.second.begin(), it->second.second.end());
        t = it->second.first;
      } else {
        out.push_back(rw.orig(t));
      }
    }
  }
  void copyReads(Rewriter& rw, ModuleInfo& m, uint32_t e, std::vector<Rewriter::Tok>& out) {
    copyReads(rw, m, e, exprStart(e), exprEnd(e), out);
  }

  // An analog block: discrete reads become cells; digital events become flags.
  void rewriteAnalog(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t block) {
    cur = &e;
    Visit visit = [&](uint32_t n) {
      NodeKind k = kind(n);
      if (k == NodeKind::Ident || k == NodeKind::Member || k == NodeKind::Index || k == NodeKind::RangeSelect) {
        std::vector<Rewriter::Tok> with;
        if (!rw.covered(exprStart(n)) && readTokens(rw, m, n, with)) rw.replace(exprStart(n), exprEnd(n), with);
        return;
      }
      if (k == NodeKind::Assign ||
          k == NodeKind::
                   TaskEnable) {  // 7.3.6.1: each assignment of a variable a digital event control waits on is an event
        std::vector<uint32_t> names;
        if (k == NodeKind::Assign) lvalues(lhs(n), names);
        std::function<void(uint32_t)> arguments = [&](uint32_t x) {  // the variables a call assigns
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
          count.insert(count.end(), {rw.ident(cnt), rw.punct(TK::Assign), rw.ident(cnt), rw.punct(TK::Plus),
                                     rw.intLit(1), rw.punct(TK::Semi)});
        }
        const uint32_t from = k == NodeKind::Assign ? exprStart(lhs(n)) : ast.firstToken(NodeId(n));
        const uint32_t semi = extents.operandEnd(from) + 1;  // (no `;`: an assignment in the head of a loop)
        if (!count.empty() && ts.kind(semi) == TK::Semi && countedAssigns.insert(n).second) {
          count.push_back(rw.kw(TK::KwEnd));
          rw.insertBefore(from, {rw.kw(TK::KwBegin)});
          rw.insertBefore(semi + 1, count);
        }
        return;
      }
      if (k == NodeKind::EventControl) rewriteAnalogEvent(rw, m, e, n);
      if (k == NodeKind::EventTrigger) {  // `-> ev;`: counted in `ev$mxe`, a named event of the digital half (A2D)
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
        if (d && d->array && kind(tgt) == NodeKind::Index && kind(lhs(tgt)) == NodeKind::Ident &&
            ts.kind(dimOpen) == TK::LBracket && ts.kind(matching(dimOpen) + 1) != TK::LBracket) {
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
    if (!n || (kind(n) != NodeKind::SizedLit && kind(n) != NodeKind::BasedLit && kind(n) != NodeKind::IntLit))
      return false;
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
    if (bits == 0) {  // decimal: one x or z digit, or a number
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
      if (ch == 'x')
        da = db = all;
      else if (ch == 'z' || ch == '?')
        db = all;
      else
        da = std::isdigit(static_cast<unsigned char>(ch)) ? ch - '0' : ch - 'a' + 10;
      a = (a << bits) | da;
      b = (b << bits) | db;
    }
    if (kind(n) == NodeKind::SizedLit) {  // the size cuts; an x or z leftmost digit fills up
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
  ScopeEdits* cur = nullptr;  // of the scope being rewritten

  // `@(posedge d) s` in an analog block is `if (mx$f<k>) s`, the digital program counting
  // the event; `@(posedge d or cross(...)) s` keeps the analog part.
  bool digitalEventItem(ModuleInfo& m, uint32_t item) {
    TK mk = ts.kind(mainTok(item));
    if (mk == TK::KwPosedge || mk == TK::KwNegedge) return true;
    if (mk == TK::KwDriverUpdate) return false;  // not an analog event: sema refuses it (LRM 9.22.5)
    uint32_t ex = lhs(item);
    if (!ex) return false;
    if (kind(ex) == NodeKind::Call) return false;  // cross, above, timer, initial_step, ...
    const uint32_t name = lvalueName(ex);
    const DeclInfo* d = name == kNone32 ? nullptr : find(m, name);
    const ModuleInfo* of = nullptr;
    std::string path;
    if (!d && !hierDigital(m, ex, d, of, path, true))
      return false;  // `u.e`, `g[0].u.q`: the digital program resolves the name
    return d && (d->kind == DeclInfo::Event || discreteRead(*d) || d->kind == DeclInfo::Var);
  }
  // The tokens of an item of an event control: `posedge d`, `(a + b)`, `initial_step`.
  uint32_t eventStart(uint32_t item) const {
    return lhs(item) ? std::min(mainTok(item), exprStart(lhs(item))) : mainTok(item);
  }
  uint32_t eventEnd(uint32_t item) const {
    return lhs(item) ? extents.closedEnd(eventStart(item), exprEnd(lhs(item))) : mainTok(item);
  }
  void rewriteAnalogEvent(Rewriter& rw, ModuleInfo& m, ModuleEdits& e, uint32_t ctl) {
    std::vector<uint32_t> digitalItems, analogItems;
    for (uint32_t item : list(ctl)) (digitalEventItem(m, item) ? digitalItems : analogItems).push_back(item);
    if (digitalItems.empty()) return;
    uint32_t at = ast.firstToken(NodeId(ctl));
    while (at > 0 && ts.kind(at) != TK::At) --at;
    uint32_t close = ts.kind(at + 1) == TK::LParen ? matching(at + 1) : exprEnd(lhs(list(ctl)[0]));  // `@e`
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
      copyRange(rw, e.processesD, eventStart(item), eventEnd(item));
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
        copyRange(rw, e.preA, eventStart(item), eventEnd(item));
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
  std::vector<std::pair<uint32_t, int>> probeIds, eventIds;  // node -> k (filled while building the analog program)
  void linkDigitalItem(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t item) {
    cur = &e;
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
          copyReads(rw, m, ex, mainTok(ex), close - 1, e.postA);
          if (fn == "cross" && nargs < 2) {
            e.postA.push_back(rw.punct(TK::Comma));
            e.postA.push_back(rw.intLit(0));
          }
          e.postA.push_back(rw.punct(TK::Comma));
          e.postA.push_back(rw.tok(TK::RealLiteral, "1.0e-12"));
          e.postA.push_back(rw.orig(close));
        } else if (fn == "absdelta") {  // allowed in the analog program only under this name (sema: LRM 5.10.3.4)
          e.postA.push_back(rw.ident("absdelta$a2d"));
          // A time_tol below the time precision is the precision (5.10.3.4:1002).
          std::span<const uint32_t> args = list(ex);
          double precision = 0.0;
          for (const TokenStream::Mark& mk : ts.marks)
            if (mk.kind == TokenStream::Mark::Timescale && mk.token <= mainTok(ex)) precision = std::pow(10.0, mk.b);
          if (args.size() >= 3 && precision > 0.0) {
            uint32_t a2 = exprStart(args[2]), e2 = exprEnd(args[2]);
            copyReads(rw, m, ex, mainTok(ex) + 1, a2 - 1, e.postA);
            e.postA.push_back(rw.ident("max"));
            e.postA.push_back(rw.punct(TK::LParen));
            copyReads(rw, m, ex, a2, e2, e.postA);
            e.postA.push_back(rw.punct(TK::Comma));
            char buf[32];
            std::snprintf(buf, sizeof buf, "%.17g", precision);
            e.postA.push_back(rw.tok(TK::RealLiteral, buf));
            e.postA.push_back(rw.punct(TK::RParen));
            copyReads(rw, m, ex, e2 + 1, close, e.postA);
          } else {
            copyReads(rw, m, ex, mainTok(ex) + 1, close, e.postA);
          }
        } else {
          copyReads(rw, m, ex, mainTok(ex), close, e.postA);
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
    if (isDigitalRoutine(item))
      walkRoutine(m, item, &visit);
    else
      walkDigitalItem(m, item, &visit);
  }

  // Of a paramset the digital half needs what selects it and what it gives the module: its
  // parameters, their aliases and the `.name = value;` statements (LRM 6.4).
  void keepSelection(Rewriter& rw, uint32_t paramset) {
    const std::span<const uint32_t> parts = list(paramset);
    std::vector<uint32_t> starts;
    for (uint32_t assign : list(parts[1])) starts.push_back(ast.firstToken(NodeId(unwrap(assign))));
    for (uint32_t it : parts.subspan(2))
      if (const uint32_t u = unwrap(it); kind(u) == NodeKind::ParamGroup || kind(u) == NodeKind::AliasParam)
        starts.push_back(mainTok(u));
    std::ranges::sort(starts);
    auto semi = [&](uint32_t t) {
      while (ts.kind(t) != TK::Semi) ++t;
      return t;
    };
    uint32_t from = semi(mainTok(paramset)) + 1;
    for (uint32_t t : starts) {
      while (ts.kind(t) != TK::Dot && ts.kind(t) != TK::KwParameter && ts.kind(t) != TK::KwLocalparam &&
             ts.kind(t) != TK::KwAliasparam)
        --t;
      if (from < t) rw.drop(from, t - 1);
      from = semi(t) + 1;
    }
    uint32_t end = from;
    while (ts.kind(end) != TK::KwEndparamset) ++end;
    if (from < end) rw.drop(from, end - 1);
  }
  // The 64 bits of a real, or of each element of a vector [L:R] of them: `[63:0]`, `[(L-R)*64+63:0]`.
  std::vector<Rewriter::Tok> wrealBits(Rewriter& rw, uint32_t range) {
    std::vector<Rewriter::Tok> t{rw.punct(TK::LBracket)};
    if (range) {
      wrealSpan(rw, t, range, [&] { copyRange(rw, t, exprStart(lhs(range)), exprEnd(lhs(range))); });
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
      copyRange(rw, t, exprStart(n), exprEnd(n));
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
    wrealSpan(rw, t, range, [&] { copyRange(rw, t, exprStart(rhs(index)), exprEnd(rhs(index))); });
    t.insert(t.end(),
             {rw.punct(TK::Star), rw.intLit(64), rw.punct(TK::PlusColon), rw.intLit(64), rw.punct(TK::RBracket)});
    return t;
  }
  // A read of the bits of a real: `((^b)===1'bx?0.0:$bitstoreal(b))`.
  std::vector<Rewriter::Tok> wrealValue(Rewriter& rw, const std::vector<Rewriter::Tok>& b) {
    std::vector<Rewriter::Tok> t{rw.punct(TK::LParen), rw.punct(TK::LParen), rw.punct(TK::Caret)};
    t.insert(t.end(), b.begin(), b.end());
    t.insert(t.end(), {rw.punct(TK::RParen), rw.punct(TK::CaseEq), rw.tok(TK::IntLiteral, "1"),
                       rw.tok(TK::BasedLiteral, "'bx"), rw.punct(TK::Question), rw.tok(TK::RealLiteral, "0.0"),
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
        rw.replace(exprStart(e), exprEnd(e), wrealElement(rw, e, d->wrealRange));
        return;
      }
    if (kind(e) == NodeKind::Concat || (lvalueName(e) != kNone32 && [&] {
          DeclInfo* d = find(m, lvalueName(e));
          return !d || d->kind == DeclInfo::Net;
        }()))
      return;
    rw.insertBefore(exprStart(e), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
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
    if (range)
      replaceRange(rw, range);
    else
      rw.insertBefore(at, wrealBits(rw, 0));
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
      if (k == NodeKind::NatureDecl || k == NodeKind::DisciplineDecl || k == NodeKind::ConnectRules) drop(rw, it);
      if (k == NodeKind::Paramset) keepSelection(rw, unwrap(it));
    }
    std::unordered_map<uint32_t, int> probe(probeIds.begin(), probeIds.end()), event(eventIds.begin(), eventIds.end());
    for (ModuleInfo& m : modules) {
      for (uint32_t ch : list(m.node))
        if (kind(unwrap(ch)) == NodeKind::PortList)
          for (uint32_t p : list(unwrap(ch)))
            if (kind(unwrap(p)) == NodeKind::PortDecl) wrealPortRange(rw, m, unwrap(p));
      const std::vector<Item> items = itemsOf(m);
      std::map<uint32_t, std::vector<Rewriter::Tok>> scopeDecls;  // by generate block (0: the module)
      std::unordered_set<std::string> evDecls;
      std::unordered_set<std::string> signals;  // names a reg, wire or variable declaration declares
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
        if (kind(u) == NodeKind::NetDecl && isWrealDecl(u)) {
          std::vector<Rewriter::Tok> net{rw.kw(TK::KwWire)};
          uint32_t range = 0;
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Range) range = g;
          if (!range)
            for (const Rewriter::Tok& t : wrealBits(rw, 0)) net.push_back(t);
          rw.replace(mainTok(u), mainTok(u), net);
          if (range) replaceRange(rw, range);
          for (uint32_t g : list(u))  // `wreal w = 2.5;`: the real's bits
            if (const uint32_t v = netAssignment(u, g)) {
              rw.insertBefore(exprStart(v), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
              rw.insertBefore(exprEnd(v) + 1, {rw.punct(TK::RParen)});
            }
          continue;
        }
        if (kind(u) == NodeKind::PortDecl) wrealPortRange(rw, m, u);
        if (kind(u) == NodeKind::WireDecl)  // `reg logic r;`: the discipline is no part of the digital program
          for (uint32_t g : list(u))
            if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::Identifier) {
              if (!disciplines.count(text(mainTok(g))))
                report(DiagId::SemaUnknownName, g)
                    .arg("discipline")
                    .arg(text(mainTok(g)))
                    .label("no discipline with this name");
              rw.drop(mainTok(g), mainTok(g));
            }
        // `ddiscrete q; reg q;`: the discipline of a variable is no second declaration for the digital elaborator
        if (kind(u) == NodeKind::NetDecl)
          dropNames(rw, u, a, b, [&](const std::string& name) { return signals.count(name) != 0; });
      }
      for (auto& [name, d] : m.decls)  // a wire joined to a wreal port carries the real's 64 bits too
        if (d.mergedWreal && !rw.covered(d.tok)) {
          if (const uint32_t r = d.wrealRange)
            replaceRange(rw, r);
          else
            rw.insertBefore(d.tok, wrealBits(rw, 0));
        }
      for (const Item& it : items) {  // what an instance connects to a real-valued port
        const uint32_t u = it.u;
        auto child = kind(u) == NodeKind::Instance ? moduleIndex.find(text(mainTok(u))) : moduleIndex.end();
        if (child == moduleIndex.end()) continue;
        ModuleInfo& cm = modules[child->second];
        std::vector<uint32_t> bodies;
        if (const uint32_t r = rhs(u); r && kind(r) == NodeKind::InstanceBodies)
          bodies.assign(list(r).begin(), list(r).end());
        else if (r)
          bodies.push_back(r);
        for (uint32_t body : bodies) {
          size_t pos = 0;
          for (uint32_t conn : list(body)) {
            if (kind(conn) == NodeKind::Range) continue;
            const bool named = kind(conn) == NodeKind::PortConn;
            const std::string port = named                   ? text(mainTok(conn))
                                     : pos < cm.ports.size() ? cm.ports[pos]
                                                             : std::string();
            ++pos;
            auto pd = cm.decls.find(port);
            if (pd != cm.decls.end() && isWreal(pd->second)) wrealConnection(rw, m, unwrap(named ? lhs(conn) : conn));
          }
        }
      }
      for (const Item& it : items) {
        const uint32_t u = it.u;
        const bool routine = isDigitalRoutine(u);
        if (!isDigitalBehaviour(kind(u)) && !routine && !assignsNets(u)) continue;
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
          if (range && kind(to) == NodeKind::Ident) {  // all of it: from a vector of the same kind
            DeclInfo* v = kind(from) == NodeKind::Ident ? find(m, mainTok(from)) : nullptr;
            if (v && v->wrealRange)
              rw.replace(mainTok(from), mainTok(from), {rw.orig(mainTok(from))});
            else
              report(DiagId::MixedRule, from)
                  .arg(
                      "a vector of real-valued nets (`wreal`) is assigned element by element, or from another one (LRM "
                      "3.7)");
            continue;
          }
          if (range && kind(to) == NodeKind::Index && kind(lhs(to)) == NodeKind::Ident)
            rw.replace(exprStart(to), exprEnd(to), wrealElement(rw, to, range));
          rw.insertBefore(exprStart(rhs(ca)), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
          rw.insertBefore(exprEnd(rhs(ca)) + 1, {rw.punct(TK::RParen)});
        }
        Visit visit = [&](uint32_t n) {
          if (kind(n) == NodeKind::EventExpr && lhs(n) && kind(lhs(n)) == NodeKind::Ident &&
              ts.kind(mainTok(n)) != TK::KwPosedge && ts.kind(mainTok(n)) != TK::KwNegedge) {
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
            if (d && d->wrealRange)
              report(DiagId::MixedRule, n)
                  .arg("`" + text(mainTok(n)) +
                       "` is a vector of real-valued nets (`wreal`): an expression reads one element of it (LRM 3.7)");
            else if (d && isWreal(*d))
              rw.replace(mainTok(n), mainTok(n), wrealValue(rw, {rw.orig(mainTok(n))}));
            return;
          }
          if (kind(n) == NodeKind::Index && lhs(n) && kind(lhs(n)) == NodeKind::Ident && !rw.covered(mainTok(lhs(n)))) {
            DeclInfo* d = find(m, mainTok(lhs(n)));
            if (d && d->wrealRange)
              rw.replace(exprStart(n), exprEnd(n), wrealValue(rw, wrealElement(rw, n, d->wrealRange)));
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
            rw.replace(eventStart(n), eventEnd(n), {rw.ident(a)});
          }
        };
        if (routine)
          walkRoutine(m, u, &visit);
        else
          walkDigitalItem(m, u, &visit);
      }
      std::map<uint32_t, std::vector<Rewriter::Tok>> processes;
      if (auto pd = digitalAdds.find(m.name); pd != digitalAdds.end())
        for (auto& [scope, adds] : pd->second) {
          std::vector<Rewriter::Tok>& decls = scopeDecls[scope];
          decls.insert(decls.end(), adds.first.begin(), adds.first.end());
          processes[scope] = adds.second;
        }
      for (const Item& it : items) scopeDecls[it.scope];  // every bare body keeps its begin-end
      for (auto& [scope, decls] : scopeDecls)
        if (scope != 0) insertInScope(rw, items, scope, decls, processes[scope]);
      rw.insertBefore(m.endTok, processes[0]);
      rw.insertBefore(m.headerSemi + 1, scopeDecls[0]);
    }
  }
  // What the analog program's rewrite asks of the digital program, per module and generate block: declarations, processes.
  std::unordered_map<std::string, std::map<uint32_t, std::pair<std::vector<Rewriter::Tok>, std::vector<Rewriter::Tok>>>>
      digitalAdds;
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

bool wantsSplit(Compilation& c, ThreadPool*) {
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
      c.options.emit != EmitKind::SharedLib && c.options.emit != EmitKind::StaticLib)
    c.diags.report(DiagId::Unimplemented)
        .arg("compiled code for a Verilog-AMS design without analog modules (it runs with --run)");
  return true;
}

bool digitalHalfDropped(const Compilation& c, std::string& why) {
  if (!c.mixed || !c.mixed->digitalBehaviour) return false;
  if (c.options.emit == EmitKind::Executable || c.options.emit == EmitKind::SharedLib ||
      c.options.emit == EmitKind::StaticLib)
    return false;  // compiled by src/backend/digital_exe.cpp (backend-digital, backend-lib hooks)
  why = "the digital half of a mixed-signal design (it runs with --run)";
  return true;
}

}  // namespace vams::mixed
