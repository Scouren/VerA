// ItemTree: a summary of what a compilation unit declares (which natures, disciplines
// and modules, and each module's ports and parameters) without any body.
//
// It is the invalidation firewall of the incremental engine: editing the *body* of a
// module changes the AST but not the item tree, so everything that only depends on
// "which modules exist and what their interfaces are" (name resolution across modules,
// elaboration of unaffected instances) is not recomputed. Items are identified by a
// stable id derived from (unit, kind, name), never from their position in the file.
#pragma once
#include <string>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/base/interner.h"

namespace vams {

enum class ItemKind : uint8_t { Nature, Discipline, Module };

struct Item {
  ItemKind kind;
  Symbol name;
  uint64_t stableId;
  uint64_t sigHash;   // interface hash (modules) or content hash (natures, disciplines)
};
struct ModuleSig {
  Symbol name;
  uint64_t stableId = 0;
  std::vector<Symbol> ports, params;
  uint64_t hash = 0;
};
struct ItemTree {
  std::vector<Item> items;          // in source order
  std::vector<ModuleSig> modules;
  std::vector<NodeId> nodes;        // parallel to `items`; position data, NOT fingerprinted

  uint64_t fingerprint() const;
  NodeId nodeOf(uint64_t stableId) const;
  const ModuleSig* sigOf(uint64_t stableId) const;
};

uint64_t stableItemId(std::string_view unit, ItemKind kind, std::string_view name);
// Without `signatures`: only the items, with sigHash 0 (a batch compile asks nothing else,
// and hashing every interface is work only the incremental engine has a use for).
void buildItemTree(const Ast& ast, const TokenStream& ts, const SourceManager& sm, StringInterner& strings,
                   std::string_view unit, ItemTree& out, bool signatures = true);
void dumpItemTree(const ItemTree& tree, const StringInterner& strings, std::string& out);

}  // namespace vams
