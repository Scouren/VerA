// What the two programs of a split are written with.
#include "splitter.h"

#include <algorithm>
#include <cstdlib>

namespace vams::mixed {

// `head` at the start of a generate block, `tail` at its end; a body written without
// begin-end gets them (it may lose its only item).
void Splitter::insertInScope(Rewriter& rw, const std::vector<Item>& items, uint32_t scope, const Toks& head,
                             const Toks& tail) {
  uint32_t first = kNone32, last = 0;
  bool bare = false;
  for (const Item& it : items)
    if (it.scope == scope) first = std::min(first, it.a), last = std::max(last, it.b), bare = it.bare;
  if (first == kNone32) return;
  if (bare) rw.insertBefore(first, {rw.kw(TK::KwBegin)});
  rw.insertBefore(first, head);
  rw.insertBefore(last + 1, tail);
  if (bare) rw.insertBefore(last + 1, {rw.kw(TK::KwEnd)});
}

void Splitter::addDecl(Rewriter& rw, Toks& to, TK type, const std::string& name, const char* init) {
  to.push_back(rw.kw(type));
  to.push_back(rw.ident(name));
  if (init) {
    to.push_back(rw.punct(TK::Assign));
    to.push_back(rw.intLit(std::atoi(init)));
  }
  to.push_back(rw.punct(TK::Semi));
}

void Splitter::copyRange(Rewriter& rw, Toks& to, uint32_t a, uint32_t b) {
  for (uint32_t t = a; t <= b; ++t) to.push_back(rw.orig(t));
}

// The first token of a root item: its keyword precedes the name (the main token).
uint32_t Splitter::rootStart(uint32_t item) const {
  uint32_t a = ast.firstToken(NodeId(item));
  if (a > 0) switch (ts.kind(a - 1)) {
      case TK::KwModule:
      case TK::KwMacromodule:
      case TK::KwConnectmodule:
      case TK::KwPrimitive:
      case TK::KwNature:
      case TK::KwDiscipline:
      case TK::KwConnectrules:
      case TK::KwParamset:
      case TK::KwConfig: --a; break;
      default: break;
    }
  return a;
}

void Splitter::drop(Rewriter& rw, uint32_t rootItem) {
  size_t i = std::find(rootItems.begin(), rootItems.end(), rootItem) - rootItems.begin();
  uint32_t a = rootStart(rootItem);
  uint32_t b = i + 1 < rootItems.size() ? rootStart(rootItems[i + 1]) - 1 : ts.size() - 2;
  rw.drop(a, b);
}

void Splitter::dropModule(Rewriter& rw, const ModuleInfo& m) {
  for (uint32_t it : rootItems)
    if (unwrap(it) == m.node) {
      uint32_t a = mainTok(m.node) - 1;
      rw.drop(a, m.endTok);
      (void)it;
      return;
    }
}

void Splitter::appendRange(Rewriter& rw, Toks& to, uint32_t range) {  // `[l:r]`, as written
  uint32_t open = ast.firstToken(NodeId(range));
  while (ts.kind(open) != TK::LBracket) --open;
  copyRange(rw, to, open, matching(open));
}

}  // namespace vams::mixed
