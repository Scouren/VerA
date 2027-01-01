// Access functions `V(a, b)`, `I(<p>)`, `potential(b)` (LRM 4.4, 5.4), what is a probe of a branch, and the
// attributes of a net's natures (3.6.1.3).
#include "analyzer.h"

#include <algorithm>
#include "vams/base/pair_table.h"
#include "vams/hier/flatten.h"

namespace vams::sema {

// ---- nature attributes of a net (LRM 3.6.1.3): net.potential.abstol, net.flow.units -----
// False if `n` is no such reference (another member access). The value is the attribute
// of the nature the net's discipline binds, as the discipline overrides it (3.6.2.5,
// 3.6.2.7), else as the nature (or the nature it derives from) declares it.
bool Analyzer::natureAttribute(NodeId n, HExprId& out) {
  const NodeId mid = ast_.lhsNode(n);
  if (ast_.kind(mid) != NodeKind::Member) return false;
  const TK which = c_.ts.kind(ast_.mainToken(mid));
  if (which != TK::KwPotential && which != TK::KwFlow) return false;
  out = errorExpr(n);
  const uint32_t attrTok = ast_.mainToken(n);
  const std::string attr(text(attrTok));
  const InternId discipline = attributedDiscipline(n, ast_.lhsNode(mid), attr);
  if (!discipline.valid()) return true;
  const InternPool::DisciplineKey dk = c_.pool.discipline(discipline);
  const InternId bound = which == TK::KwPotential ? dk.potential : dk.flow;
  if (!bound.valid()) {
    c_.diags.report(DiagId::SemaBadNatureAttribute, span(mid))
        .arg(std::string(text(ast_.mainToken(mid))))
        .arg("a nature the discipline `" + str(dk.name) + "` binds");
    return true;
  }
  const InternPool::NatureKey nk = c_.pool.nature(bound);
  if (attr == "access" || attr == "ddt_nature" || attr == "idt_nature") {  // names, not values
    c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
        .arg(attr)
        .arg("a value: `" + attr + "` names a function or a nature");
  } else if (attr == "abstol" && nk.abstol.valid()) {
    out = add(HOp::Const, Type::Real, nk.abstol.v, 0, n);
  } else if (attr == "units") {
    out = add(HOp::Const, Type::String, c_.pool.getString(nk.units).v, 0, n);
  } else if (const NodeId value = declaredAttribute(dk.name, which, nk.name, attr); value.valid()) {
    Ctx cc = constantCtx();
    out = expr(value, cc);
  } else {
    c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
        .arg(attr)
        .arg("an attribute of nature `" + str(nk.name) + "`");
  }
  return true;
}

// The discipline of `base` in the attribute reference `n`: of a net, or of the nets of a named branch (LRM 3.6.1.3
// via 5.4.2). Invalid after a diagnostic.
InternId Analyzer::attributedDiscipline(NodeId n, NodeId base, const std::string& attr) {
  const bool isName = ast_.kind(base) == NodeKind::Ident;
  const Entity* e = entityOf(base);
  if (isName && !e) {
    // The flattener's mark of a segment's own discipline (hier::kSegmentDisciplinePrefix).
    const std::string name = str(sym(ast_.mainToken(base)));
    if (!name.empty() && name[0] == hier::kSegmentDisciplinePrefix)
      if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern(name.substr(1)))) return d->id;
    unknownName("net", ast_.mainToken(base));
    return {};
  }
  ScratchVec<NetId> nets;
  Symbol name;
  if (e && e->kind == Entity::Net) {
    nets = {NetId(e->index)};
    name = m_.nets[e->index].name;
  } else if (e && e->kind == Entity::Branch && !(e->index & kBranchArrayBit)) {
    const HBranch& branch = m_.branches[e->index];
    nets = {branch.pos, branch.neg};
    name = branch.name;
  } else {
    c_.diags.report(DiagId::SemaBadNatureAttribute, span(n))
        .arg(attr)
        .arg("the nature attribute of a net: `net.potential." + attr + "`");
    return {};
  }
  for (NetId net : nets) {
    if (net.v >= m_.nets.size()) continue;  // ground
    defaultDiscipline(m_.nets[net.v]);
    if (m_.nets[net.v].discipline.valid()) return m_.nets[net.v].discipline;
  }
  c_.diags.report(DiagId::SemaNetNoDiscipline, span(base)).arg(str(name));
  return {};
}

