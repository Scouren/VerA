// The system tasks and the system functions with an effect of runtime/vams_sim.h, and
// the context they act on (vams/sim/context.h): the text a model prints, its files, its
// random sequence, what it asks of the simulator.
#include <algorithm>
#include <cctype>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vams/sim/context.h"
#include "vams/sim/device.h"
#include "vams/sim/dist.h"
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
    case VAMS_ARG_INTEGER:
      return FormatArg::integer(a.integer, static_cast<uint16_t>(a.bits ? a.bits : 32),
                                (a.flags & VAMS_ARG_SIGNED) != 0);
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
  return ctx->reportAt.empty() ? std::string() : " (at " + ctx->reportAt + ")";
}

// ---- files ---------------------------------------------------------------------------------------
// The position after it. A write behind the end leaves a gap of zeros (LRM 9.5.5, C's fseek).
size_t put(std::string& bytes, size_t pos, std::string_view text) {
  if (pos > bytes.size() && !text.empty()) bytes.resize(pos, '\0');
  pos = std::min(pos, bytes.size());
  bytes.replace(pos, std::min(text.size(), bytes.size() - pos), text);
  return pos + text.size();
}
std::string* fileContent(vams_ctx* ctx, const std::string& path, bool create) {
  for (auto& [name, bytes] : ctx->files.content)
    if (name == path) return &bytes;
  std::string bytes;
  bool onDisk = false;
  if (ctx->shared) ctx->shared->sync();
  if (std::FILE* f = std::fopen(path.c_str(), "rb")) {
    char buf[4096];
    for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) bytes.append(buf, n);
    std::fclose(f);
    onDisk = true;
  }
  for (const vams_files::Op& op : ctx->files.log)  // what this point has done to it already
    if (op.path == path) {
      if (op.kind == vams_files::Op::Open) onDisk = true;
      if (op.empties) bytes.clear();
      if (op.kind == vams_files::Op::Write) put(bytes, op.append ? bytes.size() : op.pos, op.bytes);
    }
  if (!onDisk && !create) return nullptr;
  ctx->files.content.emplace_back(path, std::move(bytes));
  return &ctx->files.content.back().second;
}

// A descriptor is a 32-bit pattern: 32'h8000_0003 and the negative integer it is as an `integer` are the same file.
int64_t descriptor(int64_t fd) {
  return fd > INT32_MAX && fd <= UINT32_MAX ? static_cast<int32_t>(static_cast<uint32_t>(fd)) : fd;
}
int64_t descriptor(const vams_arg* args, uint32_t nargs) {
  return descriptor(static_cast<int64_t>(number(args, nargs, 0, 0.0)));
}

