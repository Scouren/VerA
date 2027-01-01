// What the split knows of each module: its declarations, their domains, and in which context they are
// assigned and read.
#include "splitter.h"

#include <algorithm>
#include <cstdlib>

namespace vams::mixed {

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

void Splitter::readGlobals() {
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

Domain Splitter::domainOf(const std::string& discipline) const {
  auto it = disciplines.find(discipline);
  return it == disciplines.end() ? Domain::None : it->second;
}

bool Splitter::isAccess(uint32_t call) const {
  if (kind(call) != NodeKind::Call) return false;
  // the generic ones (LRM 5.4.1)
  if (TK k = ts.kind(mainTok(call)); k == TK::KwPotential || k == TK::KwFlow)
    return true;
  else if (k != TK::Identifier)
    return false;
  std::string f = text(mainTok(call));
  return access.count(f) || ((f == "V" || f == "I") && access.empty());
}

void Splitter::declare(ModuleInfo& m, uint32_t nameTok, DeclInfo d) {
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

void Splitter::declareList(ModuleInfo& m, uint32_t n, DeclInfo proto) {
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
        if (kind(g) == NodeKind::Range) d.array = true;
        // `reg r = v;`: assigned by the digital half (IEEE 1364 6.2.1)
        else if (proto.kind == DeclInfo::Var && proto.type == TK::KwReg)
          d.assignedD = true;
      declare(m, mainTok(ch), d);
    }
  }
}

void Splitter::readDecl(ModuleInfo& m, uint32_t n) {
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
      for (uint32_t ch : list(n))  // `reg logic r;`, `wire electrical w;` (A.2.1.3)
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
    default: break;
  }
}

