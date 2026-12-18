// The system tasks and the system functions with an effect of runtime/vams_sim.h, and
// the context they act on (vams/sim/context.h): the text a model prints, its files, its
// random sequence, what it asks of the simulator.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/format.h"

using vams::FormatArg;
using vams::FormatIssue;
using vams::FormatOptions;
using vams::ScanItem;
using vams::view;

vams_str vams_ctx::intern(std::string_view text) {
  for (const std::string& s : strings)
    if (s == text) return vams_str{s.data(), s.size()};
  strings.emplace_back(text);
  return vams_str{strings.back().data(), strings.back().size()};
}

namespace {

constexpr int64_t kStdout = static_cast<int32_t>(0x80000001u), kStderr = static_cast<int32_t>(0x80000002u);

FormatArg formatArg(const vams_arg& a) {
  switch (static_cast<vams_arg_kind>(a.kind)) {
    case VAMS_ARG_NULL: return FormatArg::null();
    case VAMS_ARG_STRING: return FormatArg::string(view(a.string), (a.flags & VAMS_ARG_LITERAL) != 0);
    case VAMS_ARG_INTEGER: return FormatArg::integer(a.integer, static_cast<uint16_t>(a.bits ? a.bits : 32), (a.flags & VAMS_ARG_SIGNED) != 0);
    case VAMS_ARG_REAL: break;
  }
  return FormatArg::real(a.real);
}

std::vector<FormatArg> formatArgs(const vams_arg* args, uint32_t nargs, uint32_t from = 0) {
  std::vector<FormatArg> out;
  for (uint32_t k = from; k < nargs; ++k) out.push_back(formatArg(args[k]));
  return out;
}

double number(const vams_arg* args, uint32_t nargs, uint32_t k, double fallback) {
  if (k >= nargs) return fallback;
  switch (static_cast<vams_arg_kind>(args[k].kind)) {
    case VAMS_ARG_REAL: return args[k].real;
    case VAMS_ARG_INTEGER: return static_cast<double>(args[k].integer);
    case VAMS_ARG_STRING:
    case VAMS_ARG_NULL: break;
  }
  return fallback;
}
std::string_view text(const vams_arg* args, uint32_t nargs, uint32_t k) {
  return k < nargs && args[k].kind == VAMS_ARG_STRING ? view(args[k].string) : std::string_view();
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
      case FormatIssue::MissingArgument: what = std::string("conversion `%") + fi.conversion + "` has no argument"; break;
      case FormatIssue::ExtraArgument: what = "more arguments than the format string has conversions"; break;
      case FormatIssue::UnknownConversion: what = std::string("`%") + fi.conversion + "` is not a conversion"; break;
      case FormatIssue::TypeMismatch: what = std::string("conversion `%") + fi.conversion + "` does not match the type of its argument"; break;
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

std::string where(const vams_ctx* ctx) { return ctx->reportAt.empty() ? std::string() : " (at " + ctx->reportAt + ")"; }

// ---- files ---------------------------------------------------------------------------------------
std::string* fileContent(vams_ctx* ctx, const std::string& path, bool create) {
  for (auto& [name, bytes] : ctx->files.content)
    if (name == path) return &bytes;
  std::string bytes;
  bool onDisk = false;
  if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) bytes.append(buf, n);
    std::fclose(f);
    onDisk = true;
  }
  if (!onDisk && !create) return nullptr;
  ctx->files.content.emplace_back(path, std::move(bytes));
  return &ctx->files.content.back().second;
}

// A descriptor is a 32-bit pattern: 32'h8000_0003 and the negative integer it is as an `integer` are the same file.
int64_t descriptor(int64_t fd) { return fd > INT32_MAX && fd <= UINT32_MAX ? static_cast<int32_t>(static_cast<uint32_t>(fd)) : fd; }
int64_t descriptor(const vams_arg* args, uint32_t nargs) { return descriptor(static_cast<int64_t>(number(args, nargs, 0, 0.0))); }

