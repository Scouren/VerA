// eval_nodes_batch of modules that read and write vams_env (runtime/vams_batch.c, the group kernels of
// src/backend/kernel/) against eval_nodes, instance by instance: the arrays, what goes back into
// each environment, and what each context recorded, the text included.
#include <dlfcn.h>
#include <unistd.h>

#include <bit>
#include <cmath>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "../runtime/vams_model.h"
#include "../runtime/vams_sim.h"
#include "helpers.h"
#include "kernel_models.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {

bool same(double a, double b) {
  return std::bit_cast<uint64_t>(a) == std::bit_cast<uint64_t>(b);
}

// One instance's environment and everything it points at.
struct Instance {
  vams_step step{};
  vams_ctx* ctx = nullptr;
  std::vector<vams_op_state> acc, nxt;
  std::vector<uint8_t> given, ports, mode;
  std::vector<double> limPrev, limNext, limRhs, limRhsQ, noise, ac;
  vams_env env{};
};

struct Batch {
  const vams_model* m;
  uint64_t n, stride;
  std::vector<double> V, P, prev;
  std::vector<double> RES, CHG, JR, JQ, next;
  std::vector<Instance> inst;
  std::vector<double> cache;  // what the card and the temperature determine (setUp)
};

// Each instance's cache, with its environment (the given flags, the ports, $mfactor) or without one.
void setUp(Batch& b, bool envs) {
  const vams_model* m = b.m;
  b.cache.assign(m->num_cache * b.stride + 1, 0.0);
  for (uint64_t i = 0; i < b.n; ++i) {
    std::vector<double> p(m->num_params + 1), c(m->num_cache + 1);
    for (size_t k = 0; k < m->num_params; ++k) p[k] = b.P[k * b.stride + i];
    if (envs && m->setup_env)
      m->setup_env(p.data(), 310.0, c.data(), &b.inst[i].env);
    else if (m->setup)
      m->setup(p.data(), 310.0, c.data());
    for (size_t k = 0; k < m->num_cache; ++k) b.cache[k * b.stride + i] = c[k];
  }
}

Batch make(const vams_model* m, uint64_t n, uint64_t stride, int round) {
  Batch b{m, n, stride, {}, {}, {}, {}, {}, {}, {}, {}, std::vector<Instance>(n), {}};
  std::mt19937_64 rng(100 + round);
  std::uniform_real_distribution<double> bias(-1.2, 1.2), spread(0.8, 1.2);
  b.V.resize(m->num_nodes * stride), b.P.resize(m->num_params * stride + 1), b.prev.resize(m->num_state * stride + 1),
      b.next.resize(m->num_state * stride + 1);
  b.RES.resize(m->num_nodes * stride), b.CHG = b.RES, b.JR.resize(m->num_jac_entries * stride + 1), b.JQ = b.JR;
  for (double& v : b.V) v = bias(rng);
  for (size_t k = 0; k < m->num_params; ++k)
    for (size_t i = 0; i < n; ++i) {
      // round 1: a card for some 20 instances; round 4: one for all; else each its own
      if (i != 0 && (round == 4 || (round == 1 && i % 20 != 0)))
        b.P[k * stride + i] = b.P[k * stride + i - 1];
      else
        b.P[k * stride + i] = std::string(m->param_names[k]) == "how" ? 1.0 + static_cast<double>(i % 2)
                                                                      : m->param_defaults[k] * spread(rng);
    }
  static constexpr uint8_t kAnalyses[] = {VAMS_ANALYSIS_TRAN, VAMS_ANALYSIS_STATIC, VAMS_ANALYSIS_NOISE,
                                          VAMS_ANALYSIS_AC, VAMS_ANALYSIS_DC};
  for (size_t i = 0; i < n; ++i) {
    Instance& x = b.inst[i];
    x.step.abstime = 1e-9, x.step.temperature = 310.0, x.step.analysis = kAnalyses[round % 5],
    x.step.initial_step = round % 2 == 0, x.step.final_step = round % 3 == 0, x.step.iteration = round + 1;
    // another one than its group
    if (round >= 2 && i % 11 == 5) x.step.analysis = VAMS_ANALYSIS_IC, x.step.iteration = 9;
    x.ctx = vams_ctx_new();
    vams_ctx_set_simparam(x.ctx, {"gmin", 4}, 1e-9);
    if (round != 1) vams_ctx_set_simparam(x.ctx, {"needed", 6}, i % 17 == 3 ? 5.0 : 7.0);
    x.acc.resize(m->num_op_sites + 1), x.nxt.resize(m->num_op_sites + 1);
    x.given.resize(m->num_params + 1), x.ports.resize(m->num_terminals + 1), x.mode.assign(m->num_flows + 1, 7);
    for (uint8_t& g : x.given) g = rng() % 2;
    for (uint8_t& g : x.ports) g = rng() % 2;
    x.limPrev.resize(m->num_limits + 1), x.limNext = x.limPrev, x.limRhs.resize(m->num_nodes), x.limRhsQ = x.limRhs,
                                         x.noise.resize(3 * m->num_noise + 1), x.ac.resize(3 * m->num_ac + 1);
    for (double& v : x.limPrev) v = 3.0 * bias(rng);
    vams_env& e = x.env;
    e.step = &x.step, e.ctx = x.ctx, e.op_acc = x.acc.data(), e.op_next = x.nxt.data(),
    e.mfactor = static_cast<double>(i % 4),
    e.lim_flags = round % 4 == 3   ? VAMS_LIM_INIT
                  : round % 4 == 2 ? 0
                                   : VAMS_LIM_ENABLE;
    if (i % 5 != 4) e.param_given = x.given.data(), e.port_connected = x.ports.data();
    e.lim_prev = x.limPrev.data(), e.domain_errors = i % 13 == 7;
    if (i % 7 != 6)
      e.lim_next = x.limNext.data(), e.lim_rhs = x.limRhs.data(), e.lim_rhs_q = x.limRhsQ.data(),
      e.noise = x.noise.data(), e.ac = x.ac.data(), e.flow_mode = x.mode.data();
  }
  return b;
}
void release(Batch& b) {
  for (Instance& x : b.inst) {
    vams_ctx_free(x.ctx);
    for (vams_op_state& s : x.acc) vams_op_state_free(&s);
    for (vams_op_state& s : x.nxt) vams_op_state_free(&s);
  }
}

