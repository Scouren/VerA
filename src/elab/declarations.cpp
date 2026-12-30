// Declarations (IEEE 1364-2005 clauses 4, 10, 12.3.3): the ports of a module, nets, variables and events with their
// ranges, tasks and functions with what is in them, named blocks.
#include <algorithm>

#include "vams/elab/elaborator.h"
#include "vams/elab/eval.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
constexpr uint64_t kMaxElements = 1u << 26;  // bits of a vector, elements of an array

NetType netTypeOf(TK k) {
  switch (k) {
    case TK::KwWire: return NetType::Wire;
    case TK::KwTri: return NetType::Tri;
    case TK::KwTri0: return NetType::Tri0;
    case TK::KwTri1: return NetType::Tri1;
    case TK::KwWand: return NetType::Wand;
    case TK::KwTriand: return NetType::Triand;
    case TK::KwWor: return NetType::Wor;
    case TK::KwTrior: return NetType::Trior;
    case TK::KwTrireg: return NetType::Trireg;
    case TK::KwSupply0: return NetType::Supply0;
    case TK::KwSupply1: return NetType::Supply1;
    case TK::KwUwire: return NetType::Uwire;
    default: return NetType::None;
  }
}
void setVarType(Decl& o, TK k) {
  o.dims.clear();
  switch (k) {
    case TK::KwInteger:
      o.kind = ObjKind::Var, o.var = VarType::Integer, o.isSigned = true, o.range = Dim{31, 0}, o.width = 32;
      break;
    case TK::KwTime:
      o.kind = ObjKind::Var, o.var = VarType::Time, o.isSigned = false, o.range = Dim{63, 0}, o.width = 64;
      break;
    case TK::KwReal: o.kind = ObjKind::Real, o.var = VarType::Real, o.isSigned = true, o.width = 64; break;
    case TK::KwRealtime: o.kind = ObjKind::Real, o.var = VarType::Realtime, o.isSigned = true, o.width = 64; break;
    case TK::KwString:
      o.kind = ObjKind::Var, o.var = VarType::String, o.isSigned = false, o.range = Dim{31, 0}, o.width = 32;
      break;
    default: o.kind = ObjKind::Var, o.var = VarType::Reg; break;
  }
}
}  // namespace

void Elaborator::checkPortExpr(uint32_t scope, uint32_t n) {
  n = unwrap(n);
  switch (kind(n)) {
    case NodeKind::Ident: {
      uint32_t tok = ast.mainToken(NodeId(n));
      auto it = scopes[scope].names.find(tokSym(tok).v);
      if (it != scopes[scope].names.end() && it->second.kind == Entity::Object && !objects[it->second.id].portDecl)
        errTok(DiagId::SemaPortMissingDirection, tok).arg(tokText(tok)).label("in a port expression here");
      return;
    }
    case NodeKind::Index:
    case NodeKind::RangeSelect: {
      auto constant = [&](uint32_t e) {
        Value v;
        if (!constValue(scope, e, v, true))
          err(DiagId::ConstNotConstant, e)
              .arg("a select of a port expression")
              .label("a constant expression is required here (IEEE 1364-2005 12.3.2)");
      };
      if (kind(n) == NodeKind::Index)
        constant(ast.rhs(NodeId(n)));
      else
        for (uint32_t k = 0; k < 2; ++k) constant(ast.extra[ast.rhs(NodeId(n)) + k]);
      checkPortExpr(scope, ast.lhs(NodeId(n)));
      return;
    }
    default: ast.forEachChild(NodeId(n), [&](NodeId c) { checkPortExpr(scope, c.v); });
  }
}

void Elaborator::portParts(uint32_t scope, uint32_t node, std::vector<PortPart>& out) {
  const uint32_t n = unwrap(node);
  if (kind(n) == NodeKind::Concat) {
    for (uint32_t c : ast.list(NodeId(n))) portParts(scope, c, out);
    return;
  }
  const bool select = kind(n) == NodeKind::Index || kind(n) == NodeKind::RangeSelect;
  const uint32_t base = select ? unwrap(ast.lhs(NodeId(n))) : n;
  if (kind(base) != NodeKind::Ident) return;
  auto it = scopes[scope].names.find(tokSym(ast.mainToken(NodeId(base))).v);
  if (it == scopes[scope].names.end() || it->second.kind != Entity::Object) return;
  const Decl& d = objects[it->second.id];
  PortPart p{it->second.id, 0, d.width};
  if (select) {
    int64_t at[2] = {0, 0};
    for (uint32_t k = 0; k < 2; ++k) {
      Value v;
      uint32_t e = kind(n) == NodeKind::Index ? ast.rhs(NodeId(n)) : ast.extra[ast.rhs(NodeId(n)) + k];
      int64_t i = 0;
      if (!constValue(scope, e, v, true) || v.isReal || !lv::toInt64(v.v, true, i) || (at[k] = d.range.offset(i)) < 0)
        return;
    }
    p.lo = static_cast<uint32_t>(std::min(at[0], at[1]));
    p.width = static_cast<uint32_t>(std::max(at[0], at[1])) - p.lo + 1;
  }
  out.push_back(p);
}

