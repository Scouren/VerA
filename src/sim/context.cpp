// The context of a model's evaluations (vams/sim/context.h, runtime/vams_sim.h): what an evaluation starts from, what it
// leaves, what is kept of it when its point is accepted, and what the simulator tells the model.
#include <bit>
#include <charconv>
#include <cmath>
#include <string>
#include <string_view>

#include "vams/sim/context.h"
#include "vams/sim/device.h"
#include "vams/sim/task_args.h"

using vams::view;

vams_str vams_ctx::intern(std::string_view text) {
  auto at = strings.find(text);
  if (at == strings.end()) at = strings.emplace(text).first;
  return vams_str{at->data(), at->size()};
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

std::string vams::timeText(double t) {
  char text[40] = "t = ";
  return std::string(text, std::to_chars(text + 4, text + sizeof text, t).ptr);
}

extern "C" {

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
  for (const vams_files::Content& f : ctx->filesAccepted.content)
    if (!f.edits.empty()) std::erase(ctx->truncatedInRun, f.path);
  ctx->filesAccepted = vams_files{};
  ctx->files = vams_files{};
  ctx->reserved.clear();
  ctx->random = ctx->randomAccepted = vams_ctx::kRandomSeed;
  ctx->scanned.clear();
  clearOutcome(ctx);
}

static bool untouched(const vams_files& f) {
  return f.open.empty() && f.content.empty() && f.truncated.empty() && f.log.empty() && f.monitors.empty();
}

void vams_ctx_begin(vams_ctx* ctx, const vams_step* step) {
  ctx->step = *step;
  ctx->initialStop = ctx->initialError = ctx->unknownRead = ctx->outsideDomain = false;
  // (a model that prints rarely has files)
  if (!untouched(ctx->files) || !untouched(ctx->filesAccepted)) ctx->files = ctx->filesAccepted;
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

void vams_ctx_accept(vams_ctx* ctx) {
  vams::sim::acceptFiles(ctx);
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
  ctx->reportTime = NAN;
}
void vams_ctx_set_analysis_name(vams_ctx* ctx, vams_str name) {
  // (called at every evaluation, mostly without a name)
  if (name.len || !ctx->analysisName.empty()) ctx->analysisName = view(name);
}
int vams_ctx_get_simparam(const vams_ctx* ctx, const char* name, double* value) {
  for (const auto& [key, v] : ctx->simparams)
    if (key == name) return *value = v, 1;
  return 0;
}
uint64_t vams_ctx_simparams_id(const vams_ctx* ctx) {
  return ctx->simparamsId;
}
// What a name and its number add to simparamsId. A sum, so that setting one asks for no other.
static uint64_t identity(std::string_view name, double value) {
  uint64_t h = 0x9e3779b97f4a7c15ull;
  auto mix = [&](uint64_t v) {  // the finaliser of splitmix64
    h = (h ^ v) + 0x9e3779b97f4a7c15ull;
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ull;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebull;
    h ^= h >> 31;
  };
  mix(name.size());
  for (char c : name) mix(static_cast<unsigned char>(c));
  mix(std::bit_cast<uint64_t>(value));
  return h;
}
void vams_ctx_clear_simparams(vams_ctx* ctx) {
  ctx->simparams.clear();
  ctx->simparamsId = 0;
  ctx->simparamStrings.clear();
}
void vams_ctx_set_simparam(vams_ctx* ctx, vams_str name, double value) {
  for (auto& [key, v] : ctx->simparams)
    if (key == view(name)) {
      if (std::bit_cast<uint64_t>(v) == std::bit_cast<uint64_t>(value)) return;
      ctx->simparamsId += identity(key, value) - identity(key, v);
      v = value;
      return;
    }
  ctx->simparams.emplace_back(std::string(view(name)), value);
  ctx->simparamsId += identity(view(name), value);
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
  // to a simulator with its own steps, 0 is no advice
  o.bound_step = ctx->boundStep > 0.0 ? ctx->boundStep : INFINITY;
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

}  // extern "C"
