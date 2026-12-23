// The callbacks an OSDI library's modules are given (src/backend/osdi.cpp, Direct) against the general
// ones of runtime/vams_osdi.c (VAMSC_OSDI_GENERAL): two libraries of one source live the same life, and
// everything a simulator can see of them is the same to the last bit: what the callbacks return and
// add, the state vectors, the step bound, the op-vars, the noise, the text.
#include <dlfcn.h>
#include <unistd.h>

#include <array>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <random>
#include <string>
#include <vector>

#include "../runtime/osdi_0_4.h"
#include "helpers.h"
#include "kernel_models.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {

// What the shared models leave out: a memory of the instance (with and without the run-time library),
// operators with a history, collapsible branches, flow probes without an end, a long device.
const char* const kOsdiModels[][2] = {
    {"omem",
     "module omem(a, c); inout a, c; electrical a, c; parameter real g = 1e-3; real peak; integer count;\n"
     "  analog begin @(initial_step) peak = -5.0; if (V(a, c) > peak) peak = V(a, c); count = count + 1;\n"
     "    I(a, c) <+ g * peak + ddt(1e-12 * V(a, c) * peak) + 1e-9 * count; end endmodule\n"},
    {"ohold",
     "module ohold(a, c); inout a, c; electrical a, c; parameter real g = 1e-3; real last, was; analog begin was = last; last = 0.5 * last + V(a, c);\n"
     "    I(a, c) <+ g * was + ddt(1e-12 * last); end endmodule\n"},
    {"oarray",   // more cells than are copied one by one
     "module oarray(a, c); inout a, c; electrical a, c; real h[0:299]; integer at; real s; integer k;\n"
     "  analog begin h[at] = V(a, c); at = (at + 7) % 300; s = 0.0; for (k = 0; k < 300; k = k + 60) s = s + h[k]; I(a, c) <+ 1e-3 * s + 1e-3 * V(a, c); end endmodule\n"},
    {"oops",
     "module oops(a, c); inout a, c; electrical a, c; integer n; real t;\n"
     "  analog begin @(cross(V(a, c) - 0.1, 1)) begin n = n + 1; $strobe(\"up %d at %g\", n, $abstime); end\n"
     "    @(timer(2e-9, 3e-9)) $strobe(\"tick\"); if (V(a, c) > 0.4) $bound_step(1e-10);\n"
     "    t = transition(n % 2, 0.0, 1e-9) + absdelay(V(a, c), 2e-9) + idt(V(a, c), 0.0); $fdebug(1, \"at %g\\n\", V(a));\n"
     "    I(a, c) <+ 1e-3 * t + 1e-6 * V(a, c); end endmodule\n"},
    {"obound",
     "module obound(a, c); inout a, c; electrical a, c; parameter real g = 1e-6; analog begin if (V(a, c) > 0.4) $bound_step(1e-10 * V(a, c)); if (V(a, c) < -0.8) $discontinuity(-1);\n"
     "    I(a, c) <+ 1e-3 * V(a, c) * $simparam(\"gmin\", 1.0) + ($param_given(g) ? 0.0 : g); end endmodule\n"},
    {"oshort",
     "module oshort(a, c); inout a, c; electrical a, c, i; parameter real rs = 0.0; analog begin\n"
     "    if (rs > 0.0) I(a, i) <+ V(a, i) / rs; else V(a, i) <+ 0.0;\n"
     "    I(i, c) <+ 1e-14 * (limexp($limit(V(i, c), \"pnjlim\", $vt, 0.6) / $vt) - 1.0) + ddt(1e-12 * V(i, c)); end endmodule\n"},
    {"ospin",
     "module ospin(a, c); inout a, c; electrical a, c; analog begin I(a, c) <+ 1e-3 * V(a, c) + 1.5 * I(a, c) + 1e-3 * sin(1e3 * I(a, c)); end endmodule\n"},
    {"olong",
     "module olong(a, b); inout a, b; electrical a, b; electrical n1, n2, n3, n4, n5, n6, n7, n8, n9, n10, n11, n12, n13, n14; parameter real r = 10.0;\n"
     "  analog begin I(a, n1) <+ V(a, n1) / r; I(n1, n2) <+ V(n1, n2) / r + ddt(1e-12 * V(n1)); I(n2, n3) <+ V(n2, n3) * V(n1) / r; I(n3, n4) <+ tanh(V(n3, n4)) / r;\n"
     "    I(n4, n5) <+ V(n4, n5) / r + ddt(1e-12 * V(n4, n5) * V(n4)); I(n5, n6) <+ V(n5, n6) / r; I(n6, n7) <+ V(n6, n7) / r; I(n7, n8) <+ V(n7, n8) / r + ddt(1e-12 * V(n8));\n"
     "    I(n8, n9) <+ V(n8, n9) / r; I(n9, n10) <+ V(n9, n10) / r; I(n10, n11) <+ V(n10, n11) / r; I(n11, n12) <+ V(n11, n12) / r; I(n12, n13) <+ V(n12, n13) / r;\n"
     "    I(n13, n14) <+ V(n13, n14) / r; I(n14, b) <+ V(n14, b) / r; I(a, b) <+ 1e-3 * V(n1) * V(n14) * V(n7); end endmodule\n"},
};