// The port list of the header: `module m(a, b)` or `module m(input a, output reg b)`.
void Elaborator::declarePorts(uint32_t scope, uint32_t moduleNode) {
  std::vector<PortInfo>& ports = modulePorts[scope];
  std::span<const uint32_t> children = ast.list(NodeId(moduleNode));
  uint32_t portList = 0;
  for (size_t i = 0; i < children.size() && i < 2; ++i)
    if (kind(children[i]) == NodeKind::PortList) portList = children[i];
  if (portList == 0) return;
  ports.reserve(ast.list(NodeId(portList)).size());
  auto placeholder = [&](uint32_t tok) -> uint32_t {
    Symbol name = tokSym(tok);
    if (auto it = scopes[scope].names.find(name.v);
        it != scopes[scope].names.end() && it->second.kind == Entity::Object)
      return it->second.id;
    Decl o;
    o.name = name;
    o.scope = scope;
    o.kind = ObjKind::Net;
    o.net = NetType::Wire;
    o.isPort = true;
    o.declTok = tok;
    uint32_t id = static_cast<uint32_t>(objects.size());
    objects.push_back(o);
    scopes[scope].names.emplace(name.v, Entity{Entity::Object, id});
    return id;
  };
  // Names inside a port expression (`.p(a[3:0])`, `{a, b}`) are ports in the sense that they
  // get a direction declaration in the body.
  auto namesIn = [&](auto&& self, uint32_t n) -> void {
    n = unwrap(n);
    if (kind(n) == NodeKind::Ident) {
      placeholder(ast.mainToken(NodeId(n)));
      return;
    }
    if (kind(n) == NodeKind::Index ||
        kind(n) == NodeKind::RangeSelect) {  // the index is a constant expression, not a port
      self(self, ast.lhs(NodeId(n)));
      return;
    }
    ast.forEachChild(NodeId(n), [&](NodeId c) { self(self, c.v); });
  };
  for (uint32_t p : ast.list(NodeId(portList))) {
    switch (kind(p)) {
      case NodeKind::Ident: {
        uint32_t tok = ast.mainToken(NodeId(p));
        // 12.3.2: an implicit port may name the same net twice (`module m(a, a)`).
        ports.push_back(PortInfo{tokSym(tok), placeholder(tok), 0, p});
        break;
      }
      case NodeKind::PortDecl: {
        declareData(scope, p, true);
        for (uint32_t c : ast.list(NodeId(p)))
          if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator) {
            Symbol name = tokSym(ast.mainToken(NodeId(c)));
            auto it = scopes[scope].names.find(name.v);
            if (it != scopes[scope].names.end() && it->second.kind == Entity::Object)
              ports.push_back(PortInfo{name, it->second.id, 0, c});
          }
        break;
      }
      case NodeKind::NamedPort: {
        for (const PortInfo& q : ports)
          if (q.name == tokSym(ast.mainToken(NodeId(p))))
            errTok(DiagId::DigPortRule, ast.mainToken(NodeId(p)))
                .arg(tokText(ast.mainToken(NodeId(p))))
                .arg("the port name is defined twice (IEEE 1364-2005 12.3.2)");
        uint32_t e = ast.lhs(NodeId(p));
        if (e) namesIn(namesIn, e);
        ports.push_back(PortInfo{tokSym(ast.mainToken(NodeId(p))), kNone32, e, p});
        break;
      }
      case NodeKind::EmptyArg: ports.push_back(PortInfo{Symbol(0), kNone32, 0, p}); break;
      case NodeKind::Error: break;
      default:  // a port expression without a name: a select or a concatenation
        namesIn(namesIn, p);
        ports.push_back(PortInfo{Symbol(0), kNone32, p, p});
        break;
    }
  }
}

bool Elaborator::evalRange(uint32_t scope, uint32_t rangeNode, Dim& out) {
  int64_t l = 0, r = 0;
  bool ok = constInt(scope, ast.lhs(NodeId(rangeNode)), l, "a range bound");
  ok = constInt(scope, ast.rhs(NodeId(rangeNode)), r, "a range bound") && ok;
  if (!ok) return false;
  if ((l > r ? (I128)l - r : (I128)r - l) >= kMaxElements) {
    err(DiagId::DigBadRange, rangeNode)
        .arg("the bounds " + std::to_string(l) + " and " + std::to_string(r) +
             " are outside what this simulator supports");
    return false;
  }
  out = Dim{l, r};
  return true;
}

// The range of a declaration: no specify parameter in it (4.10.3).
bool Elaborator::evalDeclRange(uint32_t scope, uint32_t rangeNode, Dim& out) {
  bool saved = rangeContext;
  rangeContext = true;
  bool ok = evalRange(scope, rangeNode, out);
  rangeContext = saved;
  return ok;
}

