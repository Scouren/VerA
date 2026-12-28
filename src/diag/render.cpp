#include "vams/diag/render.h"

#include <algorithm>
#include <optional>

namespace vams {

ResolvedSpan resolveSpan(const DiagSpan& span, const DiagContext& ctx) {
  ResolvedSpan r;
  const SourceManager& sm = ctx.sm;
  switch (span.kind) {
    case DiagSpan::None: return r;
    case DiagSpan::Source:
      if (span.a == 0) return r;
      r.origin = SourceLoc{span.a};
      r.range = SourceRange{sm.spelling(SourceLoc{span.a}), sm.spelling(SourceLoc{span.b})};
      break;
    case DiagSpan::Tokens:
    case DiagSpan::AfterToken: {
      const TokenStream* ts = ctx.tokens;
      if (!ts || ts->size() == 0) return r;
      uint32_t first = std::min(span.a, ts->size() - 1), last = std::min(span.b, ts->size() - 1);
      SourceLoc e = sm.spelling(ts->loc(last));
      SourceLoc end{e.raw + tokenLength(ts->kind(last), sm.ptr(e))};
      r.origin = ts->loc(first);
      r.range = SourceRange{sm.spelling(ts->loc(first)), end};
      if (span.kind == DiagSpan::AfterToken) {
        // "Just after token t". If t came out of a macro, the position meant is after the
        // outermost macro call, not inside the macro's definition.
        SourceLoc at = ts->loc(last);
        while (const ExpansionInfo* x = sm.expansion(at)) {
          end = x->callEnd;
          at = x->callBegin;
        }
        r.origin = end;
        r.range = SourceRange{end, end};
      }
      break;
    }
  }
  r.valid = r.range.begin.valid();
  return r;
}

void DiagSink::pinSpans(const DiagContext& ctx) {
  auto fix = [&](DiagSpan& sp) {
    if (sp.kind != DiagSpan::Tokens && sp.kind != DiagSpan::AfterToken) return;
    ResolvedSpan r = resolveSpan(sp, ctx);
    sp = r.valid ? DiagSpan::source(r.range) : DiagSpan{};
  };
  for (Diagnostic& d : diags_) {
    fix(d.primary.span);
    for (Label& l : d.secondary) fix(l.span);
    for (SubDiag& sd : d.subs) fix(sd.span);
    for (FixIt& f : d.fixits) fix(f.span);
  }
}

void sortDiagnostics(std::vector<Diagnostic>& ds, const DiagContext& ctx) {
  struct Key {
    uint32_t file, offset, seq;
    size_t index;
  };
  std::vector<Key> keys;
  keys.reserve(ds.size());
  for (size_t i = 0; i < ds.size(); ++i) {
    ResolvedSpan r = resolveSpan(ds[i].primary.span, ctx);
    // Diagnostics without a location (driver errors) come first.
    keys.push_back(r.valid ? Key{ctx.sm.fileOf(r.range.begin).v + 1, ctx.sm.offsetOf(r.range.begin), ds[i].seq, i}
                           : Key{0, 0, ds[i].seq, i});
  }
  std::stable_sort(keys.begin(), keys.end(), [](const Key& a, const Key& b) {
    if (a.file != b.file) return a.file < b.file;
    if (a.offset != b.offset) return a.offset < b.offset;
    return a.seq < b.seq;
  });
  std::vector<Diagnostic> sorted;
  sorted.reserve(ds.size());
  for (const Key& k : keys) sorted.push_back(std::move(ds[k.index]));
  ds.swap(sorted);
}

namespace {

struct Paint {
  bool on;
  std::string operator()(const char* code, std::string_view text) const {
    return on ? std::string(code) + std::string(text) + "\x1b[0m" : std::string(text);
  }
};
constexpr const char* kBold = "\x1b[1m";
constexpr const char* kRed = "\x1b[1;31m";
constexpr const char* kYellow = "\x1b[1;33m";
constexpr const char* kBlue = "\x1b[1;34m";
constexpr const char* kCyan = "\x1b[1;36m";
constexpr const char* kGreen = "\x1b[1;32m";

const char* severityName(Severity s) {
  switch (s) {
    case Severity::Note: return "note";
    case Severity::Help: return "help";
    case Severity::Warning: return "warning";
    case Severity::Error:
    case Severity::Fatal: return "error";
  }
  return "error";
}
const char* severityColor(Severity s) {
  switch (s) {
    case Severity::Note: return kGreen;
    case Severity::Help: return kCyan;
    case Severity::Warning: return kYellow;
    default: return kRed;
  }
}

struct Place {  // a resolved, printable position
  FileId file;
  LineCol begin, end;
  bool valid = false;
};
Place place(const DiagSpan& span, const DiagContext& ctx, SourceLoc* origin = nullptr) {
  Place p;
  ResolvedSpan r = resolveSpan(span, ctx);
  if (!r.valid) return p;
  if (origin) *origin = r.origin;
  p.file = ctx.sm.fileOf(r.range.begin);
  p.begin = ctx.sm.lineCol(r.range.begin);
  p.end = r.range.end.valid() ? ctx.sm.lineCol(r.range.end) : p.begin;
  if (ctx.sm.fileOf(r.range.end) != p.file || p.end.line < p.begin.line) p.end = p.begin;
  p.valid = true;
  return p;
}
std::string position(const Place& p, const SourceManager& sm) {
  return sm.path(p.file) + ":" + std::to_string(p.begin.line) + ":" + std::to_string(p.begin.col);
}

struct SnippetLabel {
  Place at;
  SourceLoc lineLoc;  // any location on the line, to fetch its text
  std::string text;
  bool primary;
};

// The part of a line that is shown: all of it, or of a long one (a generated netlist may be one
// line) 200 bytes around a label. A character of several bytes is not cut.
struct Window {
  size_t from = 0, to = 0;
  bool cut = false;
  bool shows(size_t col) const { return !cut || (col >= from && col < to); }
  static Window around(std::string_view line, size_t col) {
    constexpr size_t kLong = 240, kShown = 200;
    Window w{0, line.size(), line.size() > kLong};
    if (!w.cut) return w;
    w.from = std::min(col - std::min(col, kShown / 2), line.size() - kShown);
    w.to = w.from + kShown;
    auto inside = [&](size_t at) {
      return at < line.size() && (static_cast<unsigned char>(line[at]) & 0xC0) == 0x80;
    };
    while (w.from > 0 && inside(w.from)) --w.from;
    while (inside(w.to)) ++w.to;
    return w;
  }
};

// Prints "  --> file:line:col" and the labelled source lines.
void renderSnippet(std::vector<SnippetLabel> labels, const DiagContext& ctx, const Paint& paint,
                   const char* primaryColor, std::string& out) {
  if (labels.empty()) return;
  const SourceManager& sm = ctx.sm;
  const SnippetLabel head = labels.front();  // the primary label is passed first
  std::stable_sort(labels.begin(), labels.end(), [&](const SnippetLabel& a, const SnippetLabel& b) {
    bool af = a.at.file != head.at.file, bf = b.at.file != head.at.file;
    if (af != bf) return bf;
    if (a.at.file != b.at.file) return a.at.file < b.at.file;
    if (a.at.begin.line != b.at.begin.line) return a.at.begin.line < b.at.begin.line;
    return a.at.begin.col < b.at.begin.col;
  });
  uint32_t maxLine = 1;
  for (const SnippetLabel& l : labels) maxLine = std::max(maxLine, l.at.begin.line);
  size_t w = std::to_string(maxLine).size();
  std::string pad(w, ' ');
  std::string bar = paint(kBlue, "|");

  out += pad + paint(kBlue, "-->") + " " + position(head.at, sm) + "\n";
  out += pad + " " + bar + "\n";
  FileId curFile = head.at.file;
  uint32_t curLine = 0;
  Window window;
  for (const SnippetLabel& l : labels) {
    if (l.at.file != curFile) {
      out += pad + paint(kBlue, ":::") + " " + position(l.at, sm) + "\n";
      out += pad + " " + bar + "\n";
      curFile = l.at.file;
      curLine = 0;
    }
    const size_t col = l.at.begin.col - 1;
    if (l.at.begin.line != curLine || !window.shows(col)) {
      if (curLine != 0 && l.at.begin.line > curLine + 1) out += pad + paint(kBlue, "...") + "\n";
      std::string num = std::to_string(l.at.begin.line);
      const std::string_view line = sm.lineText(l.lineLoc);
      window = Window::around(line, col);
      std::string text(line.substr(window.from, window.to - window.from));
      std::replace(text.begin(), text.end(), '\t', ' ');  // keep columns aligned
      out += std::string(w - num.size(), ' ') + paint(kBlue, num) + " " + bar + " " + (window.from ? "..." : "") +
             text + (window.to < line.size() ? "..." : "") + "\n";
      curLine = l.at.begin.line;
    }
    size_t width =
        (l.at.end.line == l.at.begin.line && l.at.end.col > l.at.begin.col) ? l.at.end.col - l.at.begin.col : 1;
    if (window.cut) width = std::max<size_t>(1, std::min(width, window.to - std::min(window.to, col)));
    std::string marks(width, l.primary ? '^' : '-');
    out += pad + " " + bar + " " + std::string(col - window.from + (window.from ? 3 : 0), ' ') +
           paint(l.primary ? primaryColor : kBlue, marks);
    if (!l.text.empty()) out += " " + paint(l.primary ? primaryColor : kBlue, l.text);
    out += "\n";
  }
}

std::string macroNameAt(const SourceManager& sm, SourceLoc nameLoc) {
  const char* p = sm.ptr(nameLoc);
  return std::string(p, static_cast<size_t>(scanIdent(p) - p));
}

void renderHuman(const Diagnostic& d, const DiagContext& ctx, const RenderOptions& opts, std::string& out) {
  Paint paint{opts.color};
  const SourceManager& sm = ctx.sm;
  const char* color = severityColor(d.severity);
  out += paint(color, std::string(severityName(d.severity)) + "[" + std::string(info(d.id).code) + "]") +
         paint(kBold, ": " + d.message) + "\n";

  SourceLoc origin;
  Place primary = place(d.primary.span, ctx, &origin);
  size_t gutter = 1;
  if (primary.valid) {
    std::vector<SnippetLabel> labels;
    ResolvedSpan r = resolveSpan(d.primary.span, ctx);
    labels.push_back(SnippetLabel{primary, r.range.begin, d.primary.text, true});
    uint32_t maxLine = primary.begin.line;
    for (const Label& l : d.secondary) {
      Place p = place(l.span, ctx);
      if (!p.valid) continue;
      labels.push_back(SnippetLabel{p, resolveSpan(l.span, ctx).range.begin, l.text, false});
      maxLine = std::max(maxLine, p.begin.line);
    }
    gutter = std::to_string(maxLine).size();
    renderSnippet(labels, ctx, paint, color, out);
  }
  std::string pad(gutter, ' ');
  std::string bar = paint(kBlue, "|"), eq = paint(kBlue, "=");
  bool spacer = primary.valid;
  auto line = [&](Severity s, const std::string& text) {
    if (spacer) out += pad + " " + bar + "\n";
    spacer = false;
    out += pad + " " + eq + " " + paint(kBold, std::string(severityName(s)) + ":") + " " + text + "\n";
  };
  for (const SubDiag& s : d.subs)
    if (!s.span.valid()) line(s.severity, s.text);
  for (const FixIt& f : d.fixits) {
    Place p = place(f.span, ctx);
    if (!p.valid) continue;
    std::string at = std::to_string(p.begin.line) + ":" + std::to_string(p.begin.col);
    bool insertion = p.begin.line == p.end.line && p.begin.col == p.end.col;
    line(Severity::Help, insertion ? "fix-it: insert `" + f.replacement + "` at " + at
                                   : "fix-it: replace " + at + "-" + std::to_string(p.end.line) + ":" +
                                         std::to_string(p.end.col) + " with `" + f.replacement + "`");
  }
  // Notes that have their own location get their own snippet.
  for (const SubDiag& s : d.subs) {
    Place p = place(s.span, ctx);
    if (!s.span.valid() || !p.valid) continue;
    out += paint(severityColor(s.severity), severityName(s.severity)) + paint(kBold, ": " + s.text) + "\n";
    renderSnippet({SnippetLabel{p, resolveSpan(s.span, ctx).range.begin, "", true}}, ctx, paint,
                  severityColor(s.severity), out);
  }
  // Macro back-trace: attached automatically from the expansion location, any depth.
  for (int depth = 0; depth < 8; ++depth) {
    const ExpansionInfo* e = sm.expansion(origin);
    if (!e) break;
    Place p = place(DiagSpan::source(SourceRange{e->callBegin, e->callEnd}), ctx);
    out +=
        paint(kGreen, "note") + paint(kBold, ": in expansion of macro `" + macroNameAt(sm, e->macroName) + "`") + "\n";
    if (p.valid)
      renderSnippet({SnippetLabel{p, sm.spelling(e->callBegin), "expanded here", true}}, ctx, paint, kGreen, out);
    origin = e->callBegin;
  }
  // Include back-trace.
  if (primary.valid) {
    FileId f = primary.file;
    for (int depth = 0; depth < 16; ++depth) {
      SourceLoc from = sm.includedFrom(f);
      if (!from.valid()) break;
      LineCol lc = sm.lineCol(from);
      f = sm.fileOf(from);
      out += pad + " " + eq + " " + paint(kBold, "note:") + " included from " + sm.path(f) + ":" +
             std::to_string(lc.line) + ":" + std::to_string(lc.col) + "\n";
    }
  }
  out += "\n";
}

void jsonString(std::string& out, std::string_view s) {
  out += '"';
  for (char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      case '\r': out += "\\r"; break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
          out += buf;
        } else {
          out += c;
        }
    }
  }
  out += '"';
}
void jsonPlace(std::string& out, const Place& p, const SourceManager& sm) {
  out += "\"file\":";
  jsonString(out, sm.path(p.file));
  out += ",\"line\":" + std::to_string(p.begin.line) + ",\"column\":" + std::to_string(p.begin.col) +
         ",\"end_line\":" + std::to_string(p.end.line) + ",\"end_column\":" + std::to_string(p.end.col);
}

