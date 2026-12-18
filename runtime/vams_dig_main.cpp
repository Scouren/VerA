// The entry of a compiled digital design, its diagnostics, and the functions generated
// code calls (`vd_*`, extern "C"; their declarations in the code generator:
// src/backend/digital_codegen.cpp, `Helpers`).
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>

#include "vams_dig.h"

namespace vams::vd {

// ---- diagnostics: as `vamsc --run` renders them (src/driver/compilation.cpp,
// renderCompilationDiagnostics): sorted by place, then by the order they were reported.
namespace {
void substitute(std::string& text, char mark, const std::string& with) {
  for (size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + with.size())) text.replace(at, 1, with);
}
}  // namespace

void Rt::report(uint32_t node, int severity, const std::string& text) {
  DiagList& list = *diagList;
  if (severity >= 2) {
    ++list.errors;
    if (img.compiledErrors + list.errors > img.errorLimit) return;   // counted, not stored (DiagSink::commit)
  } else if (severity == 1) {
    ++list.warnings;
  }
  auto it = node ? img.diagSites.find(node) : img.diagSites.end();
  const DiagSite& site = it != img.diagSites.end() ? it->second : img.noSite;
  CompiledDiag d;
  d.file = site.file;
  d.offset = site.offset;
  d.seq = static_cast<uint32_t>(0x40000000u + list.diags.size());
  d.severity = static_cast<uint8_t>(severity);
  d.text = severity >= 2 ? site.error : site.warning;
  substitute(d.text, '\x01', text);
  list.diags.push_back(std::move(d));
}

void Rt::runTimeError(uint32_t node, const std::string& what) {
  report(node, 2, what);
  if (exitCode == 0) exitCode = 3;
}

void Rt::runTimeWarning(uint32_t node, const std::string& what) { report(node, 1, what); }

void Rt::noProgress(uint32_t node) {
  DiagList& list = *diagList;
  ++list.errors;
  if (img.compiledErrors + list.errors > img.errorLimit) return;
  auto it = node ? img.diagSites.find(node) : img.diagSites.end();
  const DiagSite& site = it != img.diagSites.end() ? it->second : img.noSite;
  CompiledDiag d;
  d.file = site.file;
  d.offset = site.offset;
  d.seq = static_cast<uint32_t>(0x40000000u + list.diags.size());
  d.severity = 2;
  d.text = site.noProgress;
  substitute(d.text, '\x01', std::to_string(img.eventBudget));
  substitute(d.text, '\x02', std::to_string(now));
  list.diags.push_back(std::move(d));
}

// A run of a mixed design's digital half starts with its elaboration's diagnostics.
void Rt::reportElaboration() {
  for (const CompiledDiag& c : img.compiled) {
    CompiledDiag d = c;
    d.seq = static_cast<uint32_t>(0x40000000u + diagList->diags.size());
    if (d.severity >= 2) ++diagList->errors;
    else if (d.severity == 1) ++diagList->warnings;
    diagList->diags.push_back(std::move(d));
  }
}

// The digital half's diagnostics as src/mixed/run.cpp prints them: sorted, no summary.
std::string renderSorted(std::vector<CompiledDiag> ds) {
  std::stable_sort(ds.begin(), ds.end(), [](const CompiledDiag& a, const CompiledDiag& b) {
    if (a.file != b.file) return a.file < b.file;
    if (a.offset != b.offset) return a.offset < b.offset;
    return a.seq < b.seq;
  });
  std::string err;
  for (const CompiledDiag& d : ds) err += d.text;
  return err;
}