std::string_view Elaborator::firstDeclared(uint32_t decl) const {
  for (uint32_t c : ast.list(NodeId(decl)))
    if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator) return tokText(ast.mainToken(NodeId(c)));
  return tokText(ast.mainToken(NodeId(decl)));
}

// `default_trireg_strength (Annex D.2): its scale in thirds, small, medium, large.
void Elaborator::defaultCharge(Decl& d) const {
  const Scope& m = scopes[scopes[d.scope].module == kNone32 ? d.scope : scopes[d.scope].module];
  if (d.kind == ObjKind::Net && d.net == NetType::Trireg && !d.chargeStrength && m.triregStrength >= 0)
    d.chargeStrength = m.triregStrength <= 83 ? 1 : m.triregStrength <= 166 ? 2 : 4;
}

// What the first word of a declaration makes of its names.
Elaborator::DataDecl Elaborator::startDecl(uint32_t scope, uint32_t node) {
  DataDecl d;
  d.node = node;
  d.keyword = tokKind(ast.mainToken(NodeId(node)));
  d.typeGiven = kind(node) != NodeKind::PortDecl;
  Decl& p = d.proto;
  p.scope = scope;
  p.node = node;
  switch (kind(node)) {
    case NodeKind::PortDecl:
      p.dir = d.keyword == TK::KwInput ? PortDir::Input : d.keyword == TK::KwOutput ? PortDir::Output : PortDir::Inout;
      p.kind = ObjKind::Net;
      p.net = NetType::Wire;
      break;
    case NodeKind::WireDecl:
      p.kind = d.keyword == TK::KwReg ? ObjKind::Var : ObjKind::Net;
      p.net = netTypeOf(d.keyword);
      break;
    case NodeKind::VarDecl: setVarType(p, d.keyword); break;
    case NodeKind::NetDecl:  // Verilog-AMS: `electrical a, b;`
      p.kind = ObjKind::Net;
      p.net = NetType::Wire;
      if (d.keyword != TK::KwGround)
        p.discipline = tokSym(ast.mainToken(NodeId(node)));  // `ground [discipline] g;`: the Modifier names it
      break;
    default: p.kind = ObjKind::Event; break;
  }
  return d;
}

// A word between the first and the names: `signed`, `vectored`, the type of a port, a discipline.
void Elaborator::applyModifier(DataDecl& d, uint32_t modifier) {
  const uint32_t tok = ast.mainToken(NodeId(modifier));
  const TK m = tokKind(tok);
  Decl& p = d.proto;
  switch (m) {
    case TK::KwSigned: p.isSigned = true; return;
    case TK::KwUnsigned: p.isSigned = false; return;
    case TK::KwVectored:
    case TK::KwScalared:
      d.vectoredNode = modifier;
      if (d.keyword == TK::KwReg)
        err(DiagId::DigDeclRule, modifier)
            .arg("reg")
            .arg("vectored and scalared belong to a net declaration (IEEE 1364-2005 4.3.2, A.2.1.3)");
      return;
    case TK::KwReg:
    case TK::KwInteger:
    case TK::KwTime:
    case TK::KwReal:
    case TK::KwRealtime: {
      if (kind(d.node) == NodeKind::PortDecl && p.dir != PortDir::Output && scopes[p.scope].routine == kNone32)
        err(DiagId::DigPortRule, modifier)
            .arg(firstDeclared(d.node))
            .arg("an input or inout port is a net: only an output port can be declared `" + std::string(tokText(tok)) +
                 "` (IEEE 1364-2005 12.3.3, A.2.1.2)");
      const bool isSigned = p.isSigned;
      setVarType(p, m);
      if (m == TK::KwReg) p.isSigned = isSigned;
      d.typeGiven = true;
      return;
    }
    case TK::Identifier:  // Verilog-AMS: `inout electrical p`, `reg logic r` name the discipline
      if (kind(d.node) != NodeKind::WireDecl) p.kind = ObjKind::Net, p.net = NetType::Wire;
      p.discipline = tokSym(tok);
      d.typeGiven = true;
      return;
    default: break;
  }
  if (netTypeOf(m) == NetType::None) {
    err(DiagId::DigUnsupported, modifier).arg("the qualifier `" + std::string(tokText(tok)) + "` on a declaration");
    return;
  }
  p.kind = ObjKind::Net;
  p.net = netTypeOf(m);
  d.typeGiven = true;
}

// Whether a range names what its own declaration declares: that is not constant, and in a function or task a port
// shadows what is outside it. Reported.
bool Elaborator::rangeNamesDeclared(uint32_t decl, uint32_t rangeNode) {
  std::vector<Symbol> declaring;
  for (uint32_t c : ast.list(NodeId(decl)))
    if (kind(c) == NodeKind::Ident || kind(c) == NodeKind::Declarator)
      declaring.push_back(tokSym(ast.mainToken(NodeId(c))));
  std::vector<uint32_t> stack{rangeNode};
  while (!stack.empty()) {
    const uint32_t n = stack.back();
    stack.pop_back();
    if (kind(n) == NodeKind::Ident && std::ranges::contains(declaring, tokSym(ast.mainToken(NodeId(n))))) {
      err(DiagId::ConstNotConstant, rangeNode)
          .arg("the range")
          .label("it names what is being declared: a constant expression is required here");
      return true;
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { stack.push_back(ch.v); });
  }
  return false;
}

