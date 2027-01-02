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
#include "../runtime/vams_sim.h"
#include "helpers.h"
#include "kernel_models.h"
#include "vams/backend/codegen.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {

struct Dir {
  fs::path path;
  explicit Dir(const char* what)
      : path(fs::temp_directory_path() / (std::string("vera-ut-") + what + "-" + std::to_string(getpid()))) {
    fs::create_directories(path);
  }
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
  if (messages)
    *messages = options ? err : options.error();
  else if (status != 0)
    ut::fail(__FILE__, __LINE__, err);
  return status == 0;
}
std::string slurp(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), {}};
}
const vams_model* loadModel(const std::string& library, const std::string& name) {
  void* handle = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);  // stays loaded: the descriptor is used to the end
  return handle ? static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str())) : nullptr;
}

using NodesFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* V, const double* P,
                         const double* cache, const uint32_t* card, double temperature, double abstime, double* RES,
                         double* CHG, double* JR, double* JQ, const double* prev, double* next, uint32_t* status,
                         const vams_lane_env* env);
using ResistFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* V, const double* P,
                          const double* cache, const uint32_t* card, double temperature, double abstime, double* RES,
                          double* JR, const double* prev, double* next, uint32_t* status, const vams_lane_env* env);
using SetupFn = void (*)(uint64_t first, uint64_t count, uint64_t stride, const double* P, const uint32_t* card,
                         double temperature, const double* temperatures, double* cache);

// A model as a library and its device code for this machine (--gpu=host).
struct Device {
  const vams_model* m = nullptr;
  NodesFn nodes = nullptr;
  ResistFn resist = nullptr;
  SetupFn setup = nullptr;
};
Device device(const Dir& dir, const std::string& name, const std::string& text) {
  Device d;
  const std::string src = dir / (name + ".va"), lib = dir / (name + ".so"), object = dir / (name + ".o"),
                    code = dir / (name + "-gpu.so");
  std::ofstream(src) << kPrelude << text;
  if (!compile({"--emit=shared", "--gpu=nvptx64", "-o", lib, src}) || !compile({"--gpu=host", "-o", object, src}))
    return d;
  // nothing but the C library's rounding functions may be left to link (a CPU below SSE4.1)
  CHECK_EQ(std::system(("cc -shared -Wl,--no-undefined -o '" + code + "' '" + object + "' -lm").c_str()), 0);
  d.m = loadModel(lib, name);
  void* handle = dlopen(code.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!d.m || !handle) {
    ut::fail(__FILE__, __LINE__, name + ": the library or the device object does not load");
    d.m = nullptr;
    return d;
  }
  auto symbol = [&](const char* suffix) {
    return dlsym(handle, (name + suffix).c_str());
  };
  d.nodes = reinterpret_cast<NodesFn>(symbol("_gpu_eval_nodes"));
  d.resist = reinterpret_cast<ResistFn>(symbol("_gpu_eval_nodes_resist"));
  d.setup = reinterpret_cast<SetupFn>(symbol("_gpu_setup"));
  // a long kernel, and one whose set-up reads flags, has none on a GPU
  CHECK(d.nodes && d.resist && (!d.setup || d.m->setup));
  if (!d.nodes || !d.resist) d.m = nullptr;
  return d;
}
bool same(double a, double b) {
  return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
}

}  // namespace

