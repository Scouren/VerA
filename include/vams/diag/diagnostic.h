// Diagnostics. Design rules:
//  * The hot path pays nothing: a diagnostic stores token indices or byte offsets, and
//    file/line/column, source snippets and macro back-traces are computed only when it
//    is rendered.
//  * Spans from the parser onward are *token ranges*, not absolute positions. A cached
//    diagnostic therefore stays correct when text earlier in the file moves, which is
//    what lets the incremental engine reuse results (see query/query_engine.h).
//  * Everything a diagnostic can say is declared in defs/diagnostics.def.
#pragma once
#include <string>
#include <string_view>
#include <vector>

#include "vams/source/source_manager.h"

namespace vams {

enum class Severity : uint8_t { Note, Help, Warning, Error };

enum class DiagId : uint16_t {
#define DIAG(name, code, severity, stage, group, format) name,
#include "vams/defs/diagnostics.def"
  Count_
};

struct DiagInfo {
  std::string_view name, code;
  Severity severity;
  std::string_view stage, group, format;
};
inline constexpr DiagInfo kDiagInfo[] = {
#define DIAG(name, code, severity, stage, group, format) {#name, code, Severity::severity, stage, group, format},
#include "vams/defs/diagnostics.def"
};
constexpr size_t kNumDiags = static_cast<size_t>(DiagId::Count_);
constexpr const DiagInfo& info(DiagId id) {
  return kDiagInfo[idx(id)];
}

namespace detail {
// Table validation, run by the C++ compiler.
consteval bool diagCodesWellFormed() {
  for (size_t i = 0; i < kNumDiags; ++i) {
    std::string_view c = kDiagInfo[i].code;
    if (c.size() != 6 || c[0] != 'V' || c[1] != 'A') return false;
    for (size_t k = 2; k < 6; ++k)
      if (c[k] < '0' || c[k] > '9') return false;
  }
  return true;
}
consteval bool diagCodesUniqueAndSorted() {
  for (size_t i = 1; i < kNumDiags; ++i)
    if (!(kDiagInfo[i - 1].code < kDiagInfo[i].code)) return false;
  return true;
}
consteval bool diagStagesKnown() {
  constexpr std::string_view stages[] = {
#define STAGE(name, cli) cli,
#include "vams/defs/stages.def"
      "driver"};
  for (size_t i = 0; i < kNumDiags; ++i) {
    bool found = false;
    for (std::string_view s : stages) found = found || s == kDiagInfo[i].stage;
    if (!found) return false;
  }
  return true;
}
consteval bool diagGroupsOnlyOnWarnings() {
  for (size_t i = 0; i < kNumDiags; ++i)
    if ((kDiagInfo[i].severity == Severity::Warning) != !kDiagInfo[i].group.empty()) return false;
  return true;
}
}  // namespace detail
static_assert(detail::diagCodesWellFormed(), "diagnostics.def: codes must look like VA0123");
static_assert(detail::diagCodesUniqueAndSorted(), "diagnostics.def: codes must be unique and in ascending order");
static_assert(detail::diagStagesKnown(), "diagnostics.def: stage must be a name from stages.def or \"driver\"");
static_assert(detail::diagGroupsOnlyOnWarnings(),
              "diagnostics.def: every warning needs a group, and only warnings have one");

// Where a diagnostic points. Resolved to file coordinates by diag/render.h.
struct DiagSpan {
  enum Kind : uint8_t { None, Source, Tokens, AfterToken };
  uint32_t a = 0, b = 0;
  Kind kind = None;
  static DiagSpan source(SourceRange r) { return DiagSpan{r.begin.raw, r.end.raw, Source}; }
  static DiagSpan tokens(uint32_t first, uint32_t last) { return DiagSpan{first, last, Tokens}; }
  static DiagSpan token(uint32_t t) { return DiagSpan{t, t, Tokens}; }
  static DiagSpan afterToken(uint32_t t) { return DiagSpan{t, t, AfterToken}; }  // zero width, just past token t
  bool valid() const { return kind != None; }
};

enum class Applicability : uint8_t { MachineApplicable, MaybeIncorrect };
struct Label {
  DiagSpan span;
  std::string text;
};
struct SubDiag {  // note: / help: lines, optionally with their own location
  Severity severity = Severity::Note;
  std::string text;
  DiagSpan span;
};
struct FixIt {
  DiagSpan span;  // zero-width = insertion
  std::string replacement;
  Applicability applicability = Applicability::MaybeIncorrect;
};
struct Diagnostic {
  DiagId id{};
  Severity severity = Severity::Error;
  uint32_t seq = 0;  // emission order, the final tie-break when sorting
  std::string message;
  Label primary;
  std::vector<Label> secondary;
  std::vector<SubDiag> subs;
  std::vector<FixIt> fixits;
};

// The warning groups about source that the standard forbids and VerA accepts: errors with --strict-lrm.
inline constexpr std::string_view kLrmRuleGroups[] = {"contribution-net", "port-range", "portability", "lrm"};

// The warnings the standards suggest without demanding them ("may issue a warning"): given only when asked
// for by -W<group>, -Werror=<group> or -Wextra (all of them).
inline constexpr std::string_view kQuietGroups[] = {
    "keyword-region", "undef", "predefined-macro", "input-contribution", "primitive-shadow", "truncation"};

// -W / -Werror / --strict-lrm / --error-limit.
struct DiagOptions {
  bool warningsAsErrors = false;            // -Werror
  bool noWarnings = false;                  // -w
  std::vector<std::string> errorGroups;     // -Werror=<group>
  std::vector<std::string> disabledGroups;  // -Wno-<group>
  std::vector<std::string> enabledGroups;   // -W<group>, for those of kQuietGroups
  uint32_t errorLimit = 500;                // deliberately high: report as much as possible per run
};

struct DiagContext;
class DiagSink {
 public:
  explicit DiagSink(const DiagOptions* options = nullptr) : options_(options) {}

