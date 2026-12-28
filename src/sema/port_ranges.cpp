// The two declarations of a vector port (LRM 6.5.2.2): `input [0:3] d; electrical [0:3] d;`. The
// range of the direction and that of the discipline "shall be identical"; bounds that evaluate to
// the same value are. Checked on the source, before the design is split or flattened, where both
// declarations are still there as written.
#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>

#include "vams/ast/ast.h"
#include "vams/driver/compilation.h"
#include "vams/sema/port_ranges.h"

namespace vams {
namespace {

using TK = TokenKind;

struct PortRanges {
  Compilation& c;
  std::unordered_map<std::string, NodeId> params;  // of the module: name -> its default

  TK tokKind(NodeId n) const { return c.tokens.kind(c.ast.mainToken(n)); }
  std::string text(uint32_t tok) const { return std::string(tokenText(c.tokens, c.sm, tok)); }
  NodeId unwrap(NodeId n) const {
    while (n.valid() && c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    return n;
  }

  // A bound, with the defaults of the parameters in it; none: not worked out here (sema and the
  // elaborator evaluate the declarations of each instance).
  std::optional<int64_t> value(NodeId n, int depth = 0) const {
    n = unwrap(n);
    if (!n.valid() || depth > 32) return std::nullopt;
    switch (c.ast.kind(n)) {
      case NodeKind::IntLit: {
        std::string digits = text(c.ast.mainToken(n));
        std::erase(digits, '_');
        return digits.size() < 19 ? std::optional<int64_t>(std::strtoll(digits.c_str(), nullptr, 10)) : std::nullopt;
      }
      case NodeKind::Ident: {
        auto p = params.find(text(c.ast.mainToken(n)));
        return p == params.end() ? std::nullopt : value(p->second, depth + 1);
      }
      case NodeKind::Unary: {
        const auto x = value(c.ast.lhsNode(n), depth + 1);
        if (!x) return std::nullopt;
        return tokKind(n) == TK::Minus ? std::optional<int64_t>(-*x) : tokKind(n) == TK::Plus ? x : std::nullopt;
      }
      case NodeKind::Binary: {
        const auto x = value(c.ast.lhsNode(n), depth + 1), y = value(c.ast.rhsNode(n), depth + 1);
        constexpr int64_t kSmall = int64_t(1) << 31;
        if (!x || !y || std::abs(*x) > kSmall || std::abs(*y) > kSmall) return std::nullopt;
        switch (tokKind(n)) {
          case TK::Plus: return *x + *y;
          case TK::Minus: return *x - *y;
          case TK::Star: return *x * *y;
          case TK::Slash: return *y == 0 ? std::nullopt : std::optional<int64_t>(*x / *y);
          case TK::Percent: return *y == 0 ? std::nullopt : std::optional<int64_t>(*x % *y);
          default: return std::nullopt;
        }
      }
      default: return std::nullopt;
    }
  }
  std::string spelled(NodeId range) const {  // `[W-1:0]`
    uint32_t from = c.ast.firstToken(range), to = c.ast.lastToken(range);
    while (from > 0 && c.tokens.kind(from) != TK::LBracket) --from;
    int depth = 0;
    for (uint32_t t = from; t < c.tokens.size(); ++t) {
      if (c.tokens.kind(t) == TK::LBracket) ++depth;
      if (c.tokens.kind(t) == TK::RBracket && --depth == 0) {
        to = t;
        break;
      }
    }
    std::string s;
    for (uint32_t t = from; t <= to; ++t) s += text(t);
    return s;
  }

  struct Declared {
    uint32_t tok = 0;  // the port's name
    NodeId range;      // invalid: none
  };
  void compare(const std::string& name, const Declared& direction, const Declared& net) {
    if (!direction.range.valid() && !net.range.valid()) return;
    const Declared &first = direction.tok < net.tok ? direction : net,
                   &second = direction.tok < net.tok ? net : direction;
    const char* which = direction.tok < net.tok ? "its direction is declared here" : "its discipline is declared here";
    if (!direction.range.valid() || !net.range.valid()) {
      const std::string range = spelled(direction.range.valid() ? direction.range : net.range);
      c.diags.report(DiagId::PortRangeOnce, DiagSpan::token(second.tok))
          .arg(name)
          .arg(range)
          .arg(direction.range.valid() ? "direction" : "discipline")
          .label(second.range.valid() ? "with the range here" : "without the range here")
          .secondary(DiagSpan::token(first.tok), which)
          .help("write `" + range + "` in both declarations (LRM 6.5.2.2)");
      return;
    }
    const std::string a = spelled(first.range), b = spelled(second.range);
    if (a == b) return;
    const auto al = value(c.ast.lhsNode(first.range)), ar = value(c.ast.rhsNode(first.range)),
               bl = value(c.ast.lhsNode(second.range)), br = value(c.ast.rhsNode(second.range));
    if (!al || !ar || !bl || !br || (*al == *bl && *ar == *br)) return;
    c.diags.report(DiagId::PortRangesDiffer, DiagSpan::token(second.tok))
        .arg(name)
        .arg(a)
        .arg(b)
        .label("`" + b + "` here")
        .secondary(DiagSpan::token(first.tok), "`" + a + "` here")
        .note("the ranges of the two declarations of a port shall be identical (LRM 6.5.2.2)");
  }

  void module(NodeId m) {
    // Most modules have no vector port: nothing is compared then.
    bool port = false, range = false;
    for (uint32_t it : c.ast.list(m)) {
      const NodeId n = unwrap(NodeId(it));
      const NodeKind k = c.ast.kind(n);
      if (k != NodeKind::PortDecl && k != NodeKind::NetDecl) continue;
      port = port || k == NodeKind::PortDecl;
      range = range || std::ranges::any_of(c.ast.list(n),
                                           [&](uint32_t ch) { return c.ast.kind(NodeId(ch)) == NodeKind::Range; });
    }
    if (!port || !range) return;
    params.clear();
    std::unordered_map<std::string, Declared> directions;
    std::vector<std::pair<std::string, Declared>> nets;
    auto names = [&](NodeId decl, auto&& each) {
      NodeId range;
      for (uint32_t ch : c.ast.list(decl))
        if (c.ast.kind(NodeId(ch)) == NodeKind::Range && !range.valid()) range = NodeId(ch);
      for (uint32_t ch : c.ast.list(decl))
        if (const NodeKind k = c.ast.kind(NodeId(ch)); k == NodeKind::Ident || k == NodeKind::Declarator)
          each(text(c.ast.mainToken(NodeId(ch))), Declared{c.ast.mainToken(NodeId(ch)), range});
    };
    for (uint32_t it : c.ast.list(m)) {
      const NodeId n = unwrap(NodeId(it));
      switch (c.ast.kind(n)) {
        case NodeKind::ParamGroup:
          for (uint32_t ch : c.ast.list(n))
            if (c.ast.kind(NodeId(ch)) == NodeKind::ParamDecl)
              params[text(c.ast.mainToken(NodeId(ch)))] = c.ast.lhsNode(NodeId(ch));
          break;
        case NodeKind::PortDecl:
          names(n, [&](const std::string& name, Declared d) { directions.try_emplace(name, d); });
          break;
        case NodeKind::NetDecl:
          if (tokKind(n) != TK::KwGround)
            names(n, [&](const std::string& name, Declared d) { nets.emplace_back(name, d); });
          break;
        default: break;
      }
    }
    for (const auto& [name, net] : nets)
      if (auto d = directions.find(name); d != directions.end()) compare(name, d->second, net);
  }
};

}  // namespace

void checkPortRanges(Compilation& c) {
  if (c.language == Language::Verilog) return;  // IEEE 1364-2005 12.3.3: src/elab
  PortRanges check{c, {}};
  for (uint32_t it : c.ast.list(NodeId(0)))
    if (const NodeId n = check.unwrap(NodeId(it)); c.ast.kind(n) == NodeKind::Module) check.module(n);
}

}  // namespace vams