// The value a user-defined attribute is declared with: the discipline's override, else that of the nature or of the
// nearest nature it derives from. Invalid: none.
NodeId Analyzer::declaredAttribute(Symbol discipline, TK which, Symbol nature, std::string_view attr) const {
  if (const HGlobals::Decl* d = g_.findDiscipline(discipline))
    for (uint32_t child : ast_.list(d->node)) {
      const uint32_t t = ast_.mainToken(NodeId(child));
      if (ast_.kind(NodeId(child)) == NodeKind::NatureAttr && text(t) == attr && t >= 2 && c_.ts.kind(t - 2) == which)
        return ast_.lhsNode(NodeId(child));
    }
  for (int depth = 0; depth < 64 && nature.valid(); ++depth) {
    const HGlobals::Decl* d = g_.findNature(nature);
    if (!d) break;
    nature = Symbol();
    for (uint32_t child : ast_.list(d->node)) {
      if (ast_.kind(NodeId(child)) != NodeKind::NatureAttr) continue;
      const uint32_t t = ast_.mainToken(NodeId(child));
      if (c_.ts.kind(t) == TK::Colon)
        nature = parentNature(ast_.lhsNode(NodeId(child)));
      else if (text(t) == attr)
        return ast_.lhsNode(NodeId(child));
    }
  }
  return {};
}

// What follows the colon of `nature N : parent;`: a nature, or `discipline.potential`, `discipline.flow`.
Symbol Analyzer::parentNature(NodeId parent) const {
  if (ast_.kind(parent) == NodeKind::Ident) return sym(ast_.mainToken(parent));
  if (ast_.kind(parent) != NodeKind::Member) return {};
  const HGlobals::Decl* d = g_.findDiscipline(sym(ast_.mainToken(ast_.lhsNode(parent))));
  if (!d) return {};
  const InternPool::DisciplineKey dk = c_.pool.discipline(d->id);
  const InternId bound = c_.ts.kind(ast_.mainToken(parent)) == TK::KwFlow ? dk.flow : dk.potential;
  return bound.valid() ? c_.pool.nature(bound).name : Symbol();
}

// A call is an access-function candidate if its arguments are net/branch names, or if
// the callee is the access name of any nature (so `V(typo)` reports the typo, not `V`).
bool Analyzer::looksLikeAccess(NodeId n, Symbol callee) {
  for (const HGlobals::Decl& d : g_.natures)
    if (c_.pool.nature(d.id).access == callee) return true;
  std::span<const uint32_t> args = ast_.list(n);
  if (args.empty()) return false;
  for (uint32_t a : args) {
    if (ast_.kind(NodeId(a)) != NodeKind::Ident) return false;
    const Entity* e = scope_.find(sym(ast_.mainToken(NodeId(a))));
    if (!e || (e->kind != Entity::Net && e->kind != Entity::Branch)) return false;
  }
  return true;
}

