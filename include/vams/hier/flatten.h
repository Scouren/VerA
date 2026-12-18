// Analog hierarchy: one flat module per top-level instance (docs/notes/analog-hier.md).
//
// After parsing, a design that has a hierarchy (module instances, generate constructs,
// defparams) is elaborated by the language-neutral elaborator (elab/elaborator.h) and
// rewritten, at the token level, into one module per top-level instance:
//
//   * every declaration of every instance is kept, renamed by its hierarchical path
//     relative to the top (`u1.x`, `g[2].u.r`); the top's own names are unchanged;
//   * the nets a port connects are one net: the child's port takes the name of what the
//     parent connects to it (union by port binding, the shallowest net names the class);
//   * a parameter keeps its declaration (type, range), with the value expression of its
//     final value (the default, an override or a defparam), copied from the scope that
//     wrote it, so a child parameter still follows the top's parameters;
//   * generate constructs are replaced by the blocks they select, genvars by their value;
//   * hierarchical names resolve to the renamed declarations.
//
// The result is an ordinary token stream: parse, sema, lowering, the interpreter, the
// runner, the back end and OSDI see one module and need no change. Tokens keep the source
// location of the token they come from, so diagnostics point into the original source;
// a token whose meaning changed (a renamed name, a genvar become a number) gets its new
// value through a TokenPatch, applied after resolveTokens.
#pragma once
#include <cstdint>
#include <vector>

namespace vams {
struct Compilation;
struct TokenValues;
}  // namespace vams

namespace vams::hier {

struct TokenPatch {
  uint32_t tok = 0;
  uint32_t value = 0;   // Symbol (a name) or InternId (a literal), already interned
};

// Whether `c.ast` has anything only flattening gives meaning to. Never for Verilog.
bool needsFlattening(const Compilation& c);

// Elaborates and flattens: on success c.tokens and c.ast are replaced by the flat design
// and c.tokenPatches holds the patches. On an elaboration error the diagnostics are in
// c.diags and nothing is replaced.
void flatten(Compilation& c);

void applyTokenPatches(const std::vector<TokenPatch>& patches, TokenValues& values);

}  // namespace vams::hier
