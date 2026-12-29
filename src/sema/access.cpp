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
  NodeId mid = ast_.lhsNode(n);
  if (ast_.kind(mid) != NodeKind::Member) return false;
  TK which = c_.ts.kind(ast_.mainToken(mid));
  if (which != TK::KwPotential && which != TK::KwFlow) return false;
  NodeId base = ast_.lhsNode(mid);
  uint32_t attrTok = ast_.mainToken(n);
  std::string attr(text(attrTok));
  out = errorExpr(n);
  const Entity* e = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
  InternId segment;  // the flattener's mark of a segment's own discipline (hier::kSegmentDisciplinePrefix)
  if (!e && ast_.kind(base) == NodeKind::Ident)
    if (std::string t = str(sym(ast_.mainToken(base))); !t.empty() && t[0] == hier::kSegmentDisciplinePrefix)
      if (const HGlobals::Decl* d = g_.findDiscipline(c_.strings.intern(t.substr(1)))) segment = d->id;
  if (!segment.valid() && e && e->kind == Entity::Branch && !(e->index & kBranchArrayBit)) {
    // A named branch's attribute (LRM 3.6.1.3 via 5.4.2): the nature its discipline binds.
    const HBranch& br = m_.branches[e->index];
    for (NetId nt : {br.pos, br.neg})
      if (!segment.valid() && nt.v != kNone32 && nt.v < m_.nets.size()) {
        defaultDiscipline(m_.nets[nt.v]);
        segment = m_.nets[nt.v].discipline;
      }
    if (!segment.valid()) {
      c_.diags.report(DiagId::SemaNetNoDiscipline, span(base)).arg(str(br.name));
      return true;
    }
  }
  if (segment.valid()) {
  } else if (!e || e->kind != Entity::Net) {
    if (ast_.kind(base) == NodeKind::Ident && !e)
      unknownName("net", ast_.mainToken(base));
    else
      c_.diags.report(DiagId::SemaBadNatureAttribute, span(n))
          .arg(attr)
          .arg("the nature attribute of a net: `net.potential." + attr + "`");
    return true;
  }
  InternId discipline = segment;
  if (!segment.valid()) {
    HNet& net = m_.nets[e->index];
    defaultDiscipline(net);
    if (!net.discipline.valid()) {
      c_.diags.report(DiagId::SemaNetNoDiscipline, span(base)).arg(str(net.name));
      return true;
    }
    discipline = net.discipline;
  }
  InternPool::DisciplineKey dk = c_.pool.discipline(discipline);
  InternId nat = which == TK::KwPotential ? dk.potential : dk.flow;
  if (!nat.valid()) {
    c_.diags.report(DiagId::SemaBadNatureAttribute, span(mid))
        .arg(std::string(text(ast_.mainToken(mid))))
        .arg("a nature the discipline `" + str(dk.name) + "` binds");
    return true;
  }
  InternPool::NatureKey nk = c_.pool.nature(nat);
  if (attr == "access" || attr == "ddt_nature" || attr == "idt_nature") {  // names, not values
    c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
        .arg(attr)
        .arg("a value: `" + attr + "` names a function or a nature");
    return true;
  }
  if (attr == "abstol" && nk.abstol.valid()) {
    out = add(HOp::Const, Type::Real, nk.abstol.v, 0, n);
    return true;
  }
  if (attr == "units") {
    out = add(HOp::Const, Type::String, c_.pool.getString(nk.units).v, 0, n);
    return true;
  }
  // A user-defined attribute: the discipline's override, else the nature's chain.
  Ctx cc;
  cc.mode = Ctx::Constant;
  if (const HGlobals::Decl* d = g_.findDiscipline(dk.name))
    for (uint32_t ch : ast_.list(d->node)) {
      NodeId a(ch);
      uint32_t t = ast_.mainToken(a);
      if (ast_.kind(a) == NodeKind::NatureAttr && text(t) == attr && t >= 2 && c_.ts.kind(t - 2) == which) {
        out = expr(ast_.lhsNode(a), cc);
        return true;
      }
    }
  Symbol name = nk.name;
  for (int depth = 0; depth < 64; ++depth) {
    const HGlobals::Decl* nd = g_.findNature(name);
    if (!nd) break;
    Symbol parent;
    for (uint32_t ch : ast_.list(nd->node)) {
      NodeId a(ch);
      if (ast_.kind(a) != NodeKind::NatureAttr) continue;
      uint32_t t = ast_.mainToken(a);
      if (c_.ts.kind(t) == TK::Colon) {  // derived: `nature N : parent;` (a nature, or discipline.potential / .flow)
        NodeId p = ast_.lhsNode(a);
        if (ast_.kind(p) == NodeKind::Ident)
          parent = sym(ast_.mainToken(p));
        else if (ast_.kind(p) == NodeKind::Member)
          if (const HGlobals::Decl* pd = g_.findDiscipline(sym(ast_.mainToken(ast_.lhsNode(p))))) {
            InternPool::DisciplineKey pk = c_.pool.discipline(pd->id);
            InternId pn = c_.ts.kind(ast_.mainToken(p)) == TK::KwFlow ? pk.flow : pk.potential;
            if (pn.valid()) parent = c_.pool.nature(pn).name;
          }
        continue;
      }
      if (text(t) == attr) {
        out = expr(ast_.lhsNode(a), cc);
        return true;
      }
    }
    if (!parent.valid()) break;
    name = parent;
  }
  c_.diags.report(DiagId::SemaBadNatureAttribute, DiagSpan::token(attrTok))
      .arg(attr)
      .arg("an attribute of nature `" + str(nk.name) + "`");
  return true;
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
  uint32_t tok = ast_.mainToken(n);
  Symbol callee = sym(tok);
  std::span<const uint32_t> args = ast_.list(n);
  if (c.function != kNone32) {  // LRM 4.7.1: no access functions in an analog function
    c_.diags.report(DiagId::SemaFunctionScope, span(n))
        .arg("branch access")
        .arg(text(tok))
        .label("an analog function cannot read or drive the module's nets")
        .help("read the signal in the analog block and pass its value in as an argument");
    return errorExpr(n);
  }
  if (c.initialTok != 0 && inAnalogInitial(c, span(n), "the access function `" + std::string(text(tok)) + "`"))
    return errorExpr(n);
  if (c.mode != Ctx::Analog) {
    if (c.mode == Ctx::Constant)
      c_.diags.report(DiagId::ConstNotConstant, span(n))
          .arg("a branch access")
          .label("its value is only known during simulation");
    else
      c_.diags.report(DiagId::SemaWrongContext, span(n))
          .arg("a branch access")
          .arg("a digital process")
          .label("only meaningful in an `analog` block");
    return errorExpr(n);
  }
  uint32_t pos = kNone32, neg = kNone32, namedBranch = kNone32;
  bool ok = args.size() == 1 || args.size() == 2;
  bool portFlow = false;
  for (size_t i = 0; ok && i < args.size(); ++i) {
    NodeId a(args[i]);
    if (ast_.kind(a) == NodeKind::PortBranch) {  // I(<p>)  (LRM 5.4.3)
      if (args.size() != 1) {
        ok = false;
        break;
      }
      pos = portBranchNet(a);
      if (pos == kNone32) return errorExpr(n);
      portFlow = true;
      continue;
    }
    if (ast_.kind(a) == NodeKind::Index && args.size() == 1 &&
        ast_.kind(unwrap(ast_.lhsNode(a))) != NodeKind::Index) {  // V(br[i]): an element of a branch array
      NodeId base = unwrap(ast_.lhsNode(a));
      const Entity* be = ast_.kind(base) == NodeKind::Ident ? scope_.find(sym(ast_.mainToken(base))) : nullptr;
      if (be && be->kind == Entity::Branch && (be->index & kBranchArrayBit)) {
        uint32_t br = branchElement(a, be->index & ~kBranchArrayBit);
        if (br == kNone32) return errorExpr(n);
        pos = m_.branches[br].pos.v;
        neg = m_.branches[br].neg.v;
        namedBranch = br;
        portFlow = m_.branches[br].port;
        continue;
      }
    }
    if (ast_.kind(a) == NodeKind::Index) {  // V(b[i]): an element of a vector net
      uint32_t net = netElement(a);
      if (net == kNone32) return errorExpr(n);
      (i == 0 ? pos : neg) = net;
      continue;
    }
    // `$root.m.x` in top-level module m (a design without hierarchy): its own net x.
    if (ast_.kind(a) == NodeKind::Member && ast_.kind(ast_.lhsNode(a)) == NodeKind::Member) {
      NodeId mid = ast_.lhsNode(a), root = ast_.lhsNode(mid);
      if (ast_.kind(root) == NodeKind::Ident && c_.ts.kind(ast_.mainToken(root)) == TK::SystemIdentifier &&
          text(ast_.mainToken(root)) == "$root" && sym(ast_.mainToken(mid)) == m_.name) {
        const Entity* e = scope_.find(sym(ast_.mainToken(a)));
        if (e && e->kind == Entity::Net && !buses_.count(sym(ast_.mainToken(a)).v)) {
          (i == 0 ? pos : neg) = e->index;
          continue;
        }
      }
    }
    // A hierarchical name in a connect module no rule inserted (LRM 7.6): the module is no
    // part of the elaborated design, so the name names nothing and the access is never
    // evaluated (0).
    if (ast_.kind(a) == NodeKind::Member && m_.node.valid() && ast_.mainToken(m_.node) > 0 &&
        c_.ts.kind(ast_.mainToken(m_.node) - 1) == TK::KwConnectmodule) {
      return add(HOp::Const, Type::Real, c_.pool.getReal(0.0).v, 0, n);
    }
    if (ast_.kind(a) != NodeKind::Ident) {
      ok = false;
      break;
    }
    uint32_t atok = ast_.mainToken(a);
    if (findBus(sym(atok).v) != buses_.end()) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(a))
          .arg(text(tok))
          .label("a vector net: name one element, `" + std::string(text(atok)) + "[i]`");
      return errorExpr(n);
    }
    const Entity* e = scope_.find(sym(atok));
    if (!e) {
      unknownName("net or branch", atok);
      return errorExpr(n);
    }
    if (e->kind == Entity::Branch && (e->index & kBranchArrayBit)) {
      c_.diags.report(DiagId::SemaBadAccessArgs, span(a))
          .arg(text(tok))
          .label("a branch array: name one element, `" + std::string(text(atok)) + "[i]`");
      return errorExpr(n);
    }
    if (e->kind == Entity::Branch && args.size() == 1) {
      pos = m_.branches[e->index].pos.v;
      neg = m_.branches[e->index].neg.v;
      namedBranch = e->index;
      portFlow = m_.branches[e->index].port;
    } else if (e->kind == Entity::Net) {
      (i == 0 ? pos : neg) = e->index;
    } else {
      ok = false;
    }
  }
  if (!ok) {
    c_.diags.report(DiagId::SemaBadAccessArgs, span(n)).arg(text(tok)).label("expected a branch, or one or two nets");
    return errorExpr(n);
  }
  // Both ends must be analog nets of one discipline.
  for (uint32_t net : {pos, neg}) {
    if (net == kNone32) continue;
    HNet& hn = m_.nets[net];
    if (hn.kind == NetKind::Analog && hn.discipline.valid()) continue;
    if (defaultDiscipline(hn) && hn.kind == NetKind::Analog && c_.pool.discipline(hn.discipline).continuous) continue;
    if (!hn.reported) {
      auto d = c_.diags.report(DiagId::SemaNetNoDiscipline, span(n));
      d.arg(str(hn.name))
          .label("an access function needs a net with a discipline")
          .secondary(span(hn.node), "net declared here");
      if (hn.kind == NetKind::Wire || hn.kind == NetKind::Reg)
        d.note("it is a digital net; reading it from analog code needs a connect module, which is not implemented");
      else
        d.help("declare it with a discipline, e.g. `electrical " + str(hn.name) +
               ";` after `include \"disciplines.vams\"");
      hn.reported = true;
    }
    return errorExpr(n);
  }
  InternId disc = m_.nets[pos].discipline;
  if (neg != kNone32 && !compatibleDisciplines(m_.nets[neg].discipline, disc)) {
    c_.diags.report(DiagId::SemaDisciplineMismatch, span(n))
        .arg(str(m_.nets[pos].name))
        .arg(str(m_.nets[neg].name))
        .arg(str(c_.pool.discipline(disc).name))
        .arg(str(c_.pool.discipline(m_.nets[neg].discipline).name))
        .label("no single potential or flow exists between these nets");
    return errorExpr(n);
  }
  InternPool::DisciplineKey dk = c_.pool.discipline(disc);
  Symbol potAccess = dk.potential.valid() ? c_.pool.nature(dk.potential).access : Symbol();
  Symbol flowAccess = dk.flow.valid() ? c_.pool.nature(dk.flow).access : Symbol();
  if (c_.ts.kind(tok) == TK::KwPotential ||
      c_.ts.kind(tok) == TK::KwFlow) {  // potential(b), flow(a, b): the discipline's own (LRM 5.4.1)
    callee = c_.ts.kind(tok) == TK::KwPotential ? potAccess : flowAccess;
    if (!callee.valid()) {
      c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
          .arg(text(tok))
          .arg(str(dk.name))
          .label("this discipline has no " + std::string(text(tok)) + " nature");
      return errorExpr(n);
    }
  }
  if (portFlow) {
    if (callee != flowAccess) {
      c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok))
          .arg(text(tok))
          .arg(str(dk.name))
          .label("a port branch is read with the flow access function")
          .help("write `" + str(flowAccess) + "(<" + str(m_.nets[pos].name) + ">)`");
      return errorExpr(n);
    }
    return add(HOp::PortFlow, Type::Real, pos, kNone32, n);
  }
  if (callee == potAccess || callee == flowAccess) {
    if (pos == neg && namedBranch == kNone32) {  // V(n1, n1): an error (LRM 4.4, Table 4-16)
      c_.diags.report(DiagId::SemaBadAccessArgs, span(n))
          .arg(text(tok))
          .label("both arguments are the net `" + str(m_.nets[pos].name) + "`")
          .note("the two nets of a branch are different ones (LRM 4.4)");
      return errorExpr(n);
    }
    if (pos != kNone32 && m_.nets[pos].ground) pos = kNone32;  // the reference node (LRM 3.6.4)
    if (neg != kNone32 && m_.nets[neg].ground) neg = kNone32;
    HExprId access = add(callee == potAccess ? HOp::Potential : HOp::Flow, Type::Real, pos, neg, n);
    if (namedBranch != kNone32) m_.accessBranch.emplace_back(access.v, namedBranch);
    return access;
  }
  std::string has = dk.potential.valid() ? "`" + str(potAccess) + "` (potential)" : "";
  if (dk.flow.valid()) has += (has.empty() ? "`" : " and `") + str(flowAccess) + "` (flow)";
  auto d = c_.diags.report(DiagId::SemaNotAccessFunction, DiagSpan::token(tok));
  d.arg(text(tok)).arg(str(dk.name)).label("not defined by this discipline");
  if (has.empty())
    d.note("discipline `" + str(dk.name) + "` binds no nature, so a net of it has no access function (LRM 3.6.3)");
  else
    d.help("discipline `" + str(dk.name) + "` provides " + has);
  return errorExpr(n);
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
