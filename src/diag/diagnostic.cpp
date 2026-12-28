#include "vams/diag/diagnostic.h"

#include <algorithm>
#include <charconv>
#include <cmath>

#include "vams/base/hash.h"

namespace vams {

// ---- embedded long explanations -------------------------------------------------------
// vams_diag_explain.inc is generated at build time from docs/diag/*.md by tools/gen.
namespace {
struct ExplainEntry {
  std::string_view code, text;
};
constexpr ExplainEntry kExplain[] = {
#define EXPLAIN(code, text) {code, text},
#include "vams_diag_explain.inc"
};
consteval bool everyDiagHasDoc() {
  for (size_t i = 0; i < kNumDiags; ++i) {
    bool found = false;
    for (const ExplainEntry& e : kExplain) found = found || e.code == kDiagInfo[i].code;
    if (!found) return false;
  }
  return true;
}
consteval bool everyDocHasDiag() {
  for (const ExplainEntry& e : kExplain) {
    bool found = false;
    for (size_t i = 0; i < kNumDiags; ++i) found = found || e.code == kDiagInfo[i].code;
    if (!found) return false;
  }
  return true;
}
static_assert(everyDiagHasDoc(), "every code in diagnostics.def needs a docs/diag/<code>.md explanation");
static_assert(everyDocHasDiag(), "docs/diag/ has an explanation for a code that is not in diagnostics.def");
}  // namespace

std::string_view explainDiagnostic(std::string_view code) {
  for (const ExplainEntry& e : kExplain)
    if (e.code == code) return e.text;
  return {};
}

DiagId diagFromCode(std::string_view code) {
  for (size_t i = 0; i < kNumDiags; ++i)
    if (kDiagInfo[i].code == code) return static_cast<DiagId>(i);
  return DiagId::Count_;
}

// ---- formatting -------------------------------------------------------------------------
std::string formatMessage(std::string_view format, const std::vector<std::string>& args) {
  std::string out;
  out.reserve(format.size() + 32);
  for (size_t i = 0; i < format.size(); ++i) {
    if (format[i] == '{' && i + 2 < format.size() && format[i + 1] >= '0' && format[i + 1] <= '9' &&
        format[i + 2] == '}') {
      size_t n = static_cast<size_t>(format[i + 1] - '0');
      out += n < args.size() ? args[n] : std::string("<?>");
      i += 2;
    } else {
      out += format[i];
    }
  }
  return out;
}

std::string formatReal(double v) {
  if (std::isinf(v)) return v < 0 ? "-inf" : "inf";
  if (std::isnan(v)) return "nan";
  char buf[40];
  auto end = std::to_chars(buf, buf + sizeof(buf), v).ptr;  // shortest form that round-trips; locale-independent
  return std::string(buf, end);
}

// ---- Builder ----------------------------------------------------------------------------
DiagSink::Builder::Builder(DiagSink* sink, DiagId id, DiagSpan where) : sink_(sink) {
  d_.id = id;
  d_.severity = info(id).severity;
  d_.primary.span = where;
}
DiagSink::Builder::Builder(Builder&& o) noexcept : sink_(o.sink_), d_(std::move(o.d_)), args_(std::move(o.args_)) {
  o.sink_ = nullptr;
}
DiagSink::Builder::~Builder() {
  if (!sink_) return;
  d_.message = formatMessage(info(d_.id).format, args_);
  sink_->commit(std::move(d_), true);
}
DiagSink::Builder& DiagSink::Builder::arg(std::string_view s) {
  args_.emplace_back(s);
  return *this;
}
DiagSink::Builder& DiagSink::Builder::arg(long long v) {
  args_.push_back(std::to_string(v));
  return *this;
}
DiagSink::Builder& DiagSink::Builder::arg(double v) {
  args_.push_back(formatReal(v));
  return *this;
}
DiagSink::Builder& DiagSink::Builder::label(std::string text) {
  d_.primary.text = std::move(text);
  return *this;
}
DiagSink::Builder& DiagSink::Builder::secondary(DiagSpan where, std::string text) {
  if (where.valid()) d_.secondary.push_back(Label{where, std::move(text)});
  return *this;
}
DiagSink::Builder& DiagSink::Builder::note(std::string text) {
  d_.subs.push_back(SubDiag{Severity::Note, std::move(text), DiagSpan{}});
  return *this;
}
DiagSink::Builder& DiagSink::Builder::help(std::string text) {
  d_.subs.push_back(SubDiag{Severity::Help, std::move(text), DiagSpan{}});
  return *this;
}
DiagSink::Builder& DiagSink::Builder::fixit(DiagSpan where, std::string replacement, Applicability a) {
  d_.fixits.push_back(FixIt{where, std::move(replacement), a});
  return *this;
}

// ---- DiagSink ---------------------------------------------------------------------------
bool DiagSink::asks(DiagId id) const {
  const std::string_view group = info(id).group;
  auto has = [&](const std::vector<std::string>& v) {
    return std::find(v.begin(), v.end(), group) != v.end();
  };
  return options_ && (has(options_->enabledGroups) || has(options_->errorGroups));
}

void DiagSink::commit(Diagnostic&& d, bool applyOptions) {
  if (applyOptions && d.severity == Severity::Warning &&
      std::ranges::find(kQuietGroups, info(d.id).group) != std::ranges::end(kQuietGroups) && !asks(d.id))
    return;
  if (applyOptions && options_ && d.severity == Severity::Warning) {
    std::string_view group = info(d.id).group;
    auto has = [&](const std::vector<std::string>& v) {
      return std::find(v.begin(), v.end(), group) != v.end();
    };
    if ((options_->noWarnings && !has(options_->errorGroups)) || has(options_->disabledGroups)) return;
    if (options_->warningsAsErrors || has(options_->errorGroups)) d.severity = Severity::Error;
  }
  if (d.severity == Severity::Error) {
    ++errors_;
    if (options_ && errors_ > options_->errorLimit) return;  // counted, not stored
  } else if (d.severity == Severity::Warning) {
    ++warnings_;
  }
  d.seq = seq_++;
  diags_.push_back(std::move(d));
}

std::vector<Diagnostic> DiagSink::take() {
  std::vector<Diagnostic> out = std::move(diags_);
  diags_.clear();
  return out;
}

void DiagSink::truncate(size_t n) {
  for (; diags_.size() > n; diags_.pop_back()) {
    if (diags_.back().severity == Severity::Error)
      --errors_;
    else if (diags_.back().severity == Severity::Warning)
      --warnings_;
  }
}

void DiagSink::append(const std::vector<Diagnostic>& ds, bool applyOptions) {
  for (const Diagnostic& d : ds) {
    Diagnostic copy = d;
    commit(std::move(copy), applyOptions);
  }
}

uint64_t hashDiagnostics(const std::vector<Diagnostic>& ds) {
  uint64_t h = ds.size();
  auto span = [&](const DiagSpan& s) {
    h = hashCombine(h, (uint64_t(s.a) << 32) ^ s.b ^ (uint64_t(s.kind) << 60));
  };
  for (const Diagnostic& d : ds) {
    h = hashCombine(h, static_cast<uint64_t>(d.id) * 8 + static_cast<uint64_t>(d.severity));
    h = hashString(d.message, h);
    span(d.primary.span);
    h = hashString(d.primary.text, h);
    for (const Label& l : d.secondary) {
      span(l.span);
      h = hashString(l.text, h);
    }
    for (const SubDiag& s : d.subs) {
      span(s.span);
      h = hashString(s.text, h);
    }
    for (const FixIt& f : d.fixits) {
      span(f.span);
      h = hashString(f.replacement, h);
    }
  }
  return h;
}

}  // namespace vams
