// The natures and disciplines of a source (disciplines.h).
#include "disciplines.h"

namespace vams::hier {

using TK = TokenKind;

void DisciplineTable::read(const elab::Elaborator& el) {
  const Ast& ast = el.ast;
  const TokenStream& ts = el.ts;
  // `nature n : disc.flow`: resolved once disciplines are read
  std::vector<std::pair<Symbol, uint32_t>> pendingDerived;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) == NodeKind::NatureDecl) {
      Symbol name = el.tokSym(ast.mainToken(n));
      for (uint32_t a : ast.list(n)) {
        NodeId attr(a);
        if (ast.kind(attr) != NodeKind::NatureAttr) continue;
        uint32_t tok = ast.mainToken(attr);
        NodeId value = ast.lhsNode(attr);
        if (ts.kind(tok) == TK::Colon && value.v != 0) {  // derived nature
          if (ast.kind(value) == NodeKind::Ident)
            natureParent_[name.v] = el.tokSym(ast.mainToken(value)).v;
          else if (ast.kind(value) == NodeKind::Member) {  // discipline.potential / .flow: resolved below
            natureParent_[name.v] = 0;
            pendingDerived.push_back({name, value.v});
          }
        }
        if (ts.kind(tok) == TK::KwAccess && value.v != 0 && ast.kind(value) == NodeKind::Ident)
          accessOf_[name.v] = el.tokSym(ast.mainToken(value)).v;
        if (ts.kind(tok) == TK::KwUnits && value.v != 0)
          unitsOf_[name.v] = std::string(tokenText(ts, el.sm, ast.mainToken(value)));
      }
    } else if (ast.kind(n) == NodeKind::DisciplineDecl) {
      DiscInfo di;
      for (uint32_t a : ast.list(n)) {
        NodeId item(a);
        if (ast.kind(item) != NodeKind::DisciplineItem) continue;
        TK k = ts.kind(ast.mainToken(item));
        uint32_t v = ast.lhs(item);
        if (k == TK::KwPotential)
          di.potential = el.tokSym(v);
        else if (k == TK::KwFlow)
          di.flow = el.tokSym(v);
        else if (k == TK::KwDomain)
          di.discrete = ts.kind(v) == TK::KwDiscrete;
      }
      discs_[el.tokSym(ast.mainToken(n)).v] = di;
    }
  }
  for (auto& [nature, member] : pendingDerived) {
    NodeId m(member);
    Symbol disc = el.tokSym(ast.mainToken(ast.lhsNode(m)));
    auto it = discs_.find(disc.v);
    if (it == discs_.end()) {
      natureParent_.erase(nature.v);
      continue;
    }
    bool pot = ts.kind(ast.mainToken(m)) == TK::KwPotential || el.tokText(ast.mainToken(m)) == "potential";
    Symbol parent = pot ? it->second.potential : it->second.flow;
    if (parent.valid())
      natureParent_[nature.v] = parent.v;
    else
      natureParent_.erase(nature.v);
  }
  for (auto& [name, di] : discs_) {
    if ((di.potentialAccess = accessFunction(di.potential)).valid()) potentialAccess_.insert(di.potentialAccess.v);
    if ((di.flowAccess = accessFunction(di.flow)).valid()) flowAccess_.insert(di.flowAccess.v);
    di.potential = di.potential.valid() ? baseNature(di.potential) : di.potential;
    di.flow = di.flow.valid() ? baseNature(di.flow) : di.flow;
  }
}

// Its own, or the one it inherits from its parent (LRM 3.6.1.2).
Symbol DisciplineTable::accessFunction(Symbol nature) const {
  for (int guard = 0; nature.valid() && guard < 64; ++guard) {
    if (auto own = accessOf_.find(nature.v); own != accessOf_.end()) return Symbol(own->second);
    auto parent = natureParent_.find(nature.v);
    nature = parent == natureParent_.end() ? Symbol() : Symbol(parent->second);
  }
  return Symbol();
}

Symbol DisciplineTable::baseNature(Symbol n) const {
  for (int guard = 0; guard < 64; ++guard) {
    auto it = natureParent_.find(n.v);
    if (it == natureParent_.end()) return n;
    n = Symbol(it->second);
  }
  return n;
}

// `acc` is an access function of the discipline (of its natures or the natures they derive from).
bool DisciplineTable::ownAccess(const DiscInfo& di, Symbol acc) const {
  if (acc == di.potentialAccess || acc == di.flowAccess) return true;
  for (Symbol n : {di.potential, di.flow})
    if (n.valid())
      if (auto it = accessOf_.find(n.v); it != accessOf_.end() && Symbol(it->second) == acc) return true;
  return false;
}

std::string DisciplineTable::unitsOf(Symbol n) const {
  uint32_t v = n.v;
  for (int depth = 0; depth < 16; ++depth) {
    auto u = unitsOf_.find(v);
    if (u != unitsOf_.end()) return u->second;
    auto p = natureParent_.find(v);
    if (p == natureParent_.end() || p->second == 0) break;
    v = p->second;
  }
  return std::string();
}

bool DisciplineTable::compatible(Symbol a, Symbol b) const {
  if (a == b || !a.valid() || !b.valid()) return true;
  auto ia = discs_.find(a.v), ib = discs_.find(b.v);
  if (ia == discs_.end() || ib == discs_.end()) return true;  // sema reports an unknown discipline
  const DiscInfo &x = ia->second, &y = ib->second;
  if (x.discrete != y.discrete) return false;
  // LRM 3.11.1: natures are compatible when their units are (the Units Value Rule).
  auto same = [&](Symbol p, Symbol q) {
    return !p.valid() || !q.valid() || p == q || (!unitsOf(p).empty() && unitsOf(p) == unitsOf(q));
  };
  return same(x.potential, y.potential) && same(x.flow, y.flow);
}

}  // namespace vams::hier