// `name [dimensions] [= value]` of a declaration.
void Elaborator::declareItem(DataDecl& d, uint32_t item, bool ansiPort) {
  const uint32_t scope = d.proto.scope, nameTok = ast.mainToken(NodeId(item));
  const bool analogNet = kind(d.node) == NodeKind::NetDecl;
  std::span<const uint32_t> parts =
      kind(item) == NodeKind::Declarator ? ast.list(NodeId(item)) : std::span<const uint32_t>{};
  if (analogNet && parts.size() == 2 && kind(parts[0]) == NodeKind::Member)
    return;  // `electrical inst.net = v;`: out of context (src/hier)
  Decl o = d.proto;
  defaultCharge(o);
  uint32_t init = 0;
  for (uint32_t part : parts) {
    if (kind(part) != NodeKind::Range) {
      init = part;
      d.anyInit = true;
      continue;
    }
    Dim dim;
    if (!evalDeclRange(scope, part, dim)) continue;
    if (uint64_t(o.count) * dim.size() > kMaxElements) {
      err(DiagId::DigBadRange, part).arg("the array has more than 2**26 elements");
      o.count = 1;
      o.dims.clear();
      break;
    }
    o.dims.push_back(dim);
    o.count *= dim.size();
  }
  const ScopeKind in = scopes[scope].kind;
  if (init && (scopes[scope].routine != kNone32 || in == ScopeKind::Block || in == ScopeKind::Fork)) {
    err(DiagId::DigDeclRule, item)
        .arg(tokText(nameTok))
        .arg("a variable of a task, a function or a block has no declaration assignment (IEEE 1364-2005 6.2.1, A.2.8)");
    return;
  }
  if (analogNet &&
      d.keyword == TK::KwGround) {  // Verilog-AMS `ground g;` of a net declared with its discipline (3.6.4)
    auto prev = scopes[scope].names.find(tokSym(nameTok).v);
    if (prev != scopes[scope].names.end() && prev->second.kind == Entity::Object &&
        objects[prev->second.id].kind == ObjKind::Net)
      return;
  }
  const uint32_t id =
      declareObject(scope, nameTok, std::move(o), d.typeGiven, kind(d.node) == NodeKind::PortDecl, ansiPort);
  if (id != kNone32 && init != 0 && !analogNet)
    initialise(id, item, init, d.strengthNode);  // (of an analog net: a nodeset, 3.6.3.2, read by sema)
}

// The declaration assignment of a net, a continuous assignment (6.1.1), or of a variable, made as by an initial
// construct (6.2.1).
void Elaborator::initialise(uint32_t id, uint32_t item, uint32_t init, uint32_t strengthNode) {
  const uint32_t scope = objects[id].scope;
  const bool net = objects[id].kind == ObjKind::Net,
             isString = objects[id].kind == ObjKind::Var && objects[id].var == VarType::String;
  const bool pattern = elabOptions.analogMath && !net &&
                       (kind(init) == NodeKind::AssignPattern || kind(init) == NodeKind::PatternRepeat);
  if (!objects[id].dims.empty() && !pattern) {  // (a pattern, Verilog-AMS 3.2: element by element, Sim::assignPattern)
    err(DiagId::DigDeclRule, item)
        .arg(tokText(ast.mainToken(NodeId(item))))
        .arg("an array cannot have a declaration assignment (IEEE 1364-2005 4.9, 6.2.1)");
    return;
  }
  objects[id].initialised = true;
  Value ignored;
  // (A string's may read others: the examples of Verilog-AMS 3.3.)
  if (!net && !isString && objects[id].dims.empty() && !constValue(scope, init, ignored, true)) {
    err(DiagId::ConstNotConstant, init)
        .arg("the declaration assignment of a variable")
        .label("a constant expression is required here (IEEE 1364-2005 6.2.1)");
    return;
  }
  addItem(net ? Item::NetInit : Item::VarInit, scope, item, id, strengthNode);
}

