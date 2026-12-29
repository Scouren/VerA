// Rules of generate constructs and parameter overrides (LRM 6.3, 6.6) that hold for every module as it is
// written, whether or not a construct is selected.
#include "flattener.h"

#include <functional>

namespace vams::hier {

// Rules of LRM 6.6 that hold for every module, whether or not a construct is selected.
void Flattener::generateRules() {
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId m(el.unwrap(child));
    if (ast.kind(m) != NodeKind::Module) continue;
    std::unordered_map<uint32_t, uint32_t> labels;
    generateItems(ast.list(m), false, labels);
    // A parameter port list declares at least one parameter, and no localparam (LRM 6.2, A.1.3).
    std::span<const uint32_t> items = ast.list(m);
    if (!items.empty() && ast.kind(NodeId(items[0])) == NodeKind::ParamPortList) {
      std::span<const uint32_t> groups = ast.list(NodeId(items[0]));
      if (groups.empty()) rule(items[0], "a parameter port list `#()` declares at least one parameter (LRM 6.2)");
      for (uint32_t g : groups)
        if (ast.kind(NodeId(g)) == NodeKind::ParamGroup && ts.kind(ast.mainToken(NodeId(g))) == TK::KwLocalparam)
          rule(g, "a parameter port list declares parameters, not localparams (LRM 6.2)");
    }
  }
  for (uint32_t i = 1; i < ast.size(); ++i) {
    NodeId n(i);
    if (ast.kind(n) == NodeKind::Instance && ast.lhs(n) && ast.kind(ast.lhsNode(n)) == NodeKind::ParamAssigns) {
      std::span<const uint32_t> list = ast.list(ast.lhsNode(n));
      if (list.empty() && ts.kind(ast.mainToken(ast.lhsNode(n))) != TK::Hash)
        rule(ast.lhs(n), "a parameter override `#()` gives at least one value (LRM 6.3.2)");
      std::unordered_set<uint32_t> seen;
      for (uint32_t o : list)
        if (ast.kind(NodeId(o)) == NodeKind::ParamAssign && !seen.insert(el.tokSym(ast.mainToken(NodeId(o))).v).second)
          rule(o, "the parameter `" + std::string(el.tokText(ast.mainToken(NodeId(o)))) +
                      "` is overridden twice in one instance (LRM 6.3.2)");
    }
    // $mfactor multiplying a flow contribution scales it twice (LRM 6.3.6).
    if (ast.kind(n) == NodeKind::Contribution && isFlowAccess(ast.lhs(n))) {
      std::function<bool(uint32_t)> factor = [&](uint32_t e) -> bool {
        NodeId x(e);
        NodeKind k = ast.kind(x);
        if (k == NodeKind::Call && ts.kind(ast.mainToken(x)) == TK::SystemIdentifier &&
            el.tokText(ast.mainToken(x)) == "$mfactor")
          return true;
        if (k == NodeKind::Binary && ts.kind(ast.mainToken(x)) == TK::Star)
          return factor(ast.lhs(x)) || factor(ast.rhs(x));
        if (k == NodeKind::Binary && ts.kind(ast.mainToken(x)) == TK::Slash) return factor(ast.lhs(x));
        if (k == NodeKind::Unary) return factor(ast.lhs(x));
        return false;
      };
      if (factor(ast.rhs(n)))
        rule(ast.rhs(n),
             "a flow contribution is multiplied by $mfactor already; multiplying it by $mfactor again scales it twice "
             "(LRM 6.3.6)");
    }
  }
}

