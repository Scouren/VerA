// User-defined primitive definitions (IEEE 1364-2005 clause 8): ports, the initial
// value and the state table, checked; the table itself is sim/udp.h.
#include <algorithm>

#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

namespace {
// Reads one definition; the first rule it breaks is reported and ends it.
struct UdpReader {
  Elaborator& el;
  Udp& u;
  const Ast& ast = el.ast;
  struct Port {
    Symbol name;
    uint32_t node;
    TK dir = TK::Eof;
    bool reg = false;
  };
  std::vector<Port> ports{};
  uint32_t initNode = 0, initValue = 0, table = 0;
  bool ok = true;

  NodeKind kind(uint32_t n) const { return ast.kind(NodeId(n)); }
  Symbol nameOf(uint32_t n) const { return el.tokSym(ast.mainToken(NodeId(n))); }
  std::string quoted(Symbol s) const { return "`" + std::string(el.symText(s)) + "`"; }
  void fail(uint32_t node, const std::string& why) {
    if (ok) el.err(DiagId::DigUdpRule, node).arg(el.symText(u.name)).arg(why);
    ok = false;
  }
  Port* find(Symbol s) {
    for (Port& p : ports)
      if (p.name == s) return &p;
    return nullptr;
  }

  void portList(uint32_t list);
  void portDecl(uint32_t decl, bool header);
  void regDecl(uint32_t decl);
  void initialStatement(uint32_t node);
  void checkPorts();
  void initial();
  void rows();
};

void UdpReader::portList(uint32_t list) {
  for (uint32_t p : ast.list(NodeId(list))) {
    if (kind(p) == NodeKind::Ident)
      ports.push_back(Port{nameOf(p), p});
    else if (kind(p) == NodeKind::PortDecl)
      portDecl(p, true);
    else
      fail(p, "a UDP port list holds port names or port declarations (IEEE 1364-2005 8.1.1)");
  }
}

// `output q`, `output reg q = 1'b0`, `input a, b`: in the header, or for names the header lists.
void UdpReader::portDecl(uint32_t decl, bool header) {
  const TK dir = el.tokKind(ast.mainToken(NodeId(decl)));
  bool reg = false;
  for (uint32_t c : ast.list(NodeId(decl))) {
    const NodeKind k = kind(c);
    if (k == NodeKind::Modifier && el.tokKind(ast.mainToken(NodeId(c))) == TK::KwReg) reg = true;
    if (k == NodeKind::Range) fail(c, "a port of a UDP is a scalar (IEEE 1364-2005 8.1.2)");
    if (k != NodeKind::Ident && k != NodeKind::Declarator) continue;
    Port* p = find(nameOf(c));
    if (header) {
      ports.push_back(Port{nameOf(c), c, dir, reg});
    } else if (!p) {
      fail(c, quoted(nameOf(c)) + " is not in the port list (IEEE 1364-2005 8.1.2)");
    } else if (p->dir != TK::Eof) {
      fail(c, "port " + quoted(p->name) + " is declared twice (IEEE 1364-2005 8.1.2)");
    } else {
      p->dir = dir;
      p->reg = reg;
    }
    if (k != NodeKind::Declarator) continue;
    for (uint32_t x : ast.list(NodeId(c))) {
      if (kind(x) == NodeKind::Range) continue;
      if (dir != TK::KwOutput || !reg)
        fail(x, "only the `output reg` of a sequential UDP has an initial value (IEEE 1364-2005 8.1.3)");
      initValue = x;
      initNode = c;
    }
  }
}

void UdpReader::regDecl(uint32_t decl) {  // reg q;
  for (uint32_t x : ast.list(NodeId(decl))) {
    if (kind(x) == NodeKind::Range) fail(x, "a port of a UDP is a scalar (IEEE 1364-2005 8.1.2)");
    if (kind(x) != NodeKind::Ident && kind(x) != NodeKind::Declarator) continue;
    Port* p = find(nameOf(x));
    if (!p || p->dir != TK::KwOutput)
      fail(x, "only the output of a UDP can be declared `reg` (IEEE 1364-2005 8.1.2)");
    else
      p->reg = true;
    if (kind(x) != NodeKind::Declarator) continue;
    for (uint32_t v : ast.list(NodeId(x)))
      if (kind(v) != NodeKind::Range) initValue = v, initNode = x;
  }
}

void UdpReader::initialStatement(uint32_t node) {
  const uint32_t target = ast.lhs(NodeId(node));
  const Port* p = kind(target) == NodeKind::Ident ? find(nameOf(target)) : nullptr;
  if (!p || p->dir != TK::KwOutput)
    fail(target, "the initial statement assigns the output (IEEE 1364-2005 8.1.3)");
  else if (initValue)
    fail(node, "the output has two initial values (IEEE 1364-2005 8.1.3)");
  initValue = ast.rhs(NodeId(node));
  initNode = node;
}

void UdpReader::checkPorts() {
  if (ports.empty()) return fail(u.node, "a UDP has one output and at least one input (IEEE 1364-2005 8.1.1)");
  for (const Port& p : ports) {
    if (p.dir == TK::Eof) fail(p.node, "port " + quoted(p.name) + " has no direction (IEEE 1364-2005 8.1.2)");
    if (p.dir == TK::KwInout) fail(p.node, "a UDP has no inout ports (IEEE 1364-2005 8.1.2)");
  }
  if (ports[0].dir != TK::KwOutput) fail(ports[0].node, "the output is the first port of a UDP (IEEE 1364-2005 8.1.1)");
  for (size_t i = 1; i < ports.size(); ++i)
    if (ports[i].dir == TK::KwOutput) fail(ports[i].node, "a UDP has exactly one output (IEEE 1364-2005 8.1.1)");
  if (ports.size() < 2) fail(u.node, "a UDP has at least one input (IEEE 1364-2005 8.1.1)");
  u.sequential = ports[0].reg;
  u.inputs = static_cast<uint32_t>(ports.size() - 1);
  for (const Port& p : ports) u.portNames.push_back(p.name);
}

// The initial value: 1'b0, 1'b1, 1'bx, 0 or 1 (8.1.3).
void UdpReader::initial() {
  if (!u.sequential)
    return fail(initNode,
                "only a sequential UDP (one with a `reg` output) has an initial value (IEEE 1364-2005 8.1.3)");
  const uint32_t v = el.unwrap(initValue);
  Bit b = Bit::Z;  // no such value
  if (NodeKind k = kind(v); k == NodeKind::IntLit || k == NodeKind::SizedLit || k == NodeKind::BasedLit) {
    const uint32_t e = el.literal(v);
    const LogicVec& c = el.consts[el.exprs[e].a];
    uint64_t n = 0;
    if (k == NodeKind::SizedLit) {
      if (el.exprs[e].width == 1) b = c.bit(0);
    } else if (lv::toUint64(c, n) && n <= 1) {
      b = n ? Bit::One : Bit::Zero;
    } else if (c.hasUnknown() && k == NodeKind::BasedLit) {
      b = Bit::X;
    }
  }
  if (b == Bit::Z) fail(initValue, "the initial value of a UDP is 1'b0, 1'b1, 1'bx, 0 or 1 (IEEE 1364-2005 8.1.3)");
  u.initial = b == Bit::Z ? Bit::X : b;
  u.hasInitial = true;
}

void UdpReader::rows() {
  std::vector<uint32_t> nodes;
  for (uint32_t r : ast.list(NodeId(table))) {
    if (kind(r) != NodeKind::UdpEntry) continue;
    std::string row;
    for (uint32_t t = ast.lhs(NodeId(r)); t <= ast.rhs(NodeId(r)); ++t)
      for (char ch : el.tokText(t))
        if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') row += ch;
    u.rows.push_back(std::move(row));
    nodes.push_back(r);
  }
  if (nodes.empty()) return fail(table, "the state table has no entry (IEEE 1364-2005 8.1.6)");
  if (!ok) return;
  const auto colons = std::ranges::count(u.rows[0], ':');
  if (u.sequential && colons == 1)
    return fail(nodes[0],
                "the output is a `reg`, so the UDP is sequential and its entries are `inputs : state : next state` "
                "(IEEE 1364-2005 8.1.2, 8.1.6)");
  if (!u.sequential && colons == 2)
    return fail(nodes[0], "a sequential UDP declares its output `reg` (IEEE 1364-2005 8.1.2)");
  size_t bad = 0;
  if (std::string why = u.table.build(u.inputs, u.sequential, u.rows, bad); !why.empty())
    fail(nodes[bad < nodes.size() ? bad : 0], why);
}
}  // namespace

void Elaborator::defineUdp(Udp& u) {
  UdpReader r{*this, u};
  for (uint32_t child : ast.list(NodeId(u.node))) {
    uint32_t c = unwrap(child);
    switch (kind(c)) {
      case NodeKind::PortList: r.portList(c); break;
      case NodeKind::PortDecl: r.portDecl(c, false); break;
      case NodeKind::WireDecl: r.regDecl(c); break;
      case NodeKind::UdpInitial: r.initialStatement(c); break;
      case NodeKind::UdpTable: r.table = c; break;
      default: break;
    }
  }
  r.checkPorts();
  if (r.ports.empty()) return;
  if (r.initValue) r.initial();
  if (!r.table) return r.fail(u.node, "a UDP has a state table (IEEE 1364-2005 8.1.6)");
  r.rows();
  u.valid = r.ok;
}

}  // namespace vams::elab
