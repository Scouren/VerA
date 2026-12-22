// GPU kernels (src/backend/gpu_kernel.cpp). No GPU runs here: the device code compiled for this
// machine (--gpu=host) is compared with the CPU's kernels, and the images are read.
#include <dlfcn.h>
#include <elf.h>
#include <unistd.h>

#include <bit>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <vector>

#include "../runtime/vams_model.h"
#include "helpers.h"
#include "kernel_models.h"
#include "vams/backend/codegen.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {

struct Dir {
  fs::path path;
  explicit Dir(const char* what) : path(fs::temp_directory_path() / (std::string("vamsc-ut-") + what + "-" + std::to_string(getpid()))) { fs::create_directories(path); }
  ~Dir() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
  std::string operator/(const std::string& name) const { return (path / name).string(); }
};
bool compile(std::vector<std::string> args, std::string* messages = nullptr) {
  std::string out, err;
  auto options = parseArgs(args);
  const int status = options ? runCompiler(*options, out, err) : 2;
  if (messages) *messages = options ? err : options.error();
  else if (status != 0) ut::fail(__FILE__, __LINE__, err);
  return status == 0;
}
std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
const vams_model* loadModel(const std::string& library, const std::string& name) {
  void* handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);   // stays loaded: the descriptor is used to the end
  return handle ? static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str())) : nullptr;
}

using NodesFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* V, const double* P, const double* cache, const uint32_t* card, double temperature, double abstime,
                         double* RES, double* CHG, double* JR, double* JQ, const double* prev, double* next, uint32_t* status);
using ResistFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* V, const double* P, const double* cache, const uint32_t* card, double temperature, double abstime,
                          double* RES, double* JR, const double* prev, double* next, uint32_t* status);
using SetupFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* P, double temperature, double* cache);

}  // namespace

