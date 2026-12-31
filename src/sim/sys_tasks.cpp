// System tasks and system functions with an effect (runtime/vams_sim.h, LRM 9): the text a model prints, how it ends a
// run, what it asks of the simulator and reads of its command line. Files: model_files.cpp, random numbers:
// model_random.cpp, the context they all act on: context.cpp.
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/format.h"
#include "vams/sim/task_args.h"

using vams::FormatArg;
using vams::FormatIssue;
using vams::FormatOptions;
using vams::ScanItem;
using vams::view;
using vams::sim::displayLine, vams::sim::monitorChanged, vams::sim::number, vams::sim::text;

namespace {

FormatArg formatArg(const vams_arg& a) {
  switch (static_cast<vams_arg_kind>(a.kind)) {
    case VAMS_ARG_NULL: return FormatArg::null();
    case VAMS_ARG_STRING: return FormatArg::string(view(a.string), (a.flags & VAMS_ARG_LITERAL) != 0);
    case VAMS_ARG_INTEGER:
      return FormatArg::integer(a.integer, static_cast<uint16_t>(a.bits ? a.bits : 32),
                                (a.flags & VAMS_ARG_SIGNED) != 0);
    case VAMS_ARG_REAL: break;
  }
  return FormatArg::real(a.real);
}

std::vector<FormatArg> formatArgs(const vams_arg* args, uint32_t nargs, uint32_t from = 0) {
  std::vector<FormatArg> out;
  for (uint32_t k = from; k < nargs; ++k) {
    if (!(args[k].flags & VAMS_ARG_MORE))
      out.push_back(formatArg(args[k]));
    else if (!out.back().more)
      out.back().more = &args[k];
  }
  return out;
}

FormatOptions options(const vams_ctx* ctx, char radix = 'd') {
  FormatOptions fo;
  fo.radix = radix ? radix : 'd';
  fo.hierName = ctx->hierName;
  fo.libraryCell = ctx->libraryCell;
  return fo;
}

void reportIssues(vams_ctx* ctx, std::string_view task, const std::vector<FormatIssue>& issues) {
  for (const FormatIssue& fi : issues) {
    std::string what;
    switch (fi.kind) {
      case FormatIssue::MissingArgument:
        what = std::string("conversion `%") + fi.conversion + "` has no argument";
        break;
      case FormatIssue::ExtraArgument: what = "more arguments than the format string has conversions"; break;
      case FormatIssue::UnknownConversion: what = std::string("`%") + fi.conversion + "` is not a conversion"; break;
      case FormatIssue::TypeMismatch:
        what = std::string("conversion `%") + fi.conversion + "` does not match the type of its argument";
        break;
    }
    ctx->messages.push_back(std::string(task) + ": " + what);
  }
}

// "$displayb", "$fstrobe": the task a display call is, for messages.
std::string displayName(uint32_t what, bool file) {
  static constexpr std::string_view kVariants[] = {"display", "write", "strobe", "monitor", "debug"};
  uint32_t variant = what & 0xff;
  char radix = static_cast<char>(what >> 8 & 0xff);
  std::string name = file ? "$f" : "$";
  name += variant < std::size(kVariants) ? kVariants[variant] : kVariants[0];
  if (radix && radix != 'd') name += radix;
  return name;
}

std::string where(const vams_ctx* ctx) {
  const std::string at = std::isnan(ctx->reportTime) ? ctx->reportAt : vams::timeText(ctx->reportTime);
  return at.empty() ? at : " (at " + at + ")";
}

const ScanItem* scanned(const vams_ctx* ctx, uint32_t index) {
  return index < ctx->scanned.size() ? &ctx->scanned[index] : nullptr;
}

}  // namespace

