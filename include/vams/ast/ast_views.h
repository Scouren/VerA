// Typed, zero-cost views over SoA nodes: the ergonomics of `node->name` without storing
// a node object. A view is two words (Ast*, NodeId) built on demand and never kept.
#pragma once
#include "vams/ast/ast.h"

namespace vams {

struct ModuleView {
  const Ast& ast;
  NodeId node;
  uint32_t nameToken() const { return ast.mainToken(node); }
  std::span<const uint32_t> children() const { return ast.list(node); }
  NodeId portList() const {   // invalid if the module has no port list
    std::span<const uint32_t> c = children();
    for (size_t i = 0; i < c.size() && i < 2; ++i) {   // it follows the parameter port list, if there is one
      if (ast.kind(NodeId(c[i])) == NodeKind::PortList) return NodeId(c[i]);
      if (ast.kind(NodeId(c[i])) != NodeKind::ParamPortList) break;
    }
    return NodeId();
  }
};

struct ParamDeclView {
  const Ast& ast;
  NodeId node;
  uint32_t nameToken() const { return ast.mainToken(node); }
  NodeId init() const { return ast.lhsNode(node); }
  bool hasRange() const { return ast.rhs(node) != 0; }
  NodeId range() const { return ast.rhsNode(node); }
};

struct ParamRangeView {
  const Ast& ast;
  NodeId node;
  NodeId lo() const { return ast.pairFirst(ast.lhs(node)); }
  NodeId hi() const { return ast.pairSecond(ast.lhs(node)); }
  bool loInclusive() const { return (ast.rhs(node) & 1) != 0; }
  bool hiInclusive() const { return (ast.rhs(node) & 2) != 0; }
};

struct IfView {
  const Ast& ast;
  NodeId node;
  NodeId cond() const { return ast.lhsNode(node); }
  NodeId thenStmt() const { return ast.kind(node) == NodeKind::If ? ast.rhsNode(node) : ast.pairFirst(ast.rhs(node)); }
  NodeId elseStmt() const { return ast.kind(node) == NodeKind::If ? NodeId(0) : ast.pairSecond(ast.rhs(node)); }
};

struct InstanceView {
  const Ast& ast;
  NodeId node;
  uint32_t moduleToken() const { return ast.mainToken(node); }
  bool hasOverrides() const { return ast.lhs(node) != 0; }
  std::span<const uint32_t> overrides() const { return ast.list(ast.lhsNode(node)); }
  uint32_t nameToken() const { return ast.mainToken(ast.rhsNode(node)); }
  std::span<const uint32_t> connections() const { return ast.list(ast.rhsNode(node)); }
};

}  // namespace vams