TEST(a_gpu_thread_computes_the_bits_of_eval_nodes) {
  Dir dir("gpu-host");
  constexpr size_t n = 301, stride = 320, cards = 5;   // n is no multiple of anything; lanes n .. stride - 1 must stay
  constexpr double T = 327.15, kGuard = -1.2345678e300;
  for (auto [name, text] : kKernelModels) {
    const std::string src = dir / (std::string(name) + ".va"), lib = dir / (std::string(name) + ".so"), object = dir / (std::string(name) + ".o"), device = dir / (std::string(name) + "-gpu.so");
    std::ofstream(src) << kPrelude << text;
    if (!compile({"--emit=shared", "-o", lib, src}) || !compile({"--gpu=host", "-o", object, src})) continue;
    // nothing but the C library's rounding functions may be left to link (a CPU below SSE4.1)
    CHECK_EQ(std::system(("cc -shared -Wl,--no-undefined -o '" + device + "' '" + object + "' -lm").c_str()), 0);
    const vams_model* m = loadModel(lib, name);
    void* handle = dlopen(device.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!m || !handle) {
      ut::fail(__FILE__, __LINE__, std::string(name) + ": the library or the device object does not load");
      continue;
    }
    auto symbol = [&](const char* suffix) { return dlsym(handle, (std::string(name) + suffix).c_str()); };
    const NodesFn nodesFn = reinterpret_cast<NodesFn>(symbol("_gpu_eval_nodes"));
    const ResistFn resistFn = reinterpret_cast<ResistFn>(symbol("_gpu_eval_nodes_resist"));
    const SetupFn setupFn = reinterpret_cast<SetupFn>(symbol("_gpu_setup"));
    CHECK(nodesFn && resistFn && (setupFn != nullptr) == (m->setup != nullptr));
    if (!nodesFn || !resistFn) continue;
    const size_t nodes = m->num_nodes, entries = m->num_jac_entries, params = m->num_params, caches = m->num_cache, states = m->num_state;
    std::mt19937_64 rng(11);
    std::uniform_real_distribution<double> bias(-1.2, 1.2), spread(0.8, 1.2);
    std::vector<double> V(nodes * stride + 1), P(params * stride + 1), C(caches * stride + 1, kGuard), prev(states * stride + 1), next(states * stride + 1);
    std::vector<uint32_t> card(stride), status(stride, 77);
    for (double& v : V) v = bias(rng);
    for (size_t i = 0; i < stride; ++i) card[i] = static_cast<uint32_t>((i * 7 + 3) % cards);
    // a handful of cards that all instances share, set up on the device
    for (size_t j = 0; j < cards; ++j)
      for (size_t k = 0; k < params; ++k) P[k * stride + j] = m->param_defaults[k] * spread(rng);
    if (setupFn) setupFn(0, cards, stride, P.data(), T, C.data());
    size_t setupDiffer = 0, stray = 0, differ = 0, statusDiffer = 0;
    std::vector<std::vector<double>> cardP(cards, std::vector<double>(params + 1)), cardC(cards, std::vector<double>(caches + 1));
    for (size_t j = 0; j < cards; ++j) {
      for (size_t k = 0; k < params; ++k) cardP[j][k] = P[k * stride + j];
      if (m->setup) m->setup(cardP[j].data(), T, cardC[j].data());
      for (size_t k = 0; k < caches; ++k) setupDiffer += std::bit_cast<uint64_t>(cardC[j][k]) != std::bit_cast<uint64_t>(C[k * stride + j]);
    }
    for (size_t k = 0; k < caches; ++k)
      for (size_t j = cards; j < stride; ++j) stray += C[k * stride + j] != kGuard;
    // Threads in a scrambled order, 7 at a time, over both kernels.
    std::vector<double> RES(nodes * stride, kGuard), CHG = RES, JR(entries * stride + 1, kGuard), JQ = JR, RES2 = RES, JR2 = JR;
    constexpr size_t groups = (n + 6) / 7;   // 43, prime
    for (size_t g = 0; g < groups; ++g) {
      const size_t first = (g * 29 + 5) % groups * 7, count = std::min<size_t>(7, n - first);
      nodesFn(first, count, stride, V.data(), P.data(), C.data(), card.data(), T, 0.0, RES.data(), CHG.data(), JR.data(), JQ.data(), prev.data(), next.data(), status.data());
      resistFn(first, count, stride, V.data(), P.data(), C.data(), card.data(), T, 0.0, RES2.data(), JR2.data(), prev.data(), next.data(), nullptr);
    }
    auto same = [](double a, double b) { return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b); };
    for (size_t i = 0; i < stride; ++i) {
      if (i >= n) {
        for (size_t k = 0; k < nodes; ++k) stray += RES[k * stride + i] != kGuard || CHG[k * stride + i] != kGuard || RES2[k * stride + i] != kGuard;
        for (size_t k = 0; k < entries; ++k) stray += JR[k * stride + i] != kGuard || JQ[k * stride + i] != kGuard || JR2[k * stride + i] != kGuard;
        stray += status[i] != 77;
        continue;
      }
      std::vector<double> v(nodes), r(nodes), q(nodes), jr(entries + 1, kGuard), jq(entries + 1, kGuard), s(states + 1), t(states + 1);
      for (size_t k = 0; k < nodes; ++k) v[k] = V[k * stride + i];
      const uint32_t st = m->eval_nodes(v.data(), cardP[card[i]].data(), cardC[card[i]].data(), T, 0.0, r.data(), q.data(), jr.data(), jq.data(), s.data(), t.data(), nullptr);
      statusDiffer += st != status[i];
      for (size_t k = 0; k < nodes; ++k) differ += !same(r[k], RES[k * stride + i]) + !same(q[k], CHG[k * stride + i]) + !same(r[k], RES2[k * stride + i]);
      for (size_t k = 0; k < entries; ++k) differ += !same(jr[k], JR[k * stride + i]) + !same(jq[k], JQ[k * stride + i]) + !same(jr[k], JR2[k * stride + i]);
    }
    if (setupDiffer + stray + differ + statusDiffer)
      ut::fail(__FILE__, __LINE__, std::format("{}: {} doubles differ from eval_nodes, {} cached values from setup, {} statuses; {} elements written that must not be", name, differ, setupDiffer,
                                               statusDiffer, stray));
  }
}