struct Host {
  void* lib = nullptr;
  const OsdiDescriptor* d = nullptr;
  std::vector<double> model, inst;   // doubles: aligned to 8, and to 16 as malloc gives them
  std::vector<double> solution, rhs, G, C, prev, next, noise;
  std::string log;
};
Host* logging = nullptr;
void onLog(void*, const char* text, uint32_t level) {
  if (logging) logging->log += std::to_string(level) + ":" + text;
}
char* at(std::vector<double>& blob, size_t offset) { return reinterpret_cast<char*>(blob.data()) + offset; }

std::array<char*, 4> gNames{const_cast<char*>("gmin"), const_cast<char*>("needed"), const_cast<char*>("iteration"), nullptr};
std::array<double, 3> gValues{1e-9, 5.0, 1.0};
std::array<char*, 2> gTexts{const_cast<char*>("module"), nullptr};
std::array<char*, 1> gTextValues{const_cast<char*>("top.x1")};
OsdiSimParas paras() { return {gNames.data(), gValues.data(), gTexts.data(), gTextValues.data()}; }

bool setUp(Host& h, double mfactor, double temperature) {
  const OsdiDescriptor& d = *h.d;
  const size_t n = d.num_nodes;
  OsdiInitInfo info{};
  OsdiSimParas p = paras();
  logging = &h;
  d.setup_model(nullptr, h.model.data(), &p, &info);
  if (info.flags) return false;
  *static_cast<double*>(d.access(h.inst.data(), h.model.data(), d.num_instance_params - 1, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE)) = mfactor;
  d.setup_instance(nullptr, h.inst.data(), h.model.data(), temperature, d.num_terminals, &p, &info);
  if (info.flags) return false;
  auto* map = reinterpret_cast<uint32_t*>(at(h.inst, d.node_mapping_offset));
  for (uint32_t k = 0; k < n; ++k) map[k] = k + 1;
  const bool* collapsed = reinterpret_cast<const bool*>(at(h.inst, d.collapsed_offset));
  for (uint32_t k = 0; k < d.num_collapsible; ++k)
    if (collapsed[k]) map[d.collapsible[k].node_1] = d.collapsible[k].node_2 == OSDI_NO_OFFSET ? 0 : map[d.collapsible[k].node_2];
  auto** slot = reinterpret_cast<double**>(at(h.inst, d.jacobian_ptr_resist_offset));
  for (uint32_t k = 0; k < d.num_jacobian_entries; ++k) {   // one slot in seven is not wanted
    const OsdiJacobianEntry& e = d.jacobian_entries[k];
    const size_t where = size_t(map[e.nodes.node_1]) * (n + 1) + map[e.nodes.node_2];
    slot[k] = k % 7 == 5 ? nullptr : &h.G[where];
    if (e.react_ptr_off != OSDI_NO_OFFSET) *reinterpret_cast<double**>(at(h.inst, e.react_ptr_off)) = k % 7 == 3 ? nullptr : &h.C[where];
  }
  for (uint32_t k = 0; k < d.num_states; ++k) reinterpret_cast<uint32_t*>(at(h.inst, d.state_idx_off))[k] = 2 * k + 1;
  std::ranges::fill(h.prev, 0.0), std::ranges::fill(h.next, 0.0);
  return true;
}

