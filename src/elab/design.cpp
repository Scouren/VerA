// Name lookup in the elaborated design (elab/design.h).
#include "vams/elab/design.h"

#include <algorithm>
#include <numeric>

namespace vams::elab {

Entity Design::lookupLexical(uint32_t scope, Symbol name, uint32_t* foundScope) const {
  bool crossed = false;
  for (uint32_t s = scope; s != kNone32; s = scopes[s].parent) {
    auto it = scopes[s].names.find(name.v);
    if (it != scopes[s].names.end()) {
      Entity e = it->second;
      bool scopeLike = e.kind == Entity::Scope || e.kind == Entity::Function || e.kind == Entity::Task;
      if (!crossed || scopeLike) {
        if (foundScope) *foundScope = s;
        return e;
      }
    }
    if (scopes[s].kind == ScopeKind::Module) crossed = true;
  }
  return Entity{};
}

uint32_t Design::upwardScope(uint32_t scope, Symbol name) const {
  // An enclosing instance by its instance name or by the name of its module (12.5) ...
  for (uint32_t s = scopes[scope].module; s != kNone32; s = scopes[s].parent == kNone32 ? kNone32 : scopes[scopes[s].parent].module) {
    if (scopes[s].kind != ScopeKind::Module) break;
    if (scopes[s].name == name || scopes[s].moduleName == name) return s;
  }
  // ... then a top-level module.
  for (uint32_t t : topScopes)
    if (scopes[t].name == name) return t;
  return kNone32;
}

uint32_t Design::findScope(std::string_view path) const {
  if (scopeByPath_.size() != scopes.size()) {   // asked for the first time, or the design has grown since
    scopeByPath_.resize(scopes.size());
    std::iota(scopeByPath_.begin(), scopeByPath_.end(), 0u);
    std::ranges::stable_sort(scopeByPath_, {}, [&](uint32_t s) -> std::string_view { return scopes[s].path; });
  }
  const auto at = std::ranges::lower_bound(scopeByPath_, path, {}, [&](uint32_t s) -> std::string_view { return scopes[s].path; });
  return at != scopeByPath_.end() && scopes[*at].path == path ? *at : kNone32;
}

// The declarations an expression reads (for @*, continuous assignments, waits).
void Design::collectReads(uint32_t expr, std::vector<uint32_t>& objs) const {
  const Expr& e = exprs[expr];
  auto list = [&](uint32_t at) {
    for (uint32_t i = 0; i < extra[at]; ++i) collectReads(extra[at + 1 + i], objs);
  };
  switch (e.op) {
    case EOp::Const:
    case EOp::RealConst:
    case EOp::Scope:
    case EOp::Empty: return;
    case EOp::Read:
      objs.push_back(e.a);
      return;
    case EOp::ReadElem:
      objs.push_back(e.a);
      list(e.b);
      return;
    case EOp::Concat:
    case EOp::Resolve:
      list(e.a);
      return;
    case EOp::Repl:
      collectReads(e.b, objs);
      return;
    case EOp::Call:
    case EOp::SysCall:
      list(e.b);
      return;
    case EOp::BitSel:
    case EOp::IdxPartSel:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
    case EOp::PartSel:
    case EOp::Neg:
    case EOp::BitNot:
    case EOp::LogNot:
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor:
    case EOp::Resize:
    case EOp::ToReal:
    case EOp::ToVec:
      collectReads(e.a, objs);
      return;
    case EOp::Cond:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      collectReads(e.c, objs);
      return;
    default:
      collectReads(e.a, objs);
      collectReads(e.b, objs);
      return;
  }
}

}  // namespace vams::elab