// Schema (stable; additions only):
// {"code","severity","stage","message","spans":[{file,line,column,end_line,end_column,primary,label}],
//  "notes":[{"kind":"note"|"help","message", optional position}],
//  "fixits":[{position,"replacement","applicability"}], "expansion":[{"macro", position}]}
void renderJson(const Diagnostic& d, const DiagContext& ctx, std::string& out) {
  const SourceManager& sm = ctx.sm;
  out += "{\"code\":";
  jsonString(out, info(d.id).code);
  out += ",\"severity\":";
  jsonString(out, severityName(d.severity));
  out += ",\"stage\":";
  jsonString(out, info(d.id).stage);
  out += ",\"message\":";
  jsonString(out, d.message);
  out += ",\"spans\":[";
  SourceLoc origin;
  bool first = true;
  auto span = [&](const Label& l, bool primary, SourceLoc* o) {
    Place p = place(l.span, ctx, o);
    if (!p.valid) return;
    out += first ? "{" : ",{";
    first = false;
    jsonPlace(out, p, sm);
    out += std::string(",\"primary\":") + (primary ? "true" : "false") + ",\"label\":";
    jsonString(out, l.text);
    out += "}";
  };
  span(d.primary, true, &origin);
  for (const Label& l : d.secondary) span(l, false, nullptr);
  out += "],\"notes\":[";
  first = true;
  for (const SubDiag& s : d.subs) {
    out += first ? "{" : ",{";
    first = false;
    out += "\"kind\":";
    jsonString(out, severityName(s.severity));
    out += ",\"message\":";
    jsonString(out, s.text);
    Place p = place(s.span, ctx);
    if (p.valid) {
      out += ",";
      jsonPlace(out, p, sm);
    }
    out += "}";
  }
  out += "],\"fixits\":[";
  first = true;
  for (const FixIt& f : d.fixits) {
    Place p = place(f.span, ctx);
    if (!p.valid) continue;
    out += first ? "{" : ",{";
    first = false;
    jsonPlace(out, p, sm);
    out += ",\"replacement\":";
    jsonString(out, f.replacement);
    out += std::string(",\"applicability\":\"") +
           (f.applicability == Applicability::MachineApplicable ? "machine-applicable" : "maybe-incorrect") + "\"}";
  }
  out += "],\"expansion\":[";
  first = true;
  for (int depth = 0; depth < 8; ++depth) {
    const ExpansionInfo* e = sm.expansion(origin);
    if (!e) break;
    Place p = place(DiagSpan::source(SourceRange{e->callBegin, e->callEnd}), ctx);
    out += first ? "{" : ",{";
    first = false;
    out += "\"macro\":";
    jsonString(out, macroNameAt(sm, e->macroName));
    if (p.valid) {
      out += ",";
      jsonPlace(out, p, sm);
    }
    out += "}";
    origin = e->callBegin;
  }
  out += "]}\n";
}