void Elaborator::declareData(uint32_t scope, uint32_t node, bool ansiPort) {
  DataDecl d = startDecl(scope, node);
  Decl& p = d.proto;
  const std::string_view word = tokText(ast.mainToken(NodeId(node)));
  for (uint32_t c : ast.list(NodeId(node))) {
    switch (kind(c)) {
      case NodeKind::Modifier: applyModifier(d, c); break;
      case NodeKind::Range:
        if (p.kind == ObjKind::Real || (p.kind == ObjKind::Var && p.var != VarType::Reg)) {
          err(DiagId::DigDeclRule, c)
              .arg(word)
              .arg("an integer, time or real variable takes no vector range (IEEE 1364-2005 4.2.2, 4.8)");
        } else if (!(scopes[scope].routine != kNone32 && rangeNamesDeclared(node, c)) &&
                   evalDeclRange(scope, c, p.range)) {
          p.hasRange = true;
          p.width = p.range.size();
        }
        break;
      case NodeKind::Strength: {
        d.strengthNode = c;
        const TK s = tokKind(ast.lhs(NodeId(c)));
        p.chargeStrength = s == TK::KwSmall ? 1 : s == TK::KwMedium ? 2 : s == TK::KwLarge ? 4 : 0;
        if (!p.chargeStrength)
          checkDriveStrength(c, false);
        else if (p.net != NetType::Trireg)
          err(DiagId::DigDeclRule, c)
              .arg(word)
              .arg("a charge strength belongs to a trireg net only (IEEE 1364-2005 4.4.1)");
        break;
      }
      case NodeKind::Delay:
        if (d.keyword == TK::KwReg)
          err(DiagId::DigDeclRule, c)
              .arg("reg")
              .arg("a delay belongs to a net declaration (IEEE 1364-2005 6.1.3, A.2.1.3)");
        p.delayNode = c;
        p.delayScope = scope;
        break;
      case NodeKind::Ident:
      case NodeKind::Declarator: declareItem(d, c, ansiPort); break;
      default: break;
    }
  }
  if (d.strengthNode && !d.anyInit && p.chargeStrength == 0 && kind(node) == NodeKind::WireDecl)
    err(DiagId::DigDeclRule, d.strengthNode)
        .arg(word)
        .arg("a drive strength is given only with a declaration assignment (IEEE 1364-2005 6.1.2)");
  if (d.vectoredNode && !p.hasRange)
    err(DiagId::DigDeclRule, d.vectoredNode)
        .arg(tokText(ast.mainToken(NodeId(d.vectoredNode))))
        .arg("vectored and scalared need a range (IEEE 1364-2005 4.3.2)");
}

// Declares one name, or completes a port that has only its direction or only its type so
// far (12.3.3: `output q; reg q;`).
uint32_t Elaborator::declareObject(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl,
                                   bool ansiPort) {
  uint32_t id = declareName(scope, nameTok, std::move(proto), typeGiven, portDecl, ansiPort);
  // Both halves of `input a; reg a;` are known, in either order. Verilog-AMS declares the digital side
  // of a bidirectional connect module so (LRM 7.6).
  if (id != kNone32 && !ansiPort && !elabOptions.analogMath && scopes[scope].kind == ScopeKind::Module) {
    const Decl& o = objects[id];
    if (o.portDecl && (o.dir == PortDir::Input || o.dir == PortDir::Inout) &&
        (o.kind == ObjKind::Var || o.kind == ObjKind::Real))
      errTok(DiagId::DigPortRule, nameTok)
          .arg(symText(o.name))
          .arg("an input or inout port is a net: only an output port can be a variable (IEEE 1364-2005 12.3.3)");
  }
  return id;
}