namespace {
std::string renderAll(const Image& img, const Rt& rt) {
  if (img.mixed) return img.prefix + renderSorted(rt.diagList->diags);
  std::vector<const CompiledDiag*> all;
  for (const CompiledDiag& d : img.compiled) all.push_back(&d);
  for (const CompiledDiag& d : rt.runDiags) all.push_back(&d);
  std::stable_sort(all.begin(), all.end(), [](const CompiledDiag* a, const CompiledDiag* b) {
    if (a->file != b->file) return a->file < b->file;
    if (a->offset != b->offset) return a->offset < b->offset;
    return a->seq < b->seq;
  });
  std::string err;
  for (const CompiledDiag* d : all) err += d->text;
  uint32_t errors = img.compiledErrors + rt.diagList->errors, warnings = img.compiledWarnings + rt.diagList->warnings;
  if (errors == 0 && warnings == 0) return err;
  auto plural = [](uint32_t n, const char* word) { return std::to_string(n) + " " + word + (n == 1 ? "" : "s"); };
  if (errors) {
    err += "error: `" + img.inputName + "`: " + plural(errors, "error") + (warnings ? ", " + plural(warnings, "warning") : "") + "\n";
    if (img.errorLimit < errors) err += "note: only the first " + std::to_string(img.errorLimit) + " errors are shown (--error-limit)\n";
    for (const CompiledDiag* d : all)
      if (d->severity >= 2) {
        size_t a = d->text.find('['), b = d->text.find(']');
        if (a != std::string::npos && b != std::string::npos && b > a) err += "note: run `vamsc --explain " + d->text.substr(a + 1, b - a - 1) + "` for a detailed explanation of the first error\n";
        break;
      }
  } else {
    err += "warning: `" + img.inputName + "`: " + plural(warnings, "warning") + "\n";
  }
  return err;
}
}  // namespace

}  // namespace vams::vd

vams::vd::Rt* vams::vd::makeRt(const vams::vd::vd_program* program) {
  Image img;
  if (!img.deserialize(program->image, program->imageSize)) return nullptr;
  elab::Design d;
  d.exprs = img.exprs;
  d.extra = img.extra;
  d.consts = img.consts;
  d.realConsts = img.realConsts;
  d.objects = img.objects;
  d.precision = img.precision;
  return new Rt(std::move(img), std::move(d), program);
}

using namespace vams;
using namespace vams::vd;