void release(Host& h) {
  if (h.d && !h.inst.empty()) h.d->access(h.inst.data(), h.model.data(), 0xFFFFFFFFu, 0x80000000u);   // VAMS_OSDI_RELEASE_ID
}

struct Judge {
  std::string name;
  long values = 0, wrong = 0;
  std::string first;
  void same(const char* what, const double* a, const double* b, size_t n, int step) {
    for (size_t k = 0; k < n; ++k) {
      ++values;
      if (std::memcmp(&a[k], &b[k], 8) == 0 || (std::isnan(a[k]) && std::isnan(b[k]))) continue;
      if (wrong++ == 0) first = std::format("step {}: {}[{}] is {}, the general one's {}", step, what, k, a[k], b[k]);
    }
  }
  void same(const char* what, uint64_t a, uint64_t b, int step) {
    ++values;
    if (a != b && wrong++ == 0) first = std::format("step {}: {} is {}, the general one's {}", step, what, a, b);
  }
};

void live(std::array<Host, 2>& h, Judge& j, int life) {
  const OsdiDescriptor& d = *h[0].d;
  const size_t n = d.num_nodes, cells = (n + 1) * (n + 1);
  for (Host& x : h)
    if (!setUp(x, life == 1 ? 2.5 : 1.0, 300.15 + 25.0 * life)) return ut::fail(__FILE__, __LINE__, j.name + ": set-up failed: " + x.log);
  std::mt19937 rng(static_cast<unsigned>(17 + life));
  std::uniform_real_distribution<double> unit(-1.0, 1.0);
  static constexpr uint32_t kAll = CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN | CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS;
  static constexpr uint32_t kCalc[] = {kAll, CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN, 0, CALC_REACT_JACOBIAN | CALC_REACT_RESIDUAL, kAll};
  static constexpr uint32_t kAnalysis[] = {ANALYSIS_DC | ANALYSIS_STATIC, ANALYSIS_TRAN, ANALYSIS_AC, ANALYSIS_TRAN, ANALYSIS_NOISE, ANALYSIS_IC | ANALYSIS_STATIC};
  double time = 0.0;
  for (int step = 0; step < 1500; ++step) {
    const uint32_t kind = static_cast<uint32_t>(step / 60) % 6;
    const bool accept = step % 3 == 2;
    uint32_t flags = kAnalysis[kind] | kCalc[rng() % 5] | (step % 60 == 0 ? INIT_LIM : rng() % 6 ? ENABLE_LIM : 0u);
    if (life == 2 && accept) flags |= CALC_OP;   // a host that marks its accepted points
    if (step % 60 == 0) time = 0.0;
    if ((flags & ANALYSIS_TRAN) && step % 3 == 0) time += 0.7e-9;
    for (size_t k = 1; k <= n; ++k) h[0].solution[k] = h[1].solution[k] = step % 5 ? h[0].solution[k] + 0.05 * unit(rng) : 1.2 * unit(rng);
    gValues[2] = 1 + step % 3, gValues[0] = step % 400 < 200 ? 1e-9 : 1e-12, gTextValues[0] = const_cast<char*>(step % 500 < 250 ? "top.x1" : "top.x2");
    const double alpha = step % 11 ? 1e9 * (1.0 + unit(rng)) : 0.0;
    std::array<uint32_t, 2> answer{};
    for (int w = 0; w < 2; ++w) {
      logging = &h[w];
      std::ranges::fill(h[w].rhs, 0.0), std::ranges::fill(h[w].G, 0.0), std::ranges::fill(h[w].C, 0.0);
      OsdiSimInfo info{};
      info.paras = paras(), info.abstime = time, info.flags = flags, info.prev_solve = h[w].solution.data();
      info.prev_state = h[w].prev.data(), info.next_state = h[w].next.data();
      answer[w] = d.eval == nullptr ? 0 : h[w].d->eval(nullptr, h[w].inst.data(), h[w].model.data(), &info);
    }
    j.same("eval", answer[0], answer[1], step);
    j.same("next_state", h[0].next.data(), h[1].next.data(), h[0].next.size(), step);
    if (d.bound_step_offset != OSDI_NO_OFFSET) j.same("bound_step", reinterpret_cast<double*>(at(h[0].inst, d.bound_step_offset)), reinterpret_cast<double*>(at(h[1].inst, h[1].d->bound_step_offset)), 1, step);
    if (h[0].log != h[1].log && j.wrong++ == 0) j.first = std::format("step {}: the log is\n{}\nthe general one's\n{}", step, h[0].log, h[1].log);
    for (size_t k = 0; k < n; ++k)
      for (uint32_t OsdiNode::*offset : {&OsdiNode::resist_residual_off, &OsdiNode::react_residual_off, &OsdiNode::resist_limit_rhs_off, &OsdiNode::react_limit_rhs_off})
        if (d.nodes[k].*offset != OSDI_NO_OFFSET)
          j.same("a value of the instance", reinterpret_cast<double*>(at(h[0].inst, d.nodes[k].*offset)), reinterpret_cast<double*>(at(h[1].inst, h[1].d->nodes[k].*offset)), 1, step);
    auto both = [&](const char* what, auto&& call) {
      for (Host& x : h) call(*x.d, x, static_cast<void*>(x.inst.data()), static_cast<void*>(x.model.data()));
      j.same(what, h[0].rhs.data(), h[1].rhs.data(), n + 1, step);
      j.same(what, h[0].G.data(), h[1].G.data(), cells, step);
      j.same(what, h[0].C.data(), h[1].C.data(), cells, step);
    };
    both("load_residual_resist", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_residual_resist(i, m, x.rhs.data()); });
    both("load_residual_react", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_residual_react(i, m, x.rhs.data()); });
    both("load_limit_rhs_resist", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_limit_rhs_resist(i, m, x.rhs.data()); });
    both("load_limit_rhs_react", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_limit_rhs_react(i, m, x.rhs.data()); });
    both("load_spice_rhs_dc", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_spice_rhs_dc(i, m, x.rhs.data(), x.solution.data()); });
    both("load_spice_rhs_tran", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_spice_rhs_tran(i, m, x.rhs.data(), x.solution.data(), alpha); });
    both("load_jacobian_resist", [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_resist(i, m); });
    both("load_jacobian_react", [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_react(i, m, alpha); });
    both("load_jacobian_tran", [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_tran(i, m, alpha); });
    for (Host& x : h) std::ranges::fill(x.G, 0.0), std::ranges::fill(x.C, 0.0);
    both("write_jacobian_array_resist", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.write_jacobian_array_resist(i, m, x.G.data()); });
    both("write_jacobian_array_react", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.write_jacobian_array_react(i, m, x.C.data()); });
    both("load_noise", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_noise(i, m, 1e3 * (1 + step % 4), x.noise.data()); });
    j.same("noise", h[0].noise.data(), h[1].noise.data(), d.num_noise_src, step);
    for (uint32_t k = 0; k < d.num_opvars; ++k)
      j.same("an op-var", static_cast<double*>(h[0].d->access(h[0].inst.data(), h[0].model.data(), d.num_params + k, 0)),
             static_cast<double*>(h[1].d->access(h[1].inst.data(), h[1].model.data(), d.num_params + k, 0)), 1, step);
    if (accept)
      for (Host& x : h) x.prev = x.next;
  }
}

}  // namespace

