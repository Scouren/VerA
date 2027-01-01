// Analog hierarchy: one flat module per top-level instance (docs/analog.md).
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
#include <string>
#include <unordered_set>
#include <vector>

#include "vams/base/language.h"
#include "vams/lex/token_stream.h"
#include "vams/base/ids.h"

namespace vams {
struct Ast;
struct Compilation;
struct TokenValues;
}  // namespace vams

namespace vams::hier {

// The compilation is of a design to simulate (`--run`, an executable, a library that a testbench drives),
// not of a library of devices.
bool runsDesign(const Compilation& c);
// Module nodes: the top-level modules of the design (LRM 6.2.1), and the one a testbench's lines are of
// (0: none): `V(p)` is a net of it, `V(t2.p)` one of the top-level module `t2`. It is the last one with
// analog behaviour that has every net the testbench's `bias`, `sweep` and `wave` name; without such a one
// the last with analog behaviour, else the last.
std::unordered_set<uint32_t> designTops(const Compilation& c);
uint32_t testbenchTop(const Compilation& c);

// A module instance or generate block of the flattened hierarchy, kept for the VPI
// (src/vpi/analog_host.cpp): its hierarchical name, its module (a block: none) and its
// parent, the instance or block it stands in (an index into the same list; kNone for a top).
// Compilation::flatOrigins says which of them a token of the flat module is from.
struct FlatInstance {
  std::string path, module;
  uint32_t parent = UINT32_MAX;
  uint32_t node = 0;                       // its declaration, in the design as written (Compilation::sourceAst)
  uint32_t file = 0;                       // FileId of the declaration
  uint32_t line = 0;                       // of the instantiation (of the module, for a top)
  bool generate = false, unnamed = false;  // a generate block; one without a name (`genblk1`)
  std::string genvar;                      // ... of a loop: its genvar and the value it has there
  int64_t genvarValue = 0;
  bool inFlat = true;                      // the flat module has it (not another top-level module's)
  // Its own nets (LRM 11.6.5, 11.6.8), as its module declares them, and the flat net each is
  // (of a vector: each bit, from `left`). `name` starts with the generate block it is in, if any.
  struct Net {
    std::string name;
    std::vector<std::string> bits;
    int64_t left = 0, right = 0;
    bool vector = false, implicit = false;
    uint32_t file = 0, line = 0;           // of the declaration; of an implicit net: its first use
  };
  std::vector<Net> nets;
};

// The disciplines of the continuous segments a net of a flat module joins (LRM 7.2.4: the
// node's tolerance is the smallest of their natures' abstols). `net` is a net, a whole
// vector (`a`: each of its bits) or one bit (`a[1]`).
struct NetSegments {
  std::string module, net;
  std::vector<Symbol> disciplines;
};

// A vector port of an instance whose bits are different nets of the flat module (a
// concatenation, a part of a wider net, a net of another range): the flat module names it
// where its index is known only to sema (a genvar loop) or all of it is meant.
struct FlatBus {
  struct Bit {
    Symbol net;
    bool element = false;   // net[index], else the scalar net
    int64_t index = 0;
  };
  Symbol module, name;
  int64_t left = 0, right = 0;
  std::vector<Bit> bits;   // from `left`
};

// A segment's own nature attribute (`p.potential.abstol` in a child whose `p` has another
// discipline than the flat net): the flattener names the discipline by this prefix and its
// name, a name no source can spell, and sema reads the attribute of that discipline.
inline constexpr char kSegmentDisciplinePrefix = '\x01';

struct TokenPatch {
  uint32_t tok = 0;
  uint32_t value = 0;   // Symbol (a name) or InternId (a literal), already interned
};

// Whether `c.ast` has anything only flattening gives meaning to. Never for Verilog.
bool needsFlattening(const Compilation& c);
bool needsFlattening(Language language, const Ast& ast, const TokenStream& tokens, const SourceManager& sm, std::string_view source);

// Elaborates and flattens: on success c.tokens and c.ast are replaced by the flat design
// and c.tokenPatches holds the patches. On an elaboration error the diagnostics are in
// c.diags and nothing is replaced.
void flatten(Compilation& c);
// The values that a testbench (`//! param`) or --param gives parameters of the top level become their defaults.
// `only`: these parameters alone. The first name that is no parameter there, or "".
std::string addTestbenchOverrides(Compilation& c, const std::unordered_set<std::string>* only = nullptr);
// The same for a module alone (flatten() applies them all): those its array dimensions may depend on.
void applyTestbenchOverrides(Compilation& c);
// c.benchParams: the parameters the testbench of this run gives a value. Before the hierarchy is
// elaborated, whose generate conditions may ask for it with $param_given (LRM 9.19).
void collectBenchParams(Compilation& c);
// c.shapeNames: the parameters the structure of the design depends on (shape_params.cpp); `digital`: and those that
// digital code reads, of a mixed-signal design before it is split.
void collectShapeNames(Compilation& c, bool digital = false);

void applyTokenPatches(const std::vector<TokenPatch>& patches, TokenValues& values);

}  // namespace vams::hier
