// The parameter values of a testbench or of --param, as the defaults of the top-level module (hier/flatten.h).
#include <cmath>
#include <format>
#include <functional>
#include <map>

#include "source_facts.h"
#include "token_extent.h"
#include "vams/driver/compilation.h"
#include "vams/hier/flatten.h"
#include "vams/sim/testbench.h"

namespace vams::hier {

using TK = TokenKind;

namespace {
uint32_t unwrap(const Ast& ast, uint32_t n) {
  while (ast.kind(NodeId(n)) == NodeKind::Attributed) n = ast.rhs(NodeId(n));
  return n;
}

using BenchValues = std::vector<std::pair<std::string, double>>;  // parameter -> its value

// The first value of each parameter; `only`: of these alone, and of a sweep too, whose fraction decides the type of
// a parameter without one (LRM 3.4.1).
BenchValues benchValues(const Compilation& c, const std::unordered_set<std::string>* only) {
  BenchValues values;
  const auto known = [&](const std::string& name) {
    return std::ranges::any_of(values, [&](const auto& pv) { return pv.first == name; });
  };
  if (const auto tb = parseTestbench(c.sm.text(c.root)); tb && runsDesign(c)) {
    for (const TbParam& p : tb->params)
      if (!p.values.empty()) values.emplace_back(p.name, p.values[0]);
    if (only)
      for (const TbParam& p : tb->psweeps)
        for (double v : p.values)
          if (v != std::trunc(v) && !known(p.name)) values.emplace_back(p.name, v);
  }
  for (const auto& pv : c.options.runParams) values.push_back(pv);
  if (only) std::erase_if(values, [&](const auto& pv) { return !only->count(pv.first); });
  return values;
}

struct Default {  // the default of a parameter: the last of its tokens, and what replaces them
  uint32_t last;
  std::string text;
  std::string_view name;
};
using Defaults = std::map<uint32_t, Default>;  // by the first token

// The last token of the default that begins at `first`: before the `from`, `exclude`, `,` or `;` that follows it, or
// the `)` of a parameter port list.
uint32_t defaultEnd(const TokenStream& ts, uint32_t first) {
  int depth = 0;
  uint32_t t = first;
  for (; t + 1 < ts.size(); ++t) {
    const TK k = ts.kind(t);
    if (TokenExtents::opens(k))
      ++depth;
    else if (TokenExtents::closes(k) && depth-- == 0)
      break;
    else if (depth == 0 && (k == TK::Comma || k == TK::Semi || k == TK::KwFrom || k == TK::KwExclude))
      break;
  }
  return t - 1;
}

void findDefaults(const Compilation& c, NodeId item, const BenchValues& values, Defaults& out) {
  const Ast& ast = c.ast;
  if (ast.kind(item) == NodeKind::ParamPortList)
    for (uint32_t group : ast.list(item)) findDefaults(c, NodeId(group), values, out);
  if (ast.kind(item) != NodeKind::ParamGroup || c.tokens.kind(ast.mainToken(item)) != TK::KwParameter) return;
  for (uint32_t p : ast.list(item)) {
    const NodeId decl(p);
    if (ast.kind(decl) != NodeKind::ParamDecl || ast.lhs(decl) == 0) continue;
    const std::string_view name = identName(tokenText(c.tokens, c.sm, ast.mainToken(decl)));
    const uint32_t first = ast.mainToken(decl) + 2, last = defaultEnd(c.tokens, first);  // after `name =`
    for (const auto& [want, v] : values)
      if (want == name && last >= first) out[first] = Default{last, std::format("({:.17g})", v), name};
  }
}

// The tokens of the source with the defaults replaced: by literals of a file of their own, so that every token has text.
TokenStream withDefaults(Compilation& c, const Defaults& defaults) {
  std::string text;
  for (const auto& [first, d] : defaults) text += d.text + "\n";
  const FileId file = c.sm.addVirtualFile("<testbench parameters>", text);
  RawTokens raw;
  lex(c.sm, file, c.diags, raw);
  PpOptions options;
  options.language = c.language;
  PpHost host;
  host.tokens = [&](FileId) -> const RawTokens& {
    return raw;
  };
  host.openFile = [](const std::string&) {
    return FileId();
  };
  TokenStream literals;  // each `( value )`, in order
  preprocess(c.sm, file, options, host, c.diags, literals);

  TokenStream joined;
  joined.files = c.tokens.files;
  joined.markTexts = c.tokens.markTexts;
  uint32_t next = 0;
  auto mark = c.tokens.marks.begin();  // in the order of the tokens they stand before
  const auto marksBefore = [&](uint32_t end) {
    for (; mark != c.tokens.marks.end() && mark->token < end; ++mark) {
      joined.marks.push_back(*mark);
      joined.marks.back().token = joined.size();
    }
  };
  for (uint32_t t = 0; t < c.tokens.size(); ++t) {
    marksBefore(t + 1);
    const auto it = defaults.find(t);
    if (it == defaults.end()) {
      joined.toks.push(c.tokens.kind(t), c.tokens.loc(t).raw);
      continue;
    }
    TK k;
    do {
      k = literals.kind(next);
      joined.toks.push(k, literals.loc(next).raw);
    } while (k != TK::RParen && ++next + 1 < literals.size());
    ++next;
    t = it->second.last;
  }
  marksBefore(kNone32);
  return joined;
}
}  // namespace

// `vera --run`: a value the testbench (`//! param`) or `--param` gives a parameter of the
// top module is that parameter's value at elaboration, so a generate construct or an
// instance that depends on it is the one the run sees (LRM 6.3.3: a top-level parameter
// is set by the simulator). An executable built from a testbench (`--emit=exe`,
// runtime/vams_tb.cpp) runs the same testbench, so it is elaborated with the same values.
std::string addTestbenchOverrides(Compilation& c, const std::unordered_set<std::string>* only) {
  const bool runs = runsDesign(c);  // a library has no testbench: `--param` sets the defaults of its top modules
  if (!runs && c.options.runParams.empty()) return {};
  const BenchValues values = benchValues(c, only);
  if (values.empty()) return {};
  std::unordered_set<uint32_t> tops;
  if (!runs)
    tops = designTops(c);
  else if (const uint32_t top = testbenchTop(c))
    tops.insert(top);
  Defaults defaults;
  for (uint32_t top : tops)
    for (uint32_t item : c.ast.list(NodeId(top))) findDefaults(c, NodeId(unwrap(c.ast, item)), values, defaults);
  const auto known = [&](const std::string& name) {
    return isSimParamOverride(name) ||
           std::ranges::any_of(defaults, [&](const auto& d) { return d.second.name == name; });
  };
  const auto missing = std::ranges::find_if_not(values, known, &BenchValues::value_type::first);
  const std::string unknown = missing == values.end() ? std::string() : missing->first;
  if (defaults.empty()) return unknown;
  TokenStream joined = withDefaults(c, defaults);
  c.diags.pinSpans(DiagContext{c.sm, &c.tokens});
  c.tokens = std::move(joined);
  c.ast = Ast();
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
  return unknown;
}

// f(name, value) for every value the testbench of this run gives a parameter.
template <typename F>
static void eachBenchValue(const Compilation& c, F&& f) {
  if (auto tb = parseTestbench(c.sm.text(c.root)))
    for (const std::vector<TbParam>* list : {&tb->params, &tb->psweeps})
      for (const TbParam& p : *list)
        for (double v : p.values) f(p.name, v);
  for (const auto& [name, v] : c.options.runParams) f(name, v);
}

void collectBenchParams(Compilation& c) {
  if (c.language == Language::Verilog || !runsDesign(c)) return;
  if (c.options.runParams.empty() && c.sm.text(c.root).find("//! p") == std::string_view::npos) return;
  eachBenchValue(c, [&](const std::string& name, double) { c.benchParams.insert(name); });
}

// The parameters without a type that the testbench gives a value with a fraction: the type
// is the final value's (LRM 3.4.1), so the default's is not known to be right before.
static void realValuedParams(Compilation& c, std::unordered_set<std::string>& out) {
  std::unordered_set<std::string> fractions;
  eachBenchValue(c, [&](const std::string& name, double v) {
    if (v != std::trunc(v)) fractions.insert(name);
  });
  if (fractions.empty()) return;
  const Ast& ast = c.ast;
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::ParamGroup) continue;
    std::span<const uint32_t> parts = ast.list(NodeId(i));
    // a type, a range
    if (std::ranges::any_of(parts, [&](uint32_t p) { return ast.kind(NodeId(p)) != NodeKind::ParamDecl; })) continue;
    for (uint32_t p : parts)
      if (std::string name(identName(tokenText(c.tokens, c.sm, ast.mainToken(NodeId(p))))); fractions.count(name))
        out.insert(name);
  }
}

