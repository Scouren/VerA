// What the names in an item of an instance become when it is copied into the flat module (LRM 6.7), and the
// rules of the names.
#include "flattener.h"
#include "source_facts.h"

#include <functional>

namespace vams::hier {

// What a simple name means where it is read: what replaces it, or None.
FlatWriter::Emit Flattener::entityEmitter(elab::Entity e, uint32_t found, Symbol orig) {
  auto nameEmitter = [&](Symbol s) {
    return nameUnless(orig, s);
  };
  switch (e.kind) {
    case elab::Entity::Object: {
      const elab::Decl& o = d.objects[e.id];
      if (found != kNone32 && inRoutine(found)) {
        uint32_t r = d.scopes[found].routine;
        if (r != kNone32 && d.routines[r].result == e.id)
          return nameEmitter(flatSym(d.scopes[d.routines[r].scope].parent, d.routines[r].name));
        return {};  // a formal or a local of a function keeps its name
      }
      if (o.kind == elab::ObjKind::Net) {
        if (elems_.count(e.id)) {  // the bits are different nets: sema reads the name as that list (FlatBus)
          usedBuses_.insert(e.id);
          return nameEmitter(netSym(e.id));
        }
        Alias t = netTarget(e.id);
        if (t.index == kWhole) return nameEmitter(netSym(t.obj));
        return Emit{Emit::NetBit, netSym(t.obj), t.index};
      }
      return nameEmitter(netSym(e.id));
    }
    case elab::Entity::Param: return nameEmitter(paramSym(e.id));
    case elab::Entity::Genvar: {  // a genvar as the index of an analog `for` (unrolled): an integer of the flat module
      if (recordSources_) usedGenvars_.insert({found, orig.v});
      return Emit{Emit::Name, flatSym(found, orig), 0};
    }
    case elab::Entity::GenvarValue: return Emit{Emit::Int, Symbol(), d.scopes[e.id].genvarValue};
    case elab::Entity::Branch: return nameEmitter(flatSym(d.branches[e.id].scope, d.branches[e.id].name));
    case elab::Entity::Function:
    case elab::Entity::Task: {
      const elab::Routine& r = d.routines[e.id];
      return nameEmitter(flatSym(d.scopes[r.scope].parent, r.name));
    }
    default: return {};
  }
}

bool Flattener::inFunction(uint32_t scope) const {
  for (; scope != kNone32; scope = d.scopes[scope].parent)
    if (d.scopes[scope].kind == elab::ScopeKind::Function) return true;
  return false;
}

void Flattener::resolveIdent(uint32_t scope, uint32_t tok) {
  uint32_t found = kNone32;
  Symbol s = el.tokSym(tok);
  elab::Entity e = d.lookupLexical(scope, s, &found);
  // A paramset variable of the same name hides the module's own from outside only (LRM
  // 6.4.3): inside the module the name is the module's declaration.
  if (e.kind == elab::Entity::Object && found != kNone32 && d.objects[e.id].scope != found &&
      d.scopes[found].kind == elab::ScopeKind::Module)
    for (uint32_t o : objectsOf_.of(found))
      if (d.objects[o].name == s) {
        e.id = o;
        break;
      }
  checkBehaviouralNet(e, tok);
  if (e.kind == elab::Entity::Genvar && !liveGenvars_.count(e.id)) {
    if (inFunction(scope))
      sink()
          .report(DiagId::SemaFunctionScope, DiagSpan::token(tok))
          .arg("genvar")
          .arg(c.strings.str(s))
          .label("an analog function reads its own variables and arguments, and parameters (LRM 4.7.1)");
    else
      sink()
          .report(DiagId::HierRule, DiagSpan::token(tok))
          .arg("the genvar `" + std::string(c.strings.str(s)) +
               "` is used outside a loop that has it as its index (LRM 6.6)");
    failed_ = true;
  }
  replaceToken(tok, entityEmitter(e, found, s));
}

// LRM 3.6.2.4: a net without a discipline of its own (a port that only passes a
// connection on) cannot be used in analog behaviour, whatever it is connected to.
// A contribution wants more (LRM 5.6.1): contributedNet().
void Flattener::checkBehaviouralNet(elab::Entity e, uint32_t tok) {
  if (!inAnalog_ || e.kind != elab::Entity::Object) return;
  const elab::Decl& o = d.objects[e.id];
  // an out-of-context declaration gives it one (LRM 3.10)
  if (o.kind != elab::ObjKind::Net || o.discipline.valid() || oocDisc_.count(e.id)) return;
  // an implicit net takes the discipline of the ports it connects (discipline resolution)
  if (o.implicit && classDisc_.count(e.id)) return;
  if (disciplineFromBelow(e.id)) return;
  if (!reportedNoDisc_.insert(e.id).second) return;
  sink()
      .report(DiagId::SemaNetNoDiscipline, DiagSpan::token(tok))
      .arg(c.strings.str(o.name))
      .label("used in analog behaviour here")
      .secondary(el.span(o.node), "declared without a discipline")
      .help("declare it with a discipline, e.g. `electrical " + std::string(c.strings.str(o.name)) + ";`");
  failed_ = true;
}

// A net declared without a discipline takes one from its lower connections (Annex F.2
// step 4: a child's port segment, its own or set out of context), not from above.
bool Flattener::disciplineFromBelow(uint32_t obj) {
  if (fromBelow_.empty()) {
    fromBelow_.assign(d.objects.size(), 0);
    for (uint32_t k = 0; k < d.objects.size(); ++k)
      if (d.objects[k].kind == elab::ObjKind::Net && declDisc(k).valid()) giveUpward(k, k);
  }
  return fromBelow_[obj] != 0;
}

// Marks the nets that `at` is connected to, upward, as given a discipline by `segment`.
void Flattener::giveUpward(uint32_t at, uint32_t segment) {
  auto up = [&](const Alias& outside) {
    if (outside.obj == kNone32 || outside.obj == at || fromBelow_[outside.obj]) return;
    const std::string& here = d.scopes[d.objects[outside.obj].scope].path;
    const std::string& below = d.scopes[d.objects[segment].scope].path;
    fromBelow_[outside.obj] = below.size() > here.size() && below.starts_with(here) && below[here.size()] == '.';
    if (fromBelow_[outside.obj]) giveUpward(outside.obj, segment);
  };
  if (auto bits = elems_.find(at); bits != elems_.end())
    for (const Alias& bit : bits->second) up(bit);
  else
    up(alias_[at]);
}

// LRM 5.6.1: a contribution is made to a net declared with a continuous discipline: in its
// declaration, by an out-of-context one (3.10) or by `default_discipline (10.2). One that
// only discipline resolution gave a discipline (7.4) is accepted with a warning, VA0639.
void Flattener::contributedNet(uint32_t obj, uint32_t tok, uint32_t branchTok) {
  const elab::Decl& o = d.objects[obj];
  if (o.kind != elab::ObjKind::Net) return;
  if (o.discipline.valid()) {
    if (c.resolvedNets.empty() ||
        !c.resolvedNets.contains(
            Compilation::netKey(el.tokSym(ast.mainToken(NodeId(d.scopes[d.scopes[o.scope].module].defNode))), o.name)))
      return;
  } else if (!classDisc_.count(netTarget(obj).obj)) {
    return;  // it has none at all: VA0313
  }
  if (isPrimitive(o.scope) || oocClass(obj) ||
      !defaultDisciplineAt(ts, o.implicit ? tok : o.declTok, !o.implicit && o.typeDecl ? "wire" : "").empty())
    return;
  if (!reportedContribution_.insert(obj).second) return;
  const std::string net(c.strings.str(o.name));
  auto r = sink().report(DiagId::ContributionNet, DiagSpan::token(tok));
  r.arg(net)
      .label("a contribution needs a net declared with a continuous discipline (LRM 5.6.1)")
      .help("declare it, e.g. `electrical " + net + ";`");
  r.note("it has the discipline that its connections give it (LRM 7.4)");
  if (branchTok != kNone32) r.secondary(DiagSpan::token(branchTok), "through this branch");
}

// `%m` is the name of the scope or named block around it (LRM 9.4.4).
void Flattener::collectFormat(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  if (scope == top_ && blockPath_.empty()) return;  // the run-time library knows the name of the top-level module
  uint32_t tok = ast.mainToken(n);
  std::string_view t = el.tokText(tok);
  if (!showsScope(t)) return;
  std::string v = el.unescape(t.substr(1, t.size() >= 2 ? t.size() - 2 : 0)), r;
  // `%m`: of the scope or named block around it (LRM 9.4.4)
  const std::string path = d.scopes[scope].path + blockPath_;
  for (size_t i = 0; i < v.size(); ++i) {
    if (v[i] == '%' && i + 1 < v.size() && v[i + 1] == '%') {
      r += "%%";
      ++i;
    } else if (v[i] == '%' && i + 1 < v.size() && (v[i + 1] == 'm' || v[i + 1] == 'M')) {
      r += path;
      ++i;
    } else {
      r += v[i];
    }
  }
  replace(tok, tok, [this, r, tok](size_t) { stringLit(r, tok); });
}

// `for (i = ...)` with a genvar i: the loop is unrolled, i lives in it.
void Flattener::collectFor(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  // `for (i = ...)` with a genvar i: the loop is unrolled, i lives in it
  std::span<const uint32_t> parts = ast.list(n);
  uint32_t live = kNone32;
  if (!parts.empty() && ast.kind(NodeId(parts[0])) == NodeKind::Assign &&
      ast.kind(ast.lhsNode(NodeId(parts[0]))) == NodeKind::Ident) {
    elab::Entity g = d.lookupLexical(scope, el.tokSym(ast.mainToken(ast.lhsNode(NodeId(parts[0])))));
    if (g.kind == elab::Entity::Genvar) live = g.id;
  }
  if (live != kNone32) liveGenvars_.insert(live);
  for (uint32_t ch : parts) collect(ch, scope);
  if (live != kNone32) liveGenvars_.erase(liveGenvars_.find(live));
}

void Flattener::collectBlock(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  std::span<const uint32_t> items = ast.list(n);
  const size_t around = blockPath_.size();
  if (!items.empty() && ast.kind(NodeId(items[0])) == NodeKind::Label) {  // a named block: renamed per instance
    uint32_t tok = ast.mainToken(NodeId(items[0]));
    replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(scope, el.tokSym(tok))));
    blockPath_.append(".").append(c.strings.str(el.tokSym(tok)));
  }
  for (uint32_t ch : items) collect(ch, scope);
  blockPath_.resize(around);
}