// $fclose(closing) closes `fd`: itself, or a channel of the multichannel descriptor.
bool closes(int64_t closing, int64_t fd) {
  return closing == fd || (closing > 0 && fd > 0 && (closing & fd));
}
vams_files::Open* openFile(vams_ctx* ctx, int64_t fd) {
  using Op = vams_files::Op;
  fd = descriptor(fd);
  auto at = std::ranges::find(ctx->files.open, fd, [](const auto& o) { return o.first; });
  if (at != ctx->files.open.end() && !at->second.stale) return &at->second;
  if (!ctx->shared) return nullptr;
  // As the table has it, and what this point has done with it already.
  for (const Op& op : ctx->files.log | std::views::reverse) {
    if (op.kind == Op::Open && op.fd == fd) break;
    if (op.kind == Op::Close && closes(op.fd, fd)) return nullptr;
  }
  vams::sim::FileTable::View v;
  ctx->shared->sync();
  if (fd == 0 || (fd > 0 && (fd & (fd - 1))) || !ctx->shared->view(static_cast<uint32_t>(fd), v)) return nullptr;
  if (at == ctx->files.open.end()) at = ctx->files.open.emplace(at, fd, vams_files::Open{});
  vams_files::Open& o = at->second;
  for (const Op& op : ctx->files.log)
    if (op.fd == fd)
      v.pos = op.kind == Op::Seek    ? op.pos
              : op.kind == Op::Write ? (op.append ? v.pos : op.pos) + op.bytes.size()
                                     : v.pos;
  o = vams_files::Open{v.path, v.pos, v.read, v.write, o.eof && o.pos == v.pos, v.append, false, o.error};
  return &o;
}
// The view's position has moved: the table's shall, too.
void moved(vams_ctx* ctx, int64_t fd, const vams_files::Open& o) {
  if (!ctx->shared) return;
  if (!ctx->files.log.empty() && ctx->files.log.back().kind == vams_files::Op::Seek &&
      ctx->files.log.back().fd == descriptor(fd))
    ctx->files.log.back().pos = o.pos;
  else
    ctx->files.log.push_back({vams_files::Op::Seek, descriptor(fd), o.pos});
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
    if (ctx->shared) {  // (the content only where something has read it)
      auto read = std::ranges::find(ctx->files.content, o->path, [](const auto& f) { return f.first; });
      ctx->files.log.push_back({vams_files::Op::Write, key, o->pos, o->path, line, o->append});
      o->pos = read == ctx->files.content.end() ? o->pos + line.size()
                                                : put(read->second, o->append ? read->second.size() : o->pos, line);
      return;
    }
    std::string* bytes = fileContent(ctx, o->path, true);
    o->pos = put(*bytes, o->append ? bytes->size() : o->pos,
                 line);  // "a": every write goes to the end (LRM 9.5.1, C's append mode)
    markDirty(ctx, o->path);
  };
  fd = descriptor(fd);
  if (fd < 0) return one(fd);
  for (int bit = 0; bit < 31; ++bit)
    if (fd >> bit & 1) one(int64_t(1) << bit);
}

uint32_t nextRandom(vams_ctx* ctx) {
  uint64_t& x = ctx->random;
  x ^= x << 13;
  x ^= x >> 7;
  x ^= x << 17;
  return static_cast<uint32_t>(x >> 16);
}

const ScanItem* scanned(const vams_ctx* ctx, uint32_t index) {
  return index < ctx->scanned.size() ? &ctx->scanned[index] : nullptr;
}

}  // namespace

void vams::keepFileOps(vams_ctx& ctx, std::span<const vams_files::Op> with) {
  for (vams_files::Op& op : entriesBeyond<vams_files::Op>(with, ctx.files.log)) {
    if (op.kind == vams_files::Op::Open) std::erase(ctx.reserved, static_cast<uint32_t>(op.fd));  // given out for good
    ctx.filesAccepted.log.push_back(std::move(op));
  }
}

void vams::takeOutcome(const vams_ctx& ctx, DeviceResult& r) {
  // (most evaluations print nothing)
  auto take = [](std::string& to, const std::string& from) {
    if (!from.empty())
      to = from;
    else
      to.clear();
  };
  take(r.text, ctx.text);
  take(r.debugText, ctx.debugText);
  r.messages.insert(r.messages.end(), ctx.messages.begin(), ctx.messages.end());
  r.finish = ctx.finish;
  r.initialFinish = ctx.initialStop;
  r.unknownRead = ctx.unknownRead;
  r.outsideDomain = ctx.outsideDomain && r.failure.empty();
  r.stop = ctx.stop;
  r.fatal = ctx.fatal;
  r.fatalCode = ctx.fatalCode;
  take(r.fatalText, ctx.fatalText);
  r.discontinuity = ctx.discontinuity;
  r.vetoed = ctx.veto;
  r.errors = ctx.errors;
  r.boundStep = ctx.boundStep;
  if (r.failure.empty()) r.failure = ctx.failure;
}

