// The analog program of a split design: the source without its digital behaviour, and variables where the two
// halves meet.
#include "splitter.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace vams::mixed {

void Splitter::buildAnalog(Rewriter& rw) {
  for (uint32_t it : rootItems)
    if (kind(unwrap(it)) == NodeKind::Primitive) drop(rw, it);
  for (ModuleInfo& m : modules) {
    if (m.relevantA)
      buildAnalogModule(rw, m);
    else
      dropModule(rw, m);
  }
}

void Splitter::buildAnalogModule(Rewriter& rw, ModuleInfo& m) {
  const std::vector<Item> items = itemsOf(m);
  std::map<uint32_t, ScopeEdits> scopes;
  std::unordered_set<std::string> withDiscipline;  // the nets that a discipline declaration declares
  for (const Item& it : items)
    if (kind(it.u) == NodeKind::NetDecl)
      for (uint32_t g : list(it.u))
        if (isDeclaredName(g)) withDiscipline.insert(text(mainTok(g)));
  for (const Item& it : items) analogItem(rw, m, it, scopes[it.scope], withDiscipline);
  // Digital probes and analog events of digital processes: evaluated by the analog program.
  for (const Item& it : items)
    if (hasDigitalExpressions(it.u)) linkDigitalItem(rw, m, scopes[it.scope], it.u);
  // Analog variables read by the digital half are made to keep their value (cells); with a VPI application all of
  // them are: it may wait for a change.
  for (auto& [name, d] : m.decls)
    if (d.kind == DeclInfo::Var && d.assignedA && (d.readD || c.options.vpiAccess)) {
      keep(rw, scopes[d.scope], name);
      md->outputs[m.name].push_back(name);
    }
  for (auto& [scope, in] : scopes) {
    digitalAdds[m.name][scope] = {in.declsD, in.processesD};
    if (scope == 0) continue;
    Toks head = in.declsA;
    append(head, analogBlock(rw, in.preA));
    insertInScope(rw, items, scope, head, analogBlock(rw, in.postA));
  }
  addToModule(rw, m, items, scopes[0]);
}

// What an item is in the analog program.
void Splitter::analogItem(Rewriter& rw, ModuleInfo& m, const Item& it, ScopeEdits& in,
                          const std::unordered_set<std::string>& withDiscipline) {
  const uint32_t u = it.u;
  const TK keyword = ts.kind(mainTok(u));
  switch (kind(u)) {
    case NodeKind::EventDecl:
    case NodeKind::TaskDecl: rw.drop(it.a, it.b); return;
    case NodeKind::FunctionDecl:
      if (isDigitalRoutine(u)) rw.drop(it.a, it.b);
      return;
    case NodeKind::Instance: {
      const std::string target = text(mainTok(u));
      const auto module = moduleIndex.find(target);
      if (udps.contains(target) || (module != moduleIndex.end() && !modules[module->second].relevantA))
        rw.drop(it.a, it.b);
      else
        blankDigitalConnections(rw, m, u);
      return;
    }
    case NodeKind::NetDecl:
      if (isWrealDecl(u)) rw.drop(it.a, it.b);  // the analog half reads it through its cell
      return;
    case NodeKind::ParamGroup: return;  // (a specparam too: it "can appear in any expression", IEEE 1364-2005 4.10.3)
    case NodeKind::PortDecl: analogPort(rw, m, it); return;
    case NodeKind::WireDecl:
      if (keyword != TK::KwReg) return analogWire(rw, it, withDiscipline);
      [[fallthrough]];
    case NodeKind::VarDecl: {
      // (`output q; reg q;`: q is then an implicit net of the port; `output reg q` stays)
      const bool ansi = std::ranges::any_of(
          list(u), [&](uint32_t ch) { return kind(ch) == NodeKind::Modifier && ts.kind(mainTok(ch)) == TK::KwOutput; });
      if (ansi) return;
      dropNames(rw, u, it.a, it.b, [&](const std::string& name) {
        auto d = m.decls.find(name);
        return d != m.decls.end() && d->second.assignedD;
      });
      return;
    }
    case NodeKind::AnalogBlock: rewriteAnalog(rw, m, in, u); return;
    default:
      if (isDigitalBehaviour(kind(u))) rw.drop(it.a, it.b);
      return;
  }
}

// `wire names;`: the analog program needs a net for what it connects and its range, not its net type, strength
// or delay. A name with a discipline declaration (`wire y; ddiscrete y;`) is declared there.
void Splitter::analogWire(Rewriter& rw, const Item& it, const std::unordered_set<std::string>& withDiscipline) {
  uint32_t discipline = 0;  // `wire logic r;`: the net `logic r;`
  for (uint32_t g : list(it.u))
    if (kind(g) == NodeKind::Modifier && ts.kind(mainTok(g)) == TK::Identifier) discipline = mainTok(g);
  plainNets(rw, it, discipline ? rw.orig(discipline) : rw.kw(TK::KwWire), withDiscipline);
}