// Whether name token `tok` declares a variable of `scope`, a module or a generate block (not one of a named block in it).
bool Flattener::declaresVariable(uint32_t scope, uint32_t tok) const {
  if (inRoutine(scope)) return false;
  auto declares = [&](uint32_t o) {
    return d.objects[o].declTok == tok && d.objects[o].scope == scope && d.objects[o].kind != elab::ObjKind::Net;
  };
  const elab::Entity e = d.member(scope, el.tokSym(tok));
  if (e.kind != elab::Entity::Object) return false;
  if (d.objects[e.id].scope == scope) return declares(e.id);
  return std::ranges::any_of(objectsOf_.of(scope), declares);  // a paramset variable of that name hides it
}

// The names a declaration declares are its own (a paramset variable of the same name hides a module's from outside only).
void Flattener::collectVariables(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  // The names it declares are its own (a paramset variable of the same name hides
  // a module's from outside only).
  for (uint32_t ch : ast.list(n)) {
    NodeId x(ch);
    if (const uint32_t tok = ast.mainToken(x);
        (ast.kind(x) == NodeKind::Ident || ast.kind(x) == NodeKind::Declarator) && declaresVariable(scope, tok)) {
      replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(scope, el.tokSym(tok))));
      if (ast.kind(x) == NodeKind::Declarator) ast.forEachChild(x, [&](NodeId g) { collect(g.v, scope); });
    } else {
      collect(ch, scope);
    }
  }
}

