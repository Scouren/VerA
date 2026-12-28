// The syntax tree, stored as struct-of-arrays: one row per node,
//   kind u8 | main_token u32 | lhs u32 | rhs u32      = 13 bytes, no padding,
// plus one flat `extra` array for child lists and pairs. There are no pointers and no
// per-node allocations: a node is a 4-byte NodeId, children are found through the
// schema in defs/ast_nodes.def, and the whole tree hashes and serialises as flat arrays.
#pragma once
#include <expected>
#include <string>
#include <vector>

#include "vams/lex/token_stream.h"

namespace vams {

enum class NodeKind : uint8_t {
#define NODE(name, dump, lhs, rhs, showTok, langs) name,
#include "vams/defs/ast_nodes.def"
  Count_
};
constexpr size_t kNumNodeKinds = static_cast<size_t>(NodeKind::Count_);

// How to read a node's lhs/rhs (see ast_nodes.def).
enum class Slot : uint8_t { X, N, T, U, P, RB, RE };
struct NodeInfo {
  std::string_view name, dumpName;
  Slot lhs, rhs;
  bool showToken;
  uint8_t langs;
};
inline constexpr NodeInfo kNodeInfo[] = {
#define NODE(name, dump, lhs, rhs, showTok, langs) {#name, dump, Slot::lhs, Slot::rhs, showTok, langs},
#include "vams/defs/ast_nodes.def"
};
constexpr const NodeInfo& info(NodeKind k) {
  return kNodeInfo[idx(k)];
}
namespace detail {
consteval bool nodeSchemasValid() {
  for (size_t i = 0; i < kNumNodeKinds; ++i) {
    const NodeInfo& n = kNodeInfo[i];
    if ((n.lhs == Slot::RB) != (n.rhs == Slot::RE)) return false;  // a list uses both slots
    if (n.lhs == Slot::RE || n.rhs == Slot::RB) return false;
  }
  return true;
}
}  // namespace detail
static_assert(detail::nodeSchemasValid(), "ast_nodes.def: RB must be paired with RE (lhs, rhs)");
static_assert(kNumNodeKinds <= 256, "NodeKind must stay one byte");

struct Ast {
  enum : size_t { Kind, MainToken, Lhs, Rhs };
  MultiArray<NodeKind, uint32_t, uint32_t, uint32_t> nodes;
  std::vector<uint32_t> extra;
  // Attribute instances where the tree has no Attributed node for them (an ANSI port
  // declaration, a port connection, after a unary operator, a `?` or a function name):
  // (the node they belong to, its Attributes). Read by the VPI (26.6.42); the rest of the
  // compiler sees them as before (not at all).
  std::vector<std::pair<uint32_t, uint32_t>> sideAttributes;

  // Which kinds of node occur, so that work only a rare construct needs can be skipped
  // with one test. Known once the parser has finished the tree (noteKinds); a tree made in
  // another way may hold anything.
  bool mayHave(NodeKind k) const { return !kindsKnown_ || kinds_[idx(k)] != 0; }
  void noteKinds() {
    kinds_.fill(0);
#pragma GCC unroll 8
    for (NodeKind k : nodes.column<Kind>()) kinds_[idx(k)] = 1;
    kindsKnown_ = true;
  }

  uint32_t size() const { return nodes.size(); }
  NodeKind kind(NodeId n) const { return nodes.at<Kind>(n.v); }
  uint32_t mainToken(NodeId n) const { return nodes.at<MainToken>(n.v); }
  uint32_t lhs(NodeId n) const { return nodes.at<Lhs>(n.v); }
  uint32_t rhs(NodeId n) const { return nodes.at<Rhs>(n.v); }
  NodeId lhsNode(NodeId n) const { return NodeId(lhs(n)); }
  NodeId rhsNode(NodeId n) const { return NodeId(rhs(n)); }
  // Child list of a node whose schema is (RB, RE).
  std::span<const uint32_t> list(NodeId n) const {
    return std::span<const uint32_t>(extra.data() + lhs(n), rhs(n) - lhs(n));
  }
  NodeId pairFirst(uint32_t extraIndex) const { return NodeId(extra[extraIndex]); }
  NodeId pairSecond(uint32_t extraIndex) const { return NodeId(extra[extraIndex + 1]); }

  // Calls f(NodeId child) for every present child, in source order. Table-driven.
  template <class F>
  void forEachChild(NodeId n, F&& f) const {
    const NodeInfo& ni = info(kind(n));
    if (ni.lhs == Slot::RB) {
      for (uint32_t c : list(n)) f(NodeId(c));
      return;
    }
    auto slot = [&](Slot s, uint32_t v) {
      if (s == Slot::N && v != 0) f(NodeId(v));
      if (s == Slot::P) {
        if (extra[v] != 0) f(NodeId(extra[v]));
        if (extra[v + 1] != 0) f(NodeId(extra[v + 1]));
      }
    };
    slot(ni.lhs, lhs(n));
    slot(ni.rhs, rhs(n));
  }

  // Token extent of a subtree: used for diagnostic spans. O(subtree), cold path only.
  uint32_t firstToken(NodeId n) const;
  uint32_t lastToken(NodeId n) const;

  uint64_t fingerprint() const { return hashBytes(extra.data(), extra.size() * 4, nodes.hash()); }
  size_t bytesUsed() const { return nodes.bytesUsed() + extra.size() * 4; }
  void serialize(std::string& out) const;
  bool deserialize(std::string_view in);

 private:
  std::array<uint8_t, kNumNodeKinds> kinds_{};
  bool kindsKnown_ = false;
};
static_assert(decltype(Ast::nodes)::kBytesPerRow == 13, "an AST node is 13 bytes");

inline DiagSpan tokenSpan(const Ast& ast, NodeId n) {
  return DiagSpan::tokens(ast.firstToken(n), ast.lastToken(n));
}

// S-expression dump, one node per line; the format the parser golden tests compare.
void dumpAst(const Ast& ast, const TokenStream& ts, const SourceManager& sm, std::string& out);
// Structural invariants (indices in range, tree-shaped). The error says what is broken.
std::expected<void, std::string> verifyAst(const Ast& ast, uint32_t tokenCount);

// Visiting. Any object is a visitor: for a node of kind K the walker calls
// `visitor.visitK(NodeId)` if that member exists (checked with `requires`, no base class
// needed) and otherwise descends into the children. The dispatch is generated from
// ast_nodes.def, so a new node kind is visitable without touching this file.
template <class Visitor>
void visitAst(const Ast& ast, NodeId n, Visitor& visitor) {
  switch (ast.kind(n)) {
#define NODE(name, dump, lhs, rhs, showTok, langs)                       \
  case NodeKind::name:                                                   \
    if constexpr (requires { visitor.visit##name(n); })                  \
      visitor.visit##name(n);                                            \
    else                                                                 \
      ast.forEachChild(n, [&](NodeId c) { visitAst(ast, c, visitor); }); \
    break;
#include "vams/defs/ast_nodes.def"
    case NodeKind::Count_: break;
  }
}

}  // namespace vams