vams_files::Open* openFile(vams_ctx* ctx, int64_t fd) {
  fd = descriptor(fd);
  for (auto& [key, o] : ctx->files.open)
    if (key == fd) return &o;
  return nullptr;
}

void markDirty(vams_ctx* ctx, const std::string& path) {
  for (const std::string& d : ctx->files.dirty)
    if (d == path) return;
  ctx->files.dirty.push_back(path);
}

// A multichannel descriptor (no bit 31) names every channel whose bit is set; bit 0 is the transcript.
void fileWrite(vams_ctx* ctx, int64_t fd, const std::string& line, bool atEnd) {
  auto one = [&](int64_t key) {
    if (key == kStdout || key == kStderr || key == 1) {
      (atEnd ? ctx->strobeText : ctx->text) += line;
      return;
    }
    vams_files::Open* o = openFile(ctx, key);
    if (!o || !o->write) return;
    std::string* bytes = fileContent(ctx, o->path, true);
    if (o->append) o->pos = bytes->size();   // "a": every write goes to the end (LRM 9.5.1, C's append mode)
    if (o->pos > bytes->size()) o->pos = bytes->size();
    bytes->replace(o->pos, std::min(line.size(), bytes->size() - o->pos), line);
    o->pos += line.size();
    markDirty(ctx, o->path);
  };
  fd = descriptor(fd);
  if (fd < 0) return one(fd);
  for (int bit = 0; bit < 31; ++bit)
    if (fd >> bit & 1) one(int64_t(1) << bit);
}

uint32_t nextRandom(vams_ctx* ctx) {
  uint64_t& x = ctx->files.randomState;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return static_cast<uint32_t>(x >> 16);
}

const ScanItem* scanned(const vams_ctx* ctx, uint32_t index) { return index < ctx->scanned.size() ? &ctx->scanned[index] : nullptr; }

}  // namespace

extern "C" {

// ---- the context -------------------------------------------------------------------------------------
vams_ctx* vams_ctx_new(void) { return new vams_ctx(); }
void vams_ctx_free(vams_ctx* ctx) { delete ctx; }

void vams_ctx_reset(vams_ctx* ctx) {
  ctx->filesAccepted = vams_files{};
  ctx->files = vams_files{};
  ctx->scanned.clear();
  ctx->text.clear();
  ctx->strobeText.clear();
  ctx->debugText.clear();
  ctx->messages.clear();
  ctx->finish = ctx->stop = ctx->fatal = ctx->discontinuity = ctx->veto = false;
  ctx->errors = 0;
  ctx->boundStep = INFINITY;
  ctx->failure.clear();
}

void vams_ctx_begin(vams_ctx* ctx, const vams_step* step) {
  ctx->step = *step;
  ctx->initialStop = ctx->initialError = false;
  ctx->files = ctx->filesAccepted;
  ctx->text.clear();
  ctx->strobeText.clear();
  ctx->debugText.clear();
  ctx->messages.clear();
  ctx->finish = ctx->stop = ctx->fatal = ctx->discontinuity = ctx->veto = false;
  ctx->errors = 0;
  ctx->boundStep = INFINITY;
  ctx->failure.clear();
}

void vams_ctx_end(vams_ctx* ctx) {
  // LRM 9.7.1, 9.7.3: after $finish, $stop, $fatal or $error in an analog initial block no
  // simulation follows: the analog block's strobes of this evaluation are dropped, and an
  // $error ends the run as a failure.
  if (ctx->initialStop || ctx->initialError) ctx->strobeText.clear();
  if (ctx->initialError && !ctx->finish && !ctx->stop) ctx->fatal = true;
  ctx->text += ctx->strobeText;
  ctx->strobeText.clear();
}

void vams_ctx_accept(vams_ctx* ctx) {
  for (const std::string& path : ctx->files.dirty)
    for (const auto& [name, bytes] : ctx->files.content)
      if (name == path)
        if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
          std::fwrite(bytes.data(), 1, bytes.size(), f);
          std::fclose(f);
        }
  ctx->files.dirty.clear();
  for (const std::string& path : ctx->files.truncated)
    if (std::find(ctx->truncatedInRun.begin(), ctx->truncatedInRun.end(), path) == ctx->truncatedInRun.end()) ctx->truncatedInRun.push_back(path);
  ctx->files.truncated.clear();
  ctx->filesAccepted = ctx->files;
}

