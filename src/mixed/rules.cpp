// The rules of the analog and the digital context (LRM 7.2 to 7.6; VA14xx), for a design that is split and
// for one that is not (mixed::check).
#include "splitter.h"

#include <algorithm>
#include <cstdlib>

#include "vams/sema/builtins.h"
#include "vams/sema/systasks.h"

namespace vams::mixed {

namespace {
// A number with a scale factor (`1n`).
bool scaled(std::string_view t) {
  if (t.empty()) return false;
  char last = t.back();
  return std::string_view("TGMKkmunpfa").find(last) != std::string_view::npos &&
         t.find('\'') == std::string_view::npos && t[0] >= '0' && t[0] <= '9';
}
}  // namespace

// Whether the module's own digital behaviour names `net`, other than in an access function.
bool Splitter::usesDigitally(const ModuleInfo& m, const std::string& net) {
  std::function<bool(uint32_t)> names = [&](uint32_t n) {
    if (!n || (kind(n) == NodeKind::Call && isAccess(n))) return false;
    if (kind(n) == NodeKind::Ident && text(mainTok(n)) == net) return true;
    bool any = false;
    ast.forEachChild(NodeId(n), [&](NodeId ch) { any = any || names(ch.v); });
    return any;
  };
  auto behaviour = [&](uint32_t u) {
    return (isDigitalBehaviour(kind(u)) || (kind(u) == NodeKind::Instance && udps.count(text(mainTok(u))))) && names(u);
  };
  return std::ranges::any_of(m.items, [&](uint32_t it) { return behaviour(unwrap(it)); }) ||
         std::ranges::any_of(m.genLeaves, [&](const ModuleInfo::Leaf& l) { return behaviour(l.node); });
}

void Splitter::rule(uint32_t node, const std::string& msg, const std::string& label) {
  if (label.empty())
    report(DiagId::MixedRule, node).arg(msg);
  else
    report(DiagId::MixedRule, node).arg(msg).label(label);
}

bool Splitter::continuousNet(ModuleInfo& m, uint32_t n) {
  uint32_t t = lvalueName(n);
  if (t == kNone32) return false;
  DeclInfo* d = find(m, t);
  return d && d->kind == DeclInfo::Net && netDomain(*d) == Domain::Continuous;
}

// A delay of the digital context: a number with a scale factor is a real of the analog
// context (LRM 2.6.2).
void Splitter::checkDelay(uint32_t n) {
  if (!n) return;
  for (uint32_t t = ast.firstToken(NodeId(n)), e = exprEnd(n); t <= e && t < ts.size(); ++t)
    if ((ts.kind(t) == TK::RealLiteral || ts.kind(t) == TK::IntLiteral) && scaled(text(t)))
      c.diags.report(DiagId::MixedRule, DiagSpan::token(t))
          .arg("a number with a scale factor (`" + text(t) +
               "`) is a real of the analog context; a delay of the digital context takes a plain number (LRM 2.6.2)");
}

void Splitter::checkDigital(ModuleInfo& m, uint32_t n, bool inEvent) {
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
      // an analog event: its own rules
      if (ex && kind(ex) == NodeKind::Call && isAnalogEventFn(text(mainTok(ex)))) return;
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

void Splitter::checkAnalogEventBody(ModuleInfo& m, uint32_t n) {
  if (!n) return;
  if (kind(n) == NodeKind::Contribution) {
    rule(n, "a contribution statement cannot be under an event control (LRM 5.10)");
    return;
  }
  ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalogEventBody(m, ch.v); });
}

// An operand of `===`, `!==` or a case label: x and z digits may stand in it, in a concatenation too.
void Splitter::checkFourState(ModuleInfo& m, uint32_t n) {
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

// What an analog block may read of the digital half (LRM 5.2.1, 7.3.2). True: nothing below `n` is left to check.
bool Splitter::checkAnalogRead(ModuleInfo& m, uint32_t n) {
  const NodeKind k = kind(n);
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
    if (DeclInfo* d = kind(base) == NodeKind::Ident ? find(m, mainTok(base)) : nullptr; d && discreteRead(*d)) {
      checkAnalog(m, base);
      return true;
    }
  }
  if (k == NodeKind::Index && kind(lhs(n)) == NodeKind::Ident) {
    DeclInfo* d = find(m, mainTok(lhs(n)));
    if (d && discreteRead(*d)) {
      checkAnalog(m, rhs(n));
      return true;  // one bit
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
      return true;  // the select itself is checked; its base is read through it
    }
  }
  return false;
}

