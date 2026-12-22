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
                   std::string_view unit, ItemTree& out, bool signatures) {
  out.items.clear();
  out.modules.clear();
  out.nodes.clear();
  if (ast.size() == 0) return;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);   // (* ... *) module m; ...
    ItemKind kind;
    switch (ast.kind(n)) {
      case NodeKind::NatureDecl: kind = ItemKind::Nature; break;
      case NodeKind::DisciplineDecl: kind = ItemKind::Discipline; break;
      case NodeKind::Module: kind = ItemKind::Module; break;
      default: continue;   // Error nodes
    }
    std::string_view name = identName(tokenText(ts, sm, ast.mainToken(n)));
    Item item{kind, strings.intern(name), stableItemId(unit, kind, name), 0};
    if (!signatures) {
      out.items.push_back(item);
      out.nodes.push_back(n);
      continue;
    }
    if (kind == ItemKind::Module) {
      // The signature covers what other modules can observe: ports and parameters.
      ModuleSig sig;
      sig.name = item.name;
      sig.stableId = item.stableId;
      uint64_t h = hashString(name);
      ModuleView mv{ast, n};
      auto port = [&](NodeId p) {
        std::string_view pn = identName(tokenText(ts, sm, ast.mainToken(p)));
        sig.ports.push_back(strings.intern(pn));
        h = hashString(pn, h);
      };
      if (mv.portList().valid())
        for (uint32_t p : ast.list(mv.portList())) {
          NodeId pn(p);
          if (ast.kind(pn) == NodeKind::PortDecl) {   // ANSI style: the names are the declaration's Ident / Declarator children
            for (uint32_t d : ast.list(pn))
              if (ast.kind(NodeId(d)) == NodeKind::Ident || ast.kind(NodeId(d)) == NodeKind::Declarator) port(NodeId(d));
          } else {
            port(pn);
          }
        }
      auto params = [&](NodeId group) {
        h = hashSubtreeText(ast, ts, sm, group, h);   // qualifiers of the group are part of the signature
        for (uint32_t c : ast.list(group))
          if (ast.kind(NodeId(c)) == NodeKind::ParamDecl) sig.params.push_back(strings.intern(identName(tokenText(ts, sm, ast.mainToken(NodeId(c))))));
      };
      for (uint32_t c : mv.children()) {
        NodeId cn(c);
        while (ast.kind(cn) == NodeKind::Attributed) cn = ast.rhsNode(cn);
        if (ast.kind(cn) == NodeKind::ParamGroup) params(cn);
        if (ast.kind(cn) == NodeKind::ParamPortList)
          for (uint32_t g : ast.list(cn))
            if (ast.kind(NodeId(g)) == NodeKind::ParamGroup) params(NodeId(g));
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