extern "C" {

int vams_dig_main(const vd_program* program, int argc, char** argv) {
  Rt* rt = makeRt(program);
  if (!rt) {
    std::fputs("vamsc program: the design image is damaged\n", stderr);
    return 70;
  }
  for (int i = 1; i < argc; ++i)
    if (argv[i][0] == '+') rt->img.plusargs.push_back(argv[i] + 1);
  if (rt->img.mixed) rt->reportElaboration();
  int status = rt->run();
  // As vamsc prints them (tools/vamsc/main.cpp): C strings, so a NUL ends the text.
  std::fputs(rt->out.c_str(), stdout);
  std::fflush(stdout);
  std::string err = renderAll(rt->img, *rt);
  std::fputs(err.c_str(), stderr);
  std::fflush(stderr);
  return status;
}

// ---- called by generated code ----
// The instruction at th->pc, interpreted (Sim::step). 1: go on at th->code/th->pc.
int32_t vd_step(vd_hot* h, Thread* th) { return h->rt->step(*th, th->tid) ? 1 : 0; }
// The end of a body (a pc past its last instruction).
void vd_done(vd_hot*, Thread* th) { th->state = ThreadState::Done; }

// An expression the compiler did not compile, at most 64 bits: its two planes.
void vd_eval(vd_hot* h, uint32_t expr, uint64_t* out) {
  LogicVec v = h->rt->evalVec(expr);
  out[0] = v.width() ? v.a()[0] : 0;
  out[1] = v.width() ? v.b()[0] : 0;
}
double vd_eval_real(vd_hot* h, uint32_t expr) { return h->rt->evalReal(expr); }
// The truth of a condition (9.4): 1 only for a known nonzero value.
uint32_t vd_cond(vd_hot* h, uint32_t expr) { return h->rt->evalCond(expr) == Bit::One ? 1 : 0; }

// lval = value
void vd_assign_bits(vd_hot* h, uint32_t lval, uint64_t a, uint64_t b, uint32_t width) {
  Value v;
  v.v = LogicVec(width);
  if (width) {
    v.v.a()[0] = a;
    v.v.b()[0] = b;
  }
  h->rt->assign(lval, v);
}
void vd_assign_real(vd_hot* h, uint32_t lval, double r) {
  Value v;
  v.isReal = true;
  v.r = r;
  h->rt->assign(lval, v);
}
void vd_assign_expr(vd_hot* h, uint32_t lval, uint32_t expr) {
  Rt& rt = *h->rt;
  Value v = rt.eval(expr);
  rt.assign(lval, v);
}
// A whole non-automatic vector variable of at most 64 bits, written with a new value:
// the compiled code stored it, the kernel tells whoever waits on it.
void vd_changed(vd_hot* h, uint32_t obj) { h->rt->changed(obj); }
// Writes the generated code may not do itself: a variable held by assign/force exists.
uint32_t vd_overrides(vd_hot* h) { return h->rt->objOverrides.empty() ? 0 : 1; }

// lv::fromReal of at most 64 bits.
void vd_from_real(double r, uint32_t width, uint64_t* out) {
  LogicVec v = lv::fromReal(r, width);
  out[0] = v.a()[0];
  out[1] = v.b()[0];
}
// $time and $realtime in the unit of the executing statement's scope.
uint64_t vd_time(vd_hot* h) { return static_cast<uint64_t>(std::llround(h->rt->scaledTime(h->curScope))); }
double vd_realtime(vd_hot* h) { return h->rt->scaledTime(h->curScope); }
// #amount (Sim::step, SOp::Delay): the thread waits; it resumes at nextPc.
void vd_delay(vd_hot* h, Thread* th, double amount, uint32_t scope, uint32_t nextPc) {
  Rt& rt = *h->rt;
  uint64_t ticks = rt.delayTicks(amount, scope);
  th->pc = nextPc;
  th->state = ThreadState::Waiting;
  ++th->gen;
  Event ev;
  ev.kind = Event::Resume;
  ev.a = th->tid;
  ev.gen = th->gen;
  rt.schedule(rt.now + ticks, std::move(ev), ticks == 0 ? 1 : 0);
}
// lval <= value (Sim::step, SOp::AssignNB without a timing control).
static void nba(Rt& rt, uint32_t lval, const LogicVec& bits, double real) {
  std::vector<Rt::ResolvedLval> resolved;
  rt.resolveLval(lval, resolved);
  std::vector<Thread::NbaPart> parts;
  for (const Rt::ResolvedLval& r : resolved) parts.push_back(Thread::NbaPart{r.obj, r.elem, r.lo, r.width, r.valid, r.isReal});
  rt.scheduleNba(parts, bits, real, rt.now);
}
void vd_nba_bits(vd_hot* h, uint32_t lval, uint64_t a, uint64_t b, uint32_t width, uint32_t sgn) {
  LogicVec v(width);
  v.a()[0] = a;
  v.b()[0] = b;
  nba(*h->rt, lval, v, lv::toReal(v, sgn != 0));
}
void vd_nba_real(vd_hot* h, uint32_t lval, double r) { nba(*h->rt, lval, lv::fromReal(r, h->rt->lvals[lval].width), r); }

// casez (flags 1) / casex (2) of two values of at most 64 bits (lv::caseMatch).
uint32_t vd_case_match(uint64_t xa, uint64_t xb, uint64_t ya, uint64_t yb, uint32_t flags) {
  LogicVec x(64), y(64);
  x.a()[0] = xa, x.b()[0] = xb, y.a()[0] = ya, y.b()[0] = yb;
  return lv::caseMatch(x, y, true, flags == 2) ? 1 : 0;
}

}  // extern "C"