bool vams::sim::monitorChanged(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs, uint32_t first) {
  uint32_t site = what >> 16;
  if ((what & 0xff) != VAMS_MONITOR || site == 0) return true;
  std::string key;
  for (uint32_t k = first; k < nargs; ++k) {
    const vams_arg& a = args[k];
    if (a.flags & VAMS_ARG_TIME) continue;
    char buf[64];
    if (a.kind == VAMS_ARG_STRING)
      key.append(a.string.ptr, a.string.len);
    else if (a.kind == VAMS_ARG_INTEGER)
      key += std::to_string(a.integer);
    else if (a.kind == VAMS_ARG_REAL)
      key.append(buf, static_cast<size_t>(std::snprintf(buf, sizeof buf, "%.17g", printable(a.real))));
    key += '\x1f';
  }
  for (auto& [s, last] : ctx->files.monitors)
    if (s == site) {
      if (last == key) return false;
      last = key;
      return true;
    }
  ctx->files.monitors.emplace_back(site, key);
  return true;
}

std::string vams::sim::displayLine(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs, uint32_t first) {
  std::vector<FormatIssue> issues;
  std::string line;
  vams::formatDisplay(formatArgs(args, nargs, first), options(ctx, static_cast<char>(what >> 8 & 0xff)), line, &issues);
  if ((what & 0xff) != VAMS_WRITE) line += '\n';
  reportIssues(ctx, displayName(what, first > 0), issues);
  return line;
}

