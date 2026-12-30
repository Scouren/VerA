// Port bindings (IEEE 1364-2005 12.3.5, 12.3.6) and implicit nets (4.5).
#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

// (strong0, weak1) -> 6, 3: the strength levels of 7.9 (supply 7 ... highz 0).
void Elaborator::strengthOf(uint32_t strengthNode, uint8_t& s0, uint8_t& s1) const {
  auto one = [&](uint32_t tok) {
    switch (tokKind(tok)) {
      case TK::KwSupply0: s0 = 7; break;
      case TK::KwStrong0: s0 = 6; break;
      case TK::KwPull0: s0 = 5; break;
      case TK::KwWeak0: s0 = 3; break;
      case TK::KwHighz0: s0 = 0; break;
      case TK::KwSupply1: s1 = 7; break;
      case TK::KwStrong1: s1 = 6; break;
      case TK::KwPull1: s1 = 5; break;
      case TK::KwWeak1: s1 = 3; break;
      case TK::KwHighz1: s1 = 0; break;
      default: break;
    }
  };
  one(ast.lhs(NodeId(strengthNode)));
  one(ast.rhs(NodeId(strengthNode)));
}

// A drive strength (7.9): one strength for 0 and one for 1, not both high impedance;
// `single`: a pull gate may name only its own one. A charge strength is not a drive
// strength. Reports and returns false when the rule is broken.
bool Elaborator::checkDriveStrength(uint32_t node, bool single) {
  uint32_t a = ast.lhs(NodeId(node)), b = ast.rhs(NodeId(node));
  auto level = [&](TK k) {
    return k == TK::KwSupply0 || k == TK::KwStrong0 || k == TK::KwPull0 || k == TK::KwWeak0 || k == TK::KwHighz0   ? 0
           : k == TK::KwSupply1 || k == TK::KwStrong1 || k == TK::KwPull1 || k == TK::KwWeak1 || k == TK::KwHighz1 ? 1
                                                                                                                   : -1;
  };
  TK ka = tokKind(a), kb = tokKind(b);
  if (ka == TK::KwSmall || ka == TK::KwMedium || ka == TK::KwLarge) {
    err(DiagId::DigNotAllowed, node)
        .arg("a charge strength")
        .arg("here: only a trireg declaration has one (IEEE 1364-2005 4.4.1)");
    return false;
  }
  if (a == b) {
    if (single) return true;
    err(DiagId::DigNotAllowed, node)
        .arg("a single strength")
        .arg("here: a drive strength names one for 0 and one for 1 (IEEE 1364-2005 7.9)");
    return false;
  }
  if (level(ka) < 0 || level(kb) < 0 || level(ka) == level(kb)) {
    err(DiagId::DigNotAllowed, node)
        .arg("this drive strength")
        .arg("here: a drive strength pairs one 0-strength with one 1-strength (IEEE 1364-2005 7.9)");
    return false;
  }
  if ((ka == TK::KwHighz0 || ka == TK::KwHighz1) && (kb == TK::KwHighz0 || kb == TK::KwHighz1)) {
    err(DiagId::DigNotAllowed, node)
        .arg("(highz1, highz0)")
        .arg("as a drive strength: both drive strengths cannot be high impedance (IEEE 1364-2005 7.9)");
    return false;
  }
  return true;
}

// 4.5: an implicit scalar net of the default net type (19.2), in the scope of the
// reference. kNone32 (and an error) under `default_nettype none.
uint32_t Elaborator::implicitNet(uint32_t scope, uint32_t nameTok) {
  NetType type = NetType::Wire;
  switch (ts.defaultNettype(nameTok)) {
    case TK::KwWire: type = NetType::Wire; break;
    case TK::KwTri: type = NetType::Tri; break;
    case TK::KwTri0: type = NetType::Tri0; break;
    case TK::KwTri1: type = NetType::Tri1; break;
    case TK::KwWand: type = NetType::Wand; break;
    case TK::KwTriand: type = NetType::Triand; break;
    case TK::KwWor: type = NetType::Wor; break;
    case TK::KwTrior: type = NetType::Trior; break;
    case TK::KwTrireg: type = NetType::Trireg; break;
    case TK::KwUwire: type = NetType::Uwire; break;
    default: type = NetType::None; break;  // `default_nettype none
  }
  if (type == NetType::None) {
    errTok(DiagId::SemaUnknownName, nameTok)
        .arg("net")
        .arg(identName(tokText(nameTok)))
        .label("not declared, and `default_nettype none forbids an implicit net (IEEE 1364-2005 19.2)");
    return kNone32;
  }
  uint32_t s = scope;
  while (scopes[s].kind != ScopeKind::Module && scopes[s].kind != ScopeKind::GenBlock && scopes[s].parent != kNone32)
    s = scopes[s].parent;
  Decl o;
  o.name = tokSym(nameTok);
  o.scope = s;
  o.kind = ObjKind::Net;
  o.net = type;
  o.implicit = true;
  o.typeDecl = true;
  o.declTok = nameTok;
  uint32_t id = static_cast<uint32_t>(objects.size());
  objects.push_back(o);
  scopes[s].names.emplace(o.name.v, Entity{Entity::Object, id});
  return id;
}