  class Builder {
   public:
    Builder(DiagSink* sink, DiagId id, DiagSpan where);
    Builder(Builder&& o) noexcept;
    Builder(const Builder&) = delete;
    ~Builder();
    Builder& arg(std::string_view s);
    Builder& arg(long long v);
    Builder& arg(double v);
    Builder& error();                                      // whatever the options make of a warning
    Builder& label(std::string text);                      // text under the primary span
    Builder& secondary(DiagSpan where, std::string text);  // an additional labelled span
    Builder& note(std::string text);
    Builder& help(std::string text);
    Builder& fixit(DiagSpan where, std::string replacement, Applicability a = Applicability::MachineApplicable);

   private:
    DiagSink* sink_;
    Diagnostic d_;
    std::vector<std::string> args_;
  };

  Builder report(DiagId id, DiagSpan where) { return Builder(this, id, where); }
  Builder report(DiagId id) { return Builder(this, id, DiagSpan{}); }

  const std::vector<Diagnostic>& all() const { return diags_; }
  std::vector<Diagnostic> take();
  void truncate(size_t n);  // forgets the diagnostics after the first n
  void append(const std::vector<Diagnostic>& ds,
              bool applyOptions = false);  // replays stored diagnostics (cached queries, worker threads)
  // Turns token spans into source positions (render.cpp): before the token stream they index is replaced.
  void pinSpans(const DiagContext& ctx);
  uint32_t errorCount() const { return errors_; }
  uint32_t warningCount() const { return warnings_; }
  bool hasErrors() const { return errors_ != 0; }
  bool asks(DiagId id) const;  // whether a warning of kQuietGroups is wanted: ask before working it out

 private:
  friend class Builder;
  void commit(Diagnostic&& d, bool applyOptions);
  const DiagOptions* options_;
  std::vector<Diagnostic> diags_;
  uint32_t errors_ = 0, warnings_ = 0, seq_ = 0;
};

std::string formatMessage(std::string_view format, const std::vector<std::string>& args);
std::string formatReal(double v);                             // shortest round-trip form, stable across platforms
uint64_t hashDiagnostics(const std::vector<Diagnostic>& ds);  // for query fingerprints
DiagId diagFromCode(std::string_view code);                   // DiagId::Count_ if unknown
std::string_view explainDiagnostic(std::string_view code);    // embedded docs/diag/<code>.md, empty if unknown

}  // namespace vams