void Flattener::collectCall(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  uint32_t tok = ast.mainToken(n);
  // A noise source in an instance with $mfactor m is m uncorrelated copies (LRM 6.3.6):
  // its power is m times a flow source's and 1/m a potential source's. A flow
  // contribution is scaled by m (contribution()), a potential one is not: both come out
  // right when the source itself is divided by sqrt(m) (its value is 0 at every
  // large-signal point).
  if (const Geo* m = mOf(scope); m && ts.kind(tok) == TK::Identifier && !d.lookupLexical(scope, el.tokSym(tok)).kind)
    if (std::string_view fn = el.tokText(tok);
        fn == "white_noise" || fn == "flicker_noise" || fn == "noise_table" || fn == "noise_table_log") {
      auto [a, b] = extents_.expression(node);
      replace(a, b, [this, a, b, m](size_t level) {
        push(TK::LParen, a);
        emitRange(a, b, level + 1);
        push(TK::Slash, a);
        if (m->terms.empty())
          realLit(std::sqrt(m->c), a);
        else {
          name("sqrt", a);
          push(TK::LParen, a);
          emitGeo(*m, 0, a);
          push(TK::RParen, a);
        }
        push(TK::RParen, a);
      });
    }
  if (const TK callee = ts.kind(tok); callee == TK::Identifier || callee == TK::KwPotential || callee == TK::KwFlow) {
    uint32_t found = kNone32;
    Symbol s = el.tokSym(tok);
    elab::Entity e = callee == TK::Identifier ? d.lookupLexical(scope, s, &found) : elab::Entity{};
    if (e.kind == elab::Entity::Function)
      replaceToken(tok, entityEmitter(e, found, s));
    else if (e.kind == elab::Entity::None && (isPotentialName(tok) || isFlowName(tok))) {
      // A flow probe in an instance with $mfactor m reads one copy's flow: 1/m of it (LRM 6.3.6).
      if (const Geo* m = mOf(scope); m && isFlowName(tok)) {
        auto [a, b] = extents_.expression(node);
        replace(a, b, [this, a, b, m](size_t level) {
          push(TK::LParen, a);
          emitRange(a, b, level + 1);
          push(TK::Slash, a);
          emitGeo(*m, 0, a);
          push(TK::RParen, a);
        });
      }
      if (accessCall(node, scope, nullptr)) return;
    }
  } else if (ts.kind(tok) == TK::SystemIdentifier && systemCall(node, scope)) {
    return;
  }
  for (uint32_t a : ast.list(n)) collect(a, scope);
}