// The statements and calls that belong to the digital half. True: as above.
bool Splitter::checkAnalogStatement(ModuleInfo& m, uint32_t n) {
  const NodeKind k = kind(n);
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
      return true;
    case NodeKind::Call:
      if (ts.kind(mainTok(n)) == TK::Identifier && m.digitalFunctions.count(text(mainTok(n)))) {
        rule(n, "the digital function `" + text(mainTok(n)) +
                    "` can be called only from the digital context (LRM 7.3, 10.4)");
        return true;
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
  return false;
}

void Splitter::checkAnalog(ModuleInfo& m, uint32_t n) {
  if (!n) return;
  NodeKind k = kind(n);
  if (k == NodeKind::Block) {  // a named block's declarations hide the module's (as in walk)
    locals.push_back(blockNames(n));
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
  if (checkAnalogRead(m, n) || (k == NodeKind::Call && isAccess(n)) || checkAnalogStatement(m, n)) return;
  ast.forEachChild(NodeId(n), [&](NodeId ch) { checkAnalog(m, ch.v); });
}

// IEEE 1364-2005 A.3.2: a pullup takes a 1-side strength, a pulldown a 0-side one.
// EXTEND: these three are rules of the digital elaborator (src/elab); checked here until it has them.
void Splitter::checkPullStrength(uint32_t gate) {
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
void Splitter::checkSpecify(uint32_t blk) {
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
            rule(ch, "a path delay has 1, 2, 3, 6 or 12 values, not " + std::to_string(k) + " (IEEE 1364-2005 14.3.1)");
        }
    }
    ast.forEachChild(NodeId(n), [&](NodeId ch) { visit(ch.v); });
  };
  visit(blk);
}

void Splitter::checkInstance(ModuleInfo& m, uint32_t inst) {
  auto mi = moduleIndex.find(text(mainTok(inst)));
  if (mi == moduleIndex.end()) return;
  ModuleInfo& child = modules[mi->second];
  for (uint32_t body : instanceBodies(inst)) {
    size_t pos = 0;
    for (uint32_t conn : list(body)) {
      if (kind(conn) == NodeKind::Range) continue;
      const std::string port = connectedPort(child, conn, pos++);
      const uint32_t e = kind(conn) == NodeKind::PortConn ? lhs(conn) : conn;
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
      }
      if (pd == child.decls.end() || pd->second.kind != DeclInfo::Net || netDomain(pd->second) != Domain::Continuous)
        continue;
      if (lvalueName(e) != kNone32 || kind(e) == NodeKind::Concat) continue;
      rule(e, "port `" + port + "` of instance `" + text(mainTok(body)) +
                  "` has a continuous discipline: its actual must be a net, not an expression (LRM 6.5.4, 7.3)");
    }
  }
}

std::string Splitter::spelled(uint32_t n) const {
  std::string s;
  for (uint32_t t = exprStart(n), e = exprEnd(n); t <= e; ++t) s += text(t);
  return s;
}

// A format string of the digital context with `%r` (LRM 9.4.7, a Verilog-AMS
// conversion): each consuming conversion needs an argument.
void Splitter::checkFormat(uint32_t call) {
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
    while (j < fmt.size() && (std::isdigit(static_cast<unsigned char>(fmt[j])) || fmt[j] == '.' || fmt[j] == '-')) ++j;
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

void Splitter::checkPortTypes(uint32_t pd) {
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

void Splitter::checkModule(ModuleInfo& m) {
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

// A literal with x or z digits: its two planes (a: 1 or x; b: x or z), or false.
bool Splitter::literalPlanes(uint32_t n, int64_t& a, int64_t& b) const {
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

bool Splitter::fourStateLiteral(uint32_t n) const {
  int64_t a, b;
  return n && kind(n) != NodeKind::IntLit && literalPlanes(n, a, b) && b != 0;
}

}  // namespace vams::mixed
