// The digital program of a split design: the source without its analog blocks, natures and disciplines.
#include "splitter.h"

#include <algorithm>

namespace vams::mixed {

void Splitter::buildDigital(Rewriter& rw) {
  for (uint32_t it : rootItems) {
    const NodeKind k = kind(unwrap(it));
    if (k == NodeKind::NatureDecl || k == NodeKind::DisciplineDecl || k == NodeKind::ConnectRules) drop(rw, it);
    if (k == NodeKind::Paramset) keepSelection(rw, unwrap(it));
  }
  for (const auto& [node, k] : probeIds) probeOf[node] = k;
  for (const auto& [node, k] : eventIds) eventOf[node] = k;
  for (ModuleInfo& m : modules) buildDigitalModule(rw, m);
}

void Splitter::buildDigitalModule(Rewriter& rw, ModuleInfo& m) {
  const std::vector<Item> items = itemsOf(m);
  digitalDeclarations(rw, m, items);
  for (const Item& it : items) wrealPorts(rw, m, it.u);
  std::map<uint32_t, Toks> decls, processes;  // by generate block (0: the module)
  eventsDeclared.clear();
  for (const Item& it : items) {
    decls[it.scope];  // every body without begin-end gets them, as in the analog program
    if (hasDigitalExpressions(it.u)) rewriteDigital(rw, m, it, decls);
  }
  if (auto asked = digitalAdds.find(m.name); asked != digitalAdds.end())
    for (auto& [scope, adds] : asked->second) {
      append(decls[scope], adds.first);
      processes[scope] = adds.second;
    }
  for (auto& [scope, d] : decls)
    if (scope != 0) insertInScope(rw, items, scope, d, processes[scope]);
  rw.insertBefore(m.endTok, processes[0]);
  rw.insertBefore(m.headerSemi + 1, decls[0]);
}

// The declarations: no disciplines, and a real-valued net is a net of 64 bits, the real's bits ($realtobits on every
// continuous assignment to it, $bitstoreal on every read; undriven, it reads 0.0).
void Splitter::digitalDeclarations(Rewriter& rw, ModuleInfo& m, const std::vector<Item>& items) {
  for (uint32_t ch : list(m.node))
    if (kind(unwrap(ch)) == NodeKind::PortList)
      for (uint32_t p : list(unwrap(ch)))
        if (kind(unwrap(p)) == NodeKind::PortDecl) wrealDeclaration(rw, m, unwrap(p), nullptr);
  std::unordered_set<std::string> signals;  // names a reg, wire or variable declaration declares
  for (const Item& it : items)
    if (kind(it.u) == NodeKind::WireDecl || kind(it.u) == NodeKind::VarDecl)
      for (uint32_t ch : list(it.u))
        if (isDeclaredName(ch)) signals.insert(text(mainTok(ch)));
  for (const Item& it : items) switch (kind(it.u)) {
      case NodeKind::AnalogBlock: rw.drop(it.a, it.b); break;
      case NodeKind::PortDecl: wrealDeclaration(rw, m, it.u, &it); break;
      case NodeKind::NetDecl:
        // `ddiscrete q; reg q;`: the discipline of a variable is no second declaration for the digital elaborator
        if (isWrealDecl(it.u))
          wrealNet(rw, it.u);
        else
          dropNames(rw, it.u, it.a, it.b, [&](const std::string& name) { return signals.contains(name); });
        break;
      case NodeKind::WireDecl:
        dropDiscipline(rw, it.u);
        wrealDeclaration(rw, m, it.u, &it);
        break;
      default: break;
    }
}

void Splitter::wrealNet(Rewriter& rw, uint32_t decl) {
  uint32_t range = 0;
  for (uint32_t g : list(decl))
    if (kind(g) == NodeKind::Range) range = g;
  Toks net{rw.kw(TK::KwWire)};
  if (!range) append(net, wrealBits(rw, 0));
  rw.replace(mainTok(decl), mainTok(decl), net);
  if (range) replaceRange(rw, range);
  for (uint32_t g : list(decl))  // `wreal w = 2.5;`
    if (const uint32_t v = netAssignment(decl, g)) toBits(rw, v);
}

// The expression `e` as the bits of its real value.
void Splitter::toBits(Rewriter& rw, uint32_t e) {
  rw.insertBefore(exprStart(e), {rw.tok(TK::SystemIdentifier, "$realtobits"), rw.punct(TK::LParen)});
  rw.insertBefore(exprEnd(e) + 1, {rw.punct(TK::RParen)});
}

void Splitter::dropDiscipline(Rewriter& rw, uint32_t decl) {  // `reg logic r;`
  for (uint32_t g : list(decl)) {
    if (kind(g) != NodeKind::Modifier || ts.kind(mainTok(g)) != TK::Identifier) continue;
    if (!disciplines.contains(text(mainTok(g))))
      report(DiagId::SemaUnknownName, g).arg("discipline").arg(text(mainTok(g))).label("no discipline with this name");
    rw.drop(mainTok(g), mainTok(g));
  }
}

// What an instance connects to its module's real-valued ports.
void Splitter::wrealPorts(Rewriter& rw, ModuleInfo& m, uint32_t inst) {
  const auto child = kind(inst) == NodeKind::Instance ? moduleIndex.find(text(mainTok(inst))) : moduleIndex.end();
  if (child == moduleIndex.end()) return;
  const ModuleInfo& cm = modules[child->second];
  for (uint32_t body : instanceBodies(inst))
    for (size_t at = 0; uint32_t conn : list(body)) {
      if (kind(conn) == NodeKind::Range) continue;
      const auto port = cm.decls.find(connectedPort(cm, conn, at++));
      if (port != cm.decls.end() && isWreal(port->second))
        wrealConnection(rw, m, unwrap(kind(conn) == NodeKind::PortConn ? lhs(conn) : conn));
    }
}

// The behaviour in item `it`: probes, analog events and real-valued nets in its expressions.
void Splitter::rewriteDigital(Rewriter& rw, ModuleInfo& m, const Item& it, std::map<uint32_t, Toks>& decls) {
  const uint32_t u = it.u;
  if (kind(u) == NodeKind::ContinuousAssign) wrealAssignment(rw, m, u);
  if (kind(u) == NodeKind::AssignGroup)
    for (uint32_t ch : list(u))
      if (kind(ch) == NodeKind::ContinuousAssign) wrealAssignment(rw, m, ch);
  auto named = [&](uint32_t n) {
    return n && kind(n) == NodeKind::Ident ? find(m, mainTok(n)) : nullptr;
  };
  Visit visit = [&](uint32_t n) {
    if (auto p = probeOf.find(n); p != probeOf.end()) {
      const std::string v = "mx$v" + std::to_string(p->second);
      addDecl(rw, decls[it.scope], TK::KwReal, v);
      rw.replace(mainTok(n), exprEnd(n), {rw.ident(v)});
    } else if (auto ev = eventOf.find(n); ev != eventOf.end()) {
      const std::string a = "mx$a" + std::to_string(ev->second);
      addDecl(rw, decls[it.scope], TK::KwEvent, a);
      rw.replace(eventStart(n), eventEnd(n), {rw.ident(a)});
    } else if (kind(n) == NodeKind::EventExpr) {
      const DeclInfo* d =
          ts.kind(mainTok(n)) == TK::KwPosedge || ts.kind(mainTok(n)) == TK::KwNegedge ? nullptr : named(lhs(n));
      if (!d || !d->digitalEvent) return;
      const std::string assigned = text(mainTok(lhs(n))) + "$ev";
      if (eventsDeclared.insert(assigned).second) addDecl(rw, decls[d->scope], TK::KwEvent, assigned);
      rw.replace(mainTok(lhs(n)), mainTok(lhs(n)), {rw.ident(assigned)});
    } else if (kind(n) == NodeKind::Ident && !rw.covered(mainTok(n))) {
      const DeclInfo* d = named(n);
      if (d && d->wrealRange)
        report(DiagId::MixedRule, n)
            .arg("`" + text(mainTok(n)) +
                 "` is a vector of real-valued nets (`wreal`): an expression reads one element of it (LRM 3.7)");
      else if (d && isWreal(*d))
        rw.replace(mainTok(n), mainTok(n), wrealValue(rw, {rw.orig(mainTok(n))}));
    } else if (kind(n) == NodeKind::Index && !rw.covered(exprStart(n))) {
      const DeclInfo* d = named(lhs(n));
      if (d && d->wrealRange) rw.replace(exprStart(n), exprEnd(n), wrealValue(rw, wrealElement(rw, n, d->wrealRange)));
    }
  };
  if (isDigitalRoutine(u))
    walkRoutine(m, u, &visit);
  else
    walkDigitalItem(m, u, &visit);
}

// A continuous assignment to a real-valued net or an element of a vector of them.
void Splitter::wrealAssignment(Rewriter& rw, ModuleInfo& m, uint32_t assign) {
  const uint32_t to = lhs(assign), from = rhs(assign), name = lvalueName(to);
  const DeclInfo* d = name == kNone32 ? nullptr : find(m, name);
  if (!d || !isWreal(*d)) return;
  if (d->wrealRange && kind(to) == NodeKind::Ident) {  // all of it: from a vector of the same kind
    const DeclInfo* v = kind(from) == NodeKind::Ident ? find(m, mainTok(from)) : nullptr;
    if (v && v->wrealRange)
      rw.replace(mainTok(from), mainTok(from), {rw.orig(mainTok(from))});
    else
      report(DiagId::MixedRule, from)
          .arg("a vector of real-valued nets (`wreal`) is assigned element by element, or from another one (LRM 3.7)");
    return;
  }
  if (d->wrealRange && kind(to) == NodeKind::Index && kind(lhs(to)) == NodeKind::Ident)
    rw.replace(exprStart(to), exprEnd(to), wrealElement(rw, to, d->wrealRange));
  toBits(rw, from);
}

// Of a paramset the digital half needs what selects it and what it gives the module: its
// parameters, their aliases and the `.name = value;` statements (LRM 6.4).
void Splitter::keepSelection(Rewriter& rw, uint32_t paramset) {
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
Splitter::Toks Splitter::wrealBits(Rewriter& rw, uint32_t range) {
  Toks t{rw.punct(TK::LBracket)};
  if (range) {
    wrealSpan(rw, t, range, [&] { copyRange(rw, t, exprStart(lhs(range)), exprEnd(lhs(range))); });
    t.insert(t.end(), {rw.punct(TK::Star), rw.intLit(64), rw.punct(TK::Plus)});
  }
  t.insert(t.end(), {rw.intLit(63), rw.punct(TK::Colon), rw.intLit(0), rw.punct(TK::RBracket)});
  return t;
}

// `v[i]` of a vector of wreal: `v[(offset)*64+:64]`.
Splitter::Toks Splitter::wrealElement(Rewriter& rw, uint32_t index, uint32_t range) {
  Toks t{rw.orig(mainTok(lhs(index))), rw.punct(TK::LBracket)};
  wrealSpan(rw, t, range, [&] { copyRange(rw, t, exprStart(rhs(index)), exprEnd(rhs(index))); });
  t.insert(t.end(),
           {rw.punct(TK::Star), rw.intLit(64), rw.punct(TK::PlusColon), rw.intLit(64), rw.punct(TK::RBracket)});
  return t;
}

// A read of the bits of a real: `((^b)===1'bx?0.0:$bitstoreal(b))`.
Splitter::Toks Splitter::wrealValue(Rewriter& rw, const Toks& b) {
  Toks t{rw.punct(TK::LParen), rw.punct(TK::LParen), rw.punct(TK::Caret)};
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
void Splitter::wrealConnection(Rewriter& rw, ModuleInfo& m, uint32_t e) {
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
  toBits(rw, e);
}

// A declaration of real-valued nets (`input a; wreal a;`, a wire joined to a wreal port) takes the 64 bits of the
// real for each. Of its other names it keeps those, and the real-valued ones get a declaration of their own.
void Splitter::wrealDeclaration(Rewriter& rw, ModuleInfo& m, uint32_t decl, const Item* item) {
  auto isReal = [&](const std::string& name) {
    const auto d = m.decls.find(name);
    return d != m.decls.end() && isWreal(d->second);
  };
  uint32_t range = 0, first = 0;
  Toks own;  // `output [63:0] a;` for each
  bool all = true;
  for (uint32_t ch : list(decl)) {
    if (kind(ch) == NodeKind::Range) range = ch;
    if (kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::Identifier && text(mainTok(ch)) == "wreal")
      rw.drop(mainTok(ch), mainTok(ch));  // `input wreal a`
    if (!isDeclaredName(ch)) continue;
    if (!first) first = mainTok(ch);
    if (!isReal(text(mainTok(ch)))) {
      all = false;
      continue;
    }
    own.push_back(rw.orig(mainTok(decl)));
    append(own, wrealBits(rw, range));
    append(own, {rw.orig(mainTok(ch)), rw.punct(TK::Semi)});
  }
  if (own.empty()) return;
  if (!all) {
    if (!item)
      return void(report(DiagId::MixedUnsupported, decl).arg("one port declaration of `wreal` and other nets"));
    dropNames(rw, decl, item->a, item->b, isReal);
    rw.insertBefore(item->b + 1, own);
  } else if (range) {
    replaceRange(rw, range);
  } else {
    rw.insertBefore(first, wrealBits(rw, 0));
  }
}

void Splitter::replaceRange(Rewriter& rw, uint32_t range) {
  uint32_t open = ast.firstToken(NodeId(range));
  while (open > 0 && ts.kind(open) != TK::LBracket) --open;
  Toks bits = wrealBits(rw, range);
  rw.replace(open, matching(open), bits);
}

}  // namespace vams::mixed