// `output integer o;`, `output reg [3:0] r;` of variables the digital half assigns:
// for the analog program a port net (what it reads goes through the cells).
void Splitter::analogPort(Rewriter& rw, ModuleInfo& m, const Item& it) {
  bool variable = false;
  for (uint32_t ch : list(it.u)) {
    variable |= kind(ch) == NodeKind::Modifier && isVariableType(ts.kind(mainTok(ch)));
    if (!isDeclaredName(ch)) continue;
    auto d = m.decls.find(text(mainTok(ch)));
    if (d == m.decls.end() || !d->second.assignedD) return;
  }
  if (variable) plainNets(rw, it, rw.kw(ts.kind(mainTok(it.u))), {});
}

// The declaration `it` as `<head> [l:r] names;`, without the names `but`.
void Splitter::plainNets(Rewriter& rw, const Item& it, Rewriter::Tok head, const std::unordered_set<std::string>& but) {
  Toks plain{head};
  for (uint32_t g : list(it.u))
    if (kind(g) == NodeKind::Range) appendRange(rw, plain, g);
  const size_t names = plain.size();
  for (uint32_t g : list(it.u)) {
    if (!isDeclaredName(g) || but.contains(text(mainTok(g)))) continue;
    if (plain.size() > names) plain.push_back(rw.punct(TK::Comma));
    plain.push_back(rw.orig(mainTok(g)));
  }
  if (plain.size() == names)
    plain.clear();
  else
    plain.push_back(rw.punct(TK::Semi));
  rw.replace(it.a, it.b, plain);
}

// The declarations and statements added to the module's own scope.
void Splitter::addToModule(Rewriter& rw, const ModuleInfo& m, const std::vector<Item>& items, const ScopeEdits& e) {
  // The cells stand behind the parameters their dimensions may use, before the first analog block.
  uint32_t cellsAt = m.headerSemi + 1;
  const Item* firstAnalog = nullptr;  // not an analog initial block
  bool anyAnalog = false;
  for (const Item& it : items) {
    if (it.scope != 0) continue;
    if (kind(it.u) == NodeKind::AnalogBlock) {
      anyAnalog = true;
      if (!firstAnalog && ts.kind(mainTok(it.u) + 1) != TK::KwInitial) firstAnalog = &it;
    }
    if (kind(it.u) != NodeKind::ParamGroup || anyAnalog) continue;
    uint32_t t = std::max(cellsAt, ast.firstToken(NodeId(it.u)));
    while (ts.kind(t) != TK::Semi && t + 1 < ts.size()) ++t;
    cellsAt = t + 1;
  }
  rw.insertBefore(cellsAt, e.declsA);
  if (e.preA.empty() && e.postA.empty()) return;
  Toks before = e.preA, after = e.postA;
  if (!firstAnalog) {  // no analog block: one of its own
    append(before, after);
    rw.insertBefore(m.endTok, analogBlock(rw, before));
    return;
  }
  uint32_t analogTok = ast.firstToken(NodeId(firstAnalog->u));
  while (ts.kind(analogTok) != TK::KwAnalog) ++analogTok;
  before.insert(before.begin(), rw.kw(TK::KwBegin));
  after.push_back(rw.kw(TK::KwEnd));
  rw.insertBefore(analogTok + 1, before);
  rw.insertBefore(firstAnalog->b + 1, after);
}

Splitter::Toks Splitter::analogBlock(Rewriter& rw, const Toks& body) {
  Toks t;
  if (body.empty()) return t;
  t = {rw.kw(TK::KwAnalog), rw.kw(TK::KwBegin)};
  t.insert(t.end(), body.begin(), body.end());
  t.push_back(rw.kw(TK::KwEnd));
  return t;
}

// `x = x;` first in the analog behaviour: x is read before it is assigned, so it keeps
// its value from point to point (a memory variable the runner can read).
void Splitter::keep(Rewriter& rw, ModuleEdits& e, const std::string& name) {
  e.preA.push_back(rw.ident(name));
  e.preA.push_back(rw.punct(TK::Assign));
  e.preA.push_back(rw.ident(name));
  e.preA.push_back(rw.punct(TK::Semi));
}