// A hierarchical name (LRM 6.7).
void Flattener::collectMember(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  const auto [e, found, comps, used] = resolveQuietly(node, scope);
  // `$root.` names a top-level module (LRM 6.7)
  if (e.kind == elab::Entity::None && !comps.empty() && ts.kind(comps[0].tok) == TK::SystemIdentifier) {
    size_t at = std::min(std::max<size_t>(used, 1), comps.size() - 1);
    sink()
        .report(DiagId::DigHierName, el.span(node))
        .arg(el.pathText(scope, node))
        .arg("`" + std::string(el.tokText(comps[at].tok)) + "` is not declared there");
    failed_ = true;
    return;
  }
  // `p.potential.abstol` in a scope whose `p` is a segment of another discipline than
  // the flat net's: the attribute of the segment's own discipline (LRM 7.2.4, 3.6.1.3).
  if (comps.size() == 3 && !comps[0].isIndex &&
      (ts.kind(comps[1].tok) == TK::KwPotential || ts.kind(comps[1].tok) == TK::KwFlow))
    if (elab::Entity ne = d.lookupLexical(scope, el.tokSym(comps[0].tok));
        ne.kind == elab::Entity::Object && d.objects[ne.id].kind == elab::ObjKind::Net) {
      Symbol seg = declDisc(ne.id);
      auto cd = classDisc_.find(netTarget(ne.id).obj);
      // (a vector port whose bits are different nets has no flat net of its own: always its segment's)
      if (seg.valid() && (elems_.count(ne.id) || (cd != classDisc_.end() && cd->second != seg))) {
        std::string marked = std::string(1, kSegmentDisciplinePrefix) + std::string(c.strings.str(seg));
        replaceToken(comps[0].tok, Emit{Emit::Name, c.strings.intern(marked), 0});
        return;
      }
    }
  // A name whose first component names nothing here or upward (IEEE 1364 12.5): an
  // unselected generate block's name, say (LRM 6.6.3) is no scope of the design.
  if (e.kind == elab::Entity::None && used == 0 && inAnalog_ && comps.size() >= 2 && !comps[0].isIndex &&
      ts.kind(comps[0].tok) == TK::Identifier && ts.kind(comps[1].tok) != TK::KwPotential &&
      ts.kind(comps[1].tok) != TK::KwFlow &&
      d.lookupLexical(scope, el.tokSym(comps[0].tok)).kind == elab::Entity::None &&
      d.upwardScope(scope, el.tokSym(comps[0].tok)) == kNone32) {
    sink()
        .report(DiagId::DigHierName, el.span(node))
        .arg(el.pathText(scope, node))
        .arg("`" + std::string(el.tokText(comps[0].tok)) + "` is not declared there or above (IEEE 1364-2005 12.5)");
    failed_ = true;
    return;
  }
  // `gb.k` whose `gb` the upward search finds but whose next component the scope does
  // not declare (a generate block the scheme deselected has no members, LRM 6.6.2).
  if (e.kind == elab::Entity::None && used >= 1 && used < comps.size() && inAnalog_ && !comps[used].isIndex &&
      ts.kind(comps[used].tok) == TK::Identifier && ts.kind(comps[0].tok) == TK::Identifier &&
      ts.kind(comps[1].tok) != TK::KwPotential && ts.kind(comps[1].tok) != TK::KwFlow) {
    sink()
        .report(DiagId::DigHierName, el.span(node))
        .arg(el.pathText(scope, node))
        .arg("`" + std::string(el.tokText(comps[used].tok)) + "` is not declared there");
    failed_ = true;
    return;
  }
  if (e.kind == elab::Entity::None || e.kind == elab::Entity::Scope || used != comps.size()) {
    ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
    return;
  }
  if (!pathRules(node, scope, comps, e)) return;
  checkBehaviouralNet(e, ast.mainToken(n));
  uint32_t a = firstToken(n);
  replace(a, lastToken(n), a, entityEmitter(e, found, Symbol()));
}

