// The parameters that decide the structure of a design (Compilation::shapeNames): those in a generate construct, the
// range of an array, a bus or an instance array, the head of a genvar loop and the path of an $analog_node_alias,
// and those the values of these are computed from: through defaults, overrides, defparam, paramsets and aliases. Of a
// mixed-signal design also what its digital code reads: it is elaborated once, when the design is compiled. By
// module and name (`module.name`). A card that changes one is refused; where an expression names something of
// another module, every parameter of that name counts.
#include <array>
#include <functional>
#include <map>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "source_facts.h"
#include "vams/driver/compilation.h"

namespace vams::hier {
namespace {

using TK = TokenKind;

class ShapeNames {
 public:
  ShapeNames(Compilation& comp, bool digital)
      : c(comp), ast(comp.ast), kinds(comp.ast.nodes.column<Ast::Kind>()), digitalToo(digital) {}
  void collect() {
    readHomes();
    readStructure();
    if (work.empty()) return;
    readParams();
    readValues();
    while (!work.empty()) {
      const std::string name = std::move(work.back());
      work.pop_back();
      for (auto [it, end] = values.equal_range(name); it != end; ++it) shapedBy(it->second);
    }
  }

 private:
  Compilation& c;
  const Ast& ast;
  const std::span<const NodeKind> kinds;
  const bool digitalToo;
  std::map<uint32_t, std::pair<uint32_t, std::string>>
      homes;  // first token -> last token, name: the modules and paramsets
  std::unordered_set<std::string> genvars;
  std::unordered_map<std::string, std::vector<std::string>> ordered;  // module -> its parameters in order
  std::unordered_multimap<std::string, std::string> declared;         // parameter -> the modules that declare it
  std::unordered_multimap<std::string, NodeId> values;  // `module.name` -> the expressions it takes its value from
  std::vector<std::string> work;                        // found, and their values not followed yet

  std::string nameAt(uint32_t tok) const { return std::string(identName(tokenText(c.tokens, c.sm, tok))); }
  std::string nameOf(NodeId n) const { return nameAt(ast.mainToken(n)); }
  std::string homeOf(NodeId n) const {  // the module or paramset a node stands in
    const uint32_t tok = ast.mainToken(n);
    auto at = homes.upper_bound(tok);
    return at == homes.begin() || std::prev(at)->second.first < tok ? std::string() : std::prev(at)->second.second;
  }
  template <class Each>
  void eachNode(Each&& each) {
    for (uint32_t i = 1; i < kinds.size(); ++i) each(kinds[i], NodeId(i));
  }

  void readHomes() {
    eachNode([&](NodeKind k, NodeId n) {
      if (k == NodeKind::Module || k == NodeKind::Paramset) homes[ast.mainToken(n)] = {ast.lastToken(n), nameOf(n)};
      if (k == NodeKind::GenvarDecl) ast.forEachChild(n, [&](NodeId g) { genvars.insert(nameOf(g)); });
    });
  }
  void readParams() {  // once something asks for them
    if (!declared.empty()) return;
    eachNode([&](NodeKind k, NodeId n) {
      if (k == NodeKind::ParamDecl || k == NodeKind::AliasParam) declared.emplace(nameOf(n), homeOf(n));
      if (k != NodeKind::ParamGroup || c.tokens.kind(ast.mainToken(n)) != TK::KwParameter) return;
      ast.forEachChild(n, [&](NodeId p) {
        if (ast.kind(p) == NodeKind::ParamDecl) ordered[homeOf(n)].push_back(nameOf(p));
      });
    });
  }

  void shaped(const std::string& home, const std::string& name) {
    if (c.shapeNames.insert(home + "." + name).second) work.push_back(home + "." + name);
  }
  // `n` decides the structure, or the value of a parameter that does.
  // `digitalCode`: but for the arguments of cross, above, timer and absdelta, which the analog half evaluates.
  void shapedBy(NodeId n, bool digitalCode = false) {
    if (!n.valid()) return;
    const std::string home = homeOf(n);
    for (uint32_t t = ast.firstToken(n), last = ast.lastToken(n); t <= last; ++t) {
      if (c.tokens.kind(t) != TK::Identifier) continue;
      const std::string name = nameAt(t);
      if (digitalCode && t < last && c.tokens.kind(t + 1) == TK::LParen && isMonitor(name)) {
        t = closingParen(t + 1, last);
        continue;
      }
      if (t == 0 || c.tokens.kind(t - 1) != TK::Dot) {
        shaped(home, name);
        continue;
      }
      readParams();
      for (auto [it, end] = declared.equal_range(name); it != end; ++it) shaped(it->second, name);
    }
  }

  static bool isMonitor(std::string_view name) {
    return name == "cross" || name == "above" || name == "timer" || name == "absdelta";
  }
  uint32_t closingParen(uint32_t open, uint32_t last) const {
    uint32_t t = open;
    for (int depth = 0; t < last; ++t) {
      if (c.tokens.kind(t) == TK::LParen) ++depth;
      if (c.tokens.kind(t) == TK::RParen && --depth == 0) break;
    }
    return t;
  }