TEST(an_osdi_library_does_what_the_general_callbacks_do) {
  const fs::path dir = fs::temp_directory_path() / ("vamsc-ut-osdi-direct-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kKernelModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kEnvModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kOsdiModels) models.emplace_back(name, text);
  {   // a device of some 400 entries, resistive and reactive ones mixed: the callbacks over tables
    std::string cells;
    for (int k = 0; k < 100; ++k)
      cells += std::format("I(n[{0}], n[{1}]) <+ V(n[{0}], n[{1}]) / r + {2}e-3 * tanh(V(n[{1}]));{3}\n", k, k + 1, k % 7 + 1, k % 3 ? "" : std::format(" I(n[{0}], b) <+ ddt(1e-12 * V(n[{0}], b) * V(n[{0}]));", k));
    models.emplace_back("oladder", "module oladder(a, b); inout a, b; electrical a, b; electrical [0:100] n; parameter real r = 10.0;\n analog begin I(a, n[0]) <+ V(a, n[0]) / r;\n" + cells + "end endmodule\n");
  }
  size_t lines = 0;
  for (const auto& [name, text] : models) {
    const std::string source = (dir / (name + ".va")).string();
    std::ofstream(source) << kPrelude << text;
    std::array<Host, 2> h;
    bool ok = true;
    for (int w = 0; w < 2; ++w) {   // 0: the module's own callbacks, 1: the general ones
      const std::string lib = (dir / std::format("{}{}.osdi", name, w)).string();
      if (w) setenv("VAMSC_OSDI_GENERAL", "1", 1);
      std::string out, err;
      const int rc = runCompiler(parseArgs(std::vector<std::string>{"--emit=osdi", "--no-cache", "-w", "-o", lib, source}).value(), out, err);
      unsetenv("VAMSC_OSDI_GENERAL");
      if (rc != 0) ut::fail(__FILE__, __LINE__, name + ": " + err), ok = false;
      if (!ok) break;
      h[w].lib = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (!h[w].lib) ut::fail(__FILE__, __LINE__, dlerror()), ok = false;
      if (!ok) break;
      const auto* d = h[w].d = static_cast<const OsdiDescriptor*>(dlsym(h[w].lib, "OSDI_DESCRIPTORS"));
      *static_cast<osdi_log_ptr*>(dlsym(h[w].lib, "osdi_log")) = onLog;
      const size_t n = d->num_nodes;
      h[w].model.assign(d->model_size / 8 + 2, 0.0), h[w].inst.assign(d->instance_size / 8 + 2, 0.0);
      h[w].solution.assign(n + 1, 0.0), h[w].rhs = h[w].solution, h[w].G.assign((n + 1) * (n + 1) + d->num_jacobian_entries, 0.0), h[w].C = h[w].G;
      h[w].prev.assign(2 * d->num_states + 2, 0.0), h[w].next = h[w].prev, h[w].noise.assign(d->num_noise_src + 1, 0.0);
    }
    if (ok) {
      Judge j;
      j.name = name;
      for (int life = 0; life < 3; ++life) live(h, j, life);
      if (j.wrong) ut::fail(__FILE__, __LINE__, std::format("{}: {} of {} values differ; {}", name, j.wrong, j.values, j.first));
      lines += h[0].log.size();
    }
    logging = nullptr;
    for (Host& x : h) {
      release(x);
      if (x.lib) dlclose(x.lib);
    }
  }
  CHECK(lines > 1000);   // the models that print did
  fs::remove_all(dir);
}