void applyTestbenchOverrides(Compilation& c) {
  if (c.language == Language::Verilog || !c.root.valid()) return;
  if (!c.options.run && c.options.emit != EmitKind::None && !c.options.runParams.empty()) {
    if (const std::string unknown = addTestbenchOverrides(c); !unknown.empty())
      c.usageError = "the design has no parameter `" + unknown + "` at its top that takes a value";
    return;
  }
  if (!c.benchParams.empty()) {
    std::unordered_set<std::string> fractions;
    realValuedParams(c, fractions);
    if (!fractions.empty()) addTestbenchOverrides(c, &fractions);
  }
  if (!c.ast.mayHave(NodeKind::Declarator)) return;
  // Only the parameters an array dimension names: the rest the run sets when it binds the
  // card, which also checks the declared ranges.
  std::unordered_set<std::string> dims;
  const Ast& ast = c.ast;
  std::function<void(NodeId)> names = [&](NodeId n) {
    if (ast.kind(n) == NodeKind::Ident)
      dims.insert(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(n)))));
    ast.forEachChild(n, names);
  };
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Declarator)
      for (uint32_t ch : ast.list(NodeId(i)))
        if (ast.kind(NodeId(ch)) == NodeKind::Range) names(NodeId(ch));
  if (!dims.empty()) addTestbenchOverrides(c, &dims);
}

}  // namespace vams::hier