  void readStructure() {
    eachNode([&](NodeKind k, NodeId n) {
      switch (k) {
        case NodeKind::Range: shapedBy(n); break;
        case NodeKind::Call:  // the net a path names (LRM 9.20)
          if (c.tokens.kind(ast.mainToken(n)) == TK::SystemIdentifier && ast.list(n).size() == 2)
            if (const std::string_view f = tokenText(c.tokens, c.sm, ast.mainToken(n));
                f == "$analog_node_alias" || f == "$analog_port_alias")
              shapedBy(NodeId(ast.list(n)[1]));
          break;
        case NodeKind::GenIf: shapedBy(NodeId(ast.lhs(n))); break;
        case NodeKind::GenCase: readCase(n); break;
        case NodeKind::GenFor: readLoop(n); break;
        case NodeKind::For:  // an analog loop over a genvar is unrolled
          if (!ast.list(n).empty()) {
            const uint32_t target = ast.firstToken(NodeId(ast.list(n)[0]));
            if (c.tokens.kind(target) == TK::Identifier && genvars.contains(nameAt(target))) readLoop(n);
          }
          break;
        case NodeKind::InitialBlock:
        case NodeKind::AlwaysBlock:
        case NodeKind::ContinuousAssign:
        case NodeKind::AssignGroup:
        case NodeKind::GateInst:
        case NodeKind::SpecifyBlock:
        case NodeKind::TaskDecl:
        case NodeKind::Declarator:  // (its initial value)
          if (digitalToo) shapedBy(n, true);
          break;
        case NodeKind::FunctionDecl:
          if (digitalToo && !isAnalogFunction(n)) shapedBy(n, true);
          break;
        default: break;
      }
    });
  }
  bool isAnalogFunction(NodeId n) const {
    return std::ranges::any_of(ast.list(n), [&](uint32_t part) {
      return ast.kind(NodeId(part)) == NodeKind::Modifier && c.tokens.kind(ast.mainToken(NodeId(part))) == TK::KwAnalog;
    });
  }
  void readCase(NodeId n) {  // the selector and the labels
    bool selector = true;
    ast.forEachChild(n, [&](NodeId item) {
      if (std::exchange(selector, false)) return shapedBy(item);
      if (ast.kind(item) != NodeKind::CaseItem) return;
      const uint32_t body = ast.list(item).empty() ? 0 : ast.list(item).back();
      ast.forEachChild(item, [&](NodeId label) {
        if (label.v != body) shapedBy(label);
      });
    });
  }
  void readLoop(NodeId n) {  // the head
    const auto parts = ast.list(n);
    for (size_t k = 0; k < 3 && parts.size() >= 3; ++k) shapedBy(NodeId(parts[k]));
  }

  void readValues() {
    eachNode([&](NodeKind k, NodeId n) {
      switch (k) {
        case NodeKind::ParamDecl:
        case NodeKind::AliasParam:
          if (ast.lhs(n)) values.emplace(homeOf(n) + "." + nameOf(n), NodeId(ast.lhs(n)));
          break;
        case NodeKind::DefparamAssign: {
          const std::string name = nameAt(ast.lastToken(NodeId(ast.lhs(n))));
          for (auto [it, end] = declared.equal_range(name); it != end; ++it)
            values.emplace(it->second + "." + name, NodeId(ast.rhs(n)));
          break;
        }
        case NodeKind::Paramset:  // `.name = value;` sets the module's (or the next paramset's) parameter
          if (ast.list(n).size() > 1)
            ast.forEachChild(NodeId(ast.list(n)[1]), [&](NodeId v) {
              if (ast.kind(v) == NodeKind::ParamAssign && ast.lhs(v))
                values.emplace(nameOf(NodeId(ast.list(n)[0])) + "." + nameOf(v), NodeId(ast.lhs(v)));
            });
          break;
        case NodeKind::Instance: readOverrides(n); break;
        default: break;
      }
    });
  }
  void readOverrides(NodeId instance) {
    const NodeId given(ast.lhs(instance));
    if (!given.valid() || ast.kind(given) != NodeKind::ParamAssigns) return;
    const std::string module = nameOf(instance);
    const std::vector<std::string>& names = ordered[module];
    size_t position = 0;
    ast.forEachChild(given, [&](NodeId v) {
      const bool named = ast.kind(v) == NodeKind::ParamAssign;
      const NodeId value = named ? NodeId(ast.lhs(v)) : v;
      if (value.valid() && (named || position < names.size()))
        values.emplace(module + "." + (named ? nameOf(v) : names[position]), value);
      position += !named;
    });
  }
};

}  // namespace

void collectShapeNames(Compilation& c, bool digital) {
  constexpr std::array kStructural{NodeKind::Range,  NodeKind::GenIf,      NodeKind::GenCase,
                                   NodeKind::GenFor, NodeKind::GenvarDecl, NodeKind::Call};
  if (digital || std::ranges::any_of(kStructural, [&](NodeKind k) { return c.ast.mayHave(k); }))
    ShapeNames(c, digital).collect();
}

}  // namespace vams::hier