uint32_t Elaborator::declareName(uint32_t scope, uint32_t nameTok, Decl proto, bool typeGiven, bool portDecl,
                                 bool ansiPort) {
  Symbol name = tokSym(nameTok);
  proto.name = name;
  proto.declTok = nameTok;
  Scope& sc = scopes[scope];
  if (sc.routine != kNone32 && sc.automatic) {
    proto.isAuto = true;
    proto.routine = sc.routine;
  }
  auto it = sc.names.find(name.v);
  if (it != sc.names.end()) {
    if (it->second.kind != Entity::Object) {
      errTok(DiagId::SemaRedefinition, nameTok).arg("name").arg(symText(name)).label("already declared in this scope");
      return kNone32;
    }
    Decl& o = objects[it->second.id];
    bool routinePort = sc.kind == ScopeKind::Function || sc.kind == ScopeKind::Task;
    if (portDecl && (o.isPort || routinePort) && !o.portDecl) {
      // The direction of a port that is in the port list (or was declared by its type first).
      // A range that only the direction or only the discipline has is taken for both (VA0640,
      // src/sema/port_ranges.cpp).
      o.dir = proto.dir;
      o.portDecl = true;
      o.isPort = true;
      bool fixed = o.typeDecl && (o.kind == ObjKind::Real || (o.kind == ObjKind::Var && o.var != VarType::Reg));
      if (o.typeDecl && !routinePort &&
          ((o.hasRange != proto.hasRange && !fixed && !o.discipline.valid()) || (fixed && proto.hasRange)))
        errTok(DiagId::DigPortRule, nameTok)
            .arg(symText(name))
            .arg("the port declaration differs from its net or variable declaration's range (IEEE 1364-2005 12.3.3)");
      if (proto.hasRange || !o.typeDecl) {
        if (o.typeDecl && o.hasRange && (o.range.left != proto.range.left || o.range.right != proto.range.right))
          errTok(DiagId::DigPortRule, nameTok)
              .arg(symText(name))
              .arg(
                  "the range of the port declaration differs from the range of its net or variable declaration (IEEE "
                  "1364-2005 12.3.3)");
        if (!o.typeDecl || proto.hasRange) {
          o.range = proto.range;
          o.hasRange = proto.hasRange;
          o.width = proto.width;
        }
      }
      o.isSigned = o.isSigned || proto.isSigned;
      if (typeGiven) {
        if (o.typeDecl) {
          errTok(DiagId::DigPortRule, nameTok)
              .arg(symText(name))
              .arg("the port already has a net or variable type (IEEE 1364-2005 12.3.3)");
        } else {
          o.kind = proto.kind, o.net = proto.net, o.var = proto.var, o.typeDecl = true;
          if (proto.discipline.valid() && symText(proto.discipline) != "wreal")
            o.discipline = proto.discipline;  // `inout electrical a;` (`input wreal a;`: a net type)
          if (proto.kind == ObjKind::Real || proto.var != VarType::Reg)
            o.range = proto.range, o.width = proto.width, o.isSigned = proto.isSigned;
        }
      }
      return it->second.id;
    }
    if (!portDecl && typeGiven && o.isPort && !o.typeDecl) {
      // The net or variable type of a port.
      bool fixedType = proto.kind == ObjKind::Real || (proto.kind == ObjKind::Var && proto.var != VarType::Reg);
      if (o.portDecl &&
          ((o.hasRange && proto.hasRange && (o.range.left != proto.range.left || o.range.right != proto.range.right)) ||
           (o.hasRange != proto.hasRange && !fixedType && !proto.discipline.valid()) || (fixedType && o.hasRange)))
        errTok(DiagId::DigPortRule, nameTok)
            .arg(symText(name))
            .arg("the net or variable declaration differs from its port declaration's range (IEEE 1364-2005 12.3.3)");
      o.kind = proto.kind, o.net = proto.net, o.var = proto.var, o.typeDecl = true;
      if (proto.hasRange || fixedType) o.range = proto.range, o.hasRange = proto.hasRange, o.width = proto.width;
      o.isSigned = o.isSigned || proto.isSigned;
      o.dims = proto.dims, o.count = proto.count;
      o.node = proto.node;
      o.chargeStrength = proto.chargeStrength;
      defaultCharge(o);
      o.delayNode = proto.delayNode, o.delayScope = proto.delayScope;
      if (proto.discipline.valid()) o.discipline = proto.discipline;  // `inout a; electrical a;`
      // Verilog-AMS 4.7.2.3: an array argument
      const bool analogArgument = sc.routine != kNone32 && routines[sc.routine].analog;
      if (!proto.dims.empty() && !analogArgument)
        errTok(DiagId::DigPortRule, nameTok)
            .arg(symText(name))
            .arg("a port cannot be an array (IEEE 1364-2005 12.3.3)");
      return it->second.id;
    }
    // `wire [1:0] c; ddiscrete [1:0] c;`: a net's type and its discipline in two declarations (LRM 3.6.3).
    if (!portDecl && o.kind == ObjKind::Net && proto.kind == ObjKind::Net && !o.implicit &&
        o.discipline.valid() != proto.discipline.valid() && proto.dims.empty() && o.hasRange == proto.hasRange &&
        o.range.left == proto.range.left && o.range.right == proto.range.right) {
      if (proto.discipline.valid())
        o.discipline = proto.discipline;
      else
        o.net = proto.net, o.chargeStrength = proto.chargeStrength, o.delayNode = proto.delayNode,
        o.delayScope = proto.delayScope;
      o.isSigned = o.isSigned || proto.isSigned;
      return it->second.id;
    }
    if (o.implicit) {
      errTok(DiagId::DigDeclRule, nameTok)
          .arg(symText(name))
          .arg("the name was already used as an implicitly declared net (IEEE 1364-2005 4.5)");
      return kNone32;
    }
    auto b = errTok(DiagId::SemaRedefinition, nameTok);
    b.arg(o.isPort ? "port" : "name")
        .arg(symText(name))
        .label("already declared in this scope")
        .secondary(DiagSpan::token(o.declTok), "previous declaration");
    return kNone32;
  }
  if (portDecl && !ansiPort && sc.kind == ScopeKind::Module) {
    errTok(DiagId::SemaNotAPort, nameTok).arg(symText(name)).arg(symText(sc.moduleName)).label("not in the port list");
    proto.dir = PortDir::None;
    portDecl = false;
  }
  proto.portDecl = portDecl;
  proto.isPort = portDecl;
  proto.typeDecl = typeGiven || ansiPort;
  uint32_t id = static_cast<uint32_t>(objects.size());
  if (proto.isAuto) routines[proto.routine].autoObjects.push_back(id);  // gets a slot in every activation's frame
  objects.push_back(std::move(proto));
  scopes[scope].names.emplace(name.v, Entity{Entity::Object, id});
  return id;
}

