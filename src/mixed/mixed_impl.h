// Internal header of the mixed-signal track (src/mixed/): the split design and what links its halves.
// See include/vams/mixed/mixed.h.
#pragma once
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vams/ast/ast.h"
#include "vams/diag/render.h"
#include "vams/lex/token_stream.h"
#include "vams/mixed/mixed.h"
#include "vams/sema/sema.h"
#include "vams/sim/mixed.h"

namespace vams {
struct Compilation;
}
namespace vams::dig {
struct Sim;
}

namespace vams::mixed {

using TK = TokenKind;

// What the names of the cells end in that the statement of an explicit D2A event reads (LRM 8.5.3.6).
inline constexpr std::string_view kAtEvent = "$1b";

// The 31-bit pieces of a vector of another module whose range depends on a parameter there.
inline constexpr int64_t kPiecesOfOther = 32;

struct MixedDesign {
  // The digital program (the source of the digital reference simulator).
  TokenStream tokens;
  Ast ast;
  TokenValues values;
  bool digitalBehaviour = false;                   // the design has digital processes, assignments or primitives
  bool analogModules = false;                      // the analog program has at least one module
  std::unordered_set<std::string> digitalModules;  // the modules with digital behaviour, their own or an instance's
  // Per module: the analog variables a digital process reads (written into the digital
  // half when a solution is final).
  std::unordered_map<std::string, std::vector<std::string>> outputs;
  // The variables the statements of explicit D2A events assign (LRM 8.5.3.6): what the
  // statement leaves in them outlives a second event of the same time slot.
  std::unordered_set<std::string> latched;
  // The digital objects analog blocks read by a hierarchical name: the name their cells have
  // (`mx$h0`) and the path from the module that reads (`u1.q`, `g[2].n`).
  std::unordered_map<std::string, std::string> hierReads;  // (`.name`: of the reading module itself)
  std::string top;  // --top
  // the other top-level modules the analog program holds under their own names (hier/flatten.cpp, joinDesign)
  std::unordered_set<std::string> joinedTops;
  // `module.name` of the real-valued nets an analog block reads (64-bit nets of the digital program)
  std::unordered_set<std::string> wreals;
};

// Discipline resolution and connect module insertion (LRM 7.4, 7.7, 7.8, Annex F;
// src/mixed/connect.cpp): checks the connect rules, resolves the disciplines of the
// nets of the elaborated hierarchy and rewrites c.tokens / c.ast with the inserted
// connect modules and the resolved disciplines as declarations.
void insertConnectModules(Compilation& c);

// Diagnostics reported against `ts` (the digital program), with their spans turned into
// source ranges, so they render against any token stream.
void appendRebased(DiagSink& to, const std::vector<Diagnostic>& ds, const SourceManager& sm, const TokenStream& ts);

// The digital declaration of each link (`sigs`: scope path, name) and whether it is a
// real-valued net, in the elaborated digital program (src/mixed/run.cpp; the back end's
// compiled mixed programs look them up the same way). Selects by offset get their declared
// indices; a whole value of more than 32 bits is an error (LRM 7.3.2).
void mixedLinks(const dig::Sim& sim, const MixedDesign& md,
                const std::vector<std::pair<std::string, std::string>>& sigs, std::vector<uint32_t>& handles,
                std::vector<uint8_t>& wreal, MixedLinks& links, DiagSink& diags);

// The links of a split design by the names of the memory variables of the flat analog
// module `top`, and the digital object each names (`sigs`: scope path, name).
void mixedLinkPlan(const Compilation& c, size_t top, MixedLinks& links,
                   std::vector<std::pair<std::string, std::string>>& sigs);
// Keeps the output candidates that are digital objects (`found`) an analog block assigns.
void keepDigitalOutputs(const MixedDesign& md, const std::vector<std::pair<std::string, std::string>>& sigs,
                        const std::function<bool(uint32_t)>& found, MixedLinks& links);

}  // namespace vams::mixed
