// Parser: TokenStream -> Ast. Hand-written recursive descent with precedence climbing
// for expressions (table from defs/operators.def). It never stops at the first error:
// it reports, inserts an Error node, re-synchronises on a follow set, and carries on,
// so one run reports every syntax error in the file.
#pragma once
#include "vams/ast/ast.h"

namespace vams {

class ThreadPool;

void parse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out, ThreadPool* threads = nullptr);

}  // namespace vams