void Elaborator::declareRoutine(uint32_t scope, uint32_t node, RoutineKind rk) {
  if (!routinesDeclared.insert((uint64_t(scope) << 32) | node).second)
    return;  // declared early, at a call before it (10.4.5)
  uint32_t nameTok = ast.mainToken(NodeId(node));
  Symbol name = tokSym(nameTok);
  uint32_t rid = static_cast<uint32_t>(routines.size());
  routines.emplace_back();
  routines[rid].kind = rk;
  routines[rid].name = name;
  routines[rid].node = node;
  if (!declare(scope, name, Entity{rk == RoutineKind::Function ? Entity::Function : Entity::Task, rid}, nameTok,
               rk == RoutineKind::Function ? "function" : "task"))
    return;
  uint32_t rs = newScope(rk == RoutineKind::Function ? ScopeKind::Function : ScopeKind::Task, name, scope, node);
  routines[rid].scope = rs;
  std::span<const uint32_t> children = ast.list(NodeId(node));
  Decl result;
  result.kind = ObjKind::Var;
  result.var = VarType::Reg;
  bool automatic = false;
  for (uint32_t c : children) {
    if (kind(c) == NodeKind::Modifier) {
      TK m = tokKind(ast.mainToken(NodeId(c)));
      if (m == TK::KwAutomatic)
        automatic = true;
      else if (m == TK::KwAnalog)
        routines[rid].analog = true;  // Verilog-AMS analog function
      else if (m == TK::KwSigned)
        result.isSigned = true;
      else if (m == TK::KwInteger || m == TK::KwTime || m == TK::KwReal || m == TK::KwRealtime)
        setVarType(result, m);
      else if (m != TK::KwUnsigned && !routines[rid].analog)
        err(DiagId::DigUnsupported, c)
            .arg("the qualifier `" + std::string(tokText(ast.mainToken(NodeId(c)))) + "` on a function");
    } else if (kind(c) == NodeKind::Range) {
      if (evalDeclRange(scope, c, result.range)) result.hasRange = true, result.width = result.range.size();
    }
  }
  routines[rid].automatic = automatic;
  scopes[rs].routine = rid;
  scopes[rs].automatic = automatic;
  if (rk == RoutineKind::Function) {
    result.scope = rs;
    result.node = node;
    result.typeDecl = true;
    Decl r = result;
    uint32_t id = declareObject(rs, nameTok, r, true, false, false);
    routines[rid].result = id;
  }
  bool clash = false;
  // Ports and local declarations; the last child is the body.
  for (size_t i = 0; i + 1 < children.size(); ++i) {
    uint32_t c = unwrap(children[i]);
    switch (kind(c)) {
      case NodeKind::PortDecl: {
        declareData(rs, c, true);
        TK d = tokKind(ast.mainToken(NodeId(c)));
        PortDir dir = d == TK::KwInput ? PortDir::Input : d == TK::KwOutput ? PortDir::Output : PortDir::Inout;
        bool typed = false;  // `input real x`, `input integer x`, `input reg x`: complete
        for (uint32_t n : ast.list(NodeId(c)))
          if (kind(n) == NodeKind::Modifier) {
            TK m = tokKind(ast.mainToken(NodeId(n)));
            typed = typed || m == TK::KwReg || m == TK::KwInteger || m == TK::KwTime || m == TK::KwReal ||
                    m == TK::KwRealtime;
          }
        for (uint32_t n : ast.list(NodeId(c)))
          if (kind(n) == NodeKind::Ident || kind(n) == NodeKind::Declarator) {
            auto it = scopes[rs].names.find(tokSym(ast.mainToken(NodeId(n))).v);
            if (it == scopes[rs].names.end() || it->second.kind != Entity::Object) continue;
            if (rk == RoutineKind::Function && it->second.id == routines[rid].result) {
              err(DiagId::SemaRedefinition, n)
                  .arg("name")
                  .arg(symText(name))
                  .label("the function's result is a variable of this name (IEEE 1364-2005 10.4.2)");
              clash = true;
              continue;
            }
            Decl& o = objects[it->second.id];
            // A port of a task or function is a variable: `input [7:0] a` is a reg (10.2.1).
            if (o.kind == ObjKind::Net) o.kind = ObjKind::Var, o.var = VarType::Reg, o.net = NetType::None;
            o.typeDecl = typed;  // `input a; reg [3:0] a;` may still complete it; `input real a; integer a;` may not
            routines[rid].ports.push_back(it->second.id);
            routines[rid].portDirs.push_back(dir);
            if (rk == RoutineKind::Function && dir != PortDir::Input &&
                !routines[rid].analog)  // an analog function has them (LRM 4.7.2.3)
              err(DiagId::DigNotAllowed, n)
                  .arg("an `output` or `inout` argument")
                  .arg("in a function (IEEE 1364-2005 10.4.4)");
          }
        break;
      }
      case NodeKind::WireDecl:
      case NodeKind::VarDecl:
      case NodeKind::EventDecl: declareData(rs, c); break;
      case NodeKind::ParamGroup: declareParams(rs, c, false); break;
      default: break;
    }
  }
  if (!children.empty()) predeclareBlocks(rs, children.back());
  if (rk == RoutineKind::Function && routines[rid].ports.empty() && !routines[rid].analog &&
      !clash)  // an analog one: VA0638, sema
    errTok(DiagId::DigBadCall, nameTok)
        .arg(symText(name))
        .arg("a function needs at least one input (IEEE 1364-2005 10.4.1)");
}