void vams_ctx_set_names(vams_ctx* ctx, vams_str hier_name, vams_str library_cell) {
  ctx->hierName = view(hier_name);
  ctx->libraryCell = view(library_cell);
}
void vams_ctx_set_report_at(vams_ctx* ctx, vams_str at) { ctx->reportAt = view(at); }
void vams_ctx_set_analysis_name(vams_ctx* ctx, vams_str name) { ctx->analysisName = view(name); }
void vams_ctx_clear_simparams(vams_ctx* ctx) {
  ctx->simparams.clear();
  ctx->simparamStrings.clear();
}
void vams_ctx_set_simparam(vams_ctx* ctx, vams_str name, double value) {
  for (auto& [key, v] : ctx->simparams)
    if (key == view(name)) {
      v = value;
      return;
    }
  ctx->simparams.emplace_back(std::string(view(name)), value);
}
void vams_ctx_set_simparam_str(vams_ctx* ctx, vams_str name, vams_str value) {
  for (auto& [key, v] : ctx->simparamStrings)
    if (key == view(name)) {
      v = view(value);
      return;
    }
  ctx->simparamStrings.emplace_back(std::string(view(name)), std::string(view(value)));
}

vams_outcome vams_ctx_outcome(const vams_ctx* ctx) {
  vams_outcome o{};
  o.finish = ctx->finish;
  o.stop = ctx->stop;
  o.fatal = ctx->fatal;
  o.discontinuity = ctx->discontinuity;
  o.veto = ctx->veto;
  o.errors = ctx->errors;
  o.bound_step = ctx->boundStep;
  return o;
}
vams_str vams_ctx_text(const vams_ctx* ctx) { return vams::str(ctx->text); }
vams_str vams_ctx_debug_text(const vams_ctx* ctx) { return vams::str(ctx->debugText); }
vams_str vams_ctx_failure(const vams_ctx* ctx) { return vams::str(ctx->failure); }
uint32_t vams_ctx_message_count(const vams_ctx* ctx) { return static_cast<uint32_t>(ctx->messages.size()); }
vams_str vams_ctx_message(const vams_ctx* ctx, uint32_t index) { return index < ctx->messages.size() ? vams::str(ctx->messages[index]) : vams_str{nullptr, 0}; }

// ---- tasks ----------------------------------------------------------------------------------------------

