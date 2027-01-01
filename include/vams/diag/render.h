// Turning diagnostics into text. Nothing here runs unless a diagnostic exists:
// this is where token spans become file/line/column, source lines are fetched, and the
// macro-expansion and include back-traces are reconstructed from SourceLocs.
//
// Three renderers: human (rustc-style snippets, optional ANSI colour), JSON (one object
// per line, stable schema, for editors and CI) and short (file:line:col: message).
#pragma once
#include <string>
#include <vector>

#include "vams/diag/diagnostic.h"
#include "vams/lex/token_stream.h"

namespace vams {

struct DiagContext {
  const SourceManager& sm;
  const TokenStream* tokens = nullptr;  // needed to resolve token spans
};

enum class ErrorFormat : uint8_t { Human, Json, Short };
struct RenderOptions {
  ErrorFormat format = ErrorFormat::Human;
  bool color = false;
};

struct ResolvedSpan {
  SourceRange range;  // spelling positions in a file
  SourceLoc origin;   // first token's location as recorded (may be an expansion location)
  bool valid = false;
};
ResolvedSpan resolveSpan(const DiagSpan& span, const DiagContext& ctx);

// Deterministic order: by file, then position, then emission sequence. Required before
// rendering whenever diagnostics were produced by more than one task.
void sortDiagnostics(std::vector<Diagnostic>& ds, const DiagContext& ctx);

void renderDiagnostic(const Diagnostic& d, const DiagContext& ctx, const RenderOptions& options, std::string& out);
void renderDiagnostics(const std::vector<Diagnostic>& ds, const DiagContext& ctx, const RenderOptions& options,
                       std::string& out);

}  // namespace vams