// Named blocks are scopes that hierarchical names can reach, so they and what they
// declare exist before any statement is bound.
void Elaborator::predeclareBlocks(uint32_t scope, uint32_t stmt) {
  if (stmt == 0) return;
  stmt = unwrap(stmt);
  NodeKind k = kind(stmt);
  if (k == NodeKind::Block || k == NodeKind::ParBlock) {
    std::span<const uint32_t> children = ast.list(NodeId(stmt));
    bool named = !children.empty() && kind(children[0]) == NodeKind::Label;
    bool hasDecls = false;
    for (uint32_t c : children) {
      NodeKind ck = kind(unwrap(c));
      hasDecls = hasDecls || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl ||
                 ck == NodeKind::ParamGroup;
    }
    uint32_t inner = scope;
    if (named || hasDecls) {
      inner = blockScope(scope, stmt, k == NodeKind::ParBlock ? ScopeKind::Fork : ScopeKind::Block);
      if (hasDecls && !named)
        err(DiagId::DigDeclRule, stmt)
            .arg("a block item")
            .arg("only a named block can declare variables, events and parameters (IEEE 1364-2005 9.8.1)");
    }
    for (uint32_t c : children) {
      uint32_t n = unwrap(c);
      NodeKind ck = kind(n);
      if (ck == NodeKind::Label || ck == NodeKind::WireDecl || ck == NodeKind::VarDecl || ck == NodeKind::EventDecl ||
          ck == NodeKind::ParamGroup)
        continue;
      predeclareBlocks(inner, n);
    }
    return;
  }
  // Any other statement: descend into the statements it contains.
  switch (k) {
    case NodeKind::If: predeclareBlocks(scope, ast.rhs(NodeId(stmt))); break;
    case NodeKind::IfElse:
      predeclareBlocks(scope, ast.extra[ast.rhs(NodeId(stmt))]);
      predeclareBlocks(scope, ast.extra[ast.rhs(NodeId(stmt)) + 1]);
      break;
    case NodeKind::Case:
      for (uint32_t c : ast.list(NodeId(stmt))) {
        if (kind(c) == NodeKind::CaseItem)
          predeclareBlocks(scope, ast.list(NodeId(c)).back());
        else if (kind(c) == NodeKind::CaseDefault)
          predeclareBlocks(scope, ast.lhs(NodeId(c)));
      }
      break;
    case NodeKind::For: predeclareBlocks(scope, ast.list(NodeId(stmt)).back()); break;
    case NodeKind::While:
    case NodeKind::Repeat:
    case NodeKind::DelayStmt:
    case NodeKind::EventStmt:
    case NodeKind::Wait: predeclareBlocks(scope, ast.rhs(NodeId(stmt))); break;
    case NodeKind::Forever: predeclareBlocks(scope, ast.lhs(NodeId(stmt))); break;
    default: break;
  }
}

uint32_t Elaborator::blockScope(uint32_t scope, uint32_t node, ScopeKind kind_) {
  uint64_t key = (uint64_t(scope) << 32) | node;
  if (auto it = blockScopes.find(key); it != blockScopes.end()) return it->second;
  std::span<const uint32_t> children = ast.list(NodeId(node));
  Symbol name;
  uint32_t nameTok = ast.mainToken(NodeId(node));
  if (!children.empty() && kind(children[0]) == NodeKind::Label) {
    nameTok = ast.mainToken(NodeId(children[0]));
    name = tokSym(nameTok);
  } else {
    name = strings.intern("$unnamed" + std::to_string(node));
  }
  uint32_t s = newScope(kind_, name, scope, node);
  declare(scope, name, Entity{Entity::Scope, s}, nameTok, "block");
  blockScopes[key] = s;
  declareBlockItems(s, node);
  return s;
}

void Elaborator::declareBlockItems(uint32_t scope, uint32_t node) {
  for (uint32_t c : ast.list(NodeId(node))) {
    uint32_t n = unwrap(c);
    switch (kind(n)) {
      case NodeKind::WireDecl:
      case NodeKind::VarDecl:
      case NodeKind::EventDecl: declareData(scope, n); break;
      case NodeKind::ParamGroup: declareParams(scope, n, false); break;
      default: break;
    }
  }
}

}  // namespace vams::elab