HExprId Analyzer::accessExpr(NodeId n, Ctx& c) {
  if (!accessAllowed(n, c)) return errorExpr(n);
  std::span<const uint32_t> args = ast_.list(n);
  // A hierarchical name in a connect module no rule inserted (LRM 7.6): the module is no part of the elaborated
  // design, so the name names nothing and the access is never evaluated.
  const uint32_t moduleTok = m_.node.valid() ? ast_.mainToken(m_.node) : 0;
  if (moduleTok > 0 && c_.ts.kind(moduleTok - 1) == TK::KwConnectmodule &&
      std::ranges::any_of(args, [&](uint32_t a) { return ast_.kind(NodeId(a)) == NodeKind::Member; }))
    return realImm(0.0, n);
  Terminals t;
  if (!terminalsOf(n, t) || !terminalsOk(n, t)) return errorExpr(n);

  const uint32_t tok = ast_.mainToken(n);
  const TK keyword = c_.ts.kind(tok);
  const InternPool::DisciplineKey dk = c_.pool.discipline(m_.nets[t.pos].discipline);
  const Symbol potential = dk.potential.valid() ? c_.pool.nature(dk.potential).access : Symbol();
  const Symbol flow = dk.flow.valid() ? c_.pool.nature(dk.flow).access : Symbol();
  Symbol callee = sym(tok);
  if (keyword == TK::KwPotential || keyword == TK::KwFlow) {  // the discipline's own (LRM 5.4.1)
    callee = keyword == TK::KwPotential ? potential : flow;
    if (!callee.valid()) {
      c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
          .arg(text(tok))
          .arg(str(dk.name))
          .label("this discipline has no " + std::string(text(tok)) + " nature");
      return errorExpr(n);
    }
  }
  if (t.port) {
    if (callee == flow) return add(HOp::PortFlow, Type::Real, t.pos, kNone32, n);
    c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
        .arg(text(tok))
        .arg(str(dk.name))
        .label("a port branch is read with the flow access function")
        .help("write `" + str(flow) + "(<" + str(m_.nets[t.pos].name) + ">)`");
    return errorExpr(n);
  }
  if (callee != potential && callee != flow) {
    std::string has = dk.potential.valid() ? "`" + str(potential) + "` (potential)" : "";
    if (dk.flow.valid()) has += (has.empty() ? "`" : " and `") + str(flow) + "` (flow)";
    auto d = c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok));
    d.arg(text(tok)).arg(str(dk.name)).label("not defined by this discipline");
    if (has.empty())
      d.note("discipline `" + str(dk.name) + "` binds no nature, so a net of it has no access function (LRM 3.6.3)");
    else
      d.help("discipline `" + str(dk.name) + "` provides " + has);
    return errorExpr(n);
  }
  if (t.pos == t.neg && t.branch == kNone32) {  // V(n1, n1): an error (LRM 4.4, Table 4-16)
    c_.diags.report(DiagId::SemaBadAccessArgs, span(n))
        .arg(text(tok))
        .label("both arguments are the net `" + str(m_.nets[t.pos].name) + "`")
        .note("the two nets of a branch are different ones (LRM 4.4)");
    return errorExpr(n);
  }
  auto node = [&](uint32_t net) {  // the reference node (LRM 3.6.4) is none
    return net != kNone32 && m_.nets[net].ground ? kNone32 : net;
  };
  const HExprId access = add(callee == potential ? HOp::Potential : HOp::Flow, Type::Real, node(t.pos), node(t.neg), n);
  if (t.branch != kNone32) m_.accessBranch.emplace_back(access.v, t.branch);
  return access;
}

// Where a branch may be accessed: in an analog block, not in an analog function, an analog initial block or a constant
// expression. Reports it otherwise.
bool Analyzer::accessAllowed(NodeId n, const Ctx& c) {
  auto name = [&] {
    return text(ast_.mainToken(n));
  };
  if (c.function != kNone32) {  // LRM 4.7.1
    c_.diags.report(DiagId::SemaFunctionScope, span(n))
        .arg("branch access")
        .arg(name())
        .label("an analog function cannot read or drive the module's nets")
        .help("read the signal in the analog block and pass its value in as an argument");
    return false;
  }
  if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the access function `" + std::string(name()) + "`"))
    return false;
  if (c.mode == Ctx::Constant)
    c_.diags.report(DiagId::ConstNotConstant, span(n))
        .arg("a branch access")
        .label("its value is only known during simulation");
  else if (c.mode == Ctx::Digital)
    c_.diags.report(DiagId::SemaWrongContext, span(n))
        .arg("a branch access")
        .arg("a digital process")
        .label("only meaningful in an `analog` block");
  return c.mode == Ctx::Analog;
}