// The batch by eval_nodes.
uint32_t oneByOne(Batch& b, bool envs) {
  const vams_model* m = b.m;
  uint32_t all = 0;
  for (uint64_t i = 0; i < b.n; ++i) {
    std::vector<double> v(m->num_nodes), p(m->num_params + 1), r(m->num_nodes), q(m->num_nodes),
        jr(m->num_jac_entries + 1), jq(m->num_jac_entries + 1), s(m->num_state + 1), t(m->num_state + 1),
        c(m->num_cache + 1);
    for (size_t k = 0; k < m->num_cache; ++k) c[k] = b.cache[k * b.stride + i];
    for (size_t k = 0; k < v.size(); ++k) v[k] = b.V[k * b.stride + i];
    for (size_t k = 0; k < m->num_params; ++k) p[k] = b.P[k * b.stride + i];
    for (size_t k = 0; k < m->num_state; ++k) s[k] = b.prev[k * b.stride + i];
    all |= m->eval_nodes(v.data(), p.data(), c.data(), 310.0, 1e-9, r.data(), q.data(), jr.data(), jq.data(), s.data(),
                         t.data(), envs ? &b.inst[i].env : nullptr);
    for (size_t k = 0; k < v.size(); ++k) b.RES[k * b.stride + i] = r[k], b.CHG[k * b.stride + i] = q[k];
    for (size_t k = 0; k < m->num_jac_entries; ++k) b.JR[k * b.stride + i] = jr[k], b.JQ[k * b.stride + i] = jq[k];
    for (size_t k = 0; k < m->num_state; ++k) b.next[k * b.stride + i] = t[k];
  }
  return all;
}

}  // namespace