// A bit of a vector port whose bits connect to different nets.
void Flattener::collectIndex(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  // a bit of a vector port whose bits connect to different nets
  if (NodeId b = ast.lhsNode(n); ast.kind(b) == NodeKind::Ident && !elems_.empty()) {
    elab::Entity e = d.lookupLexical(scope, el.tokSym(ast.mainToken(b)));
    if (e.kind == elab::Entity::Object && elems_.count(e.id)) {
      int64_t v = 0;
      ++el.quiet;
      bool known = el.constInt(scope, ast.rhs(n), v, "an index");
      --el.quiet;
      if (known && d.objects[e.id].range.offset(v) >= 0) {
        Alias t = elemTarget(e.id, v);
        auto [a, z] = extents_.expression(node);
        replace(a, z, a, Emit{Emit::NetBit, netSym(t.obj), t.index});
        return;
      }
    }
  }
  ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
}

void Flattener::collectName(uint32_t node, uint32_t scope) {
  const NodeId n(node);
  if (uint32_t tok = ast.mainToken(n);
      psModule_ != kNone32 && tok > 0 &&
      ts.kind(tok - 1) == TK::Dot) {  // `.gm`: the module's output variable (LRM 6.4.1)
    Symbol s = el.tokSym(tok);
    uint32_t obj = kNone32;
    for (uint32_t o : objectsOf_.of(psModule_))
      if (obj == kNone32 && d.objects[o].name == s && d.objects[o].kind != elab::ObjKind::Net) obj = o;
    if (obj == kNone32) {
      rule(node, "`." + std::string(c.strings.str(s)) + "` names no variable of the module `" +
                     std::string(c.strings.str(d.scopes[psModule_].moduleName)) + "` (LRM 6.4.1)");
      return;
    }
    replace(tok - 1, tok, tok, Emit{Emit::Name, netSym(obj), 0});
    return;
  }
  if (ts.kind(ast.mainToken(n)) == TK::Identifier) resolveIdent(scope, ast.mainToken(n));
}