// The tokens of each connection in the list of an instance (`last < first`: an empty one).
std::vector<hier::TokenExtent> Splitter::connections(uint32_t body) const {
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
void Splitter::blankDigitalConnections(Rewriter& rw, ModuleInfo& m, uint32_t inst) {
  const auto child = moduleIndex.find(text(mainTok(inst)));
  for (uint32_t body : instanceBodies(inst)) {
    const std::vector<hier::TokenExtent> written = connections(body);
    for (size_t pos = 0; uint32_t conn : list(body)) {
      if (kind(conn) == NodeKind::Range) continue;
      const bool named = kind(conn) == NodeKind::PortConn;
      const uint32_t e = named ? lhs(conn) : conn;
      const size_t at = pos++;
      if (!e || kind(e) == NodeKind::EmptyArg) continue;
      bool real = false;  // a real-valued port is no net of the analog program
      if (child != moduleIndex.end()) {
        const ModuleInfo& cm = modules[child->second];
        if (auto d = cm.decls.find(connectedPort(cm, conn, at)); d != cm.decls.end()) real = isWreal(d->second);
      }
      if (!real && namesNets(m, e)) continue;
      if (named)
        rw.drop(mainTok(conn) + 2, matching(mainTok(conn) + 1) - 1);  // `.p(` stays
      else if (at < written.size() && written[at].first <= written[at].last)
        rw.drop(written[at].first, written[at].last);
    }
  }
}

// An analog block: discrete reads become cells; digital events become flags.
void Splitter::rewriteAnalog(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t block) {
  cur = &e;
  Visit visit = [&](uint32_t n) {
    NodeKind k = kind(n);
    if (k == NodeKind::Ident || k == NodeKind::Member || k == NodeKind::Index || k == NodeKind::RangeSelect) {
      Toks with;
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
      Toks count;
      for (uint32_t t : names) {
        DeclInfo* d = find(m, t);
        if (d && explicitDepth) md->latched.insert(text(t));
        if (!d || !d->digitalEvent) continue;
        std::string cnt = text(t) + "$ev$mxe";
        if (e.events.insert(cnt).second) addDecl(rw, e.declsA, TK::KwInteger, cnt);
        count.insert(count.end(), {rw.ident(cnt), rw.punct(TK::Assign), rw.ident(cnt), rw.punct(TK::Plus), rw.intLit(1),
                                   rw.punct(TK::Semi)});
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
        Toks idx{rw.punct(TK::LBracket)};
        copyRange(rw, idx, exprStart(rhs(tgt)), exprEnd(rhs(tgt)));
        idx.push_back(rw.punct(TK::RBracket));
        Toks with{rw.ident(cnt)};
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

// The tokens of an item of an event control: `posedge d`, `(a + b)`, `initial_step`.
uint32_t Splitter::eventStart(uint32_t item) const {
  return lhs(item) ? std::min(mainTok(item), exprStart(lhs(item))) : mainTok(item);
}

uint32_t Splitter::eventEnd(uint32_t item) const {
  return lhs(item) ? extents.closedEnd(eventStart(item), exprEnd(lhs(item))) : mainTok(item);
}

void Splitter::rewriteAnalogEvent(Rewriter& rw, ModuleInfo& m, ModuleEdits& e, uint32_t ctl) {
  std::vector<uint32_t> digitalItems, analogItems;
  for (uint32_t item : list(ctl)) (digitalEventItem(m, item) ? digitalItems : analogItems).push_back(item);
  if (digitalItems.empty()) return;
  uint32_t at = ast.firstToken(NodeId(ctl));
  while (at > 0 && ts.kind(at) != TK::At) --at;
  uint32_t close = ts.kind(at + 1) == TK::LParen ? matching(at + 1) : exprEnd(lhs(list(ctl)[0]));  // `@e`
  if (rw.covered(at)) return;
  Toks cond;
  for (uint32_t item : digitalItems) {
    int k = ++linkCounter;
    std::string flag = "mx$f" + std::to_string(k), count = "mx$n" + std::to_string(k);
    addDecl(rw, e.declsA, TK::KwInteger, flag);
    // digital program: integer mx$n<k> = 0; always begin @(<item>) mx$n<k> = mx$n<k> + 1; end
    // (so written it begins to wait after the `initial` blocks: the first value of a variable is no event to the analog block)
    addDecl(rw, e.declsD, TK::KwInteger, count, "0");
    e.processesD.push_back(rw.kw(TK::KwAlways));
    e.processesD.push_back(rw.kw(TK::KwBegin));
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
    e.processesD.push_back(rw.kw(TK::KwEnd));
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
  Toks with{rw.kw(TK::KwIf), rw.punct(TK::LParen)};
  with.insert(with.end(), cond.begin(), cond.end());
  with.push_back(rw.punct(TK::RParen));
  rw.replace(at, close, with);
}

void Splitter::linkDigitalItem(Rewriter& rw, ModuleInfo& m, ScopeEdits& e, uint32_t item) {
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

}  // namespace vams::mixed
