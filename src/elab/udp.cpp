// User-defined primitive definitions (IEEE 1364-2005 clause 8): ports, the initial
// value and the state table, checked; the table itself is sim/udp.h.
#include "vams/elab/elaborator.h"
#include "vams/lex/lexer.h"
#include "vams/sema/sema.h"

namespace vams::elab {

using TK = TokenKind;

void Elaborator::defineUdp(Udp& u) {
  std::string name(symText(u.name));
  bool ok = true;
  auto fail = [&](uint32_t node, const std::string& why) {
    if (ok) err(DiagId::DigUdpRule, node).arg(name).arg(why);
    ok = false;
  };
  struct PortRec {
    Symbol name;
    uint32_t node;
    TK dir = TK::Eof;
    bool reg = false;
  };
  std::vector<PortRec> ports;
  auto find = [&](Symbol s) -> PortRec* {
    for (PortRec& p : ports)
      if (p.name == s) return &p;
    return nullptr;
  };
  uint32_t initNode = 0, initValue = 0, tableNode = 0;
  // A declaration of ports: `output q`, `output reg q = 1'b0`, `input a, b`.
  auto portDecl = [&](uint32_t d, bool header) {
    TK dir = tokKind(ast.mainToken(NodeId(d)));
    bool reg = false;
    for (uint32_t c : ast.list(NodeId(d))) {
      NodeKind k = kind(c);
      if (k == NodeKind::Modifier) {
        if (tokKind(ast.mainToken(NodeId(c))) == TK::KwReg) reg = true;
        continue;
      }
      if (k == NodeKind::Range) {
        fail(c, "a port of a UDP is a scalar (IEEE 1364-2005 8.1.2)");
        continue;
      }
      if (k != NodeKind::Ident && k != NodeKind::Declarator) continue;
      Symbol s = tokSym(ast.mainToken(NodeId(c)));
      PortRec* p = find(s);
      if (header) {
        ports.push_back(PortRec{s, c, dir, reg});
        p = &ports.back();
      } else if (!p) {
        fail(c, "`" + std::string(symText(s)) + "` is not in the port list (IEEE 1364-2005 8.1.2)");
        continue;
      } else if (p->dir != TK::Eof) {
        fail(c, "port `" + std::string(symText(s)) + "` is declared twice (IEEE 1364-2005 8.1.2)");
        continue;
      } else {
        p->dir = dir;
        p->reg = reg;
      }
      if (k == NodeKind::Declarator) {
        for (uint32_t x : ast.list(NodeId(c)))
          if (kind(x) != NodeKind::Range) {
            if (dir != TK::KwOutput || !reg)
              fail(x, "only the `output reg` of a sequential UDP has an initial value (IEEE 1364-2005 8.1.3)");
            else
              initValue = x, initNode = c;
          }
      }
    }
  };
  for (uint32_t child : ast.list(NodeId(u.node))) {
    uint32_t c = unwrap(child);
    switch (kind(c)) {
      case NodeKind::PortList:
        for (uint32_t p : ast.list(NodeId(c))) {
          if (kind(p) == NodeKind::Ident)
            ports.push_back(PortRec{tokSym(ast.mainToken(NodeId(p))), p});
          else if (kind(p) == NodeKind::PortDecl)
            portDecl(p, true);
          else
            fail(p, "a UDP port list holds port names or port declarations (IEEE 1364-2005 8.1.1)");
        }
        break;
      case NodeKind::PortDecl: portDecl(c, false); break;
      case NodeKind::WireDecl: {  // reg q;
        for (uint32_t x : ast.list(NodeId(c))) {
          if (kind(x) == NodeKind::Range) fail(x, "a port of a UDP is a scalar (IEEE 1364-2005 8.1.2)");
          if (kind(x) != NodeKind::Ident && kind(x) != NodeKind::Declarator) continue;
          PortRec* p = find(tokSym(ast.mainToken(NodeId(x))));
          if (!p || p->dir != TK::KwOutput)
            fail(x, "only the output of a UDP can be declared `reg` (IEEE 1364-2005 8.1.2)");
          else
            p->reg = true;
          if (kind(x) == NodeKind::Declarator)
            for (uint32_t v : ast.list(NodeId(x)))
              if (kind(v) != NodeKind::Range) initValue = v, initNode = x;
        }
        break;
      }
      case NodeKind::UdpInitial: {
        uint32_t target = ast.lhs(NodeId(c));
        PortRec* p = kind(target) == NodeKind::Ident ? find(tokSym(ast.mainToken(NodeId(target)))) : nullptr;
        if (!p || p->dir != TK::KwOutput)
          fail(target, "the initial statement assigns the output (IEEE 1364-2005 8.1.3)");
        else if (initValue)
          fail(c, "the output has two initial values (IEEE 1364-2005 8.1.3)");
        else
          initValue = ast.rhs(NodeId(c)), initNode = c;
        break;
      }
      case NodeKind::UdpTable: tableNode = c; break;
      default: break;
    }
  }
  if (ports.empty()) {
    fail(u.node, "a UDP has one output and at least one input (IEEE 1364-2005 8.1.1)");
    return;
  }
  for (const PortRec& p : ports) {
    if (p.dir == TK::Eof)
      fail(p.node, "port `" + std::string(symText(p.name)) + "` has no direction (IEEE 1364-2005 8.1.2)");
    else if (p.dir == TK::KwInout)
      fail(p.node, "a UDP has no inout ports (IEEE 1364-2005 8.1.2)");
  }
  if (ports[0].dir != TK::KwOutput) fail(ports[0].node, "the output is the first port of a UDP (IEEE 1364-2005 8.1.1)");
  for (size_t i = 1; i < ports.size(); ++i)
    if (ports[i].dir == TK::KwOutput) fail(ports[i].node, "a UDP has exactly one output (IEEE 1364-2005 8.1.1)");
  if (ports.size() < 2) fail(u.node, "a UDP has at least one input (IEEE 1364-2005 8.1.1)");
  u.sequential = ports[0].reg;
  u.inputs = static_cast<uint32_t>(ports.size() - 1);
  for (const PortRec& p : ports) u.portNames.push_back(p.name);
  if (initValue) {
    if (!u.sequential) {
      fail(initNode, "only a sequential UDP (one with a `reg` output) has an initial value (IEEE 1364-2005 8.1.3)");
    } else {
      // 1'b0, 1'b1, 1'bx, 0 or 1 (8.1.3).
      uint32_t v = unwrap(initValue);
      NodeKind k = kind(v);
      Bit b = Bit::X;
      bool good = false;
      if (k == NodeKind::IntLit || k == NodeKind::SizedLit || k == NodeKind::BasedLit) {
        uint32_t e = literal(v);
        const LogicVec& c = consts[exprs[e].a];
        uint64_t n = 0;
        if (k == NodeKind::SizedLit)
          good = exprs[e].width == 1, b = c.bit(0);
        else if (lv::toUint64(c, n) && n <= 1)
          good = true, b = n ? Bit::One : Bit::Zero;
        else if (c.hasUnknown() && k == NodeKind::BasedLit)
          good = true, b = Bit::X;
      }
      if (!good || b == Bit::Z)
        fail(initValue, "the initial value of a UDP is 1'b0, 1'b1, 1'bx, 0 or 1 (IEEE 1364-2005 8.1.3)");
      u.initial = b == Bit::Z ? Bit::X : b;
      u.hasInitial = true;
    }
  }
  if (!tableNode) {
    fail(u.node, "a UDP has a state table (IEEE 1364-2005 8.1.6)");
    return;
  }
  std::vector<uint32_t> rowNodes;
  for (uint32_t r : ast.list(NodeId(tableNode))) {
    if (kind(r) != NodeKind::UdpEntry) continue;
    std::string row;
    for (uint32_t t = ast.lhs(NodeId(r)); t <= ast.rhs(NodeId(r)); ++t) row += tokText(t);
    std::string packed;
    for (char ch : row)
      if (ch != ' ' && ch != '\t' && ch != '\n' && ch != '\r') packed += ch;
    u.rows.push_back(packed);
    rowNodes.push_back(r);
  }
  if (u.rows.empty()) {
    fail(tableNode, "the state table has no entry (IEEE 1364-2005 8.1.6)");
    return;
  }
  size_t colons = 0;
  for (char ch : u.rows[0]) colons += ch == ':';
  if (!ok) return;
  if (u.sequential && colons == 1) {
    fail(rowNodes[0],
         "the output is a `reg`, so the UDP is sequential and its entries are `inputs : state : next state` (IEEE "
         "1364-2005 8.1.2, 8.1.6)");
    return;
  }
  if (!u.sequential && colons == 2) {
    fail(rowNodes[0], "a sequential UDP declares its output `reg` (IEEE 1364-2005 8.1.2)");
    return;
  }
  size_t bad = 0;
  std::string why = u.table.build(u.inputs, u.sequential, u.rows, bad);
  if (!why.empty()) {
    fail(rowNodes[bad < rowNodes.size() ? bad : 0], why);
    return;
  }
  u.valid = ok;
}

}  // namespace vams::elab