TEST(a_batch_does_to_its_environments_what_eval_nodes_does) {
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-batch-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::pair<std::string, std::string>> models;
  for (auto [name, text] : kEnvModels) models.emplace_back(name, text);
  for (auto [name, text] : kKernelModels)
    if (std::string(name) == "kflow" || std::string(name) == "kloop" || std::string(name) == "krare")
      models.emplace_back(name, text);
  {  // more conditions of the card than a word of the set-up cache has bits
    std::string text = "module kswitches(a, c, g); inout a, c, g; electrical a, c, g; real f; integer k;\n";
    for (int k = 0; k < 140; ++k) text += std::format("  parameter real s{} = 1.0;\n", k);
    text += "  analog begin f = V(a, c); for (k = 0; k < 2 * s1; k = k + 1) f = f * (1.0 + V(g, c));\n";
    for (int k = 0; k < 140; ++k)
      text += std::format("    if (s{} > 1.0{}) f = f {} {} * V(g, c) * s{};\n", k, k % 3 ? "" : " && V(g) > 0.0",
                          k % 2 ? "+" : "-", 0.01 * (k + 1), (k + 70) % 140);
    models.emplace_back("kswitches", text + "    I(a, c) <+ 1e-3 * f + ddt(1e-12 * f * V(g, c)); end endmodule\n");
  }
  std::vector<std::string> cpus{"native"};
#ifdef __x86_64__
  cpus.push_back("x86-64");
  if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma")) cpus.push_back("x86-64-v3");
#endif
  // loop: one instance after the other, the batch of what has no lanes
  std::vector<std::pair<bool, std::string>> ways;
  for (bool loop : {false, true})
    for (const std::string& cpu : cpus) ways.emplace_back(loop, cpu);
  for (const auto& [loop, cpu] : ways)
    for (const auto& [name, text] : models) {
      const std::string src = dir / (name + ".va"), lib = dir / (name + "-" + cpu + (loop ? "-loop.so" : ".so"));
      if (loop) setenv("VAMSC_CFG_LANES", "0", 1);
      std::ofstream(src) << kPrelude << text;
      std::string out, err;
      const std::vector<std::string> args{"--emit=shared", "--target-cpu=" + cpu, "--no-cache", "-w", "-o", lib, src};
      auto options = parseArgs(args);
      const bool built = options && runCompiler(*options, out, err) == 0;
      unsetenv("VAMSC_CFG_LANES");
      if (!built) {
        ut::fail(__FILE__, __LINE__, name + ": " + (options ? err : options.error()));
        continue;
      }
      void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);  // stays loaded
      const vams_model* m =
          handle ? static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str())) : nullptr;
      if (!m || !m->eval_nodes_batch) {
        ut::fail(__FILE__, __LINE__, name + ": no batch");
        continue;
      }
      CHECK(((m->node_form_flags & VAMS_NODES_ONE_BY_ONE) != 0) == loop);
      size_t numbers = 0, back = 0, records = 0, statuses = 0, printed = 0;
      for (int round = 0; round < 6; ++round) {
        const uint64_t n = round == 5 ? 3 : 150;  // two groups and a part of one; less than a vector
        for (bool envs : {true, false}) {
          Batch a = make(m, n, 160, round), b = make(m, n, 160, round);
          setUp(a, envs), setUp(b, envs);
          std::vector<vams_env> list;
          for (Instance& x : b.inst) list.push_back(x.env);
          const uint32_t want = oneByOne(a, envs);
          const uint32_t got = m->eval_nodes_batch(n, 160, b.V.data(), b.P.data(), b.cache.data(), 310.0, 1e-9,
                                                   b.RES.data(), b.CHG.data(), b.JR.data(), b.JQ.data(), b.prev.data(),
                                                   b.next.data(), envs ? list.data() : nullptr);
          statuses += want != got;
          for (uint64_t i = 0; i < n; ++i) {
            auto rows = [&](const std::vector<double>& x, const std::vector<double>& y, size_t count) {
              for (size_t k = 0; k < count; ++k) numbers += !same(x[k * 160 + i], y[k * 160 + i]);
            };
            rows(a.RES, b.RES, m->num_nodes), rows(a.CHG, b.CHG, m->num_nodes), rows(a.JR, b.JR, m->num_jac_entries),
                rows(a.JQ, b.JQ, m->num_jac_entries), rows(a.next, b.next, m->num_state);
            const Instance &x = a.inst[i], &y = b.inst[i];
            auto equal = [&](const std::vector<double>& p, const std::vector<double>& q) {
              for (size_t k = 0; k < p.size(); ++k) back += !same(p[k], q[k]);
            };
            equal(x.limNext, y.limNext), equal(x.limRhs, y.limRhs), equal(x.limRhsQ, y.limRhsQ),
                equal(x.noise, y.noise), equal(x.ac, y.ac);
            back += x.mode != y.mode;
            if (envs)
              back += (x.env.limited != list[i].limited) + !same(x.env.retry_at, list[i].retry_at) +
                      !same(x.env.breakpoint, list[i].breakpoint);
            const vams_outcome p = vams_ctx_outcome(x.ctx), q = vams_ctx_outcome(y.ctx);
            auto text = [](vams_str s) {
              return std::string(s.ptr ? s.ptr : "", s.len);
            };
            records += p.finish != q.finish || p.stop != q.stop || p.fatal != q.fatal ||
                       p.discontinuity != q.discontinuity || p.veto != q.veto || p.errors != q.errors ||
                       !same(p.bound_step, q.bound_step) || text(vams_ctx_text(x.ctx)) != text(vams_ctx_text(y.ctx)) ||
                       text(vams_ctx_failure(x.ctx)) != text(vams_ctx_failure(y.ctx));
            printed += vams_ctx_text(x.ctx).len != 0;
          }
          release(a), release(b);
        }
      }
      if (numbers + back + records + statuses)
        ut::fail(__FILE__, __LINE__,
                 std::format("{} for {}: {} doubles differ, {} values in the environments, {} contexts, {} statuses",
                             name, cpu, numbers, back, records, statuses));
      if (name == "kfet") CHECK(printed > 100);  // evaluations that print are among them
    }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
}

