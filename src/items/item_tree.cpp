#include "vams/items/item_tree.h"

#include "vams/ast/ast_views.h"

namespace vams {

uint64_t stableItemId(std::string_view unit, ItemKind kind, std::string_view name) {
  return hashCombine(hashString(unit, static_cast<uint64_t>(kind) + 1), hashString(name));
}

uint64_t ItemTree::fingerprint() const {
  uint64_t h = items.size();
  for (const Item& it : items) h = hashCombine(hashCombine(h, it.stableId), it.sigHash);
  for (const ModuleSig& m : modules) h = hashCombine(h, m.hash);
  return h;
}

NodeId ItemTree::nodeOf(uint64_t stableId) const {
  for (size_t i = 0; i < items.size(); ++i)
    if (items[i].stableId == stableId) return nodes[i];
  return NodeId();
}

const ModuleSig* ItemTree::sigOf(uint64_t stableId) const {
  for (const ModuleSig& m : modules)
    if (m.stableId == stableId) return &m;
  return nullptr;
}

namespace {
// Hash of the spelling of every token in a subtree: position-independent.
uint64_t hashSubtreeText(const Ast& ast, const TokenStream& ts, const SourceManager& sm, NodeId n, uint64_t h) {
  uint32_t last = ast.lastToken(n);
  for (uint32_t t = ast.firstToken(n); t <= last; ++t) h = hashString(tokenText(ts, sm, t), hashCombine(h, static_cast<uint64_t>(ts.kind(t))));
  return h;
}
}  // namespace

void buildItemTree(const Ast& ast, const TokenStream& ts, const SourceManager& sm, StringInterner& strings,
                   std::string_view unit, ItemTree& out) {
  out.items.clear();
  out.modules.clear();
  out.nodes.clear();
  if (ast.size() == 0) return;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    ItemKind kind;
    switch (ast.kind(n)) {
      case NodeKind::NatureDecl: kind = ItemKind::Nature; break;
      case NodeKind::DisciplineDecl: kind = ItemKind::Discipline; break;
      case NodeKind::Module: kind = ItemKind::Module; break;
      default: continue;   // Error nodes
    }
    std::string_view name = tokenText(ts, sm, ast.mainToken(n));
    Item item{kind, strings.intern(name), stableItemId(unit, kind, name), 0};
    if (kind == ItemKind::Module) {
      // The signature covers what other modules can observe: ports and parameters.
      ModuleSig sig;
      sig.name = item.name;
      sig.stableId = item.stableId;
      uint64_t h = hashString(name);
      ModuleView mv{ast, n};
      if (mv.portList().valid())
        for (uint32_t p : ast.list(mv.portList())) {
          std::string_view pn = tokenText(ts, sm, ast.mainToken(NodeId(p)));
          sig.ports.push_back(strings.intern(pn));
          h = hashString(pn, h);
        }
      for (uint32_t c : mv.children())
        if (ast.kind(NodeId(c)) == NodeKind::ParamDecl) {
          sig.params.push_back(strings.intern(tokenText(ts, sm, ast.mainToken(NodeId(c)))));
          h = hashSubtreeText(ast, ts, sm, NodeId(c), h);
        }
      sig.hash = h;
      item.sigHash = h;
      out.modules.push_back(std::move(sig));
    } else {
      item.sigHash = hashSubtreeText(ast, ts, sm, n, 0);
    }
    out.items.push_back(item);
    out.nodes.push_back(n);
  }
}

void dumpItemTree(const ItemTree& tree, const StringInterner& strings, std::string& out) {
  auto hex = [](uint64_t v) {
    char buf[20];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
  };
  for (const Item& it : tree.items) {
    const char* kind = it.kind == ItemKind::Nature ? "nature" : it.kind == ItemKind::Discipline ? "discipline" : "module";
    out += std::string(kind) + " " + std::string(strings.str(it.name)) + " id=" + hex(it.stableId) + " sig=" + hex(it.sigHash);
    if (const ModuleSig* sig = it.kind == ItemKind::Module ? tree.sigOf(it.stableId) : nullptr) {
      out += " ports(";
      for (size_t i = 0; i < sig->ports.size(); ++i) out += (i ? ", " : "") + std::string(strings.str(sig->ports[i]));
      out += ") params(";
      for (size_t i = 0; i < sig->params.size(); ++i) out += (i ? ", " : "") + std::string(strings.str(sig->params[i]));
      out += ")";
    }
    out += "\n";
  }
}

}  // namespace vams