// $display, $write, $strobe, $monitor, $debug (LRM 9.4). $display prints when it is
// executed, $strobe at the end of the evaluation, $write adds no newline; $debug output
// is kept apart because it is wanted for every iteration, not only the accepted one.
// A $monitor check (a site number in `what`): true if the arguments other than times
// differ from what the site reported last; that is then remembered (LRM 9.4.1).
static bool monitorChanged(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs, uint32_t first) {
  uint32_t site = what >> 16;
  if ((what & 0xff) != VAMS_MONITOR || site == 0) return true;
  std::string key;
  for (uint32_t k = first; k < nargs; ++k) {
    const vams_arg& a = args[k];
    if (a.flags & VAMS_ARG_TIME) continue;
    char buf[64];
    if (a.kind == VAMS_ARG_STRING) key.append(a.string.ptr, a.string.len);
    else if (a.kind == VAMS_ARG_INTEGER) key += std::to_string(a.integer);
    else if (a.kind == VAMS_ARG_REAL) key.append(buf, static_cast<size_t>(std::snprintf(buf, sizeof buf, "%.17g", a.real)));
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

void vams_sys_display(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (!monitorChanged(ctx, what, args, nargs, 0)) return;
  if ((what & 0xff) == VAMS_MONITOR && (what >> 16) != 0) what = (what & 0xff00) | VAMS_STROBE;   // reported with the strobes
  uint32_t variant = what & 0xff;
  std::vector<FormatArg> fa = formatArgs(args, nargs);
  std::vector<FormatIssue> issues;
  std::string line;
  vams::formatDisplay(fa, options(ctx, static_cast<char>(what >> 8 & 0xff)), line, &issues);
  if (variant != VAMS_WRITE) line += '\n';
  if (variant == VAMS_DEBUG) ctx->debugText += line;
  else if (variant == VAMS_STROBE) ctx->strobeText += line;
  else ctx->text += line;
  reportIssues(ctx, displayName(what, false), issues);
}

// $fdisplay, $fwrite, $fstrobe, $fmonitor, $fdebug: the same text, to the file(s) the descriptor names (LRM 9.5.2).
void vams_sys_fdisplay(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (!monitorChanged(ctx, what, args, nargs, 1)) return;
  uint32_t variant = what & 0xff;
  std::vector<FormatArg> fa = formatArgs(args, nargs, 1);
  std::vector<FormatIssue> issues;
  std::string line;
  vams::formatDisplay(fa, options(ctx, static_cast<char>(what >> 8 & 0xff)), line, &issues);
  if (variant != VAMS_WRITE) line += '\n';
  if (nargs > 0) fileWrite(ctx, descriptor(args, nargs), line, variant == VAMS_STROBE);
  reportIssues(ctx, displayName(what, true), issues);
}

void vams_sys_initial_task(vams_ctx* ctx, vams_sys_task_fn* fn, uint32_t what, const vams_arg* args, uint32_t nargs) {
  std::string at = std::move(ctx->reportAt);
  ctx->reportAt = "initialization";
  uint32_t errors = ctx->errors;
  fn(ctx, what, args, nargs);
  ctx->reportAt = std::move(at);
  if (ctx->finish || ctx->stop || ctx->fatal) ctx->initialStop = true;
  if (ctx->errors != errors) ctx->initialError = true;
}

int vams_sys_domain_error(vams_ctx* ctx, uint32_t fn, double x, double y) {
  if (std::isnan(x) || std::isnan(y)) return 0;
  const char* bad = nullptr;
  switch (fn) {
    case VAMS_DOMAIN_SQRT: bad = x < 0.0 ? "sqrt of a negative number" : nullptr; break;
    case VAMS_DOMAIN_LN:
    case VAMS_DOMAIN_LOG: bad = x <= 0.0 ? "the logarithm of a number that is not positive" : nullptr; break;
    case VAMS_DOMAIN_LN1P: bad = x <= -1.0 ? "ln1p of a number at or below -1" : nullptr; break;
    case VAMS_DOMAIN_POW: bad = (x < 0.0 && y != std::trunc(y)) || (x == 0.0 && y < 0.0) ? "pow outside its domain (a negative base with a fractional exponent, or 0 to a negative power)" : nullptr; break;
    case VAMS_DOMAIN_ASIN:
    case VAMS_DOMAIN_ACOS: bad = std::fabs(x) > 1.0 ? "asin or acos of a number outside [-1, 1]" : nullptr; break;
    case VAMS_DOMAIN_ACOSH: bad = x < 1.0 ? "acosh of a number below 1" : nullptr; break;
    case VAMS_DOMAIN_ATANH: bad = std::fabs(x) >= 1.0 ? "atanh of a number outside (-1, 1)" : nullptr; break;
    case VAMS_DOMAIN_MOD: bad = y == 0.0 ? "a modulus by zero" : nullptr; break;
    default: break;
  }
  if (!bad) return 0;
  if (ctx->failure.empty()) ctx->failure = std::string(bad) + (fn == VAMS_DOMAIN_MOD ? " (LRM 4.2.4)" : " (LRM 4.3.2)");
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
  if (what == VAMS_FATAL) ctx->fatal = true;
  if (what == VAMS_ERROR) ++ctx->errors;
  reportIssues(ctx, "$" + std::string(name), issues);
}

// $finish, $stop (LRM 9.7.1, 9.7.2). The argument is what to print (table 9-25): 0
// nothing, 1 (the default) the time and the location, 2 statistics as well.
void vams_sys_control(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  (what == VAMS_STOP ? ctx->stop : ctx->finish) = true;
  double level = number(args, nargs, 0, 1.0);
  if (level >= 1.0) ctx->text += std::string(what == VAMS_STOP ? "$stop" : "$finish") + " called in `" + ctx->hierName + "`" + where(ctx) + "\n";
}

// $fclose, $fflush (LRM 9.5.1, 9.5.6). Content reaches the disk when the point is accepted, so a flush has nothing to do.
void vams_sys_file(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (what != VAMS_FCLOSE || nargs == 0) return;
  int64_t fd = descriptor(args, nargs);
  std::erase_if(ctx->files.open, [&](const auto& o) { return o.first == fd; });
}

// $discontinuity, $bound_step (LRM 9.17.1, 9.17.2): advice to a solver that chooses its
// own step. It is recorded for the caller; the reference runner has a fixed grid.
void vams_sys_solver(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (what == VAMS_DISCONTINUITY) {
    ctx->discontinuity = true;
    // A negative degree (converted to an integer: -1.0 is -1) says that this iterate is
    // not a solution yet: the solver iterates again (LRM 9.17.1, with $limit).
    if (nargs > 0 && std::round(number(args, nargs, 0, 0.0)) < 0.0) ctx->veto = true;
  } else if (what == VAMS_BOUND_STEP) {
    double bound = number(args, nargs, 0, INFINITY);
    if (bound > 0.0 && bound < ctx->boundStep) ctx->boundStep = bound;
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
  return ctx->intern(out);
}

double vams_sys_sscanf(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned = vams::scanFormat(text(args, nargs, 0), text(args, nargs, 1));
  return static_cast<double>(ctx->scanned.size());
}

// $fopen(name) opens a multichannel descriptor for writing; $fopen(name, mode) a file
// descriptor (bit 31 set) with C's modes (LRM 9.5.1).
double vams_sys_fopen(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  bool hasMode = nargs > 1;
  std::string path(text(args, nargs, 0));
  std::string_view mode = hasMode ? text(args, nargs, 1) : std::string_view("w");
  vams_files::Open o;
  o.path = path;
  bool plus = mode.find('+') != std::string_view::npos;
  char kind = mode.empty() ? 'x' : mode[0];
  if (kind != 'r' && kind != 'w' && kind != 'a') return 0.0;
  std::string* bytes = fileContent(ctx, path, kind != 'r');
  if (!bytes) {   // "r" of a file that does not exist: $ferror(0, ...) reports it
    ctx->files.lastError = 2;
    return 0.0;
  }
  bool again = kind == 'w' && std::find(ctx->truncatedInRun.begin(), ctx->truncatedInRun.end(), path) != ctx->truncatedInRun.end();
  if (kind == 'w' && !again) {   // the first "w" of the run empties the file; a later one appends
    bytes->clear();
    markDirty(ctx, path);
    ctx->files.truncated.push_back(path);
  }
  if (again) kind = 'a';
  o.read = kind == 'r' || plus;
  o.write = kind != 'r' || plus;
  o.append = kind == 'a';
  o.pos = kind == 'a' ? bytes->size() : 0;
  // The lowest free descriptor or channel: closed ones are reused (LRM 9.5.1); channels
  // are bits 1..30 of a multichannel descriptor (bit 31 marks an fd), so a 31st fails.
  auto inUse = [&](int64_t fd) { return openFile(ctx, fd) != nullptr; };
  int64_t fd = 0;
  if (hasMode) {
    for (uint32_t k = 3; k < 0x7fffffffu && fd == 0; ++k)
      if (int64_t f = static_cast<int32_t>(0x80000000u | k); !inUse(f)) fd = f;
  } else {
    for (int bit = 1; bit < 31 && fd == 0; ++bit)
      if (!inUse(int64_t(1) << bit)) fd = int64_t(1) << bit;
    if (fd == 0) return 0.0;
  }
  ctx->files.open.emplace_back(fd, o);
  return static_cast<double>(fd);
}

// $fgets(str, fd): one line, its newline included; 0 at the end of the file (LRM 9.5.4.1).
double vams_sys_fgets(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  if (o && !o->read) {   // a descriptor opened for writing only (LRM 9.5.4.1, 9.5.7)
    o->error = 9;
    return 0.0;
  }
  std::string* bytes = o && o->read ? fileContent(ctx, o->path, false) : nullptr;
  if (!bytes || o->pos >= bytes->size()) {
    if (o) o->eof = true;
    return 0.0;
  }
  size_t nl = bytes->find('\n', o->pos);
  size_t end = nl == std::string::npos ? bytes->size() : nl + 1;
  ScanItem line;
  line.kind = ScanItem::String;
  line.s = bytes->substr(o->pos, end - o->pos);
  o->pos = end;
  if (nl == std::string::npos) o->eof = true;   // the read ran into the end of the file (C's fgets)
  double count = static_cast<double>(line.s.size());
  ctx->scanned.push_back(std::move(line));
  return count;
}

double vams_sys_fscanf(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  std::string* bytes = o && o->read ? fileContent(ctx, o->path, false) : nullptr;
  if (!bytes) return -1.0;
  size_t used = 0;
  ctx->scanned = vams::scanFormat(std::string_view(*bytes).substr(std::min(o->pos, bytes->size())), text(args, nargs, 1), &used);
  o->pos += used;
  if (ctx->scanned.empty()) {   // looking for a field consumes white space; the end of the input before any is EOF (9.5.4.2)
    while (o->pos < bytes->size() && std::isspace(static_cast<unsigned char>((*bytes)[o->pos]))) ++o->pos;
    if (o->pos >= bytes->size()) {
      o->eof = true;
      return -1.0;
    }
  }
  if (o->pos >= bytes->size()) o->eof = true;
  return static_cast<double>(ctx->scanned.size());
}

double vams_sys_feof(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  return o && o->eof ? 1.0 : 0.0;   // no descriptor: nothing was read, no end of file seen (9.5.8)
}

double vams_sys_ftell(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  return o ? static_cast<double>(o->pos) : -1.0;
}

double vams_sys_fseek(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  vams_files::Open* o = openFile(ctx, descriptor(args, nargs));
  std::string* bytes = o ? fileContent(ctx, o->path, false) : nullptr;
  if (!bytes) return -1.0;
  double offset = number(args, nargs, 1, 0.0), whence = number(args, nargs, 2, 0.0);
  double target = whence == 0.0 ? offset : whence == 1.0 ? static_cast<double>(o->pos) + offset : static_cast<double>(bytes->size()) + offset;
  if (target < 0.0 || (whence != 0.0 && whence != 1.0 && whence != 2.0)) return -1.0;
  o->pos = static_cast<size_t>(target);
  o->eof = false;
  return 0.0;
}

double vams_sys_rewind(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) { return vams_sys_fseek(ctx, args, std::min<uint32_t>(nargs, 1)); }

double vams_sys_ferror(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  ctx->scanned.clear();
  int64_t fd = descriptor(args, nargs);
  vams_files::Open* o = openFile(ctx, fd);
  int code = o ? o->error : fd == 0 && ctx->files.lastError ? ctx->files.lastError : 9;
  ScanItem message;
  message.kind = ScanItem::String;
  message.s = code == 0 ? "" : code == 2 ? "no such file or directory" : "bad file descriptor";
  ctx->scanned.push_back(std::move(message));
  return static_cast<double>(code);
}

// The random functions (LRM 9.13). With a seed argument (an integer, inout) the value is
// a function of the seed, which is advanced (69069 * seed + 1, 32 bits) and handed back
// as item 0 of the context's scan list for the caller to store in the seed variable.
// Without one they draw from the context's own sequence (xorshift64), restarted by
// vams_ctx_reset.
namespace {
struct Draw {
  vams_ctx* ctx;
  bool seeded = false;
  uint32_t seed = 0;
  uint32_t next() {
    if (!seeded) return nextRandom(ctx);
    seed = 69069u * seed + 1u;
    uint32_t v = seed;   // a second scrambling round so that close seeds give unrelated values
    v ^= v >> 16;
    v *= 0x45d9f3bu;
    v ^= v >> 16;
    return v;
  }
  double unit() { return (next() + 0.5) / 4294967296.0; }   // in (0, 1)
  ~Draw() {
    if (!seeded) return;
    ScanItem item;
    item.kind = ScanItem::Integer;
    item.i = static_cast<int32_t>(seed);
    ctx->scanned.assign(1, item);
  }
};
Draw draw(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d{ctx};
  if (nargs > 0 && args[0].kind == VAMS_ARG_INTEGER) {
    d.seeded = true;
    d.seed = static_cast<uint32_t>(args[0].integer);
  }
  return d;
}
}  // namespace

double vams_sys_random(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return static_cast<double>(static_cast<int32_t>(d.next()));
}

double vams_sys_rdist_uniform(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  double lo = number(args, nargs, 1, 0.0), hi = number(args, nargs, 2, 1.0);
  return lo + (hi - lo) * (d.next() / 4294967296.0);
}

double vams_sys_rdist_normal(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {   // Box-Muller
  Draw d = draw(ctx, args, nargs);
  double u1 = d.unit(), u2 = d.unit();
  return number(args, nargs, 1, 0.0) + number(args, nargs, 2, 1.0) * std::sqrt(-2.0 * std::log(u1)) * std::cos(6.283185307179586 * u2);
}

double vams_sys_rdist_exponential(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return -number(args, nargs, 1, 1.0) * std::log(d.unit());
}

// $simparam("name" [, default]) (LRM 9.15). "iteration" is the step's.
double vams_sys_simparam(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  std::string_view name = text(args, nargs, 0);
  if (name == "iteration") return static_cast<double>(ctx->step.iteration);
  for (const auto& [key, value] : ctx->simparams)
    if (key == name) return value;
  if (nargs > 1) return number(args, nargs, 1, 0.0);
  ctx->failure = "$simparam: the simulator has no parameter \"" + std::string(name) + "\" and the call gives no default";
  return 0.0;
}

// $simparam$str("name"). "analysis_type" is the step's; "analysis_name" the name the
// simulator gave the analysis, or its type.
vams_str vams_sys_simparam_str(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  static constexpr std::string_view kKinds[] = {"static", "ic", "nodeset", "dc", "tran", "ac", "noise"};
  std::string_view name = text(args, nargs, 0);
  std::string_view kind = kKinds[ctx->step.analysis < std::size(kKinds) ? ctx->step.analysis : 0];
  if (name == "analysis_type") return ctx->intern(kind);
  if (name == "analysis_name") return ctx->intern(ctx->analysisName.empty() ? kind : std::string_view(ctx->analysisName));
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
  return it->kind == ScanItem::Real ? static_cast<int64_t>(std::llround(it->r)) : it->kind == ScanItem::Integer ? it->i : 0;
}

vams_str vams_sys_scan_string(vams_ctx* ctx, uint32_t index) {
  const ScanItem* it = scanned(ctx, index);
  if (!it) return ctx->intern("");
  return ctx->intern(it->kind == ScanItem::String ? it->s : it->kind == ScanItem::Real ? std::to_string(it->r) : std::to_string(it->i));
}

}  // extern "C"