TEST(a_gpu_thread_computes_the_bits_of_eval_nodes) {
  Dir dir("gpu-host");
  constexpr size_t n = 301, stride = 320, cards = 5;  // n is no multiple of anything; lanes n .. stride - 1 must stay
  constexpr double T = 327.15, kGuard = -1.2345678e300;
  for (auto [name, text] : kKernelModels) {
    const Device code = device(dir, name, text);
    const vams_model* m = code.m;
    if (!m) continue;
    const NodesFn nodesFn = code.nodes;
    const ResistFn resistFn = code.resist;
    const SetupFn setupFn = code.setup;
    const size_t nodes = m->num_nodes, entries = m->num_jac_entries, params = m->num_params, caches = m->num_cache,
                 states = m->num_state;
    std::mt19937_64 rng(11);
    std::uniform_real_distribution<double> bias(-1.2, 1.2), spread(0.8, 1.2);
    std::vector<double> V(nodes * stride + 1), P(params * stride + 1), C(caches * stride + 1, kGuard),
        prev(states * stride + 1), next(states * stride + 1);
    std::vector<uint32_t> card(stride), status(stride, 77);
    for (double& v : V) v = bias(rng);
    for (size_t i = 0; i < stride; ++i) card[i] = static_cast<uint32_t>((i * 7 + 3) % cards);
    // a handful of cards that all instances share, set up on the device
    for (size_t j = 0; j < cards; ++j)
      for (size_t k = 0; k < params; ++k) P[k * stride + j] = m->param_defaults[k] * spread(rng);
    if (setupFn) setupFn(0, cards, stride, P.data(), nullptr, T, nullptr, C.data());
    size_t setupDiffer = 0, stray = 0, differ = 0, statusDiffer = 0;
    std::vector<std::vector<double>> cardP(cards, std::vector<double>(params + 1)),
        cardC(cards, std::vector<double>(caches + 1));
    for (size_t j = 0; j < cards; ++j) {
      for (size_t k = 0; k < params; ++k) cardP[j][k] = P[k * stride + j];
      if (m->setup) m->setup(cardP[j].data(), T, cardC[j].data());
      for (size_t k = 0; k < caches && setupFn; ++k)
        setupDiffer += std::bit_cast<uint64_t>(cardC[j][k]) != std::bit_cast<uint64_t>(C[k * stride + j]);
    }
    for (size_t k = 0; k < caches; ++k)
      for (size_t j = cards; j < stride; ++j) stray += C[k * stride + j] != kGuard;
    // Threads in a scrambled order, 7 at a time, over both kernels.
    std::vector<double> RES(nodes * stride, kGuard), CHG = RES, JR(entries * stride + 1, kGuard), JQ = JR, RES2 = RES,
                                                     JR2 = JR;
    constexpr size_t groups = (n + 6) / 7;  // 43, prime
    for (size_t g = 0; g < groups; ++g) {
      const size_t first = (g * 29 + 5) % groups * 7, count = std::min<size_t>(7, n - first);
      nodesFn(first, count, stride, V.data(), P.data(), C.data(), card.data(), T, 0.0, RES.data(), CHG.data(),
              JR.data(), JQ.data(), prev.data(), next.data(), status.data(), nullptr);
      resistFn(first, count, stride, V.data(), P.data(), C.data(), card.data(), T, 0.0, RES2.data(), JR2.data(),
               prev.data(), next.data(), nullptr, nullptr);
    }
    for (size_t i = 0; i < stride; ++i) {
      if (i >= n) {
        for (size_t k = 0; k < nodes; ++k)
          stray += RES[k * stride + i] != kGuard || CHG[k * stride + i] != kGuard || RES2[k * stride + i] != kGuard;
        for (size_t k = 0; k < entries; ++k)
          stray += JR[k * stride + i] != kGuard || JQ[k * stride + i] != kGuard || JR2[k * stride + i] != kGuard;
        stray += status[i] != 77;
        continue;
      }
      std::vector<double> v(nodes), r(nodes), q(nodes), jr(entries + 1, kGuard), jq(entries + 1, kGuard), s(states + 1),
          t(states + 1);
      for (size_t k = 0; k < nodes; ++k) v[k] = V[k * stride + i];
      const uint32_t st = m->eval_nodes(v.data(), cardP[card[i]].data(), cardC[card[i]].data(), T, 0.0, r.data(),
                                        q.data(), jr.data(), jq.data(), s.data(), t.data(), nullptr);
      statusDiffer += st != status[i];
      for (size_t k = 0; k < nodes; ++k)
        differ +=
            !same(r[k], RES[k * stride + i]) + !same(q[k], CHG[k * stride + i]) + !same(r[k], RES2[k * stride + i]);
      for (size_t k = 0; k < entries; ++k)
        differ +=
            !same(jr[k], JR[k * stride + i]) + !same(jq[k], JQ[k * stride + i]) + !same(jr[k], JR2[k * stride + i]);
    }
    if (setupDiffer + stray + differ + statusDiffer)
      ut::fail(__FILE__, __LINE__,
               std::format("{}: {} doubles differ from eval_nodes, {} cached values from setup, {} statuses; {} "
                           "elements written that must not be",
                           name, differ, setupDiffer, statusDiffer, stray));
  }
}