// The noise of an instance (vams_contract.noise_psd) is computed when a host asks, at the point that was evaluated last,
// whatever has happened to the instance since: the numbers of kernels that compute it at every evaluation
// (VAMSC_EAGER_NOISE=1). An evaluation alone does not contain it.
TEST(a_contract_computes_noise_when_it_is_asked_for) {
  const std::pair<std::string, std::string> models[] = {
      {"nplain",
       "module nplain(a, c); inout a, c; electrical a, c, i; parameter real r = 10 from (0:inf), kf = 1e-12; real g;\n"
       "  analog begin g = 1m * cosh(V(i, c)); I(i, c) <+ g * V(i, c) + flicker_noise(kf * tanh(g), 1.0 + kf, \"f\");\n"
       "    I(a, i) <+ V(a, i) / r + white_noise(1e-20 / r * $temperature, \"r\"); if (V(a) > 0.2) I(a) <+ V(i) * "
       "white_noise(asinh(V(a)) * 1e-20, \"late\"); end endmodule\n"},
      {"nlimit",
       "module nlimit(a, c); inout a, c; electrical a, c; parameter real is = 1e-14; real v, i;\n"
       "  analog begin v = $limit(V(a, c), \"pnjlim\", $vt, 0.6); i = is * (exp(v / $vt) - 1) + $simparam(\"gmin\", 0) "
       "* "
       "v; I(a, c) <+ i + ddt(1p * v) + white_noise(3.2e-19 * abs(i), \"shot\"); end endmodule\n"},
      {"nstate",
       "module nstate(a, c); inout a, c; electrical a, c; (* desc = \"s\" *) real s; real n;\n"
       "  analog begin @(initial_step) s = 1; n = s + V(a, c); I(a, c) <+ 1m * V(a, c) * s; s = s + 0.5 * V(a, c);\n"
       "    I(a, c) <+ white_noise(1e-20 * (n * n + s * s), \"s\") + 2 * white_noise(1e-20 * tanh(s), \"t\"); I(c) <+ "
       "ac_stim(\"ac\", 2 + s); end endmodule\n"},
      {"ntable",
       "module ntable(a, c); inout a, c; electrical a, c; real n; analog begin n = white_noise(1e-20 * exp(V(a, c)), "
       "\"common\");\n"
       "    V(a, c) <+ 10 * I(a, c) + n; I(c) <+ 0.1 * n + V(c) * 1u; end endmodule\n"},
      // (the noise's own part of the module does not read gmin: tnom keeps its number there)
      {"nnames",
       "module nnames(a, c); inout a, c; electrical a, c; analog begin I(a, c) <+ V(a, c) * $simparam(\"gmin\", "
       "1.0);\n    I(a, c) <+ white_noise($simparam(\"tnom\", 5.0) * exp(V(a, c)), \"n\"); end endmodule\n"},
  };
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-noise-" + std::to_string(getpid()));
  fs::create_directories(dir);
  for (const auto& [name, text] : models) {
    const std::string src = dir / (name + ".va");
    std::ofstream(src) << kPrelude << text;
    std::vector<double> told[2];
    for (const bool eager : {false, true}) {
      const std::string lib = dir / (name + (eager ? "-eager.so" : ".so"));
      if (eager) setenv("VAMSC_EAGER_NOISE", "1", 1);
      std::string out, err;
      const std::vector<std::string> args{"--emit=shared", "--small-signal", "--no-cache", "-w", "-o", lib, src};
      const bool built = runCompiler(parseArgs(args).value(), out, err) == 0;
      unsetenv("VAMSC_EAGER_NOISE");
      if (!built) ut::fail(__FILE__, __LINE__, err);
      void* handle = built ? dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL) : nullptr;
      const vams_model* m =
          handle ? static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str())) : nullptr;
      CHECK(m && m->contract && (m->eval_nodes_noise == nullptr) == eager);
      if (!m) return;
      const vams_contract& C = *m->contract;
      std::vector<std::max_align_t> card(m->card_size / sizeof(std::max_align_t) + 1),
          inst(m->instance_size / sizeof(std::max_align_t) + 1);
      char report[256];
      C.card_init(m, card.data());
      CHECK_EQ(C.card_prepare(card.data(), report, sizeof report), 0u);
      C.instance_create(m, inst.data());
      CHECK_EQ(C.instance_init(inst.data(), card.data(), m->num_terminals, report, sizeof report), 0u);
      C.init_state(inst.data());
      std::vector<double>& seen = told[eager];
      auto ask = [&] {
        std::vector<double> psd(m->num_noise, 7.0);
        C.noise_psd(inst.data(), 1e3, psd.data());
        seen.insert(seen.end(), psd.begin(), psd.end());
      };
      std::vector<double> x(m->num_nodes), res(x), chg(x), jr(m->num_jac_entries + 1), jq(jr),
          small(2 * x.size() * (x.size() + 1));
      for (int step = 0; step < 14; ++step) {
        for (size_t k = 0; k < x.size(); ++k) x[k] = 0.9 * std::sin(1.0 + 3.0 * step + double(k));
        vams_sim_state sim{};
        sim.kind = VAMS_SIM_TRAN, sim.t = 1e-9 * step, sim.dt = 1e-9, sim.initial_step = step == 0, sim.iteration = 1;
        C.eval(inst.data(), x.data(), sim, VAMS_EVAL_LIMIT, res.data(), chg.data(), jr.data(), jq.data());
        if (step % 7 == 1) ask(), ask();
        if (step % 7 == 2)
          C.set_simparam(inst.data(), "gmin", 1e-3 * step), C.set_simparam(inst.data(), "tnom", 20.0 + step), ask();
        if (step % 7 == 3) C.small_signal(inst.data(), x.data(), sim, 1e6, 1, res.data(), small.data()), ask();
        if (step % 7 == 6) C.advance_iteration(inst.data()), ask();
        C.state_ctl(inst.data(), VAMS_STATE_COMMIT);
        if (step % 7 == 4) ask();
        if (step % 7 == 5) {
          C.instance_set(inst.data(), m->num_params + 1, 300.0 + step);
          C.instance_rebind(inst.data(), card.data(), report, sizeof report);
          ask();
        }
      }
      C.instance_free(inst.data());
    }
    CHECK(!told[0].empty() && told[0].size() == told[1].size());
    size_t differ = 0;
    for (size_t k = 0; k < std::min(told[0].size(), told[1].size()); ++k) differ += !same(told[0][k], told[1][k]);
    if (differ) ut::fail(__FILE__, __LINE__, name + ": " + std::to_string(differ) + " numbers differ");
  }
  std::string out, err;
  const std::vector<std::string> args{"--dump=llvm", "-O0", "-w", dir / "nplain.va"};
  CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
  const std::string ir = out.empty() ? err : out;
  auto calls = [&](const std::string& function, const char* what) {
    const size_t at = ir.find("@nplain_" + function + "("), from = ir.rfind("define", at), end = ir.find("\n}", at);
    size_t n = 0;
    for (size_t k = ir.find(what, from); k < end; k = ir.find(what, k + 1)) ++n;
    return at == std::string::npos ? ~size_t(0) : n;
  };
  CHECK(calls("eval_nodes", "asinh") == 0 && calls("noise", "asinh") > 0);
  fs::remove_all(dir);
}
