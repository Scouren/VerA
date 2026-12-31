// Primitive instances (IEEE 1364-2005 clauses 7 and 8): gates, switches and UDPs, and arrays of them.
#include <algorithm>
#include <unordered_set>
#include <utility>

#include "digital_sim.h"

namespace vams::dig {

namespace {
constexpr std::pair<TK, GateKind> kGates[] = {
    {TK::KwAnd, GateKind::And},       {TK::KwNand, GateKind::Nand},         {TK::KwOr, GateKind::Or},
    {TK::KwNor, GateKind::Nor},       {TK::KwXor, GateKind::Xor},           {TK::KwXnor, GateKind::Xnor},
    {TK::KwBuf, GateKind::Buf},       {TK::KwNot, GateKind::Not},           {TK::KwBufif0, GateKind::Bufif0},
    {TK::KwBufif1, GateKind::Bufif1}, {TK::KwNotif0, GateKind::Notif0},     {TK::KwNotif1, GateKind::Notif1},
    {TK::KwPullup, GateKind::Pullup}, {TK::KwPulldown, GateKind::Pulldown}, {TK::KwNmos, GateKind::Nmos},
    {TK::KwPmos, GateKind::Pmos},     {TK::KwRnmos, GateKind::Rnmos},       {TK::KwRpmos, GateKind::Rpmos},
    {TK::KwCmos, GateKind::Cmos},     {TK::KwRcmos, GateKind::Rcmos}};

// How many terminals an instance takes (7.2 to 7.9), and how many of `given` are outputs.
struct Terminals {
  size_t least = 2, most = SIZE_MAX, outputs = 1;
};
Terminals terminalsOf(GateKind gate, size_t given) {
  switch (gate) {
    case GateKind::Buf:
    case GateKind::Not: return {2, SIZE_MAX, given == 0 ? 0 : given - 1};
    case GateKind::Bufif0:
    case GateKind::Bufif1:
    case GateKind::Notif0:
    case GateKind::Notif1:
    case GateKind::Nmos:
    case GateKind::Pmos:
    case GateKind::Rnmos:
    case GateKind::Rpmos: return {3, 3, 1};
    case GateKind::Cmos:
    case GateKind::Rcmos: return {4, 4, 1};
    case GateKind::Pullup:
    case GateKind::Pulldown: return {1, 1, 1};
    default: return {};
  }
}
}  // namespace

// The terminals of an instance and the range that makes it an array.
void Sim::instanceTerminals(uint32_t body, std::vector<uint32_t>& terms, uint32_t& range) const {
  for (uint32_t t : ast.list(NodeId(body)))
    if (kind(t) == NodeKind::Range)
      range = t;
    else
      terms.push_back(t);
}

// The drive strengths of a gate statement (7.1, 7.9); an illegal one is reported and ignored.
void Sim::gateStrength(uint32_t node, GateStatement& g) {
  if (g.mos()) {
    err(DiagId::DigNotAllowed, node)
        .arg("a drive strength")
        .arg("on `" + std::string(g.keyword) + "`: a MOS switch passes the strength of its input (IEEE 1364-2005 7.1)");
    return;
  }
  if (!checkDriveStrength(node, g.pull())) return;
  if (!g.pull()) return strengthOf(node, g.str0, g.str1);
  const bool up = g.gate == GateKind::Pullup;
  const TK k = tokKind(ast.lhs(NodeId(node)));
  const bool one =
      k == TK::KwSupply1 || k == TK::KwStrong1 || k == TK::KwPull1 || k == TK::KwWeak1 || k == TK::KwHighz1;
  if (ast.lhs(NodeId(node)) == ast.rhs(NodeId(node)) && one != up) {
    // A.3.2: `pullup (strength1)`, `pulldown (strength0)`.
    err(DiagId::DigNotAllowed, node)
        .arg("this strength")
        .arg("on `" + std::string(g.keyword) + "`: a single strength names the value the gate drives, " +
             (up ? "a 1-strength" : "a 0-strength") + " (IEEE 1364-2005 A.3.2)");
    return;
  }
  // A pull gate takes the strength of its own direction; the other one is ignored (7.9).
  constexpr uint8_t kNone = 9;
  uint8_t zero = kNone, high = kNone;
  strengthOf(node, zero, high);
  if (up && high != kNone) g.str1 = high;
  if (!up && zero != kNone) g.str0 = zero;
}

// 7.14: two delays (rise, fall) for logic gates, three for three-state gates and MOS switches, none for pullup and
// pulldown. False: reported.
bool Sim::gateDelays(uint32_t node, const GateStatement& g) {
  const bool threeState = g.gate >= GateKind::Bufif0 && g.gate <= GateKind::Notif1;
  const size_t n = ast.list(NodeId(node)).size(), most = g.pull() ? 0 : threeState || g.mos() ? 3 : 2;
  if (n <= most) return true;
  err(DiagId::DigNotAllowed, node)
      .arg(g.pull() ? std::string("a delay") : std::to_string(n) + " delays")
      .arg("on `" + std::string(g.keyword) + "` (IEEE 1364-2005 7.14: it takes " + std::to_string(most) + ")");
  return false;
}

void Sim::bindGateInstance(uint32_t scope, uint32_t body, const GateStatement& s) {
  std::vector<uint32_t> terms;
  uint32_t rangeNode = 0;
  instanceTerminals(body, terms, rangeNode);
  const uint32_t nameTok = ast.mainToken(NodeId(body));
  const std::string name(tokKind(nameTok) == TK::Identifier ? tokText(nameTok) : s.keyword);
  const Terminals want = terminalsOf(s.gate, terms.size());
  const bool blank = std::ranges::any_of(
      terms, [&](uint32_t t) { return kind(t) == NodeKind::EmptyArg || kind(t) == NodeKind::PortConn; });
  if (terms.size() < want.least || terms.size() > want.most || blank) {
    err(DiagId::DigInstanceRule, body)
        .arg(name)
        .arg(blank ? "every terminal of a gate needs an expression, connected by position (IEEE 1364-2005 7.1)"
                   : "the gate has " + std::to_string(terms.size()) + " terminal(s); this primitive needs " +
                         (want.most == SIZE_MAX ? "at least " : "") + std::to_string(want.least) +
                         " (IEEE 1364-2005 7.2 to 7.9)");
    return;
  }
  Dim range;
  if (rangeNode && !evalRange(scope, rangeNode, range)) return;
  const uint32_t count = rangeNode ? static_cast<uint32_t>(range.size()) : 1;
  for (uint32_t k = 0; k < count; ++k) {
    Gate g;
    g.kind = s.gate;
    g.scope = scope;
    g.node = body;
    g.str0 = s.str0;
    g.str1 = s.str1;
    bool ok = true;
    for (size_t t = 0; t < terms.size(); ++t)
      ok = gateTerminal(g, scope, terms[t], t < want.outputs, rangeNode != 0, count, k, name, s.keyword) && ok;
    if (!ok) continue;
    if (s.delays) g.delays = static_cast<uint8_t>(delayExprs(scope, s.delays, g.delay));
    addGate(std::move(g), scope);
  }
}

void Sim::bindGate(uint32_t scope, uint32_t node) {
  const TK kw = tokKind(ast.mainToken(NodeId(node)));
  GateStatement s;
  s.keyword = tokText(ast.mainToken(NodeId(node)));
  auto gate = std::ranges::find(kGates, kw, &std::pair<TK, GateKind>::first);
  if (gate == std::end(kGates)) return bindSwitch(scope, node, kw);
  s.gate = gate->second;
  if (s.pull()) s.str0 = s.str1 = 5;
  const bool saved = std::exchange(implicitNetsAllowed, true);
  std::unordered_set<uint32_t> names;
  for (uint32_t c : ast.list(NodeId(node))) {
    if (kind(c) == NodeKind::Strength) gateStrength(c, s);
    if (kind(c) == NodeKind::Delay && gateDelays(c, s)) s.delays = c;
    if (kind(c) != NodeKind::InstanceBody) continue;
    const uint32_t nameTok = ast.mainToken(NodeId(c));
    if (tokKind(nameTok) == TK::Identifier && !names.insert(tokSym(nameTok).v).second)
      err(DiagId::DigInstanceRule, c)
          .arg(tokText(nameTok))
          .arg("the instance name is used twice: an array of instances is one range (IEEE 1364-2005 7.1.5)");
    else
      bindGateInstance(scope, c, s);
  }
  implicitNetsAllowed = saved;
}

// One terminal of gate `k` of `count` (`array`: with a range, be it of one; an array of instances drives and reads bit by bit, 7.1.6) of
// instance `name` of a gate or of the UDP `of`. False: refused.
bool Sim::gateTerminal(Gate& g, uint32_t scope, uint32_t term, bool output, bool array, uint32_t count, uint32_t k,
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
  const bool unsized = count == 1 && exprs[e].op == EOp::Const && (exprs[e].flags & EF_Unsized);
  if (array && exprs[e].width != 1 && exprs[e].width != count && !unsized) {
    if (k == 0)
      err(DiagId::DigInstanceRule, term)
          .arg(name)
          .arg(udp ? "an input terminal of a UDP is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)"
                   : "a gate's input terminal is one bit, or one per instance of an array (IEEE 1364-2005 7.1.6)");
    return false;
  }
  // A wider expression: its slice for an array of instances, else its least significant bit.
  if (!array) wideTerminal(term, e);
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

// The strengths and delays of UDP instances: `udp (strong0, weak1) #(1, 2) u (...)`, into `g`. False: reported.
bool Sim::udpStrengthAndDelays(uint32_t scope, uint32_t instNode, std::string_view udp, Gate& g) {
  const uint32_t given = ast.lhs(NodeId(instNode));
  auto refuse = [&](uint32_t node, const char* why) {
    err(DiagId::DigInstanceRule, node).arg(udp).arg(why);
    return false;
  };
  if (given != 0 && kind(given) == NodeKind::Delay) g.delays = static_cast<uint8_t>(delayExprs(scope, given, g.delay));
  if (given != 0 && kind(given) == NodeKind::ParamAssigns)
    for (uint32_t c : ast.list(NodeId(given))) {
      if (kind(c) == NodeKind::Strength) {
        strengthOf(c, g.str0, g.str1);
      } else if (kind(c) == NodeKind::Delay) {
        g.delays = static_cast<uint8_t>(delayExprs(scope, c, g.delay));
      } else if (kind(c) == NodeKind::ParamAssign) {
        return refuse(c, "a UDP has no parameters (IEEE 1364-2005 8.6)");
      } else if (g.delays < 3) {  // `#(1, 2)` reads as parameter values
        uint32_t e = noString(bindSelf(scope, c, false), "as a number");
        g.delay[g.delays++] = exprs[e].isReal() ? e : finish(e);
      }
    }
  return g.delays <= 2 ||
         refuse(instNode, "a UDP instance takes at most two delays, rise and fall (IEEE 1364-2005 8.6)");
}

// An instance of a user-defined primitive (8.6): like a gate whose function is the table.
void Sim::bindUdpInstance(uint32_t scope, uint32_t instNode, uint32_t body, uint32_t udpIndex) {
  const elab::Udp& u = udps[udpIndex];
  const std::string udpName(symText(u.name));
  if (kind(body) != NodeKind::InstanceBody) return;
  Gate gate;
  if (!udpStrengthAndDelays(scope, instNode, udpName, gate) || !u.valid) return;
  gate.kind = GateKind::Udp;
  gate.udp = udpIndex;
  gate.scope = scope;
  gate.node = body;
  gate.state = gate.udpState = u.sequential ? u.initial : Bit::X;
  gate.lastInputs.assign(u.inputs, Bit::X);
  std::vector<uint32_t> terms;
  uint32_t rangeNode = 0;
  instanceTerminals(body, terms, rangeNode);
  const uint32_t nameTok = ast.mainToken(NodeId(body));
  const std::string name = tokKind(nameTok) == TK::Identifier ? std::string(tokText(nameTok)) : udpName;
  auto refuse = [&](uint32_t node, const std::string& why) {
    err(DiagId::DigInstanceRule, node).arg(name).arg(why);
  };
  for (uint32_t t : terms)
    if (kind(t) == NodeKind::PortConn)
      return refuse(t, "the terminals of a UDP instance are connected by position (IEEE 1364-2005 8.6)");
  if (terms.size() != u.inputs + 1)
    return refuse(body, "the UDP `" + udpName + "` has " + std::to_string(u.inputs + 1) + " terminal(s), " +
                            std::to_string(terms.size()) + " are connected (IEEE 1364-2005 8.6)");
  if (std::ranges::any_of(terms, [&](uint32_t t) { return kind(t) == NodeKind::EmptyArg; }))
    return refuse(body, "every terminal of a UDP instance is an expression (IEEE 1364-2005 8.6, A.5.4)");
  Dim range;
  if (rangeNode && !evalRange(scope, rangeNode, range)) return;
  const uint32_t count = rangeNode ? static_cast<uint32_t>(range.size()) : 1;
  const bool saved = std::exchange(implicitNetsAllowed, true);
  for (uint32_t k = 0; k < count; ++k) {
    Gate g = gate;
    bool ok = true;
    for (size_t t = 0; t < terms.size(); ++t)
      ok = gateTerminal(g, scope, terms[t], t == 0, rangeNode != 0, count, k, name, udpName) && ok;
    if (ok) addGate(std::move(g), scope);
  }
  implicitNetsAllowed = saved;
}

}  // namespace vams::dig
