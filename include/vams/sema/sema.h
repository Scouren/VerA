// Semantic analysis: Ast -> HIR. Split so that the unit of work is one module:
//   analyzeGlobals   natures and disciplines of the compilation unit
//   analyzeModule    one module; reads only the globals and its own AST subtree
// Both are pure functions of their inputs (plus the shared interners), which is what
// lets the batch driver call them in a loop and the incremental engine memoise them.
#pragma once
#include <string>
#include <unordered_set>
#include <vector>
#include "vams/sema/hir.h"

namespace vams {

// What each token means, resolved once per unit in one serial pass over the token
// columns: the Symbol of every name, the interned value of every literal. After this
// pass the string interner and the intern pool are only read by the per-module
// analysis, which is what lets modules be analysed on separate threads with ids that do
// not depend on scheduling.
struct TokenValues {
  std::vector<uint32_t> value;  // per token: Symbol (names, keywords) or InternId (literals); 0 otherwise
  InternId inf;                 // the constant of the `inf` keyword
  bool attributes = false;      // some token is `(*`: the tree may hold attribute instances
  bool escaped = false;         // some name is an escaped identifier (its Symbol has no backslash)
  // What the compiler itself knows about a name, by Symbol: looked up once per unit for
  // the few names it knows, instead of hashing the spelling at every call and declaration.
  struct NameInfo {
    static constexpr uint8_t kNoBuiltin = 0xFF;
    uint8_t builtin = kNoBuiltin;    // the built-in with this spelling (sema/builtins.h)
    uint8_t mathAlias = kNoBuiltin;  // `$sin`, ...: the function it is another spelling of (findMathAlias)
    bool reserved = false;           // a word no declaration takes (LRM Annex B)
    bool newKeyword = false;         // `expm1`, `ln1p`: ... but a function may still be named so (LRM 10.6)
  };
  std::vector<NameInfo> names;
  // By the Symbol, or by the spelling for one that was interned after resolveTokens.
  NameInfo name(Symbol s, const StringInterner& strings) const {
    return s.v < names.size() ? names[s.v] : nameInfo(strings.str(s));
  }
  static NameInfo nameInfo(std::string_view spelling);
};
class ThreadPool;
void resolveTokens(const TokenStream& ts, const SourceManager& sm, StringInterner& strings, InternPool& pool,
                   TokenValues& out, ThreadPool* threads = nullptr);

namespace hier {
struct FlatBus;
}

struct SemaContext {
  const Ast& ast;
  const TokenStream& ts;
  const SourceManager& sm;
  StringInterner& strings;  // written by analyzeGlobals only
  InternPool& pool;         // written by analyzeGlobals only
  DiagSink& diags;
  Language language;
  const TokenValues& values;
  // Of a compilation (a session has neither): the vector ports of a flat module whose bits
  // are different nets, and the parameters the testbench of this run sets.
  const std::vector<hier::FlatBus>* flatBuses = nullptr;
  const std::unordered_set<std::string>* benchParams = nullptr;
  bool runs = false;  // this compilation runs the design: the default of a parameter that nothing sets is its value
  bool device =
      false;  // --emit=core: each element of a parameter array is a parameter that a card sets, `c[3]`; and a function that
              // nobody registered is no 0
};

void analyzeGlobals(SemaContext& ctx, HGlobals& out);
// LRM 10.3: `default_transition stands outside modules.
void reportDefaultTransitionsIn(const TokenStream& ts, const SourceManager& sm, const Ast& ast, NodeId module,
                                DiagSink& diags);
void analyzeModule(SemaContext& ctx, const HGlobals& globals, NodeId moduleNode, uint64_t stableId, HModule& out);

}  // namespace vams