void renderShort(const Diagnostic& d, const DiagContext& ctx, std::string& out) {
  Place p = place(d.primary.span, ctx);
  if (p.valid) out += position(p, ctx.sm) + ": ";
  out += std::string(severityName(d.severity)) + "[" + std::string(info(d.id).code) + "]: " + d.message + "\n";
}

}  // namespace

namespace {
// Text decrypted from a protected envelope is not shown (IEEE 1364-2005 clause 28): a
// diagnostic located there keeps its code and severity, but its message, labels and notes
// are withheld, and it points at the envelope. Elsewhere, labels and notes located in
// protected text are dropped.
bool inProtected(const DiagSpan& span, const DiagContext& ctx, SourceLoc* envelope = nullptr) {
  ResolvedSpan r = resolveSpan(span, ctx);
  if (!r.valid) return false;
  SourceLoc e = ctx.sm.protectedEnvelope(r.origin.valid() ? r.origin : r.range.begin);
  if (!e.valid()) e = ctx.sm.protectedEnvelope(r.range.begin);
  if (envelope) *envelope = e;
  return e.valid();
}
std::optional<Diagnostic> redactProtected(const Diagnostic& d, const DiagContext& ctx) {
  SourceLoc env;
  Diagnostic r;
  r.id = d.id;
  r.severity = d.severity;
  r.seq = d.seq;
  if (inProtected(d.primary.span, ctx, &env)) {
    r.message = "in protected text (the details are withheld: IEEE 1364-2005 clause 28)";
    r.primary.span = DiagSpan::source(SourceRange{env, SourceLoc{env.raw + 15}});  // `begin_protected`
    r.primary.text = "in the cleartext of this envelope";
    return r;
  }
  bool changed = false;
  r.message = d.message;
  r.primary = d.primary;
  for (const Label& l : d.secondary) inProtected(l.span, ctx) ? (void)(changed = true) : r.secondary.push_back(l);
  for (const SubDiag& sd : d.subs) inProtected(sd.span, ctx) ? (void)(changed = true) : r.subs.push_back(sd);
  for (const FixIt& f : d.fixits) inProtected(f.span, ctx) ? (void)(changed = true) : r.fixits.push_back(f);
  if (!changed) return std::nullopt;
  return r;
}
}  // namespace

void renderDiagnostic(const Diagnostic& d, const DiagContext& ctx, const RenderOptions& options, std::string& out) {
  if (ctx.sm.hasProtectedText())
    if (std::optional<Diagnostic> r = redactProtected(d, ctx)) return renderDiagnostic(*r, ctx, options, out);
  switch (options.format) {
    case ErrorFormat::Human: renderHuman(d, ctx, options, out); break;
    case ErrorFormat::Json: renderJson(d, ctx, out); break;
    case ErrorFormat::Short: renderShort(d, ctx, out); break;
  }
}

void renderDiagnostics(const std::vector<Diagnostic>& ds, const DiagContext& ctx, const RenderOptions& options,
                       std::string& out) {
  for (const Diagnostic& d : ds) renderDiagnostic(d, ctx, options, out);
}

}  // namespace vams
