// Name lookup in the elaborated design (elab/design.h).
#include "vams/elab/design.h"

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
  for (uint32_t i = 0; i < scopes.size(); ++i)
    if (scopes[i].path == path) return i;
  return kNone32;
}

}  // namespace vams::elab
