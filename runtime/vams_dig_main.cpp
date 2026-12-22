// The entry of a compiled digital design and its diagnostics. The functions generated
// code calls (`vd_*`) are the kernel's (src/dig/compiled.cpp).
#include <algorithm>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <dlfcn.h>
#include <pthread.h>

#include "vams_dig.h"
#include "vams_model.h"

namespace vams::dig {

// ---- diagnostics: as `vamsc --run` renders them (src/driver/compilation.cpp,
// renderCompilationDiagnostics): sorted by place, then by the order they were reported.
namespace {
void substitute(std::string& text, char mark, const std::string& with) {
  for (size_t at = text.find(mark); at != std::string::npos; at = text.find(mark, at + with.size())) text.replace(at, 1, with);
}
}  // namespace

void ProgramKernel::add(uint32_t node, int severity, std::string text) {
  DiagList& list = *diagList;
  if (severity >= 2) {
    ++list.errors;
    if (info.compiledErrors + list.errors > info.errorLimit) return;   // counted, not stored (DiagSink::commit)
  } else if (severity == 1) {
    ++list.warnings;
  }
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  CompiledDiag d;
  d.file = site.file;
  d.offset = site.offset;
  d.seq = static_cast<uint32_t>(0x40000000u + list.diags.size());
  d.severity = static_cast<uint8_t>(severity);
  d.text = std::move(text);
  list.diags.push_back(std::move(d));
}

void ProgramKernel::report(Severity s, uint32_t node, const std::string& what) {
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  std::string text = s == Severity::Error ? site.error : site.warning;
  substitute(text, '\x01', what);
  add(node, s == Severity::Error ? 2 : 1, std::move(text));
}

void ProgramKernel::reportNoProgress(uint32_t node) {
  auto it = node ? info.diagSites.find(node) : info.diagSites.end();
  const DiagSite& site = it != info.diagSites.end() ? it->second : info.noSite;
  std::string text = site.noProgress;
  substitute(text, '\x01', std::to_string(eventBudget));
  substitute(text, '\x02', std::to_string(now));
  add(node, 2, std::move(text));
}

std::string ProgramKernel::nodeText(uint32_t node) {
  auto it = info.nodeText.find(node);
  return it != info.nodeText.end() ? it->second : std::string();
}

bool ProgramKernel::printtimescaleName(uint32_t, uint32_t node, uint32_t& found, std::string& name) {
  auto it = info.printTimescale.find(node);
  if (it == info.printTimescale.end()) return false;
  found = it->second.first;
  name = it->second.second;
  return true;
}

// The compiler bound every routine.
bool ProgramKernel::ensureCompiled(uint32_t routine, uint32_t) { return rrt(routine).compiled; }

// A run of a mixed design's digital half starts with its elaboration's diagnostics.
void ProgramKernel::reportElaboration() {
  for (const CompiledDiag& c : info.compiled) {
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
std::string renderAll(const ProgramKernel& k) {
  const ProgramInfo& info = k.info;
  if (info.mixed) return info.prefix + renderSorted(k.diagList->diags);
  std::vector<const CompiledDiag*> all;
  for (const CompiledDiag& d : info.compiled) all.push_back(&d);
  for (const CompiledDiag& d : k.diagList->diags) all.push_back(&d);
  std::stable_sort(all.begin(), all.end(), [](const CompiledDiag* a, const CompiledDiag* b) {
    if (a->file != b->file) return a->file < b->file;
    if (a->offset != b->offset) return a->offset < b->offset;
    return a->seq < b->seq;
  });
  std::string err;
  for (const CompiledDiag* d : all) err += d->text;
  uint32_t errors = info.compiledErrors + k.diagList->errors, warnings = info.compiledWarnings + k.diagList->warnings;
  if (errors == 0 && warnings == 0) return err;
  auto plural = [](uint32_t n, const char* word) { return std::to_string(n) + " " + word + (n == 1 ? "" : "s"); };
  if (errors) {
    err += "error: `" + info.inputName + "`: " + plural(errors, "error") + (warnings ? ", " + plural(warnings, "warning") : "") + "\n";
    if (info.errorLimit < errors) err += "note: only the first " + std::to_string(info.errorLimit) + " errors are shown (--error-limit)\n";
    for (const CompiledDiag* d : all)
      if (d->severity >= 2) {
        size_t a = d->text.find('['), b = d->text.find(']');
        if (a != std::string::npos && b != std::string::npos && b > a) err += "note: run `vamsc --explain " + d->text.substr(a + 1, b - a - 1) + "` for a detailed explanation of the first error\n";
        break;
      }
  } else {
    err += "warning: `" + info.inputName + "`: " + plural(warnings, "warning") + "\n";
  }
  return err;
}
}  // namespace

ProgramKernel* makeKernel(const vd_program* program) {
  if (program->layout != programLayout()) {   // (linked statically it does not get here: ProgramAbi)
    std::fputs("vamsc program: compiled for another version of the run-time library (libvamsdig): build both with one vamsc\n", stderr);
    return nullptr;
  }
  auto* k = new ProgramKernel;
  if (!readImage(program->image, program->imageSize, *k, k->info)) {
    delete k;
    return nullptr;
  }
  k->program = program;
  for (PathRt& p : k->paths) p.srcLast.resize(p.srcExprs.size());
  return k;
}

}  // namespace vams::dig

using namespace vams;
using namespace vams::dig;

namespace {
// `./design --device=lib:PATH`: the run through the digital model (vams_digital) of a
// shared library built from the same source (`vamsc --emit=shared`), driven through the
// device contract only, as a host drives it: create, next_time / run_until until nothing
// is pending or $finish, transcript, diagnostics. The program's own image gives what the
// compiler printed (`prefix`). Only the digital half of a split Verilog-AMS design (a
// Verilog design's library reports its run's diagnostics apart from the compiler's).
int runThroughLibrary(const ProgramKernel& k, const std::string& spec) {
  auto fail = [&](const std::string& why) {
    std::fprintf(stderr, "vamsc program: --device=%s: %s\n", spec.c_str(), why.c_str());
    return 70;
  };
  if (!k.info.mixed) return fail("a Verilog design through a library device (--device) is not supported");
  if (!spec.starts_with("lib:")) return fail("expected lib:PATH (a digital design has no OSDI library)");
  std::string path = spec.substr(4);
  if (path.find('/') == std::string::npos) path = "./" + path;
  void* h = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h) return fail(dlerror());
  auto* models = static_cast<const vams_model* const*>(dlsym(h, "vams_models"));
  auto* count = static_cast<const uint32_t*>(dlsym(h, "vams_model_count"));
  if (!models || !count) return fail("no vams_models table (not a library built by vamsc --emit=shared)");
  if (k.design.topScopes.empty()) return fail("the design has no top-level module");
  std::string top(k.symText(k.design.scopes[k.design.topScopes[0]].moduleName));
  for (uint32_t i = 0; i < *count; ++i) {
    const vams_model* m = models[i];
    if (top != m->name) continue;
    if (!vams_contract_compatible(m)) return fail(std::string("the library's model `") + m->name + "` has another contract version; this program expects " + VAMS_CONTRACT_VERSION);
    const vams_digital* d = m->digital;
    if (!d) return fail(std::string("the library's model `") + m->name + "` is not a digital model");
    void* inst = d->create(d);
    if (!inst) return fail("the library's design image is damaged");
    for (uint64_t t = 0; d->next_time(inst, &t);) d->run_until(inst, t);
    int status = d->finished(inst) == 3 ? 3 : 0;
    std::fputs(d->transcript(inst), stdout);
    std::fflush(stdout);
    std::string err = k.info.prefix + d->diagnostics(inst);
    d->destroy(inst);   // flushes the files
    std::fputs(err.c_str(), stderr);
    std::fflush(stderr);
    return status;
  }
  return fail("the library has no model `" + top + "`");
}

struct MainJob {
  const vd_program* program;
  int argc;
  char** argv;
  int status = 0;
};

int runProgram(const vd_program* program, int argc, char** argv) {
  ProgramKernel* k = makeKernel(program);
  if (!k) {
    std::fputs("vamsc program: the design image is damaged\n", stderr);
    return 70;
  }
  std::string device;
  for (int i = 1; i < argc; ++i)
    if (argv[i][0] == '+') k->plusargs.push_back(argv[i] + 1);
    else if (std::strncmp(argv[i], "--device=", 9) == 0) device = argv[i] + 9;
  if (!device.empty()) {
    int status = runThroughLibrary(*k, device);
    delete k;
    return status;
  }
  if (k->info.mixed) k->reportElaboration();
  int status = k->run();
  // As vamsc prints them (tools/vamsc/main.cpp): C strings, so a NUL ends the text.
  std::fputs(k->out.c_str(), stdout);
  std::fflush(stdout);
  std::string err = renderAll(*k);
  std::fputs(err.c_str(), stderr);
  std::fflush(stderr);
  delete k;
  return status;
}
}  // namespace

extern "C" {

// Recursive automatic functions and tasks recurse on the C stack (one kernel frame per
// call), so the run gets a stack of its own, as `vamsc --run` does (src/run/digital_run.cpp).
int vams_dig_main(const vd_program* program, int argc, char** argv) {
  MainJob job{program, argc, argv};
  pthread_attr_t attr;
  pthread_t thread;
  bool ok = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
            pthread_create(&thread, &attr, [](void* p) -> void* {
              auto& j = *static_cast<MainJob*>(p);
              j.status = runProgram(j.program, j.argc, j.argv);
              return nullptr;
            }, &job) == 0;
  pthread_attr_destroy(&attr);
  if (!ok) return runProgram(program, argc, argv);
  pthread_join(thread, nullptr);
  return job.status;
}

}  // extern "C"