extern "C" {

// ---- the context -------------------------------------------------------------------------------------
vams_ctx* vams_ctx_new(void) {
  return new vams_ctx();
}
void vams_ctx_free(vams_ctx* ctx) {
  delete ctx;
}

static void clearOutcome(vams_ctx* ctx) {
  ctx->text.clear();
  ctx->strobeText.clear();
  ctx->debugText.clear();
  ctx->messages.clear();
  ctx->finish = ctx->stop = ctx->fatal = ctx->discontinuity = ctx->veto = false;
  ctx->fatalCode = 1;
  ctx->fatalText.clear();
  ctx->errors = 0;
  ctx->boundStep = INFINITY;
  ctx->failure.clear();
}

void vams_ctx_reset(vams_ctx* ctx) {
  // A "w" whose emptied file never reached the disk (an evaluation before the run) has not happened.
  for (const std::string& path : ctx->filesAccepted.dirty) std::erase(ctx->truncatedInRun, path);
  ctx->filesAccepted = vams_files{};
  ctx->files = vams_files{};
  ctx->reserved.clear();
  ctx->random = ctx->randomAccepted = vams_ctx::kRandomSeed;
  ctx->scanned.clear();
  clearOutcome(ctx);
}

static bool untouched(const vams_files& f) {
  return f.open.empty() && f.content.empty() && f.dirty.empty() && f.truncated.empty() && f.log.empty() &&
         f.monitors.empty();
}

void vams_ctx_begin(vams_ctx* ctx, const vams_step* step) {
  ctx->step = *step;
  ctx->initialStop = ctx->initialError = ctx->unknownRead = ctx->outsideDomain = false;
  if (!untouched(ctx->files) || !untouched(ctx->filesAccepted))
    ctx->files = ctx->filesAccepted;  // (a model that prints rarely has files)
  ctx->opens = 0;
  ctx->random = ctx->randomAccepted;
  ctx->shownCount = 0;
  clearOutcome(ctx);
}

void vams_ctx_quiet(vams_ctx* ctx, const vams_step* step, double bound) {
  const bool clean = ctx->text.empty() && ctx->strobeText.empty() && ctx->debugText.empty() && ctx->messages.empty() &&
                     ctx->fatalText.empty() && ctx->failure.empty() && untouched(ctx->files) &&
                     untouched(ctx->filesAccepted);
  if (!clean) {
    vams_ctx_begin(ctx, step);
  } else {  // the same without a look at anything that owns memory
    ctx->step = *step;
    ctx->random = ctx->randomAccepted;
    ctx->shownCount = 0;
    ctx->initialStop = ctx->initialError = false;
    ctx->finish = ctx->stop = ctx->fatal = ctx->discontinuity = ctx->veto = false;
    ctx->fatalCode = 1;
    ctx->errors = 0;
  }
  ctx->boundStep = bound;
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

static void acceptShared(vams_ctx* ctx) {
  using Op = vams_files::Op;
  vams::sim::FileTable& table = *ctx->shared;
  for (const Op& op : ctx->files.log) {
    const uint32_t fd = static_cast<uint32_t>(op.fd);
    switch (op.kind) {
      case Op::Open:
        table.ready(fd);
        if (op.empties) ctx->files.truncated.push_back(op.path);
        break;
      case Op::Write: table.write(fd, op.bytes); break;
      case Op::Seek: table.seek(fd, static_cast<int64_t>(op.pos), 0); break;
      case Op::Close: table.close(fd); break;
    }
  }
  if (!ctx->files.log.empty()) table.sync();
  for (size_t k = ctx->opens; k < ctx->reserved.size(); ++k) table.close(ctx->reserved[k]);
  ctx->reserved.clear();
  ctx->files.log.clear();
  ctx->files.content.clear();
  for (auto& [fd, o] : ctx->files.open) o.stale = true;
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
  if (ctx->shared) acceptShared(ctx);
  for (const std::string& path : ctx->files.truncated)
    if (std::find(ctx->truncatedInRun.begin(), ctx->truncatedInRun.end(), path) == ctx->truncatedInRun.end())
      ctx->truncatedInRun.push_back(path);
  ctx->files.truncated.clear();
  if (!untouched(ctx->files) || !untouched(ctx->filesAccepted)) ctx->filesAccepted = ctx->files;
  ctx->randomAccepted = ctx->random;
}

void vams_ctx_set_names(vams_ctx* ctx, vams_str hier_name, vams_str library_cell) {
  ctx->shown.clear();  // %m and %l
  ctx->shownCount = 0;
  ctx->hierName = view(hier_name);
  ctx->libraryCell = view(library_cell);
}
void vams_ctx_set_report_at(vams_ctx* ctx, vams_str at) {
  ctx->reportAt = view(at);
}
void vams_ctx_set_analysis_name(vams_ctx* ctx, vams_str name) {
  if (name.len || !ctx->analysisName.empty())
    ctx->analysisName = view(name);  // (called at every evaluation, mostly without a name)
}
int vams_ctx_get_simparam(const vams_ctx* ctx, const char* name, double* value) {
  for (const auto& [key, v] : ctx->simparams)
    if (key == name) return *value = v, 1;
  return 0;
}
uint64_t vams_ctx_simparams_id(const vams_ctx* ctx) {
  return ctx->simparamsId;
}
static void identify(vams_ctx* ctx) {
  uint64_t h = 0x9e3779b97f4a7c15ull;
  auto mix = [&](uint64_t v) {  // the finaliser of splitmix64
    h = (h ^ v) + 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    h ^= h >> 31;
  };
  for (const auto& [key, v] : ctx->simparams) {
    mix(key.size());
    for (char c : key) mix(static_cast<unsigned char>(c));
    mix(std::bit_cast<uint64_t>(v));
  }
  ctx->simparamsId = ctx->simparams.empty() ? 0 : h;
}
void vams_ctx_clear_simparams(vams_ctx* ctx) {
  ctx->simparams.clear();
  ctx->simparamsId = 0;
  ctx->simparamStrings.clear();
}
void vams_ctx_set_simparam(vams_ctx* ctx, vams_str name, double value) {
  for (auto& [key, v] : ctx->simparams)
    if (key == view(name)) {
      v = value;
      return identify(ctx);
    }
  ctx->simparams.emplace_back(std::string(view(name)), value);
  identify(ctx);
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
  o.fatal = ctx->fatal ? ctx->fatalCode : 0;
  o.discontinuity = ctx->discontinuity;
  o.veto = ctx->veto;
  o.unknown = ctx->unknownRead;
  o.outside_domain = ctx->outsideDomain;
  o.no_run = ctx->initialStop;
  o.errors = ctx->errors;
  o.bound_step = ctx->boundStep > 0.0 ? ctx->boundStep : INFINITY;  // to a simulator with its own steps, 0 is no advice
  return o;
}
vams_str vams_ctx_text(const vams_ctx* ctx) {
  return vams::str(ctx->text);
}
vams_str vams_ctx_debug_text(const vams_ctx* ctx) {
  return vams::str(ctx->debugText);
}
vams_str vams_ctx_failure(const vams_ctx* ctx) {
  return vams::str(ctx->failure);
}
uint32_t vams_ctx_message_count(const vams_ctx* ctx) {
  return static_cast<uint32_t>(ctx->messages.size());
}
vams_str vams_ctx_message(const vams_ctx* ctx, uint32_t index) {
  return index < ctx->messages.size() ? vams::str(ctx->messages[index]) : vams_str{nullptr, 0};
}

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
    if (a.kind == VAMS_ARG_STRING)
      key.append(a.string.ptr, a.string.len);
    else if (a.kind == VAMS_ARG_INTEGER)
      key += std::to_string(a.integer);
    else if (a.kind == VAMS_ARG_REAL)
      key.append(buf, static_cast<size_t>(std::snprintf(buf, sizeof buf, "%.17g", a.real)));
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
  if ((what & 0xff) == VAMS_MONITOR && (what >> 16) != 0)
    what = (what & 0xff00) | VAMS_STROBE;  // reported with the strobes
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
  std::vector<FormatArg> fa = formatArgs(args, nargs);
  std::vector<FormatIssue> issues;
  std::string line;
  vams::formatDisplay(fa, options(ctx, static_cast<char>(what >> 8 & 0xff)), line, &issues);
  if (variant != VAMS_WRITE) line += '\n';
  to += line;
  reportIssues(ctx, displayName(what, false), issues);
  if (at == kShown) return;
  if (ctx->shown.size() <= at) ctx->shown.resize(at + 1);
  vams_ctx::Shown& s = ctx->shown[at];
  s.what = issues.empty() ? what : ~0u;  // one with something to report is made, and reported, again
  s.site = issues.empty() ? site : 0;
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

// $fdisplay, $fwrite, $fstrobe, $fmonitor, $fdebug: the same text, to the file(s) the descriptor names (LRM 9.5.2).
void vams_sys_fdisplay(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (!monitorChanged(ctx, what, args, nargs, 1)) return;
  uint32_t variant = what & 0xff;
  std::vector<FormatArg> fa = formatArgs(args, nargs, 1);
  std::vector<FormatIssue> issues;
  std::string line;
  vams::formatDisplay(fa, options(ctx, static_cast<char>(what >> 8 & 0xff)), line, &issues);
  if (variant != VAMS_WRITE) line += '\n';
  int64_t to = nargs > 0 ? descriptor(args, nargs) : 0;
  if (variant == VAMS_DEBUG &&
      ctx->shared) {  // $fdebug writes at every iteration (LRM 9.5.9, 9.4.6): the files at once, below the standard output
    const bool standard = to == kStdout || to == kStderr;
    if (!standard) ctx->shared->write(static_cast<uint32_t>(to) & (to < 0 ? ~0u : ~1u), line);
    ctx->files.content.clear();
    if (!standard) to = to > 0 ? to & 1 : 0;
  } else if (nargs > 0 && variant == VAMS_DEBUG) {
    // $fdebug writes at every iteration (LRM 9.5.9, 9.4.6): its text survives a rejected
    // iterate, so it goes into the accepted files too (they are what the next evaluation starts from).
    // The accepted files may not have the descriptor open (an `analog initial` $fopen of
    // this iterate): the text goes to the end of the file each open of it names.
    std::vector<std::string> paths;
    const int64_t fd = to;
    auto named = [&](int64_t key) {
      if (key == kStdout || key == kStderr || key == 1) return;
      if (vams_files::Open* o = openFile(ctx, key); o && o->write && !std::ranges::contains(paths, o->path))
        paths.push_back(o->path);
    };
    if (fd < 0)
      named(fd);
    else
      for (int bit = 0; bit < 31; ++bit)
        if (fd >> bit & 1) named(int64_t(1) << bit);
    std::swap(ctx->files, ctx->filesAccepted);
    for (const std::string& path : paths) {
      fileContent(ctx, path, true)->append(line);
      markDirty(ctx, path);
    }
    std::swap(ctx->files, ctx->filesAccepted);
  }
  if (nargs > 0) fileWrite(ctx, to, line, variant == VAMS_STROBE);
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

// $fclose, $fflush (LRM 9.5.1, 9.5.6). Content reaches the disk when the point is accepted, so a flush has nothing to do.
void vams_sys_file(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs) {
  if (what != VAMS_FCLOSE || nargs == 0) return;
  int64_t fd = descriptor(args, nargs);
  if (ctx->shared) ctx->files.log.push_back({vams_files::Op::Close, fd});
  std::erase_if(ctx->files.open, [&](const auto& o) { return closes(fd, o.first); });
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

// $fopen(name) opens a multichannel descriptor for writing; $fopen(name, mode) a file
// descriptor (bit 31 set) with C's modes (LRM 9.5.1).
double vams_sys_fopen(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  bool hasMode = nargs > 1;
  const std::string name(text(args, nargs, 0));
  std::string_view mode = hasMode ? text(args, nargs, 1) : std::string_view("w");
  const std::string path = ctx->shared ? ctx->shared->resolve(name, mode.starts_with('r')) : name;
  vams_files::Open o;
  o.path = path;
  bool plus = mode.find('+') != std::string_view::npos;
  if (!vams::sim::FileTable::isType(mode)) return 0.0;
  char kind = mode[0];
  // A "w" of a file the run has emptied before appends, unless this evaluation emptied it
  // (a second "w" in one evaluation empties it again).
  const bool again = kind == 'w' && std::ranges::contains(ctx->truncatedInRun, path) &&
                     !std::ranges::contains(ctx->files.truncated, path);
  std::string* bytes = ctx->shared && kind != 'r' ? nullptr : fileContent(ctx, path, kind != 'r');
  if (!bytes && (!ctx->shared || kind == 'r')) {  // "r" of a file that does not exist: $ferror(0, ...) reports it
    ctx->files.lastError = 2;
    return 0.0;
  }
  if (ctx->shared) {  // the table's next descriptor; the file opens with this point, or when the digital half uses it
    std::string type(mode);
    if (again) type[0] = 'a';
    const size_t k = ctx->opens++;
    const uint32_t before = k < ctx->reserved.size() ? ctx->reserved[k] : 0,
                   fd = ctx->shared->reserve(name, type, !hasMode, before);
    if (k < ctx->reserved.size())
      ctx->reserved[k] = fd;
    else
      ctx->reserved.push_back(fd);
    ctx->files.log.push_back({vams_files::Op::Open, descriptor(fd), 0, path, {}, false, type[0] == 'w'});
    if (type[0] == 'w') std::erase_if(ctx->files.content, [&](const auto& f) { return f.first == path; });
    return static_cast<double>(descriptor(fd));
  }
  if (kind == 'w' && !again) {  // the first "w" of the run empties the file; a later one appends
    bytes->clear();
    markDirty(ctx, path);
    ctx->files.truncated.push_back(path);
    // ... whether or not this iterate is accepted: an `analog initial` block (or an
    // `@(initial_step)`) runs again at every iterate until the first accepted point, and its
    // "w" must not empty what $fdebug wrote at the rejected ones (LRM 9.5.9).
    ctx->truncatedInRun.push_back(path);
    std::swap(ctx->files, ctx->filesAccepted);
    fileContent(ctx, path, true)->clear();
    markDirty(ctx, path);
    std::swap(ctx->files, ctx->filesAccepted);
  }
  if (again) kind = 'a';
  o.read = kind == 'r' || plus;
  o.write = kind != 'r' || plus;
  o.append = kind == 'a';
  o.pos = kind == 'a' ? bytes->size() : 0;
  // The lowest free descriptor or channel: closed ones are reused (LRM 9.5.1); channels
  // are bits 1..30 of a multichannel descriptor (bit 31 marks an fd), so a 31st fails.
  auto inUse = [&](int64_t fd) {
    return openFile(ctx, fd) != nullptr;
  };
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
  if (o && !o->read) {  // a descriptor opened for writing only (LRM 9.5.4.1, 9.5.7)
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
  moved(ctx, descriptor(args, nargs), *o);
  if (nl == std::string::npos) o->eof = true;  // the read ran into the end of the file (C's fgets)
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
  ctx->scanned = vams::scanFormat(std::string_view(*bytes).substr(std::min(o->pos, bytes->size())),
                                  text(args, nargs, 1), &used, ctx->hierName);
  o->pos += used;
  moved(ctx, descriptor(args, nargs), *o);
  if (ctx->scanned
          .empty()) {  // looking for a field consumes white space; the end of the input before any is EOF (9.5.4.2)
    while (o->pos < bytes->size() && std::isspace(static_cast<unsigned char>((*bytes)[o->pos]))) ++o->pos;
    moved(ctx, descriptor(args, nargs), *o);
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
  return o && o->eof ? 1.0 : 0.0;  // no descriptor: nothing was read, no end of file seen (9.5.8)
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
  double target = whence == 0.0   ? offset
                  : whence == 1.0 ? static_cast<double>(o->pos) + offset
                                  : static_cast<double>(bytes->size()) + offset;
  if (target < 0.0 || (whence != 0.0 && whence != 1.0 && whence != 2.0)) return -1.0;
  o->pos = static_cast<size_t>(target);
  moved(ctx, descriptor(args, nargs), *o);
  o->eof = false;
  return 0.0;
}

double vams_sys_rewind(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  return vams_sys_fseek(ctx, args, std::min<uint32_t>(nargs, 1));
}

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

// The random functions (LRM 9.13): the algorithm of IEEE 1364-2005 17.9.3 (vams::dist),
// which Verilog-AMS 9.13.3 names for its own as well (Table 9-26). With a seed argument
// (an integer, inout) the value is a function of the seed, which the listing advances and
// which is handed back as item 0 of the context's scan list for the caller to store in
// the seed variable (sema gives a literal seed a hidden variable of its own). Without one
// the seed is drawn from the context's own sequence (xorshift64), restarted by
// vams_ctx_reset. An argument outside a function's domain (9.13.2: a mean or a count
// that is not greater than zero, a count that is not an integer) fails the evaluation.
namespace {
struct Draw {
  vams_ctx* ctx;
  bool seeded = false;
  int32_t seed = 0;
  ~Draw() {
    if (!seeded) return;
    ScanItem item;
    item.kind = ScanItem::Integer;
    item.i = seed;
    ctx->scanned.assign(1, item);
  }
};
Draw draw(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d{ctx};
  if (nargs > 0 && args[0].kind == VAMS_ARG_INTEGER) {
    d.seeded = true;
    d.seed = static_cast<int32_t>(args[0].integer);
  } else {
    d.seed = static_cast<int32_t>(nextRandom(ctx));
  }
  return d;
}
bool domainFail(vams_ctx* ctx, const char* fn, const char* what) {
  if (ctx->failure.empty())
    ctx->failure = std::string(fn) + ": the " + what + " shall be greater than zero (LRM 9.13.2)";
  return false;
}
// A mean: greater than zero.
bool mean(vams_ctx* ctx, const char* fn, double m) {
  return m > 0.0 || domainFail(ctx, fn, "mean");
}
// A count (degrees of freedom, Erlang's k): a positive integer of 32 bits.
bool count(vams_ctx* ctx, const char* fn, double x, const char* what, int32_t& out) {
  if (!(x > 0.0)) return domainFail(ctx, fn, what);
  if (x != std::floor(x) || x > 2147483647.0) {
    if (ctx->failure.empty())
      ctx->failure = std::string(fn) + ": the " + what + " shall be an integer that 32 bits can hold (LRM 9.13.2)";
    return false;
  }
  out = static_cast<int32_t>(x);
  return true;
}
int32_t intArg(const vams_arg* args, uint32_t nargs, uint32_t k) {
  double x = number(args, nargs, k, 0.0);
  if (!(x >= -2147483648.0)) return INT32_MIN;
  if (!(x <= 2147483647.0)) return INT32_MAX;
  return static_cast<int32_t>(std::round(x));  // half away from zero (LRM 4.2.1.1)
}
}  // namespace

double vams_sys_random(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return static_cast<double>(vams::dist::random(d.seed));
}

double vams_sys_rdist_uniform(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::uniformR(d.seed, number(args, nargs, 1, 0.0), number(args, nargs, 2, 1.0));
}

double vams_sys_rdist_normal(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::normalR(d.seed, number(args, nargs, 1, 0.0), number(args, nargs, 2, 1.0));
}

double vams_sys_rdist_exponential(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  double m = number(args, nargs, 1, 1.0);
  return mean(ctx, "$rdist_exponential", m) ? vams::dist::exponentialR(d.seed, m) : 0.0;
}

double vams_sys_rdist_poisson(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  double m = number(args, nargs, 1, 1.0);
  return mean(ctx, "$rdist_poisson", m) ? vams::dist::poissonR(d.seed, m) : 0.0;
}

double vams_sys_rdist_chi_square(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$rdist_chi_square", number(args, nargs, 1, 1.0), "degree of freedom", df)
             ? vams::dist::chiSquareR(d.seed, df)
             : 0.0;
}

double vams_sys_rdist_t(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$rdist_t", number(args, nargs, 1, 1.0), "degree of freedom", df) ? vams::dist::tR(d.seed, df)
                                                                                      : 0.0;
}

double vams_sys_rdist_erlang(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t k = 0;
  double m = number(args, nargs, 2, 1.0);
  if (!count(ctx, "$rdist_erlang", number(args, nargs, 1, 1.0), "k-stage count", k) || !mean(ctx, "$rdist_erlang", m))
    return 0.0;
  return vams::dist::erlangR(d.seed, k, m);
}

// The integer family (IEEE 1364 17.9.2, in the analog context by Verilog-AMS Table 9-10).
double vams_sys_dist_uniform(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::uniform(d.seed, intArg(args, nargs, 1), intArg(args, nargs, 2));
}

double vams_sys_dist_normal(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  return vams::dist::normal(d.seed, intArg(args, nargs, 1), intArg(args, nargs, 2));
}

// 17.9.3 rounds the listing's double half away from zero; a value 32 bits cannot hold
// (an Erlang product that underflowed to 0: an infinite draw) fails.
static double rounded(vams_ctx* ctx, const char* fn, double r) {
  if (!(std::fabs(r) < 2147483647.5)) {
    if (ctx->failure.empty())
      ctx->failure = std::string(fn) + ": the drawn value cannot be represented as an integer (LRM 9.13.2)";
    return 0.0;
  }
  return r >= 0 ? std::floor(r + 0.5) : -std::floor(-r + 0.5);
}

double vams_sys_dist_exponential(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t m = intArg(args, nargs, 1);
  return mean(ctx, "$dist_exponential", m) ? rounded(ctx, "$dist_exponential", vams::dist::exponentialR(d.seed, m))
                                           : 0.0;
}

double vams_sys_dist_poisson(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t m = intArg(args, nargs, 1);
  return mean(ctx, "$dist_poisson", m) ? vams::dist::poissonR(d.seed, m) : 0.0;
}

double vams_sys_dist_chi_square(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$dist_chi_square", intArg(args, nargs, 1), "degree of freedom", df)
             ? rounded(ctx, "$dist_chi_square", vams::dist::chiSquareR(d.seed, df))
             : 0.0;
}

double vams_sys_dist_t(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t df = 0;
  return count(ctx, "$dist_t", intArg(args, nargs, 1), "degree of freedom", df)
             ? rounded(ctx, "$dist_t", vams::dist::tR(d.seed, df))
             : 0.0;
}

double vams_sys_dist_erlang(vams_ctx* ctx, const vams_arg* args, uint32_t nargs) {
  Draw d = draw(ctx, args, nargs);
  int32_t k = 0, m = intArg(args, nargs, 2);
  if (!count(ctx, "$dist_erlang", intArg(args, nargs, 1), "k-stage count", k) || !mean(ctx, "$dist_erlang", m))
    return 0.0;
  return rounded(ctx, "$dist_erlang", vams::dist::erlangR(d.seed, k, m));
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