// What the arguments of an access name: one branch, or one or two nets. False after a diagnostic.
bool Analyzer::terminalsOf(NodeId call, Terminals& t) {
  std::span<const uint32_t> args = ast_.list(call);
  bool understood = args.size() == 1 || args.size() == 2;
  for (size_t i = 0; understood && i < args.size(); ++i) {
    const NodeId arg(args[i]);
    uint32_t& end = i == 0 ? t.pos : t.neg;
    switch (ast_.kind(arg)) {
      case NodeKind::PortBranch:  // I(<p>)  (LRM 5.4.3)
        understood = args.size() == 1;
        if (!understood) break;
        t.port = true;
        end = portBranchNet(arg);
        if (end == kNone32) return false;
        break;
      case NodeKind::Index: {
        const NodeId base = unwrap(ast_.lhsNode(arg));
        const Entity* e = entityOf(base);
        if (args.size() == 1 && e && e->kind == Entity::Branch && (e->index & kBranchArrayBit)) {  // V(br[i])
          const uint32_t branch = branchElement(arg, e->index & ~kBranchArrayBit);
          if (branch == kNone32) return false;
          t.ofBranch(m_.branches[branch], branch);
          break;
        }
        end = netElement(arg);  // V(b[i]): an element of a vector net
        if (end == kNone32) return false;
        break;
      }
      case NodeKind::Member: end = rootedNet(arg), understood = end != kNone32; break;
      case NodeKind::Ident:
        if (!namedTerminal(arg, call, args.size() == 1, end, t, understood)) return false;
        break;
      default: understood = false; break;
    }
  }
  if (!understood)
    c_.diags.report(DiagId::SemaBadAccessArgs, span(call))
        .arg(text(ast_.mainToken(call)))
        .label("expected a branch, or one or two nets");
  return understood;
}

// A plain name as an argument: a net, or the only argument a branch. False after a diagnostic.
bool Analyzer::namedTerminal(NodeId arg, NodeId call, bool only, uint32_t& end, Terminals& t, bool& understood) {
  const uint32_t tok = ast_.mainToken(arg);
  auto oneElement = [&](const char* what) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(arg))
        .arg(text(ast_.mainToken(call)))
        .label(std::string(what) + ": name one element, `" + std::string(text(tok)) + "[i]`");
    return false;
  };
  if (findBus(sym(tok).v) != buses_.end()) return oneElement("a vector net");
  const Entity* e = scope_.find(sym(tok));
  if (!e) {
    unknownName("net or branch", tok);
    return false;
  }
  if (e->kind == Entity::Branch && (e->index & kBranchArrayBit)) return oneElement("a branch array");
  if (e->kind == Entity::Branch && only)
    t.ofBranch(m_.branches[e->index], e->index);
  else if (e->kind == Entity::Net)
    end = e->index;
  else
    understood = false;
  return true;
}

// `$root.m.x` in top-level module m (a design without hierarchy): its own net x; else kNone32.
uint32_t Analyzer::rootedNet(NodeId member) const {
  const NodeId mid = ast_.lhsNode(member);
  if (ast_.kind(mid) != NodeKind::Member) return kNone32;
  const NodeId root = ast_.lhsNode(mid);
  if (ast_.kind(root) != NodeKind::Ident || text(ast_.mainToken(root)) != "$root" ||
      sym(ast_.mainToken(mid)) != m_.name)
    return kNone32;
  const Symbol name = sym(ast_.mainToken(member));
  const Entity* e = scope_.find(name);
  return e && e->kind == Entity::Net && !buses_.contains(name.v) ? e->index : kNone32;
}

// Both ends are analog nets, and of compatible disciplines (LRM 3.11).
bool Analyzer::terminalsOk(NodeId n, const Terminals& t) {
  for (uint32_t net : {t.pos, t.neg}) {
    if (net == kNone32) continue;
    HNet& hn = m_.nets[net];
    if (hn.kind == NetKind::Analog && hn.discipline.valid()) continue;
    if (defaultDiscipline(hn) && hn.kind == NetKind::Analog && c_.pool.discipline(hn.discipline).continuous) continue;
    if (std::exchange(hn.reported, true)) return false;
    auto d = c_.diags.report(DiagId::SemaNetNoDiscipline, span(n));
    d.arg(str(hn.name))
        .label("an access function needs a net with a discipline")
        .secondary(span(hn.node), "net declared here");
    if (hn.kind == NetKind::Wire || hn.kind == NetKind::Reg)
      d.note("it is a digital net; reading it from analog code needs a connect module, which is not implemented");
    else
      d.help("declare it with a discipline, e.g. `electrical " + str(hn.name) +
             ";` after `include \"disciplines.vams\"");
    return false;
  }
  const HNet& pos = m_.nets[t.pos];
  if (t.neg == kNone32 || compatibleDisciplines(m_.nets[t.neg].discipline, pos.discipline)) return true;
  c_.diags.report(DiagId::SemaDisciplineMismatch, span(n))
      .arg(str(pos.name))
      .arg(str(m_.nets[t.neg].name))
      .arg(str(c_.pool.discipline(pos.discipline).name))
      .arg(str(c_.pool.discipline(m_.nets[t.neg].discipline).name))
      .label("no single potential or flow exists between these nets");
  return false;
}