// The flow of a port that an instance reads itself, `I(<p>)` (LRM 5.4.3), is the flow of the 0 V source between the
// net outside and the instance's own copy of the port (bindPorts). False: the port has no copy.
bool Flattener::ownPortFlow(uint32_t port, uint32_t first, uint32_t last) {
  const auto it = portFlowIso_.find(port);
  if (it == portFlowIso_.end() || it->second.obj == kNone32) return false;
  const Symbol outside = netSym(netTarget(it->second.obj).obj), inside = netSym(port);
  replace(first, last, [this, first, outside, inside](size_t) {
    name(outside, first);
    push(TK::Comma, first);
    name(inside, first);
  });
  return true;
}

// `<p>` as the flat module names it: a port of the top, or a net aliased to one (LRM 9.20).
void Flattener::collectPortBranch(uint32_t node, uint32_t scope) {
  const uint32_t tok = ast.mainToken(NodeId(node)), index = ast.lhs(NodeId(node));
  if (ts.kind(tok) != TK::Identifier) return;
  const elab::Entity e = d.lookupLexical(scope, el.tokSym(tok));
  if (e.kind == elab::Entity::Object && tok > 0 && ts.kind(tok - 1) == TK::Lt && ts.kind(tok + 1) == TK::Gt &&
      ownPortFlow(e.id, tok - 1, tok + 1))
    return;
  resolveIdent(scope, tok);
  if (index != 0) collect(index, scope);  // `<p[i]>`
}

// Collects the replacements of a subtree read in `scope`.
void Flattener::collect(uint32_t node, uint32_t scope) {
  if (node == 0) return;
  NodeId n(node);
  NodeKind k = ast.kind(n);
  switch (k) {
    case NodeKind::Ident: collectName(node, scope); return;
    case NodeKind::Index: collectIndex(node, scope); return;
    case NodeKind::HierCall:  // `inst.branch(<p>)`
      if (const uint32_t port = branchPortOf(node, scope); port != kNone32) {
        const auto [first, last] = extents_.expression(node);
        if (ownPortFlow(port, first, last)) return;
      }
      ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
      return;
    case NodeKind::PortBranch: collectPortBranch(node, scope); return;
    case NodeKind::Member: collectMember(node, scope); return;
    case NodeKind::Call: collectCall(node, scope); return;
    case NodeKind::VarDecl: collectVariables(node, scope); return;
    case NodeKind::Declarator:
    case NodeKind::ParamDecl:
    case NodeKind::BranchDecl:
    case NodeKind::BranchArray:
      resolveIdent(scope, ast.mainToken(n));
      ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
      return;
    case NodeKind::FunctionDecl:
    case NodeKind::TaskDecl: {
      uint32_t found = kNone32;
      Symbol s = el.tokSym(ast.mainToken(n));
      elab::Entity e = d.lookupLexical(scope, s, &found);
      replaceToken(ast.mainToken(n), entityEmitter(e, found, s));
      uint32_t inner = scope;
      if (e.kind == elab::Entity::Function || e.kind == elab::Entity::Task) inner = d.routines[e.id].scope;
      ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, inner); });
      return;
    }
    case NodeKind::Block:
    case NodeKind::ParBlock: collectBlock(node, scope); return;
    case NodeKind::Disable:  // `disable name` in analog behaviour: the named block, renamed like its label
      if (NodeId t = ast.lhsNode(n); ast.kind(t) == NodeKind::Ident && inAnalog_) {
        uint32_t tok = ast.mainToken(t);
        replaceToken(tok, nameUnless(el.tokSym(tok), flatSym(scope, el.tokSym(tok))));
        return;
      }
      ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); });
      return;
    case NodeKind::Contribution: contribution(node, scope); return;
    case NodeKind::For: collectFor(node, scope); return;
    case NodeKind::AttrSpec:
    case NodeKind::NatureAttr:
    case NodeKind::PortConn:
    case NodeKind::ParamAssign:
      if (ast.lhs(n) != 0) collect(ast.lhs(n), scope);
      return;
    case NodeKind::StringLit: collectFormat(node, scope); return;
    default: ast.forEachChild(n, [&](NodeId ch) { collect(ch.v, scope); }); return;
  }
}