// The same with a temperature for every instance: the cards' lanes in P, a cache of its own.
TEST(a_gpu_thread_has_a_temperature_of_its_own) {
  Dir dir("gpu-temp");
  constexpr size_t n = 64, stride = 67, cards = 3;
  for (size_t which : {0u, 1u, 3u}) {  // two without control flow, one with
    const std::string name = kKernelModels[which][0];
    const Device code = device(dir, name, kKernelModels[which][1]);
    const vams_model* m = code.m;
    if (!m) continue;
    const size_t nodes = m->num_nodes, entries = m->num_jac_entries, params = m->num_params, caches = m->num_cache;
    std::vector<double> V(nodes * stride), P(params * stride + 1), C(caches * stride + 1), T(stride),
        RES(nodes * stride), CHG = RES, JR(entries * stride), JQ = JR;
    std::vector<double> prev(m->num_state * stride + 1), next = prev;
    std::vector<uint32_t> card(stride);
    std::mt19937_64 rng(5);
    std::uniform_real_distribution<double> bias(-1.0, 1.0), kelvin(250.0, 400.0), spread(0.8, 1.2);
    for (double& v : V) v = bias(rng);
    for (double& t : T) t = kelvin(rng);
    for (size_t i = 0; i < stride; ++i) card[i] = static_cast<uint32_t>(i * 2 % cards);
    for (size_t k = 0; k < params; ++k)
      for (size_t j = 0; j < cards; ++j) P[k * stride + j] = m->param_defaults[k] * spread(rng);
    if (code.setup) code.setup(0, n, stride, P.data(), card.data(), 1.0, T.data(), C.data());
    vams_lane_env env{};
    env.temperature = T.data();
    env.flags = VAMS_LANE_OWN_CACHE;
    code.nodes(0, n, stride, V.data(), P.data(), C.data(), card.data(), 1.0, 0.0, RES.data(), CHG.data(), JR.data(),
               JQ.data(), prev.data(), next.data(), nullptr, &env);
    size_t differ = 0;
    for (size_t i = 0; i < n; ++i) {
      std::vector<double> v(nodes), p(params + 1), c(caches + 1), r(nodes), q(nodes), jr(entries), jq(entries);
      for (size_t k = 0; k < nodes; ++k) v[k] = V[k * stride + i];
      for (size_t k = 0; k < params; ++k) p[k] = P[k * stride + card[i]];
      if (m->setup) m->setup(p.data(), T[i], c.data());
      m->eval_nodes(v.data(), p.data(), c.data(), T[i], 0.0, r.data(), q.data(), jr.data(), jq.data(), prev.data(),
                    next.data(), nullptr);
      for (size_t k = 0; k < nodes; ++k) differ += !same(r[k], RES[k * stride + i]) + !same(q[k], CHG[k * stride + i]);
      for (size_t k = 0; k < entries; ++k)
        differ += !same(jr[k], JR[k * stride + i]) + !same(jq[k], JQ[k * stride + i]);
    }
    if (differ) ut::fail(__FILE__, __LINE__, std::format("{}: {} doubles differ", name, differ));
  }
}