// The branch of an access is one of an instance whose terminals its parent connects to ground
// (the flattener names those with the instance's path): the instance does not write I(gnd, gnd).
bool Analyzer::tiedToGround(HExprId access) const {
  return std::ranges::any_of(m_.accessBranch, [&](const auto& on) {
    return on.first == access.v && c_.strings.str(m_.branches[on.second].name).contains('.');
  });
}

bool Analyzer::isProbe(HExprId e) const {
  HOp op = m_.op(e);
  if (op == HOp::Potential || op == HOp::Flow || op == HOp::PortFlow) return true;
  if (op == HOp::IntToReal || op == HOp::Neg) return isProbe(HExprId(m_.a(e)));
  if (op == HOp::Call) {
    Builtin b = static_cast<Builtin>(m_.a(e));
    uint32_t x = m_.b(e);
    return (b == Builtin::Ddt || b == Builtin::Idt || b == Builtin::Idtmod) && m_.extra[x] >= 1 &&
           isProbe(HExprId(m_.extra[x + 1]));
  }
  return false;
}

void Analyzer::addTarget(HExprId e) {
  if (targetExprs_.insert(e.v)) flowTargets_ += m_.op(e) == HOp::Flow;
}

// LRM 5.4.2: a probe branch (no contribution) is read for its potential or its flow, not both.
void Analyzer::checkProbeBranches() {
  // Most modules read no flow: every flow expression is a contribution's target.
  size_t flows = 0;
  for (HOp op : m_.exprs.column<HModule::EOp>()) flows += op == HOp::Flow;
  if (flows == flowTargets_) return;
  ScratchVec<BranchUse> pot, flo;
  for (uint32_t e = 0; e < m_.exprs.size(); ++e) {
    HExprId x(e);
    if ((m_.op(x) != HOp::Potential && m_.op(x) != HOp::Flow) || targetExprs_.count(e)) continue;
    (m_.op(x) == HOp::Potential ? pot : flo).push_back(BranchUse{m_.a(x), m_.b(x), m_.nodeOf(x)});
  }
  if (flo.empty() || pot.empty()) return;
  PairTable contributed(directPairs_.size() + indirectPairs_.size()), potentials(pot.size());
  for (const BranchUse& d : directPairs_) contributed.add(d.pos, d.neg);
  for (const BranchUse& d : indirectPairs_) contributed.add(d.pos, d.neg);
  ScratchVec<NodeId> firstRead;  // per pair of `potentials`
  for (const BranchUse& p : pot)
    if (potentials.add(p.pos, p.neg) == firstRead.size()) firstRead.push_back(p.node);
  for (const BranchUse& f : flo) {
    if (contributed.find(f.pos, f.neg) != PairTable::kNone || (f.pos == kNone32 && f.neg == kNone32)) continue;
    uint32_t both = potentials.find(f.pos, f.neg);
    if (both == PairTable::kNone) continue;
    c_.diags.report(DiagId::SemaWrongContext, span(firstRead[both]))
        .arg("reading the potential of a probe branch whose flow is also read")
        .arg("one module (LRM 5.4.2)")
        .secondary(span(f.node), "its flow")
        .note("a branch without contributions is a potential probe or a flow probe, not both");
    return;
  }
}

void Analyzer::checkIndirect() {  // LRM 5.6.7.2: a branch assigned indirectly has no direct contribution
  if (indirectPairs_.empty()) return;
  PairTable indirect(indirectPairs_.size());
  ScratchVec<NodeId> first;  // per pair of `indirect`
  for (const BranchUse& i : indirectPairs_)
    if (indirect.add(i.pos, i.neg) == first.size()) first.push_back(i.node);
  for (const BranchUse& d : directPairs_)
    if (uint32_t both = indirect.find(d.pos, d.neg); both != PairTable::kNone) {
      c_.diags.report(DiagId::SemaContribRule, span(d.node))
          .arg("it is assigned indirectly (LRM 5.6.7.2)")
          .secondary(span(first[both]), "the indirect assignment");
      return;
    }
}

}  // namespace vams::sema