// The rules of LRM 6.7.1 and 6.6.3 for an out-of-module reference that resolved.
bool Flattener::pathRules(uint32_t node, uint32_t scope, const std::vector<elab::Elaborator::PathComp>& comps,
                          elab::Entity e) {
  std::string text = el.pathText(scope, node);
  if (inParamValue_) {
    rule(node, "a parameter's value cannot use the hierarchical name `" + text + "` (LRM 6.7.1)");
    return false;
  }
  if (e.kind == elab::Entity::Object && d.objects[e.id].kind != elab::ObjKind::Net) {
    rule(node, "the variable `" + text + "` cannot be referenced from outside its module (LRM 6.7.1)");
    return false;
  }
  if (e.kind == elab::Entity::Task) {  // an analog function can be called hierarchically (6.7.1:1003)
    rule(node, "the task `" + text + "` cannot be called from outside its module (LRM 6.7.1)");
    return false;
  }
  // Upward references name an instance, not a module (LRM 6.7.1).
  Symbol first = el.tokSym(comps[0].tok);
  if (d.lookupLexical(scope, first).kind == elab::Entity::None) {
    uint32_t up = d.upwardScope(scope, first);
    if (up != kNone32 && d.scopes[up].name != first) {
      rule(node, "`" + std::string(c.strings.str(first)) +
                     "` is the name of a module; an upward reference names an instance (LRM 6.7.1)");
      return false;
    }
  }
  // An unnamed generate block has no name that can be used from outside it (LRM 6.6.3).
  uint32_t cur = kNone32;
  for (size_t i = 0; i < comps.size(); ++i) {
    if (comps[i].isIndex) continue;
    Symbol nm = el.tokSym(comps[i].tok);
    elab::Entity x = cur == kNone32 ? d.lookupLexical(scope, nm) : d.member(cur, nm);
    if (x.kind == elab::Entity::None && cur == kNone32) {
      uint32_t up = d.upwardScope(scope, nm);
      if (up != kNone32) x = elab::Entity{elab::Entity::Scope, up};
    }
    if (x.kind != elab::Entity::Scope) break;
    const elab::Scope& sc = d.scopes[x.id];
    if (sc.kind == elab::ScopeKind::GenBlock) {
      NodeId def(sc.defNode);
      bool named = ast.kind(def) == NodeKind::GenBlock && !ast.list(def).empty() &&
                   ast.kind(NodeId(ast.list(def)[0])) == NodeKind::Label;
      if (!named) {
        rule(node, "`" + std::string(c.strings.str(nm)) +
                       "` is the implicit name of an unnamed generate block, which cannot be referenced (LRM 6.6.3)");
        return false;
      }
    }
    cur = x.id;
  }
  return true;
}

// Copies [a, b] of a subtree read in `scope`.
void Flattener::copyNode(uint32_t node, uint32_t scope, uint32_t a, uint32_t b) {
  repl_.clear();
  accessCalls_.clear();
  collect(node, scope);
  emitRange(a, b);
  repl_.clear();
}

// Writes an expression of `scope` (renamed as the flat module names things).
void Flattener::emitExprOf(uint32_t node, uint32_t scope) {
  ReplList saved;
  std::swap(saved, repl_);
  auto [a, b] = extents_.expression(node);
  collect(node, scope);
  emitRange(a, b);
  std::swap(saved, repl_);
}

}  // namespace vams::hier
