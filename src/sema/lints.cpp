// Warnings about the analog source that the LRM suggests but does not demand, on the source before
// it is split or flattened. Each is worked out only when its group is asked for.
#include <algorithm>
#include <functional>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "vams/ast/ast.h"
#include "vams/driver/compilation.h"
#include "vams/sema/lints.h"

namespace vams {
namespace {

// LRM Table E.1.
constexpr std::string_view kSpicePrimitives[] = {
    "resistor", "capacitor", "inductor", "iexp", "ipulse", "ipwl", "isine",  "vexp", "vpulse", "vpwl",
    "vsine",    "tline",     "vccs",     "vcvs", "diode",  "bjt",  "mosfet", "jfet", "mesfet"};

struct Lints {
  Compilation& c;
  std::string text(NodeId n) const { return std::string(tokenText(c.tokens, c.sm, c.ast.mainToken(n))); }
  NodeId unwrap(NodeId n) const {
    while (n.valid() && c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    return n;
  }
  NodeId base(NodeId n) const {  // the net of `p` or `p[k]`
    for (n = unwrap(n); n.valid() && (c.ast.kind(n) == NodeKind::Index || c.ast.kind(n) == NodeKind::RangeSelect);
         n = unwrap(c.ast.lhsNode(n))) {
    }
    return n;
  }

  // LRM 6.5.2 and Annex G: a contribution to an analog port declared with an input direction.
  void inputs(NodeId m) {
    std::unordered_map<std::string, uint32_t> input;  // port -> the token that declares it
    std::unordered_map<std::string, NodeId> branches;
    std::function<void(NodeId)> declarations = [&](NodeId n) {
      switch (c.ast.kind(n)) {
        case NodeKind::PortDecl:
          if (c.tokens.kind(c.ast.mainToken(n)) == TokenKind::KwInput)
            for (uint32_t ch : c.ast.list(n))
              if (const NodeKind k = c.ast.kind(NodeId(ch)); k == NodeKind::Ident || k == NodeKind::Declarator)
                input[text(NodeId(ch))] = c.ast.mainToken(NodeId(ch));
          return;
        case NodeKind::BranchDecl: branches[text(n)] = n; return;
        case NodeKind::AnalogBlock: return;
        default: c.ast.forEachChild(n, declarations);
      }
    };
    c.ast.forEachChild(m, declarations);
    if (input.empty()) return;
    std::function<void(NodeId)> walk = [&](NodeId n) {
      if (c.ast.kind(n) != NodeKind::Contribution) return c.ast.forEachChild(n, walk);
      const NodeId target = unwrap(c.ast.lhsNode(n));
      if (c.ast.kind(target) != NodeKind::Call) return;
      auto terminal = [&](NodeId at) {
        const NodeId net = base(at);
        if (!net.valid() || c.ast.kind(net) != NodeKind::Ident) return false;
        auto it = input.find(text(net));
        if (it == input.end()) return false;
        c.diags.report(DiagId::InputContribution, DiagSpan::token(c.ast.mainToken(target)))
            .arg(it->first)
            .label("this statement drives it")
            .secondary(DiagSpan::token(it->second), "an input");
        return true;
      };
      for (uint32_t a : c.ast.list(target)) {
        const NodeId net = base(NodeId(a));
        if (net.valid())
          if (auto b = branches.find(text(net)); b != branches.end()) {
            if (!terminal(c.ast.lhsNode(b->second)) && c.ast.rhsNode(b->second).valid())
              terminal(c.ast.rhsNode(b->second));
            break;
          }
        if (terminal(NodeId(a))) break;
      }
    };
    walk(m);
  }
};

}  // namespace

void lintSource(Compilation& c) {
  if (c.language == Language::Verilog) return;
  Lints lints{c};
  const bool input = c.diags.asks(DiagId::InputContribution), shadow = c.diags.asks(DiagId::PrimitiveShadow);
  if (!input && !shadow) return;
  for (uint32_t it : c.ast.list(NodeId(0))) {
    const NodeId n = lints.unwrap(NodeId(it));
    if (c.ast.kind(n) != NodeKind::Module) continue;
    if (input) lints.inputs(n);
    if (shadow && std::ranges::find(kSpicePrimitives, lints.text(n)) != std::ranges::end(kSpicePrimitives))
      c.diags.report(DiagId::PrimitiveShadow, DiagSpan::token(c.ast.mainToken(n)))
          .arg(lints.text(n))
          .label("instances of it are of this module (LRM Annex E)");
  }
}

}  // namespace vams
