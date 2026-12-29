// The entry of a compiled digital design (`vams_dig_main`, called by the program's `main`) and
// its memory. Only a program has this file: a library built from a design leaves the memory
// to its host.
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

#include "vams_dig.h"
#include "vams_model.h"
#include "vams/sim/transcript.h"

// ---- operator new and delete of the program: free lists by size over one reserved range of
// addresses. The kernel's tables are many small vectors, made when the program starts and
// grown as it runs, by few threads: a block is popped or pushed in a few instructions, without
// a header, next to the ones of its size made before it. Large blocks, and everything when the
// range cannot be had (or is used up), are malloc's.
//
// A thread keeps its own lists; what it frees goes to them, whoever made it.
namespace {

// blocks of up to 1024 bytes
constexpr size_t kRange = size_t(16) << 30, kChunk = size_t(1) << 16, kUnit = 16, kClasses = 65;

struct Free {
  Free* next;
};
struct Lists {
  Free* free[kClasses];
  char *at[kClasses], *end[kClasses];  // the chunk each size is cut from
};
thread_local Lists lists;
std::atomic<char*> base{nullptr};  // null: not asked for yet; (char*)-1: refused
std::atomic<size_t> used{0};
uint8_t classOf[kRange / kChunk];  // per chunk

char* range() {
  char* b = base.load(std::memory_order_acquire);
  if (b) return b;
  void* p = mmap(nullptr, kRange, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
  char* mine = p == MAP_FAILED ? reinterpret_cast<char*>(-1) : static_cast<char*>(p);
  if (base.compare_exchange_strong(b, mine, std::memory_order_acq_rel)) return mine;
  if (p != MAP_FAILED) munmap(p, kRange);
  return b;
}

void* large(size_t n) {
  for (;;) {
    if (void* p = std::malloc(n ? n : 1)) return p;
    std::new_handler h = std::get_new_handler();
    if (!h) throw std::bad_alloc();
    h();
  }
}

[[gnu::noinline]] void* refill(size_t c) {
  char* b = range();
  if (b == reinterpret_cast<char*>(-1) || used.load(std::memory_order_relaxed) >= kRange) return large(c * kUnit);
  const size_t at = used.fetch_add(kChunk, std::memory_order_relaxed);
  if (at >= kRange) return large(c * kUnit);
  classOf[at / kChunk] = static_cast<uint8_t>(c);
  lists.at[c] = b + at + c * kUnit;
  lists.end[c] = b + at + kChunk / (c * kUnit) * (c * kUnit);
  return b + at;
}

}  // namespace

// What the program's own `operator new` and `operator delete` call: the compiler defines those
// in the module that has `main` (src/backend/digital_codegen.cpp). In this library they would
// find their way into everything that links it.
extern "C" {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
void* vams_dig_new(size_t n) {
  return large(n);
}
void vams_dig_delete(void* p) noexcept {
  std::free(p);
}
#else
void* vams_dig_new(size_t n) {
  const size_t c = (n + kUnit - 1) / kUnit;
  if (c - 1 >= kClasses - 1) return large(n);  // also 0
  Lists& l = lists;
  if (Free* f = l.free[c]) {
    l.free[c] = f->next;
    return f;
  }
  if (char* p = l.at[c]; p != l.end[c]) {
    l.at[c] = p + c * kUnit;
    return p;
  }
  return refill(c);
}
void vams_dig_delete(void* p) noexcept {
  const size_t at = static_cast<size_t>(static_cast<char*>(p) - base.load(std::memory_order_relaxed));
  if (at >= kRange) return std::free(p);  // also null, and before there is a range
  Lists& l = lists;
  const size_t c = classOf[at / kChunk];
  auto* f = static_cast<Free*>(p);
  f->next = l.free[c];
  l.free[c] = f;
}
#endif
}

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
    if (!vams_contract_compatible(m))
      return fail(std::string("the library's model `") + m->name +
                  "` has another contract version; this program expects " + VAMS_CONTRACT_VERSION);
    const vams_digital* d = m->digital;
    if (!d) return fail(std::string("the library's model `") + m->name + "` is not a digital model");
    void* inst = d->create(d);
    if (!inst) return fail("the library's design image is damaged");
    for (uint64_t t = 0; d->next_time(inst, &t);) d->run_until(inst, t);
    int status = d->finished(inst) == 3 ? 3 : 0;
    std::fputs(d->transcript(inst), stdout);
    std::fflush(stdout);
    std::string err = k.info.prefix + d->diagnostics(inst);
    d->destroy(inst);  // flushes the files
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
    if (argv[i][0] == '+')
      k->plusargs.push_back(argv[i] + 1);
    else if (std::strncmp(argv[i], "--device=", 9) == 0)
      device = argv[i] + 9;
    else if (std::strncmp(argv[i], "--vpi", 5) == 0) {
      std::fprintf(
          stderr,
          "%s: %s: this program takes no VPI application: compile it with --vpi=<lib.so> or --vpi-access=full\n",
          argv[0], argv[i]);
      return 2;
    }
  if (!device.empty()) {
    int status = runThroughLibrary(*k, device);
    delete k;
    return status;
  }
  sim::streamTranscript(k->out);
  if (k->info.mixed) k->reportElaboration();
  k->restartable = !k->info.mixed;
  auto show = [&k] {
    sim::printAll(k->out, stdout);
    std::fflush(stdout);
    std::string err = renderAll(*k) + k->endText;
    sim::printAll(err, stderr);
    std::fflush(stderr);
    k->fio.closeAll();
  };
  k->onStuck = show;
  int status = k->run();
  while (k->reset.requested) {  // $reset (IEEE 1364-2005 Annex C.7): the design again from time 0
    ProgramKernel* next = makeKernel(program);
    next->plusargs = k->plusargs;
    next->out = std::move(k->out);
    next->ownDiags = std::move(k->ownDiags);
    next->continueFrom(*k);
    sim::streamTranscript(next->out);
    next->restartable = true;
    next->onStuck = show;
    k->fio.closeAll();
    delete k;
    k = next;
    status = k->run();
  }
  show();
#if defined(__SANITIZE_ADDRESS__)
  delete k;
#endif  // else its tables go with the program
  return status;
}
}  // namespace

extern "C" {

// Recursive automatic functions and tasks recurse on the C stack (one kernel frame per
// call), so the run gets a stack of its own, as `vamsc --run` does (src/run/digital_run.cpp).
int vams_dig_main(const vd_program* program, int argc, char** argv) {
  std::set_new_handler(vams::outOfMemory);
  MainJob job{program, argc, argv};
  pthread_attr_t attr;
  pthread_t thread;
  bool ok = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
            pthread_create(
                &thread, &attr,
                [](void* p) -> void* {
                  auto& j = *static_cast<MainJob*>(p);
                  j.status = runProgram(j.program, j.argc, j.argv);
                  return nullptr;
                },
                &job) == 0;
  pthread_attr_destroy(&attr);
  if (!ok) return runProgram(program, argc, argv);
  pthread_join(thread, nullptr);
  return job.status;
}

}  // extern "C"