// What a kernel reads and writes besides the numbers: vams_lane_env against vams_env and what the
// context recorded, over the analyses and the ways to limit.
TEST(a_gpu_thread_has_the_limits_sources_and_tasks_of_eval_nodes) {
  Dir dir("gpu-env");
  constexpr size_t n = 203, stride = 211, cards = 4;
  constexpr double T = 310.0;
  for (auto [name, text] : kEnvModels) {
    const Device code = device(dir, name, text);
    const vams_model* m = code.m;
    if (!m) continue;
    const size_t nodes = m->num_nodes, entries = m->num_jac_entries, params = m->num_params, states = m->num_state,
                 limits = m->num_limits, noises = 3 * m->num_noise, acs = 3 * m->num_ac;
    CHECK(m->num_gpu_images == 1 && m->gpu_images[0]->flags == VAMS_GPU_NEEDS_ENV);
    std::mt19937_64 rng(3);
    std::uniform_real_distribution<double> bias(-1.2, 1.2), spread(0.8, 1.2);
    size_t differ = 0, statuses = 0;
    uint32_t seen = 0;
    vams_ctx* ctx = vams_ctx_new();
    // a $limit has a site, and nothing in it
    std::vector<vams_op_state> accepted(m->num_op_sites + 1), sites(m->num_op_sites + 1);
    for (int round = 0; round < 8; ++round) {
      std::vector<double> V(nodes * stride), P(params * stride), prev(states * stride + 1),
          next = prev, RES(nodes * stride), CHG = RES, JR(entries * stride), JQ = JR, RES2 = RES, JR2 = JR;
      std::vector<double> limPrev(limits * stride + 1), limNext = limPrev, limRhs = RES, limRhsQ = RES,
                                                        noise(noises * stride + 1), ac(acs * stride + 1), bound(stride),
                                                        mfactor(stride);
      std::vector<uint8_t> given(params * stride), ports(m->num_terminals * stride), mode(m->num_flows * stride + 1);
      std::vector<uint32_t> card(stride), status(stride), status2(stride);
      for (double& v : V) v = bias(rng);
      for (double& v : limPrev) v = bias(rng) * 3.0;
      // 0 reads as 1
      for (size_t i = 0; i < stride; ++i)
        card[i] = static_cast<uint32_t>(i * 3 % cards), mfactor[i] = static_cast<double>(i % 4);
      for (size_t k = 0; k < params; ++k)
        for (size_t j = 0; j < cards; ++j)
          P[k * stride + j] = std::string(m->param_names[k]) == "how" ? 1.0 + static_cast<double>(j % 2)
                                                                      : m->param_defaults[k] * spread(rng),
                         given[k * stride + j] = (k + j) % 2;
      for (uint8_t& c : ports) c = rng() % 2;
      vams_ctx_clear_simparams(ctx);
      std::vector<double> simparam(m->num_simparams + 1, std::nan(""));
      for (uint32_t k = 0; k < m->num_simparams; ++k) {
        const std::string s = m->simparams[k];
        if (s == "unknown" || (s == "needed" && round % 3 == 0)) continue;
        simparam[k] = s == "gmin" ? 1e-9 : 7.0;
        vams_ctx_set_simparam(ctx, {s.data(), s.size()}, simparam[k]);
      }
      static constexpr uint8_t kAnalyses[] = {VAMS_SIM_STATIC, VAMS_SIM_TRAN, VAMS_SIM_NOISE,   VAMS_SIM_AC,
                                              VAMS_SIM_DC,     VAMS_SIM_IC,   VAMS_SIM_NODESET, VAMS_SIM_TRAN};
      static constexpr uint32_t kLimits[] = {VAMS_LIM_INIT, VAMS_LIM_ENABLE, VAMS_LIM_ENABLE, 0};
      vams_step step{};
      step.abstime = 1e-9, step.temperature = T, step.analysis = kAnalyses[round], step.initial_step = round < 4,
      step.final_step = round >= 4, step.iteration = round + 1;
      vams_lane_env env{};
      env.analysis = step.analysis, env.initial_step = step.initial_step, env.final_step = step.final_step,
      env.iteration = step.iteration, env.lim_flags = kLimits[round % 4];
      env.simparam = simparam.data(), env.mfactor = mfactor.data(),
      env.param_given = round == 5 ? nullptr : given.data(), env.port_connected = round == 6 ? nullptr : ports.data();
      env.lim_prev = limPrev.data(), env.lim_next = limNext.data(), env.lim_rhs = limRhs.data(),
      env.lim_rhs_q = limRhsQ.data(), env.noise = noise.data(), env.ac = ac.data();
      env.bound_step = bound.data(), env.flow_mode = mode.data();
      std::vector<double> cells(m->num_cache * stride + 1);
      if (code.setup) code.setup(0, cards, stride, P.data(), nullptr, T, nullptr, cells.data());
      code.nodes(0, n, stride, V.data(), P.data(), cells.data(), card.data(), T, 1e-9, RES.data(), CHG.data(),
                 JR.data(), JQ.data(), prev.data(), next.data(), status.data(), &env);
      vams_lane_env quiet = env;  // the outputs nobody wants
      quiet.lim_next = quiet.lim_rhs = quiet.lim_rhs_q = quiet.noise = quiet.ac = quiet.bound_step = nullptr,
      quiet.flow_mode = nullptr;
      code.resist(0, n, stride, V.data(), P.data(), cells.data(), card.data(), T, 1e-9, RES2.data(), JR2.data(),
                  prev.data(), next.data(), status2.data(), &quiet);
      for (size_t i = 0; i < n; ++i) {
        std::vector<double> v(nodes), p(params), r(nodes), q(nodes), jr(entries), jq(entries), s(states + 1),
            t(states + 1), lp(limits + 1), ln(limits + 1), lr(nodes), lq(nodes), no(noises + 1), a(acs + 1);
        std::vector<uint8_t> g(params + 1), pc(m->num_terminals + 1), fm(m->num_flows + 1);
        for (size_t k = 0; k < nodes; ++k) v[k] = V[k * stride + i];
        for (size_t k = 0; k < params; ++k) p[k] = P[k * stride + card[i]], g[k] = given[k * stride + card[i]];
        for (size_t k = 0; k < m->num_terminals; ++k) pc[k] = ports[k * stride + i];
        for (size_t k = 0; k < limits; ++k) lp[k] = limPrev[k * stride + i];
        vams_env e{};
        e.step = &step, e.ctx = ctx, e.op_acc = accepted.data(), e.op_next = sites.data(),
        e.param_given = env.param_given ? g.data() : nullptr,
        e.port_connected = env.port_connected ? pc.data() : nullptr, e.mfactor = mfactor[i],
        e.lim_flags = env.lim_flags;
        e.lim_prev = lp.data(), e.lim_next = ln.data(), e.lim_rhs = lr.data(), e.lim_rhs_q = lq.data(),
        e.noise = no.data(), e.ac = a.data(), e.flow_mode = fm.data();
        e.ctx_used = 1;  // the instances share a context
        std::vector<double> c(m->num_cache + 1);
        if (m->setup_env)
          m->setup_env(p.data(), T, c.data(), &e);
        else if (m->setup)
          m->setup(p.data(), T, c.data());
        uint32_t st = m->eval_nodes(v.data(), p.data(), c.data(), T, 1e-9, r.data(), q.data(), jr.data(), jq.data(),
                                    s.data(), t.data(), &e);
        if (m->eval_nodes_noise) m->eval_nodes_noise(v.data(), p.data(), c.data(), T, 1e-9, s.data(), &e);
        // the bits vams_contract.eval adds (runtime/vams_device.c run)
        const vams_outcome o = vams_ctx_outcome(ctx);
        st |= (e.limited ? VAMS_STATUS_LIMITED : 0) | (o.fatal || vams_ctx_failure(ctx).len ? VAMS_STATUS_FATAL : 0) |
              (o.fatal == 2 ? VAMS_STATUS_FATAL2 : 0) | (o.errors ? VAMS_STATUS_ERROR : 0) |
              (o.finish ? VAMS_STATUS_FINISH : 0) | (o.stop ? VAMS_STATUS_STOP : 0) |
              (o.discontinuity ? VAMS_STATUS_DISCONTINUITY : 0) | (o.veto ? VAMS_STATUS_VETO : 0) |
              (vams_ctx_text(ctx).len ? VAMS_STATUS_TEXT : 0);
        seen |= st;
        statuses += (st != status[i]) + (st != status2[i]);
        for (size_t k = 0; k < nodes; ++k)
          differ += !same(r[k], RES[k * stride + i]) + !same(q[k], CHG[k * stride + i]) +
                    !same(r[k], RES2[k * stride + i]) + !same(lr[k], limRhs[k * stride + i]) +
                    !same(lq[k], limRhsQ[k * stride + i]);
        for (size_t k = 0; k < entries; ++k)
          differ +=
              !same(jr[k], JR[k * stride + i]) + !same(jq[k], JQ[k * stride + i]) + !same(jr[k], JR2[k * stride + i]);
        for (size_t k = 0; k < limits; ++k) differ += !same(ln[k], limNext[k * stride + i]);
        for (size_t k = 0; k < noises; ++k) differ += !same(no[k], noise[k * stride + i]);
        for (size_t k = 0; k < acs; ++k) differ += !same(a[k], ac[k * stride + i]);
        for (size_t k = 0; k < m->num_flows; ++k) differ += fm[k] != mode[k * stride + i];
        if (std::string(name) == "kfet") differ += !same(o.bound_step, bound[i]);
      }
    }
    vams_ctx_free(ctx);
    if (differ + statuses)
      ut::fail(
          __FILE__, __LINE__,
          std::format("{}: {} values differ from eval_nodes with a vams_env, {} statuses", name, differ, statuses));
    if (std::string(name) == "kfet")  // the test reaches every bit there is
      CHECK_EQ(seen, VAMS_STATUS_LIMITED | VAMS_STATUS_FATAL | VAMS_STATUS_FATAL2 | VAMS_STATUS_ERROR |
                         VAMS_STATUS_FINISH | VAMS_STATUS_STOP | VAMS_STATUS_DISCONTINUITY | VAMS_STATUS_VETO |
                         VAMS_STATUS_TEXT);
  }
}

