// Semantic analysis: Ast -> HIR. Split so that the unit of work is one module:
//   analyzeGlobals   natures and disciplines of the compilation unit
//   analyzeModule    one module; reads only the globals and its own AST subtree
// Both are pure functions of their inputs (plus the shared interners), which is what
// lets the batch driver call them in a loop and the incremental engine memoise them.
#pragma once
#include "vams/sema/hir.h"

namespace vams {

// What each token means, resolved once per unit in one serial pass over the token
// columns: the Symbol of every name, the interned value of every literal. After this
// pass the string interner and the intern pool are only read by the per-module
// analysis, which is what lets modules be analysed on separate threads with ids that do
// not depend on scheduling.
struct TokenValues {
  std::vector<uint32_t> value;   // per token: Symbol (names, keywords) or InternId (literals); 0 otherwise
  InternId inf;                  // the constant of the `inf` keyword
  bool attributes = false;       // some token is `(*`: the tree may hold attribute instances
};
void resolveTokens(const TokenStream& ts, const SourceManager& sm, StringInterner& strings, InternPool& pool, TokenValues& out);

struct SemaContext {
  const Ast& ast;
  const TokenStream& ts;
  const SourceManager& sm;
  StringInterner& strings;   // written by analyzeGlobals only
  InternPool& pool;          // written by analyzeGlobals only
  DiagSink& diags;
  Language language;
  const TokenValues& values;
};

void analyzeGlobals(SemaContext& ctx, HGlobals& out);
void analyzeModule(SemaContext& ctx, const HGlobals& globals, NodeId moduleNode, uint64_t stableId, HModule& out);

}  // namespace vams