TEST(a_library_holds_gpu_images_or_says_why_not) {
  const GpuTarget nvidia = parseGpuTarget("nvptx64").value(), amd = parseGpuTarget("amdgcn:gfx90a").value();
  if (!gpuTargetError(nvidia).empty() || !gpuTargetError(amd).empty()) return;   // an LLVM without the targets
  Dir dir("gpu-lib");
  const std::string src = dir / "two.va", lib = dir / "two.so", again = dir / "again.so", cache = dir / "cache";
  std::ofstream(src) << kPrelude << kKernelModels[1][1] << "module hist(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 1e-3 * absdelay(V(a, c), 1n) + white_noise(1e-20, \"t\"); endmodule\n";
  std::string messages;
  CHECK(compile({"--emit=shared", "--gpu=nvptx64,amdgcn:gfx90a", "--cache-dir=" + cache, "-o", lib, src}, &messages));
  CHECK(messages.find("VA0906") != std::string::npos && messages.find("`absdelay`") != std::string::npos && messages.find("`white_noise`") != std::string::npos);
  // from the cache: the same library
  CHECK(compile({"--emit=shared", "--gpu=nvptx64,amdgcn:gfx90a", "--cache-dir=" + cache, "-o", again, src}, &messages));
  CHECK(!slurp(lib).empty() && slurp(lib) == slurp(again));
  const vams_model *m = loadModel(lib, "kmos"), *refused = loadModel(lib, "hist");
  CHECK(m && refused);
  if (!m || !refused) return;
  CHECK_EQ(refused->num_gpu_images, 0u);
  CHECK(refused->gpu_missing && std::string(refused->gpu_missing) == "`absdelay`, `white_noise`" && refused->eval_nodes);
  CHECK(!m->gpu_missing);
  CHECK_EQ(m->num_gpu_images, 2u);
  if (m->num_gpu_images != 2) return;
  const vams_gpu_image &p = *m->gpu_images[0], &a = *m->gpu_images[1];
  CHECK(p.target == VAMS_GPU_NVPTX64 && p.format == VAMS_GPU_PTX && std::string(p.cpu) == "sm_75");
  CHECK(a.target == VAMS_GPU_AMDGCN && a.format == VAMS_GPU_HSACO && std::string(a.cpu) == "gfx90a");
  // PTX: a NUL-terminated text with the three entries, no call left open, no unrounded arithmetic
  // (an assembler may fuse that)
  const std::string ptx(static_cast<const char*>(p.image));
  CHECK_EQ(ptx.size(), p.image_size);
  for (const char* entry : {p.eval_nodes, p.eval_nodes_resist, p.setup}) CHECK(entry && ptx.find(".visible .entry " + std::string(entry) + "(") != std::string::npos);
  CHECK(ptx.find(".target sm_75") != std::string::npos && ptx.find(".extern") == std::string::npos);
  for (const char* op : {"add.f64", "sub.f64", "mul.f64", "div.f64", "mad.f64"}) CHECK(ptx.find(op) == std::string::npos);
  // the code object: a shared ELF object for an AMD GPU with a kernel descriptor per entry
  Elf64_Ehdr eh;
  CHECK(a.image_size > sizeof eh);
  std::memcpy(&eh, a.image, sizeof eh);
  CHECK(std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 && eh.e_type == ET_DYN && eh.e_machine == 224);   // EM_AMDGPU
  const std::string elf(static_cast<const char*>(a.image), a.image_size);
  for (const char* entry : {a.eval_nodes, a.eval_nodes_resist, a.setup}) CHECK(entry && elf.find(std::string(entry) + ".kd") != std::string::npos);
}

TEST(gpu_options_are_checked) {
  auto refused = [](std::vector<std::string> args) { return !parseArgs(args).has_value(); };
  CHECK(refused({"--gpu=spirv", "a.va"}));
  CHECK(refused({"--gpu=nvptx64:", "a.va"}));
  CHECK(refused({"--gpu=nvptx64,amdgcn", "a.va"}));            // two images, one output
  CHECK(refused({"--gpu=amdgcn", "a.va"}));                    // binary, no -o
  CHECK(refused({"--gpu=nvptx64", "--emit=exe", "a.va"}));
  CHECK(refused({"--gpu=host", "--emit=shared", "a.va"}));
  CHECK(refused({"--gpu=nvptx64", "--run", "a.va"}));
  CHECK(!refused({"--gpu=nvptx64:sm_90,amdgcn", "--emit=lib", "a.va"}));
  CHECK(!gpuTargetError(parseGpuTarget("nvptx64:gfx906").value()).empty());
}