TEST(a_library_holds_gpu_images_or_says_why_not) {
  const GpuTarget nvidia{GpuTarget::Nvptx64, "sm_75"}, amd{GpuTarget::Amdgcn, "gfx90a"};
  if (!gpuTargetError(nvidia).empty() || !gpuTargetError(amd).empty()) return;  // an LLVM without the targets
  Dir dir("gpu-lib");
  const std::string src = dir / "two.va", lib = dir / "two.so", again = dir / "again.so", cache = dir / "cache";
  std::ofstream(src) << kPrelude << kKernelModels[1][1]
                     << "module hist(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 1e-3 * absdelay(V(a, c), "
                        "1n) + white_noise(1e-20, \"t\"); endmodule\n";
  std::string messages;
  CHECK(compile({"--emit=shared", "--gpu=nvptx64,amdgcn:gfx90a", "--cache-dir=" + cache, "-o", lib, src}, &messages));
  CHECK(messages.find("VA0906") != std::string::npos && messages.find("`absdelay`") != std::string::npos);
  // from the cache: the same library
  CHECK(compile({"--emit=shared", "--gpu=nvptx64,amdgcn:gfx90a", "--cache-dir=" + cache, "-o", again, src}, &messages));
  CHECK(!slurp(lib).empty() && slurp(lib) == slurp(again));
  const vams_model *m = loadModel(lib, "kmos"), *refused = loadModel(lib, "hist");
  CHECK(m && refused);
  if (!m || !refused) return;
  CHECK_EQ(refused->num_gpu_images, 0u);
  CHECK(refused->gpu_missing && std::string(refused->gpu_missing) == "`absdelay`" && refused->eval_nodes);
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
  for (const char* entry : {p.eval_nodes, p.eval_nodes_resist, p.setup})
    CHECK(entry && ptx.find(".visible .entry " + std::string(entry) + "(") != std::string::npos);
  CHECK(ptx.find(".target sm_75") != std::string::npos && ptx.find(".extern") == std::string::npos);
  for (const char* op : {"add.f64", "sub.f64", "mul.f64", "div.f64", "mad.f64"})
    CHECK(ptx.find(op) == std::string::npos);
  // the code object: a shared ELF object for an AMD GPU with a kernel descriptor per entry
  Elf64_Ehdr eh;
  CHECK(a.image_size > sizeof eh);
  std::memcpy(&eh, a.image, sizeof eh);
  CHECK(std::memcmp(eh.e_ident, ELFMAG, SELFMAG) == 0 && eh.e_type == ET_DYN && eh.e_machine == 224);  // EM_AMDGPU
  const std::string elf(static_cast<const char*>(a.image), a.image_size);
  for (const char* entry : {a.eval_nodes, a.eval_nodes_resist, a.setup})
    CHECK(entry && elf.find(std::string(entry) + ".kd") != std::string::npos);
}

TEST(a_link_that_fails_says_what_the_linker_said) {
  if (findLld().empty()) return;
  auto linked = linkWithLld({}, {"-shared", "--no-such-flag"});
  CHECK(!linked && linked.error().contains("no-such-flag") && linked.error().contains("ld.lld"));
}

TEST(gpu_options_are_checked) {
  auto refused = [](std::vector<std::string> args) {
    return !parseArgs(args).has_value();
  };
  CHECK(refused({"--gpu=spirv", "a.va"}));
  CHECK(refused({"--gpu=nvptx64:", "a.va"}));
  CHECK(refused({"--gpu=nvptx64,amdgcn", "a.va"}));  // two images, one output
  CHECK(refused({"--gpu=amdgcn", "a.va"}));          // binary, no -o
  CHECK(refused({"--gpu=nvptx64", "--emit=exe", "a.va"}));
  CHECK(refused({"--gpu=host", "--emit=shared", "a.va"}));
  CHECK(refused({"--gpu=nvptx64", "--run", "a.va"}));
  CHECK(!refused({"--gpu=nvptx64:sm_90,amdgcn", "--emit=lib", "a.va"}));
  CHECK(!gpuTargetError(GpuTarget{GpuTarget::Nvptx64, "gfx906"}).empty());
}