extern "C" {

// ---- tasks ----------------------------------------------------------------------------------------------

// $display, $write, $strobe, $monitor, $debug (LRM 9.4). $display prints when it is
// executed, $strobe at the end of the evaluation, $write adds no newline; $debug output
// is kept apart because it is wanted for every iteration, not only the accepted one.
// A display call's line depends on its arguments and on the context's names alone. The same call of the
// evaluation before with the same arguments has made it already.
static bool sameCall(const vams_ctx::Shown& s, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (s.what != what || s.args.size() != nargs) return false;
  const char* text = s.strings.data();
  for (uint32_t k = 0; k < nargs; ++k) {
    const vams_arg &a = args[k], &b = s.args[k];
    if (a.kind != b.kind || a.flags != b.flags || a.bits != b.bits) return false;
    if (a.kind == VAMS_ARG_STRING) {
      if (a.string.len != b.string.len || (a.string.len != 0 && std::memcmp(a.string.ptr, text, a.string.len) != 0))
        return false;
      text += a.string.len;
    } else if (std::bit_cast<uint64_t>(a.real) != std::bit_cast<uint64_t>(b.real) ||
               (a.kind == VAMS_ARG_INTEGER && a.integer != b.integer)) {
      return false;
    }
  }
  return true;
}

void vams_sys_display(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if ((what & 0xff) == VAMS_MONITOR && !monitorChanged(ctx, what, args, nargs, 0)) return;
  // reported with the strobes
  if ((what & 0xff) == VAMS_MONITOR && (what >> 16) != 0) what = (what & 0xff00) | VAMS_STROBE;
  const uint32_t site = std::exchange(ctx->shownSite, 0u);
  uint32_t variant = what & 0xff;
  std::string& to = variant == VAMS_DEBUG ? ctx->debugText : variant == VAMS_STROBE ? ctx->strobeText : ctx->text;
  constexpr size_t kShown = 64;  // more calls in one evaluation (a loop that prints) are formatted each time
  const size_t at = ctx->shownCount < kShown ? ctx->shownCount++ : kShown;
  if (at < ctx->shown.size() && sameCall(ctx->shown[at], what, args, nargs)) {
    to += ctx->shown[at].line;
    ctx->shown[at].site = site;
    return;
  }
  const size_t messages = ctx->messages.size();
  std::string line = displayLine(ctx, what, args, nargs, 0);
  const bool clean = ctx->messages.size() == messages;
  to += line;
  if (at == kShown) return;
  if (ctx->shown.size() <= at) ctx->shown.resize(at + 1);
  vams_ctx::Shown& s = ctx->shown[at];
  s.what = clean ? what : ~0u;  // one with something to report is made, and reported, again
  s.site = clean ? site : 0;
  s.args.assign(args, args + nargs);
  s.strings.clear();
  for (uint32_t k = 0; k < nargs; ++k)
    if (args[k].kind == VAMS_ARG_STRING)
      s.strings.append(args[k].string.ptr ? args[k].string.ptr : "", args[k].string.len);
  s.line = std::move(line);
}

void vams_ctx_line(vams_ctx* ctx, uint32_t variant, const char* text, uint32_t length) {
  (variant == VAMS_STROBE ? ctx->strobeText : ctx->text).append(text, length);
}

void vams_ctx_new_card(vams_ctx* ctx) {
  for (vams_ctx::Shown& s : ctx->shown) s.site = 0;
}
int vams_ctx_again(vams_ctx* ctx, uint32_t variant, uint32_t site) {
  const size_t at = ctx->shownCount;
  if (at < ctx->shown.size() && ctx->shown[at].site == site) {
    ++ctx->shownCount;
    vams_ctx_line(ctx, variant, ctx->shown[at].line.data(), static_cast<uint32_t>(ctx->shown[at].line.size()));
    return 1;
  }
  ctx->shownSite = site;
  return 0;
}

void vams_sys_initial_task(vams_ctx* ctx, vams_sys_task_fn* fn, uint32_t what, const vams_arg* args, uint32_t nargs) {
  std::string at = std::move(ctx->reportAt);
  const double time = std::exchange(ctx->reportTime, NAN);
  ctx->reportAt = "initialization";
  uint32_t errors = ctx->errors;
  fn(ctx, what, args, nargs);
  ctx->reportAt = std::move(at);
  ctx->reportTime = time;
  if (ctx->finish || ctx->stop || ctx->fatal) ctx->initialStop = true;
  if (ctx->errors != errors) ctx->initialError = true;
}

int vams_sys_domain_error(vams_ctx* ctx, uint32_t fn, double x, double y) {
  if (std::isnan(x) || std::isnan(y)) return 0;
  if (fn == VAMS_DOMAIN_UNKNOWN) {  // decided when the point is accepted
    if (y != 0.0) ctx->unknownRead = true;
    return 0;
  }
  const char* bad = nullptr;
  switch (fn) {
    case VAMS_DOMAIN_SQRT: bad = x < 0.0 ? "sqrt of a negative number" : nullptr; break;
    case VAMS_DOMAIN_LN:
    case VAMS_DOMAIN_LOG: bad = x <= 0.0 ? "the logarithm of a number that is not positive" : nullptr; break;
    case VAMS_DOMAIN_LN1P: bad = x <= -1.0 ? "ln1p of a number at or below -1" : nullptr; break;
    case VAMS_DOMAIN_POW:
      bad = (x < 0.0 && y != std::trunc(y)) || (x == 0.0 && y < 0.0)
                ? "pow outside its domain (a negative base with a fractional exponent, or 0 to a negative power)"
                : nullptr;
      break;
    case VAMS_DOMAIN_ASIN:
    case VAMS_DOMAIN_ACOS: bad = std::fabs(x) > 1.0 ? "asin or acos of a number outside [-1, 1]" : nullptr; break;
    case VAMS_DOMAIN_ACOSH: bad = x < 1.0 ? "acosh of a number below 1" : nullptr; break;
    case VAMS_DOMAIN_ATANH: bad = std::fabs(x) >= 1.0 ? "atanh of a number outside (-1, 1)" : nullptr; break;
    case VAMS_DOMAIN_MOD: bad = y == 0.0 ? "a modulus by zero" : nullptr; break;
    default: break;
  }
  if (!bad) return 0;
  if (ctx->failure.empty())
    ctx->outsideDomain = true,
    ctx->failure = std::string(bad) + (fn == VAMS_DOMAIN_MOD ? " (LRM 4.2.4)" : " (LRM 4.3.2)");
  return 1;
}

// $info, $warning, $error, $fatal (LRM 9.7.3): a line with the severity, the message and where the run is.
void vams_sys_severity(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  static constexpr std::string_view kNames[] = {"info", "warning", "error", "fatal"};
  std::string_view name = kNames[what < std::size(kNames) ? what : 0];
  // $fatal's first argument is its finish number, not part of the message.
  std::vector<FormatArg> fa = formatArgs(args, nargs, what == VAMS_FATAL && nargs > 0 ? 1 : 0);
  std::vector<FormatIssue> issues;
  std::string line = std::string(name) + ": ";
  vams::formatDisplay(fa, options(ctx), line, &issues);
  ctx->text += line + where(ctx) + "\n";
  if (what == VAMS_FATAL) {
    ctx->fatal = true;
    ctx->fatalCode = number(args, nargs, 0, 1.0) == 2.0 ? 2 : 1;
    ctx->fatalText = line + where(ctx) + "\n";
  }
  if (what == VAMS_ERROR) ++ctx->errors;
  reportIssues(ctx, "$" + std::string(name), issues);
}

// $finish, $stop (LRM 9.7.1, 9.7.2). The argument is what to print (table 9-25): 0
// nothing, 1 (the default) the time and the location, 2 statistics as well.
void vams_sys_control(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  (what == VAMS_STOP ? ctx->stop : ctx->finish) = true;
  double level = number(args, nargs, 0, 1.0);
  if (level >= 1.0)
    ctx->text +=
        std::string(what == VAMS_STOP ? "$stop" : "$finish") + " called in `" + ctx->hierName + "`" + where(ctx) + "\n";
}

// $discontinuity, $bound_step (LRM 9.17.1, 9.17.2): advice to the solver, recorded for the caller. A bound of 0 is the
// solver's shortest step.
void vams_sys_solver(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (what == VAMS_DISCONTINUITY) {
    ctx->discontinuity = true;
    // A negative degree (converted to an integer: -1.0 is -1) says that this iterate is
    // not a solution yet: the solver iterates again (LRM 9.17.1, with $limit).
    if (nargs > 0 && std::round(number(args, nargs, 0, 0.0)) < 0.0) ctx->veto = true;
  } else if (what == VAMS_BOUND_STEP) {
    double bound = number(args, nargs, 0, INFINITY);
    if (bound >= 0.0 && bound < ctx->boundStep) ctx->boundStep = bound;
  }
}

// ---- functions --------------------------------------------------------------------------------------------

// $sformat(target, format, operands...) is called with (format, operands...): only the
// first argument is a format (LRM 9.5.3).
vams_str vams_sys_sformat(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::vector<FormatArg> fa = formatArgs(args, nargs);
  std::vector<FormatIssue> issues;
  std::string out;
  if (!fa.empty()) vams::formatString(fa[0].s, std::span<const FormatArg>(fa).subspan(1), options(ctx), out, &issues);
  reportIssues(ctx, "$sformat", issues);
  std::erase(out, '\0');  // what is stored in a string variable holds no NUL (padding came first)
  return ctx->intern(out);
}

vams_str vams_sys_str_repeat(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::string out;
  if (nargs >= 2 && args[0].kind == VAMS_ARG_STRING) {
    int64_t n = args[1].kind == VAMS_ARG_INTEGER ? args[1].integer : static_cast<int64_t>(args[1].real);
    std::string_view s(args[0].string.ptr, args[0].string.len);
    for (int64_t k = 0; k < n && out.size() < (size_t(1) << 28); ++k) out += s;
  }
  return ctx->intern(out);
}

vams_str vams_sys_swrite(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::vector<FormatArg> fa = formatArgs(args, nargs);
  std::vector<FormatIssue> issues;
  std::string out;
  vams::formatDisplay(fa, options(ctx), out, &issues);
  reportIssues(ctx, "$swrite", issues);
  std::erase(out, '\0');
  return ctx->intern(out);
}

double vams_sys_sscanf(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  bool ended = false;
  ctx->scanned = vams::scanFormat(text(args, nargs, 0), text(args, nargs, 1), nullptr, ctx->hierName, true, &ended);
  return ended ? -1.0 : static_cast<double>(ctx->scanned.size());  // EOF (LRM 9.5.4.2)
}

// $test$plusargs("name") / $value$plusargs("name%d", var) (LRM 9.12, IEEE 1364 17.10):
// the plusargs are the simulation parameter string "$plusargs" (one per line, without
// the `+`), which a runner publishes with the others.
namespace {
std::vector<std::string_view> plusargs(vams_ctx* ctx) {
  std::vector<std::string_view> out;
  for (const auto& [key, value] : ctx->simparamStrings)
    if (key == "$plusargs") {
      std::string_view all = value;
      while (!all.empty()) {
        size_t nl = all.find('\n');
        std::string_view one = all.substr(0, nl);
        if (!one.empty() && one[0] == '+') one.remove_prefix(1);
        out.push_back(one);
        if (nl == std::string_view::npos) break;
        all.remove_prefix(nl + 1);
      }
    }
  return out;
}
}  // namespace

double vams_sys_test_plusargs(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::string_view want = text(args, nargs, 0);
  for (std::string_view p : plusargs(ctx))
    if (p.starts_with(want)) return 1.0;
  return 0.0;
}

double vams_sys_value_plusargs(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::string_view fmt = text(args, nargs, 0);
  ctx->scanned.clear();
  size_t pct = fmt.find('%');
  if (pct == std::string_view::npos) return 0.0;
  std::string_view prefix = fmt.substr(0, pct), conv = fmt.substr(pct);
  for (std::string_view p : plusargs(ctx)) {
    if (!p.starts_with(prefix)) continue;
    std::string_view rest = p.substr(prefix.size());
    ctx->scanned = vams::scanFormat(rest, conv);
    if (ctx->scanned.empty()) {  // nothing to convert (`+empty=`): a zero, or the empty string
      ScanItem item;
      char c = conv.size() > 1 ? static_cast<char>(std::tolower(static_cast<unsigned char>(conv.back()))) : 'd';
      item.kind = c == 's' ? ScanItem::String : (c == 'e' || c == 'f' || c == 'g') ? ScanItem::Real : ScanItem::Integer;
      ctx->scanned.assign(1, item);
    }
    return 1.0;
  }
  return 0.0;
}

// $simparam("name" [, default]) (LRM 9.15). "iteration" is the step's.
double vams_sys_simparam(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::string_view name = text(args, nargs, 0);
  if (name == "iteration") return static_cast<double>(ctx->step.iteration);
  for (const auto& [key, value] : ctx->simparams)
    if (key == name) return value;
  if (nargs > 1) return number(args, nargs, 1, 0.0);
  ctx->failure =
      "$simparam: the simulator has no parameter \"" + std::string(name) + "\" and the call gives no default";
  return 0.0;
}

// $simparam$str("name"). "analysis_type" is the step's; "analysis_name" the name the
// simulator gave the analysis, or its type.
vams_str vams_sys_simparam_str(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  static constexpr std::string_view kKinds[] = {"static", "ic", "nodeset", "dc", "tran", "ac", "noise", "ac"};
  std::string_view name = text(args, nargs, 0);
  std::string_view kind = kKinds[ctx->step.analysis < std::size(kKinds) ? ctx->step.analysis : 0];
  if (name == "analysis_type") return ctx->intern(kind);
  if (name == "analysis_name")
    return ctx->intern(ctx->analysisName.empty() ? kind : std::string_view(ctx->analysisName));
  for (const auto& [key, value] : ctx->simparamStrings)
    if (key == name) return ctx->intern(value);
  ctx->failure = "$simparam$str: the simulator has no string parameter \"" + std::string(name) + "\"";
  return ctx->intern("");
}

// ---- scan items ---------------------------------------------------------------------------------------------
double vams_sys_scan_real(vams_ctx* ctx, uint32_t index) {
  const ScanItem* it = scanned(ctx, index);
  if (!it) return 0.0;
  return it->kind == ScanItem::Real ? it->r : it->kind == ScanItem::Integer ? static_cast<double>(it->i) : 0.0;
}

int64_t vams_sys_scan_integer(vams_ctx* ctx, uint32_t index) {
  const ScanItem* it = scanned(ctx, index);
  if (!it) return 0;
  return it->kind == ScanItem::Real      ? static_cast<int64_t>(std::llround(it->r))
         : it->kind == ScanItem::Integer ? it->i
                                         : 0;
}

vams_str vams_sys_scan_string(vams_ctx* ctx, uint32_t index) {
  const ScanItem* it = scanned(ctx, index);
  if (!it) return ctx->intern("");
  return ctx->intern(it->kind == ScanItem::String ? it->s
                     : it->kind == ScanItem::Real ? std::to_string(it->r)
                                                  : std::to_string(it->i));
}

}  // extern "C"