// The names of an expression in a terminal list or on the left of a continuous assignment
// that are not declared become implicit nets.
void Elaborator::implicitNetsIn(uint32_t scope, uint32_t node) {
  if (node == 0) return;
  node = unwrap(node);
  switch (kind(node)) {
    case NodeKind::Ident: {
      uint32_t tok = ast.mainToken(NodeId(node));
      uint32_t found = kNone32;
      // A simple name means what its own module declares: an instance or a function of a module above that
      // has the same name does not keep the net from being implied.
      Entity e = lookupLexical(scope, tokSym(tok), &found);
      if (e.kind == Entity::None || scopes[found].module != scopes[scope].module) implicitNet(scope, tok);
      // 4.5: the name is an implicit net here, so a later declaration in the same scope declares it twice.
      if (e.kind == Entity::Object && found == scope && !objects[e.id].isPort && objects[e.id].declTok > tok)
        errTok(DiagId::DigDeclRule, objects[e.id].declTok)
            .arg(tokText(tok))
            .arg(
                "it is already an implicit net, from its earlier use as a connection or assignment target (IEEE "
                "1364-2005 4.5)");
      return;
    }
    case NodeKind::Concat:
      for (uint32_t c : ast.list(NodeId(node))) implicitNetsIn(scope, c);
      return;
    case NodeKind::Index:
    case NodeKind::RangeSelect: {
      // A select of an undeclared name is an error the binder reports, not a declaration.
      return;
    }
    default: return;
  }
}

void Elaborator::declareImplicitNets() {
  for (size_t i = 0; i < design.items.size(); ++i) {
    Item it = design.items[i];
    switch (it.kind) {
      case Item::Assign: {
        uint32_t n = unwrap(it.node);
        if (kind(n) == NodeKind::ContinuousAssign) {
          implicitNetsIn(it.scope, ast.lhs(NodeId(n)));
        } else {
          for (uint32_t c : ast.list(NodeId(n)))
            if (kind(unwrap(c)) == NodeKind::ContinuousAssign) implicitNetsIn(it.scope, ast.lhs(NodeId(unwrap(c))));
        }
        break;
      }
      case Item::Gate:
        for (uint32_t c : ast.list(NodeId(it.node)))
          if (kind(c) == NodeKind::InstanceBody)
            for (uint32_t t : ast.list(NodeId(c))) implicitNetsIn(it.scope, t);
        break;
      case Item::UdpInstance: {
        uint32_t body = it.aux2 ? it.aux2 : ast.rhs(NodeId(it.node));
        std::vector<uint32_t> bodies;
        if (kind(body) == NodeKind::InstanceBodies)
          for (uint32_t b : ast.list(NodeId(body))) bodies.push_back(b);
        else
          bodies.push_back(body);
        for (uint32_t b : bodies)
          if (kind(b) == NodeKind::InstanceBody)
            for (uint32_t t : ast.list(NodeId(b))) implicitNetsIn(it.scope, t);
        break;
      }
      case Item::ModuleInstance:
        for (const PortBinding& pb : scopes[it.aux].bindings) implicitNetsIn(it.scope, pb.actual);
        break;
      default: break;
    }
  }
  for (auto [scope, node] : alsoImplicit) implicitNetsIn(scope, node);
}

// Pairs every port of a module instance with its connection: by name or by position.
void Elaborator::bindPorts(uint32_t child) {
  Scope& sc = scopes[child];
  const std::vector<PortInfo>& ports = modulePorts[child];
  uint32_t body = sc.instNode;
  std::span<const uint32_t> conns = ast.list(NodeId(body));
  if (!conns.empty() && kind(conns[0]) == NodeKind::Range) conns = conns.subspan(1);
  constexpr uint32_t kUnconnected = kNone32;  // until a connection names it (perhaps with a blank: 0)
  std::vector<PortBinding> bindings(ports.size());
  for (uint32_t i = 0; i < ports.size(); ++i) bindings[i] = PortBinding{i, kUnconnected};
  // `m u ();` connects nothing: one blank by position is no connection at all.
  if (conns.size() == 1 && kind(conns[0]) == NodeKind::EmptyArg && ports.size() != 1) conns = {};
  bool named = !conns.empty() && kind(conns[0]) == NodeKind::PortConn;
  for (size_t i = 0; i < conns.size(); ++i) {
    bool isNamed = kind(conns[i]) == NodeKind::PortConn;
    if (isNamed != named) {
      err(DiagId::DigInstanceRule, conns[i])
          .arg(symText(sc.name))
          .arg("connections by name and by position cannot be mixed (IEEE 1364-2005 12.3.6)");
      return;
    }
    if (named) {
      Symbol pn = tokSym(ast.mainToken(NodeId(conns[i])));
      size_t at = ports.size();
      for (size_t k = 0; k < ports.size(); ++k)
        if (ports[k].name == pn && pn.v != 0) at = k;
      if (at == ports.size()) {
        err(DiagId::DigPortRule, conns[i])
            .arg(symText(pn))
            .arg("module `" + std::string(symText(sc.moduleName)) +
                 "` has no port with this name (IEEE 1364-2005 12.3.6)");
        continue;
      }
      if (bindings[at].actual != kUnconnected) {
        err(DiagId::DigPortRule, conns[i]).arg(symText(pn)).arg("the port is connected twice (IEEE 1364-2005 12.3.6)");
        continue;
      }
      bindings[at].actual = ast.lhs(NodeId(conns[i]));
    } else {
      if (i >= ports.size()) {
        err(DiagId::ElabPortCount, body)
            .arg(symText(sc.name))
            .arg(static_cast<long long>(conns.size()))
            .arg(symText(sc.moduleName))
            .arg(static_cast<long long>(ports.size()));
        return;
      }
      bindings[i].actual = kind(conns[i]) == NodeKind::EmptyArg ? 0 : conns[i];
    }
  }
  for (PortBinding& b : bindings)
    if (b.actual == kUnconnected) b.actual = 0;
  sc.bindings = std::move(bindings);
}

}  // namespace vams::elab