void Flattener::generateItems(std::span<const uint32_t> items, bool inRegion,
                              std::unordered_map<uint32_t, uint32_t>& labels) {
  auto labelOf = [&](uint32_t arm) -> uint32_t {
    uint32_t b = el.unwrap(arm);
    if (b && ast.kind(NodeId(b)) == NodeKind::GenBlock && !ast.list(NodeId(b)).empty() &&
        ast.kind(NodeId(ast.list(NodeId(b))[0])) == NodeKind::Label)
      return ast.mainToken(NodeId(ast.list(NodeId(b))[0]));
    return 0;
  };
  // The arms of one construct may share a name (only one exists); two constructs may not.
  std::function<void(uint32_t, std::vector<uint32_t>&)> arms = [&](uint32_t node, std::vector<uint32_t>& out) {
    uint32_t n = el.unwrap(node);
    if (!n) return;
    switch (ast.kind(NodeId(n))) {
      case NodeKind::GenIf:
        arms(ast.pairFirst(ast.rhs(NodeId(n))).v, out);
        arms(ast.pairSecond(ast.rhs(NodeId(n))).v, out);
        return;
      case NodeKind::GenCase:
        for (uint32_t it : ast.list(NodeId(n))) {
          if (ast.kind(NodeId(it)) == NodeKind::CaseItem)
            arms(ast.list(NodeId(it)).back(), out);
          else if (ast.kind(NodeId(it)) == NodeKind::CaseDefault)
            arms(ast.lhs(NodeId(it)), out);
        }
        return;
      default: out.push_back(n); return;
    }
  };
  auto body = [&](uint32_t arm) {
    uint32_t b = el.unwrap(arm);
    if (!b) return;
    std::unordered_map<uint32_t, uint32_t> inner;
    if (ast.kind(NodeId(b)) == NodeKind::GenBlock) {
      for (uint32_t it : ast.list(NodeId(b))) {
        uint32_t x = el.unwrap(it);
        if (ast.kind(NodeId(x)) == NodeKind::ParamGroup && ts.kind(ast.mainToken(NodeId(x))) == TK::KwParameter)
          rule(x, "a generate block can declare a `localparam`, not a `parameter` (LRM 6.6)");
      }
      generateItems(ast.list(NodeId(b)), true, inner);
    } else {
      generateItems(std::span<const uint32_t>(&b, 1), true, inner);
    }
  };
  for (uint32_t item : items) {
    uint32_t n = el.unwrap(item);
    switch (ast.kind(NodeId(n))) {
      case NodeKind::GenerateRegion:
        if (inRegion) rule(n, "a generate region cannot contain another generate region (LRM 6.6)");
        generateItems(ast.list(NodeId(n)), true, labels);
        break;
      case NodeKind::GenBlock:
        rule(n, "a generate block must be the body of a loop or conditional generate construct (LRM 6.6)");
        break;
      case NodeKind::GenIf:
      case NodeKind::GenCase:
      case NodeKind::GenFor: {
        std::vector<uint32_t> list;
        if (ast.kind(NodeId(n)) == NodeKind::GenFor) {
          std::span<const uint32_t> parts = ast.list(NodeId(n));
          if (parts.size() == 4) list.push_back(el.unwrap(parts[3]));
        } else {
          arms(n, list);
        }
        std::unordered_set<uint32_t> mine;
        for (uint32_t a : list) {
          uint32_t tok = labelOf(a);
          if (tok) {
            Symbol s = el.tokSym(tok);
            if (!mine.count(s.v)) {
              if (auto it = labels.find(s.v); it != labels.end()) {
                sink()
                    .report(DiagId::SemaRedefinition, DiagSpan::token(tok))
                    .arg("generate block")
                    .arg(c.strings.str(s))
                    .label("another generate construct of this scope has this name")
                    .secondary(DiagSpan::token(it->second), "first used here");
                failed_ = true;
              } else {
                labels.emplace(s.v, tok);
              }
              mine.insert(s.v);
            }
          }
          body(a);
        }
        break;
      }
      default: break;
    }
  }
}

// A module with a parameter port list: the `parameter`s of its body are local (LRM 3.4.5).
void Flattener::bodyParameterRules() {
  for (const elab::Param& prm : d.params) {
    if (prm.source != elab::Param::Named && prm.source != elab::Param::Ordered) continue;
    const elab::Scope& sc = d.scopes[prm.scope];
    if (sc.kind != elab::ScopeKind::Module) continue;
    const std::span<const uint32_t> items = ast.list(NodeId(sc.defNode));
    if (items.empty() || ast.kind(NodeId(items[0])) != NodeKind::ParamPortList) continue;
    const std::span<const uint32_t> header = ast.list(NodeId(items[0]));
    if (!header.empty() && !std::ranges::contains(header, prm.group))
      rule(prm.valueNode, "`" + std::string(c.strings.str(prm.name)) + "` is declared in the body of module `" +
                              std::string(c.strings.str(sc.moduleName)) +
                              "`, which has a parameter port list: it is local and cannot be overridden (LRM 3.4.5)");
  }
}

}  // namespace vams::hier
