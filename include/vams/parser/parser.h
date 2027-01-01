// Parser: TokenStream -> Ast. Hand-written recursive descent with precedence climbing
// for expressions (table from defs/operators.def). It never stops at the first error:
// it reports, inserts an Error node, re-synchronises on a follow set, and carries on,
// so one run reports every syntax error in the file.
#pragma once
#include "vams/ast/ast.h"

namespace vams {

class ThreadPool;

void parse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out,
           ThreadPool* threads = nullptr);

// Parses tokens that a pass made from a source already parsed (hierarchy, mixed-signal split,
// connect modules, SPICE): what the first parse warned about is not said again.
inline void reparse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out) {
  DiagSink again;
  parse(ts, sm, language, again, out);
  std::vector<Diagnostic> all = again.take();
  std::erase_if(all, [](const Diagnostic& d) { return d.severity == Severity::Warning; });
  if (!all.empty()) diags.append(all);
}

}  // namespace vams