// The names that a primitive's terminals or the target of a continuous assignment declare: scalar nets of
// the default type (IEEE 1364-2005 4.5). (What only an instance names, discipline resolution declares.)
void Splitter::declareImplicit(ModuleInfo& m, uint32_t item) {
  std::vector<uint32_t> names;
  switch (kind(item)) {
    case NodeKind::ContinuousAssign: lvalues(lhs(item), names); break;
    case NodeKind::AssignGroup:
      for (uint32_t ch : list(item))
        if (kind(ch) == NodeKind::ContinuousAssign) lvalues(lhs(ch), names);
      break;
    case NodeKind::Instance:
      if (udps.contains(text(mainTok(item))))
        for (uint32_t body : instanceBodies(item))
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

bool Splitter::local(const std::string& name) const {
  for (const auto& s : locals)
    if (s.count(name)) return true;
  return false;
}

DeclInfo* Splitter::find(ModuleInfo& m, uint32_t nameTok) {
  std::string name = text(nameTok);
  if (local(name)) return nullptr;
  auto it = m.decls.find(name);
  return it == m.decls.end() ? nullptr : &it->second;
}

// The variable an lvalue names.
uint32_t Splitter::lvalueName(uint32_t n) const {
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

void Splitter::lvalues(uint32_t n, std::vector<uint32_t>& out) const {
  if (!n) return;
  if (kind(n) == NodeKind::Concat) {
    for (uint32_t ch : list(n)) lvalues(ch, out);
    return;
  }
  uint32_t t = lvalueName(n);
  if (t != kNone32) out.push_back(t);
}

void Splitter::markAssigned(DeclInfo* d, char ctx, uint32_t tok) {
  if (!d) return;
  (ctx == 'A' ? d->assignedA : d->assignedD) = true;
  if (uint32_t& first = ctx == 'A' ? d->assignTokA : d->assignTokD; first == 0) first = tok;
  if (ctx == 'A' && eventDepth == 0) d->assignedAFree = true;
}

// A call assigns its output and inout arguments (LRM 4.7.2.3, IEEE 1364-2005 10.2.2), a
// system function its seed or its target.
bool Splitter::assignsArgument(const ModuleInfo& m, const std::string& callee, uint32_t index) {
  if (auto w = m.writes.find(callee); w != m.writes.end()) return index < w->second.size() && w->second[index];
  auto is = [&](std::initializer_list<std::string_view> names) {
    return std::ranges::any_of(names, [&](std::string_view n) { return callee.starts_with(n); });
  };
  if (is({"$random", "$arandom", "$dist_", "$rdist_", "$fgets", "$fread", "$swrite", "$sformat"})) return index == 0;
  if (is({"$ferror", "$value$plusargs", "$readmem"})) return index == 1;
  return is({"$fscanf", "$sscanf"}) && index >= 2;
}

static bool isBlockDeclaration(NodeKind k) {
  return k == NodeKind::VarDecl || k == NodeKind::WireDecl || k == NodeKind::ParamGroup || k == NodeKind::EventDecl;
}

// The names a block declares, which hide the module's in it.
std::unordered_set<std::string> Splitter::blockNames(uint32_t block) {
  std::unordered_set<std::string> names;
  for (uint32_t ch : list(block)) {
    if (!isBlockDeclaration(kind(unwrap(ch)))) continue;
    for (uint32_t g : list(unwrap(ch)))
      if (kind(g) == NodeKind::Ident || kind(g) == NodeKind::Declarator || kind(g) == NodeKind::ParamDecl)
        names.insert(text(mainTok(g)));
  }
  return names;
}

void Splitter::walkBlock(ModuleInfo& m, uint32_t block, char ctx, const Visit* onExpr) {
  locals.push_back(blockNames(block));
  for (uint32_t ch : list(block)) {
    const uint32_t statement = unwrap(ch);
    if (kind(statement) != NodeKind::Label && !isBlockDeclaration(kind(statement))) walk(m, statement, ctx, onExpr);
  }
  locals.pop_back();
}

void Splitter::walk(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr) {
  if (!n) return;
  NodeKind k = kind(n);
  switch (k) {
    case NodeKind::Block:
    case NodeKind::ParBlock: return walkBlock(m, n, ctx, onExpr);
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
      if (ctx == 'A') walk(m, lhs(n), ctx, onExpr);  // in a digital process it is an error (checkDigital), not a probe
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

void Splitter::walkLvalueIndices(ModuleInfo& m, uint32_t n, char ctx, const Visit* onExpr) {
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

uint32_t Splitter::netAssignment(uint32_t decl, uint32_t ch) const {
  const bool net = (kind(decl) == NodeKind::WireDecl && ts.kind(mainTok(decl)) != TK::KwReg) ||
                   (kind(decl) == NodeKind::NetDecl && isWrealDecl(decl));
  if (!net || kind(ch) != NodeKind::Declarator || list(ch).empty() || kind(list(ch).back()) == NodeKind::Range)
    return 0;
  return list(ch).back();
}

bool Splitter::assignsNets(uint32_t decl) const {
  if (kind(decl) != NodeKind::WireDecl && kind(decl) != NodeKind::NetDecl) return false;
  return std::ranges::any_of(list(decl), [&](uint32_t ch) { return netAssignment(decl, ch) != 0; });
}

// The bodies of an instance statement: `m u1(...), u2(...);`.
std::span<const uint32_t> Splitter::instanceBodies(uint32_t inst) const {
  const uint32_t* const body = &ast.nodes.at<Ast::Rhs>(inst);
  if (*body == 0) return {};
  return kind(*body) == NodeKind::InstanceBodies ? list(*body) : std::span<const uint32_t>(body, 1);
}

// The port that connection `conn` names, or that is at position `at`.
std::string Splitter::connectedPort(const ModuleInfo& child, uint32_t conn, size_t at) const {
  if (kind(conn) == NodeKind::PortConn) return text(mainTok(conn));
  return at < child.ports.size() ? child.ports[at] : std::string();
}

void Splitter::walkDigitalItem(ModuleInfo& m, uint32_t n, const Visit* onExpr) {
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

bool Splitter::isDigitalRoutine(uint32_t u) const {  // a task, or a function that is not `analog`
  if (kind(u) != NodeKind::TaskDecl && kind(u) != NodeKind::FunctionDecl) return false;
  for (uint32_t g : list(u))
    if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::KwAnalog) return false;
  return true;
}

// The body of a digital task or function; its arguments and locals hide the module's names.
void Splitter::walkRoutine(ModuleInfo& m, uint32_t u, const Visit* onExpr) {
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

void Splitter::genChildren(std::span<const uint32_t> kids, uint32_t lastB, std::vector<ModuleInfo::Leaf>& out,
                           uint32_t scope) {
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
void Splitter::genLeaves(uint32_t n, uint32_t a, uint32_t b, std::vector<ModuleInfo::Leaf>& out, uint32_t scope,
                         bool body) {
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

// One entry of the port list in a module's header.
void Splitter::readPort(ModuleInfo& m, uint32_t port) {
  const NodeKind k = kind(port);
  if (k != NodeKind::PortDecl)
    return m.ports.push_back(k == NodeKind::Ident || k == NodeKind::NamedPort ? text(mainTok(port)) : std::string());
  readDecl(m, port);
  for (uint32_t ch : list(port))
    if (isDeclaredName(ch)) m.ports.push_back(text(mainTok(ch)));
}

// What a call of a task or function assigns, and in which context it may stand.
void Splitter::readRoutine(ModuleInfo& m, uint32_t u) {
  const std::string name = text(mainTok(u));
  std::vector<bool>& assigns = m.writes[name];
  for (uint32_t g : list(u))
    if (const uint32_t formals = unwrap(g); kind(formals) == NodeKind::PortDecl)
      for (uint32_t arg : list(formals))
        if (isDeclaredName(arg)) assigns.push_back(ts.kind(mainTok(formals)) != TK::KwInput);
  if (!isDigitalRoutine(u))
    m.analogFunctions.insert(name);
  else if (kind(u) == NodeKind::FunctionDecl)
    m.digitalFunctions.insert(name);
  else
    m.digital = true;
}

void Splitter::analyse(ModuleInfo& m) {
  for (uint32_t ch : list(m.node)) {
    uint32_t u = unwrap(ch);
    NodeKind k = kind(u);
    if (k == NodeKind::ParamPortList) {
      for (uint32_t g : list(u)) readDecl(m, unwrap(g));
      continue;
    }
    if (k == NodeKind::PortList) {
      for (uint32_t p : list(u)) readPort(m, unwrap(p));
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
    if (k == NodeKind::FunctionDecl || k == NodeKind::TaskDecl) readRoutine(m, u);
  }
  for (uint32_t u : all) declareImplicit(m, u);
  for (uint32_t u : all) {
    if (kind(u) == NodeKind::AnalogBlock)
      walk(m, lhs(u), 'A');
    else if (isDigitalBehaviour(kind(u)) || assignsNets(u))
      walkDigitalItem(m, u);
    else if (isDigitalRoutine(u))
      walkRoutine(m, u);  // what its body assigns, the digital half assigns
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
void Splitter::wrealVector(DeclInfo& d) const {
  if (!d.vector || !isWreal(d)) return;
  d.wrealRange = rangeOf(d);
  d.array = true;
  d.vector = false;
}

// The first token of a module item: a task, function, branch or alias declaration starts at
// its keyword (`task`, `analog function`, `branch`, ...), which its node's tokens may not include.
uint32_t Splitter::itemFirst(uint32_t raw) const {
  uint32_t first = extents.subtree(raw).first;
  NodeKind k = kind(raw);
  if (k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl) {
    uint32_t t = first;
    while (t > 0 && first - t < 4 && ts.kind(t) != TK::KwTask && ts.kind(t) != TK::KwFunction) --t;
    if (ts.kind(t) == TK::KwTask || ts.kind(t) == TK::KwFunction)
      first = t > 0 && ts.kind(t - 1) == TK::KwAnalog ? t - 1 : t;
  }
  if (k == NodeKind::BranchDecl || k == NodeKind::BranchArray || k == NodeKind::AliasParam) {
    // a later name of `branch (p, n) a, b;`
    if (const uint32_t name = mainTok(raw); name > 0 && ts.kind(name - 1) == TK::Comma) return name - 1;
    const TK keyword = k == NodeKind::AliasParam ? TK::KwAliasparam : TK::KwBranch;
    for (uint32_t t = first; t > 0 && ts.kind(t) != TK::Semi; --t)
      if (ts.kind(t) == keyword) return t;
  }
  return first;
}

uint32_t Splitter::itemEndRaw(const ModuleInfo& m, size_t i) const {  // before m.endTok is known
  if (i + 1 < m.rawItems.size()) return itemFirst(m.rawItems[i + 1]) - 1;
  uint32_t t = ast.lastToken(NodeId(m.rawItems[i]));
  while (t + 1 < ts.size() && ts.kind(t) != TK::KwEndmodule) ++t;
  return t - 1;
}

uint32_t Splitter::itemEnd(const ModuleInfo& m, size_t i) const {
  if (i + 1 < m.rawItems.size()) return itemFirst(m.rawItems[i + 1]) - 1;
  return m.endTok - 1;
}

// A net declared without a discipline takes the `default_discipline in force (Verilog-AMS 10.2).
Domain Splitter::netDomain(const DeclInfo& d) const {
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
bool Splitter::discreteRead(const DeclInfo& d) const {
  // A reg is a variable of the digital half also where no process assigns it (x, read 0).
  if (d.kind == DeclInfo::Var) return d.assignedD || (d.type == TK::KwReg && !d.assignedA);
  if (d.kind == DeclInfo::Net) return netDomain(d) != Domain::Continuous;
  return false;
}

// "When the two nets connected by a port are of net type wreal and wire/tri, the resulting single net will be
// assigned as wreal" (LRM 3.7): upward from a real-valued port, and down into a port that every instance connects to
// a real-valued net, through any number of levels.
void Splitter::mergeWrealNets() {
  auto takes = [&](const DeclInfo& d, const DeclInfo& wreal) {
    return d.kind == DeclInfo::Net && d.discipline.empty() && (d.type == TK::KwWire || d.type == TK::KwTri) &&
           d.vector == (wreal.wrealRange != 0);
  };
  auto merge = [&](DeclInfo& d) {
    d.discipline = "wreal";
    wrealVector(d);
  };
  bool changed = std::ranges::any_of(modules, [&](const ModuleInfo& m) {  // whether there is any
    return std::ranges::any_of(m.decls, [&](const auto& decl) { return isWreal(decl.second); });
  });
  while (changed) {
    changed = false;
    std::unordered_map<DeclInfo*, const DeclInfo*> down;  // a port -> the real-valued net on it, null: another net
    for (ModuleInfo& m : modules)
      for (const Item& it : itemsOf(m)) {
        const auto of = kind(it.u) == NodeKind::Instance ? moduleIndex.find(text(mainTok(it.u))) : moduleIndex.end();
        if (of == moduleIndex.end()) continue;
        ModuleInfo& child = modules[of->second];
        for (uint32_t body : instanceBodies(it.u))
          for (size_t at = 0; uint32_t conn : list(body)) {
            if (kind(conn) == NodeKind::Range) continue;
            const auto port = child.decls.find(connectedPort(child, conn, at++));
            const uint32_t name = lvalueName(kind(conn) == NodeKind::PortConn ? lhs(conn) : conn);
            DeclInfo* net = name == kNone32 ? nullptr : find(m, name);
            if (port == child.decls.end()) continue;
            const bool wrealBelow = isWreal(port->second), wrealAbove = net && isWreal(*net);
            if (wrealBelow && net && takes(*net, port->second)) {
              merge(*net);
              changed = true;
            }
            const auto [first, fresh] = down.try_emplace(&port->second, wrealAbove ? net : nullptr);
            if (!fresh && !wrealAbove) first->second = nullptr;
          }
      }
    for (const auto& [port, net] : down)
      if (net && takes(*port, *net)) {
        merge(*port);
        changed = true;
      }
  }
}

void Splitter::analyseAll() {
  readGlobals();
  for (ModuleInfo& m : modules) {
    analyse(m);
    for (auto& [name, d] : m.decls) wrealVector(d);
  }
  mergeWrealNets();
  for (ModuleInfo& m : modules) {
    checkModule(m);
    if (m.digital) md->digitalBehaviour = true;
  }
  // LRM 7.6, 6.2: a connect module is placed by the insertion phase; a source whose only
  // design elements are connect modules has no module to elaborate.
  bool ordinary = false;
  for (const ModuleInfo& m : modules)
    if (!m.connectModule) ordinary = true;
  if (!modules.empty() && !ordinary && (c.options.run || c.options.emit != EmitKind::None))
    c.diags.report(DiagId::MixedRule, DiagSpan::token(mainTok(modules[0].node)))
        .arg(
            "the source has no module to elaborate: a connect module is instantiated by the connect module insertion "
            "phase, never on its own (LRM 7.6, 6.2)");
  keepAnalogModules();
  listDigitalModules();
}

// `relevantA`: the modules the analog program keeps, which have analog behaviour or continuous nets, or an
// instance of one that has. What a paramset leads to stays too: the flattener selects among the paramsets.
void Splitter::keepAnalogModules() {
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
        // as if it were declared so there: its value is no digital one, and no connect module stands inside a module's own behaviour (7.8)
        const std::string net = text(d->tok);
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
}

// The modules with digital behaviour, or an instance of one that has.
void Splitter::listDigitalModules() {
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

// the items of the module and those inside its generate constructs
std::vector<Splitter::Item> Splitter::itemsOf(const ModuleInfo& m) const {
  std::vector<Item> out;
  for (size_t i = 0; i < m.items.size(); ++i)
    if (!isGenerate(kind(m.items[i])))
      out.push_back(Item{m.items[i], itemFirst(m.rawItems[i]), itemEnd(m, i), 0, false});
  for (const ModuleInfo::Leaf& l : m.genLeaves) out.push_back(Item{l.node, l.a, l.b, l.scope, l.bare});
  return out;
}

bool Splitter::constInt(uint32_t n, int64_t& v) const {
  if (!n || kind(n) != NodeKind::IntLit) return false;
  std::string t = text(mainTok(n));
  v = std::strtoll(t.c_str(), nullptr, 10);
  return true;
}

// A bound of literals, + - * and parameters of `m` that nothing can override (no instance
// of the module sets parameters, and the design has no defparam): their defaults.
bool Splitter::paramsFixed(const ModuleInfo& m) const {
  for (uint32_t i = 1; i < ast.size(); ++i) {
    NodeKind k = kind(i);
    if (k == NodeKind::Defparam) return false;
    if (k == NodeKind::Instance && text(mainTok(i)) == m.name && lhs(i) && kind(lhs(i)) == NodeKind::ParamAssigns)
      return false;
  }
  return true;
}

bool Splitter::boundValue(const ModuleInfo* m, uint32_t n, int64_t& v, int depth, bool defaults) const {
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

int64_t Splitter::vectorWidth(const DeclInfo& d, const ModuleInfo* m) const {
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

uint32_t Splitter::rangeOf(const DeclInfo& d) const {  // the Range of a vector's declaration, 0: none
  if (!d.node || !d.vector) return 0;
  for (uint32_t ch : list(unwrap(d.node)))
    if (kind(ch) == NodeKind::Range) return ch;
  return 0;
}

// The dimensions of an array, or of a vector of wreal: Range nodes.
std::vector<uint32_t> Splitter::dimensionsOf(const DeclInfo& d) const {
  std::vector<uint32_t> dims;
  if (d.wrealRange) return {d.wrealRange};
  if (!d.array || !d.node || !d.tok) return dims;
  for (uint32_t ch : list(unwrap(d.node)))
    if (kind(ch) == NodeKind::Declarator && text(mainTok(ch)) == text(d.tok))
      for (uint32_t g : list(ch))
        if (kind(g) == NodeKind::Range) dims.push_back(g);
  return dims;
}

// A net, its bits or a concatenation of such (LRM 6.5.7): what the analog program can connect.
bool Splitter::namesNets(const ModuleInfo& m, uint32_t e) const {
  if (kind(e) == NodeKind::Concat)
    return std::ranges::all_of(list(e), [&](uint32_t part) { return namesNets(m, part); });
  const uint32_t name = lvalueName(e);
  if (name == kNone32) return false;
  auto d = m.decls.find(text(name));
  return d == m.decls.end() || d->second.kind == DeclInfo::Net;  // undeclared: an implicit net
}

// The names of a module's generate blocks.
const std::unordered_set<std::string>& Splitter::labelsOf(const ModuleInfo& m) {
  auto [it, fresh] = blockLabels.try_emplace(m.name);
  if (!fresh) return it->second;
  std::function<void(uint32_t)> collect = [&](uint32_t x) {
    if (!x) return;
    const NodeKind k = kind(x);
    if (k == NodeKind::Label) it->second.insert(text(mainTok(x)));
    if (k == NodeKind::AnalogBlock || isDigitalBehaviour(k) || k == NodeKind::TaskDecl || k == NodeKind::FunctionDecl)
      return;
    ast.forEachChild(NodeId(x), [&](NodeId ch) { collect(ch.v); });
  };
  for (uint32_t u : m.items) collect(u);
  return it->second;
}

// The module an instance statement of `m`, inside a generate construct or not, gives the instance `name`.
ModuleInfo* Splitter::instanceOf(const ModuleInfo& m, const std::string& name) {
  std::unordered_map<std::string, uint32_t>& known = instancesOf[m.name];
  if (known.empty()) {
    const auto note = [&](uint32_t u) {
      if (kind(u) != NodeKind::Instance) return;
      const auto module = moduleIndex.find(text(mainTok(u)));
      if (module == moduleIndex.end()) return;
      for (uint32_t body : instanceBodies(u)) known.insert_or_assign(text(mainTok(body)), module->second);
    };
    for (uint32_t u : m.items) note(u);
    for (const ModuleInfo::Leaf& l : m.genLeaves) note(l.node);
  }
  const auto it = known.find(name);
  return it == known.end() ? nullptr : &modules[it->second];
}

// Whether the hierarchical name `n`, read in module m, is a digital object: through
// instances and generate blocks, from here or from a module above (LRM 6.7). `path` as the
// digital program spells it.
bool Splitter::hierDecl(ModuleInfo& m, uint32_t n, const DeclInfo*& found, ModuleInfo*& of, std::string& path,
                        bool& element) {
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
    if (labelsOf(*cur).contains(comps[k].first)) {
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
bool Splitter::hierDigital(ModuleInfo& m, uint32_t n, const DeclInfo*& found, const ModuleInfo*& of, std::string& path,
                           bool event) {
  ModuleInfo* in = nullptr;
  bool element = false;
  if (!hierDecl(m, n, found, in, path, element)) return false;
  of = in;
  return (event && found->kind == DeclInfo::Event) || (!element && discreteRead(*found));
}

// `@(posedge d) s` in an analog block is `if (mx$f<k>) s`, the digital program counting
// the event; `@(posedge d or cross(...)) s` keeps the analog part.
bool Splitter::digitalEventItem(ModuleInfo& m, uint32_t item) {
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
  // `u.e`, `g[0].u.q`: the digital program resolves the name
  if (!d && !hierDigital(m, ex, d, of, path, true)) return false;
  return d && (d->kind == DeclInfo::Event || discreteRead(*d) || d->kind == DeclInfo::Var);
}

}  // namespace vams::mixed
