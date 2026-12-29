// Primitive instances (IEEE 1364-2005 clauses 7 and 8): gates, switches and UDPs, and arrays of them.
#include <algorithm>

#include "digital_sim.h"

namespace vams::dig {

void Sim::bindGate(uint32_t scope, uint32_t node) {
  TK kw = tokKind(ast.mainToken(NodeId(node)));
  GateKind gk;
  switch (kw) {
    case TK::KwAnd: gk = GateKind::And; break;
    case TK::KwNand: gk = GateKind::Nand; break;
    case TK::KwOr: gk = GateKind::Or; break;
    case TK::KwNor: gk = GateKind::Nor; break;
    case TK::KwXor: gk = GateKind::Xor; break;
    case TK::KwXnor: gk = GateKind::Xnor; break;
    case TK::KwBuf: gk = GateKind::Buf; break;
    case TK::KwNot: gk = GateKind::Not; break;
    case TK::KwBufif0: gk = GateKind::Bufif0; break;
    case TK::KwBufif1: gk = GateKind::Bufif1; break;
    case TK::KwNotif0: gk = GateKind::Notif0; break;
    case TK::KwNotif1: gk = GateKind::Notif1; break;
    case TK::KwPullup: gk = GateKind::Pullup; break;
    case TK::KwPulldown: gk = GateKind::Pulldown; break;
    case TK::KwNmos: gk = GateKind::Nmos; break;
    case TK::KwPmos: gk = GateKind::Pmos; break;
    case TK::KwRnmos: gk = GateKind::Rnmos; break;
    case TK::KwRpmos: gk = GateKind::Rpmos; break;
    case TK::KwCmos: gk = GateKind::Cmos; break;
    case TK::KwRcmos: gk = GateKind::Rcmos; break;
    case TK::KwTran:
    case TK::KwRtran:
    case TK::KwTranif0:
    case TK::KwTranif1:
    case TK::KwRtranif0:
    case TK::KwRtranif1: bindSwitch(scope, node, kw); return;
    default:
      err(DiagId::DigUnsupported, node)
          .arg("the switch primitive `" + std::string(tokText(ast.mainToken(NodeId(node)))) + "`");
      return;
  }
  uint8_t s0 = 6, s1 = 6;
  if (gk == GateKind::Pullup || gk == GateKind::Pulldown) s0 = s1 = 5;
  uint32_t delayNode = 0;
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  bool mos = gk == GateKind::Nmos || gk == GateKind::Pmos || gk == GateKind::Rnmos || gk == GateKind::Rpmos ||
             gk == GateKind::Cmos || gk == GateKind::Rcmos;
  bool pull = gk == GateKind::Pullup || gk == GateKind::Pulldown;
  std::string kwText(tokText(ast.mainToken(NodeId(node))));
  std::vector<Symbol> instNames;  // an instance name is used once in the statement (7.1.5)
  for (uint32_t c : ast.list(NodeId(node))) {
    if (kind(c) == NodeKind::Strength && mos) {
      err(DiagId::DigNotAllowed, c)
          .arg("a drive strength")
          .arg("on `" + kwText + "`: a MOS switch passes the strength of its input (IEEE 1364-2005 7.1)");
      continue;
    }
    if (kind(c) == NodeKind::Strength && !checkDriveStrength(c, pull)) continue;
    if (kind(c) == NodeKind::Strength && pull && ast.lhs(NodeId(c)) == ast.rhs(NodeId(c))) {
      // A.3.2: `pullup (strength1)`, `pulldown (strength0)`.
      TK k = tokKind(ast.lhs(NodeId(c)));
      bool one = k == TK::KwSupply1 || k == TK::KwStrong1 || k == TK::KwPull1 || k == TK::KwWeak1 || k == TK::KwHighz1;
      if (one != (gk == GateKind::Pullup)) {
        err(DiagId::DigNotAllowed, c)
            .arg("this strength")
            .arg("on `" + kwText + "`: a single strength names the value the gate drives, " +
                 (gk == GateKind::Pullup ? "a 1-strength" : "a 0-strength") + " (IEEE 1364-2005 A.3.2)");
        continue;
      }
    }
    if (kind(c) == NodeKind::Delay) {
      // 7.14: two delays (rise, fall) for logic gates, three for three-state gates and
      // MOS switches, none for pullup and pulldown.
      size_t n = ast.list(NodeId(c)).size();
      size_t most = pull ? 0
                    : (gk == GateKind::Bufif0 || gk == GateKind::Bufif1 || gk == GateKind::Notif0 ||
                       gk == GateKind::Notif1 || mos)
                        ? 3
                        : 2;
      if (n > most) {
        err(DiagId::DigNotAllowed, c)
            .arg(pull ? std::string("a delay") : std::to_string(n) + " delays")
            .arg("on `" + kwText + "` (IEEE 1364-2005 7.14: it takes " + std::to_string(most) + ")");
        continue;
      }
    }
    if (kind(c) == NodeKind::InstanceBody && tokKind(ast.mainToken(NodeId(c))) == TK::Identifier) {
      Symbol nm = tokSym(ast.mainToken(NodeId(c)));
      if (std::find(instNames.begin(), instNames.end(), nm) != instNames.end()) {
        err(DiagId::DigInstanceRule, c)
            .arg(tokText(ast.mainToken(NodeId(c))))
            .arg("the instance name is used twice: an array of instances is one range (IEEE 1364-2005 7.1.5)");
        continue;
      }
      instNames.push_back(nm);
    }
    if (kind(c) == NodeKind::Strength) {
      if (gk == GateKind::Pullup || gk == GateKind::Pulldown) {
        uint8_t a = 9, b = 9;
        strengthOf(c, a, b);
        // A pull gate takes the strength of its own direction; the other one is ignored (7.9).
        if (gk == GateKind::Pullup && b != 9) s1 = b;
        if (gk == GateKind::Pulldown && a != 9) s0 = a;
      } else {
        strengthOf(c, s0, s1);
      }
      continue;
    }
    if (kind(c) == NodeKind::Delay) {
      delayNode = c;
      continue;
    }
    if (kind(c) != NodeKind::InstanceBody) continue;
    std::vector<uint32_t> terms;
    uint32_t rangeNode = 0;
    for (uint32_t t : ast.list(NodeId(c))) {
      if (kind(t) == NodeKind::Range)
        rangeNode = t;
      else
        terms.push_back(t);
    }
    std::string name = tokKind(ast.mainToken(NodeId(c))) == TK::Identifier
                           ? std::string(tokText(ast.mainToken(NodeId(c))))
                           : std::string(tokText(ast.mainToken(NodeId(node))));
    size_t nOut = 1, minTerms = 2, maxTerms = SIZE_MAX;
    switch (gk) {
      case GateKind::Buf:
      case GateKind::Not: nOut = terms.empty() ? 0 : terms.size() - 1; break;
      case GateKind::Bufif0:
      case GateKind::Bufif1:
      case GateKind::Notif0:
      case GateKind::Notif1:
      case GateKind::Nmos:
      case GateKind::Pmos:
      case GateKind::Rnmos:
      case GateKind::Rpmos: minTerms = maxTerms = 3; break;
      case GateKind::Cmos:
      case GateKind::Rcmos: minTerms = maxTerms = 4; break;
      case GateKind::Pullup:
      case GateKind::Pulldown: minTerms = maxTerms = 1; break;
      default: break;
    }
    bool blank = false;
    for (uint32_t t : terms) blank = blank || kind(t) == NodeKind::EmptyArg || kind(t) == NodeKind::PortConn;
    if (terms.size() < minTerms || terms.size() > maxTerms || blank) {
      err(DiagId::DigInstanceRule, c)
          .arg(name)
          .arg(blank ? "every terminal of a gate needs an expression, connected by position (IEEE 1364-2005 7.1)"
                     : "the gate has " + std::to_string(terms.size()) + " terminal(s); this primitive needs " +
                           (maxTerms == SIZE_MAX ? "at least " + std::to_string(minTerms) : std::to_string(minTerms)) +
                           " (IEEE 1364-2005 7.2 to 7.9)");
      continue;
    }
    // An array of instances drives and reads bit by bit (7.1.6).
    uint32_t count = 1;
    if (rangeNode) {
      Dim r;
      if (!evalRange(scope, rangeNode, r)) continue;
      count = r.size();
    }
    for (uint32_t k = 0; k < count; ++k) {
      Gate g;
      g.kind = gk;
      g.scope = scope;
      g.node = c;
      g.str0 = s0;
      g.str1 = s1;
      bool ok = true;
      for (size_t t = 0; t < terms.size(); ++t)
        ok = gateTerminal(g, scope, terms[t], t < nOut, count, k, name, tokText(ast.mainToken(NodeId(node)))) && ok;
      if (!ok) continue;
      if (delayNode) g.delays = static_cast<uint8_t>(delayExprs(scope, delayNode, g.delay));
      addGate(std::move(g), scope);
    }
  }
  implicitNetsAllowed = saved;
}

// One terminal of gate `k` of `count` (an array of instances drives and reads bit by bit, 7.1.6) of
// instance `name` of a gate or of the UDP `of`. False: refused.
bool Sim::gateTerminal(Gate& g, uint32_t scope, uint32_t term, bool output, uint32_t count, uint32_t k,
                       const std::string& name, std::string_view of) {
  const bool udp = g.kind == GateKind::Udp;
  if (output) {
    uint32_t l = bindLval(scope, term, true, false);
    if (lvals[l].obj == kNone32) return false;
    const uint32_t bit = count > 1 && lvals[l].width == count ? sliceLval(l, count - 1 - k, 1) : kNone32;
    if (bit == kNone32 && lvals[l].width != 1) {
      if (udp || k == 0)
        err(DiagId::DigInstanceRule, term)
            .arg(name)
            .arg(udp         ? "the output terminal of a UDP is a scalar net (IEEE 1364-2005 8.6)"
                 : count > 1 ? "an output terminal of an array of gates has one bit per gate (IEEE 1364-2005 7.1.6)"
                             : "an output terminal of a gate is a scalar net (IEEE 1364-2005 7.1.6)");
      return false;
    }
    g.outputs.push_back(bit == kNone32 ? l : bit);
    return true;
  }
  uint32_t e = noString(bindSelf(scope, term, false), "as a number");
  if (exprs[e].isReal()) {
    err(DiagId::DigRealOperand, term)
        .arg(of)
        .label(udp ? "a UDP terminal cannot be a real" : "a gate terminal cannot be a real");
    return false;
  }
  e = finish(e);
  if (count > 1 && exprs[e].width != 1 && exprs[e].width != count) {
    if (k == 0)
      err(DiagId::DigInstanceRule, term)
          .arg(name)
          .arg(udp ? "an input terminal of a UDP is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)"
                   : "a gate's input terminal is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)");
    return false;
  }
  // A wider expression: its slice for an array of instances, else its least significant bit.
  if (count == 1) wideTerminal(term, e);
  if (exprs[e].width != 1) {
    Expr part;
    part.op = EOp::PartSel;
    part.width = 1;
    part.a = e;
    part.b = count > 1 && exprs[e].width == count ? count - 1 - k : 0;
    part.node = term;
    e = addExpr(part);
  }
  g.inputs.push_back(e);
  return true;
}

// Its drivers, and what it waits for.
void Sim::addGate(Gate&& g, uint32_t scope) {
  driverScope = scope;
  for (uint32_t l : g.outputs) makeDrivers(l, g.outDrivers, g.str0, g.str1);
  const uint32_t id = static_cast<uint32_t>(gates.size());
  std::vector<uint32_t> objs;
  for (uint32_t e : g.inputs) collectReads(e, objs);
  gates.push_back(std::move(g));
  std::sort(objs.begin(), objs.end());
  objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
  for (uint32_t o : objs) watch(o, Watch{Watch::Gate, id});
}

// An instance of a user-defined primitive (8.6): like a gate whose function is the table.
void Sim::bindUdpInstance(uint32_t scope, uint32_t instNode, uint32_t body, uint32_t udpIndex) {
  const elab::Udp& u = udps[udpIndex];
  std::string udpName(symText(u.name));
  if (kind(body) != NodeKind::InstanceBody) return;
  // Strength and delays: `udp (strong0, weak1) #(1, 2) u (...)`.
  uint8_t s0 = 6, s1 = 6;
  uint32_t delay[3] = {kNone32, kNone32, kNone32};
  uint8_t nDelays = 0;
  if (uint32_t l = ast.lhs(NodeId(instNode)); l != 0) {
    if (kind(l) == NodeKind::Delay) {
      nDelays = static_cast<uint8_t>(delayExprs(scope, l, delay));
    } else if (kind(l) == NodeKind::ParamAssigns) {
      for (uint32_t c : ast.list(NodeId(l))) {
        if (kind(c) == NodeKind::Strength) {
          strengthOf(c, s0, s1);
        } else if (kind(c) == NodeKind::Delay) {
          nDelays = static_cast<uint8_t>(delayExprs(scope, c, delay));
        } else if (kind(c) == NodeKind::ParamAssign) {
          err(DiagId::DigInstanceRule, c).arg(udpName).arg("a UDP has no parameters (IEEE 1364-2005 8.6)");
          return;
        } else if (nDelays < 3) {
          uint32_t e = noString(bindSelf(scope, c, false), "as a number");
          delay[nDelays++] = exprs[e].isReal() ? e : finish(e);
        }
      }
    }
  }
  if (nDelays > 2) {
    err(DiagId::DigInstanceRule, instNode)
        .arg(udpName)
        .arg("a UDP instance takes at most two delays, rise and fall (IEEE 1364-2005 8.6)");
    return;
  }
  if (!u.valid) return;  // its definition was refused
  std::vector<uint32_t> terms;
  uint32_t rangeNode = 0;
  for (uint32_t t : ast.list(NodeId(body))) {
    if (kind(t) == NodeKind::Range)
      rangeNode = t;
    else
      terms.push_back(t);
  }
  std::string name = tokKind(ast.mainToken(NodeId(body))) == TK::Identifier
                         ? std::string(tokText(ast.mainToken(NodeId(body))))
                         : udpName;
  for (uint32_t t : terms)
    if (kind(t) == NodeKind::PortConn) {
      err(DiagId::DigInstanceRule, t)
          .arg(name)
          .arg("the terminals of a UDP instance are connected by position (IEEE 1364-2005 8.6)");
      return;
    }
  if (terms.size() != u.inputs + 1) {
    err(DiagId::DigInstanceRule, body)
        .arg(name)
        .arg("the UDP `" + udpName + "` has " + std::to_string(u.inputs + 1) + " terminal(s), " +
             std::to_string(terms.size()) + " are connected (IEEE 1364-2005 8.6)");
    return;
  }
  uint32_t count = 1;
  if (rangeNode) {
    Dim r;
    if (!evalRange(scope, rangeNode, r)) return;
    count = r.size();
  }
  bool saved = implicitNetsAllowed;
  implicitNetsAllowed = true;
  for (uint32_t k = 0; k < count; ++k) {
    Gate g;
    g.kind = GateKind::Udp;
    g.udp = udpIndex;
    g.scope = scope;
    g.node = body;
    g.str0 = s0;
    g.str1 = s1;
    g.delays = nDelays;
    for (int i = 0; i < 3; ++i) g.delay[i] = delay[i];
    g.state = u.sequential ? u.initial : Bit::X;
    g.udpState = g.state;
    bool ok = true;
    for (size_t t = 0; t < terms.size(); ++t) {
      if (kind(terms[t]) == NodeKind::EmptyArg) {
        err(DiagId::DigInstanceRule, body)
            .arg(name)
            .arg("every terminal of a UDP instance is an expression (IEEE 1364-2005 8.6, A.5.4)");
        ok = false;
        break;
      }
      ok = gateTerminal(g, scope, terms[t], t == 0, count, k, name, udpName) && ok;
    }
    if (!ok) continue;
    g.lastInputs.assign(g.inputs.size(), Bit::X);
    addGate(std::move(g), scope);
  }
  implicitNetsAllowed = saved;
}

}  // namespace vams::dig
