// The callbacks an OSDI library's modules are given (src/backend/osdi.cpp, Direct) against the general
// ones of runtime/vams_osdi.c (VERA_OSDI_GENERAL): two libraries of one source live the same life, and
// everything a simulator can see of them is the same to the last bit: what the callbacks return and
// add, the state vectors, the step bound, the op-vars, the noise, the text.
#include <dlfcn.h>
#include <unistd.h>

#include <array>
#include <cmath>
#include <complex>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <functional>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "../runtime/osdi_0_4.h"
#include "helpers.h"
#include "kernel_models.h"
#include "vams/run/amir_device.h"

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
     "module ohold(a, c); inout a, c; electrical a, c; parameter real g = 1e-3; real last, was; analog begin was = "
     "last; last = 0.5 * last + V(a, c);\n"
     "    I(a, c) <+ g * was + ddt(1e-12 * last); end endmodule\n"},
    {"oarray",  // more cells than are copied one by one
     "module oarray(a, c); inout a, c; electrical a, c; real h[0:299]; integer at; real s; integer k;\n"
     "  analog begin h[at] = V(a, c); at = (at + 7) % 300; s = 0.0; for (k = 0; k < 300; k = k + 60) s = s + h[k]; "
     "I(a, c) <+ 1e-3 * s + 1e-3 * V(a, c); end endmodule\n"},
    {"oops",
     "module oops(a, c); inout a, c; electrical a, c; integer n; real t;\n"
     "  analog begin @(cross(V(a, c) - 0.1, 1)) begin n = n + 1; $strobe(\"up %d at %g\", n, $abstime); end\n"
     "    @(timer(2e-9, 3e-9)) $strobe(\"tick\"); if (V(a, c) > 0.4) $bound_step(1e-10);\n"
     "    t = transition(n % 2, 0.0, 1e-9) + absdelay(V(a, c), 2e-9) + idt(V(a, c), 0.0); $fdebug(1, \"at %g\\n\", "
     "V(a));\n"
     "    I(a, c) <+ 1e-3 * t + 1e-6 * V(a, c); end endmodule\n"},
    {"obound",
     "module obound(a, c); inout a, c; electrical a, c; parameter real g = 1e-6; analog begin if (V(a, c) > 0.4) "
     "$bound_step(1e-10 * V(a, c)); if (V(a, c) < -0.8) $discontinuity(-1);\n"
     "    I(a, c) <+ 1e-3 * V(a, c) * $simparam(\"gmin\", 1.0) + ($param_given(g) ? 0.0 : g); end endmodule\n"},
    {"oshort",
     "module oshort(a, c); inout a, c; electrical a, c, i; parameter real rs = 0.0; analog begin\n"
     "    if (rs > 0.0) I(a, i) <+ V(a, i) / rs; else V(a, i) <+ 0.0;\n"
     "    I(i, c) <+ 1e-14 * (limexp($limit(V(i, c), \"pnjlim\", $vt, 0.6) / $vt) - 1.0) + ddt(1e-12 * V(i, c)); end "
     "endmodule\n"},
    {"ospin",
     "module ospin(a, c); inout a, c; electrical a, c; analog begin I(a, c) <+ 1e-3 * V(a, c) + 1.5 * I(a, c) + 1e-3 * "
     "sin(1e3 * I(a, c)); end endmodule\n"},
    {"olong",
     "module olong(a, b); inout a, b; electrical a, b; electrical n1, n2, n3, n4, n5, n6, n7, n8, n9, n10, n11, n12, "
     "n13, n14; parameter real r = 10.0;\n"
     "  analog begin I(a, n1) <+ V(a, n1) / r; I(n1, n2) <+ V(n1, n2) / r + ddt(1e-12 * V(n1)); I(n2, n3) <+ V(n2, n3) "
     "* V(n1) / r; I(n3, n4) <+ tanh(V(n3, n4)) / r;\n"
     "    I(n4, n5) <+ V(n4, n5) / r + ddt(1e-12 * V(n4, n5) * V(n4)); I(n5, n6) <+ V(n5, n6) / r; I(n6, n7) <+ V(n6, "
     "n7) / r; I(n7, n8) <+ V(n7, n8) / r + ddt(1e-12 * V(n8));\n"
     "    I(n8, n9) <+ V(n8, n9) / r; I(n9, n10) <+ V(n9, n10) / r; I(n10, n11) <+ V(n10, n11) / r; I(n11, n12) <+ "
     "V(n11, n12) / r; I(n12, n13) <+ V(n12, n13) / r;\n"
     "    I(n13, n14) <+ V(n13, n14) / r; I(n14, b) <+ V(n14, b) / r; I(a, b) <+ 1e-3 * V(n1) * V(n14) * V(n7); end "
     "endmodule\n"},
    // Shapes of the published compact models.
    {"ocorrelated",  // one noise call in two branches (PSP's induced gate noise)
     "module ocorrelated(a, b, c); inout a, b, c; electrical a, b, c; parameter real g = 1e-3; real n; analog begin n "
     "= white_noise(4e-21 * g, \"common\");\n"
     "    I(a, c) <+ g * V(a, c) + n; I(b, c) <+ 2 * g * V(b, c) + 0.5 * n * (1 + V(a, c)); end endmodule\n"},
    {"ointegral",  // idt with an initial condition (the charge equations of PSP's non-quasi-static form)
     "module ointegral(a, c); inout a, c; electrical a, c; real y; analog begin y = idt(1e6 * (V(a, c) - 0.2), 0.25); "
     "I(a, c) <+ 1e-3 * y + idt(V(a, c)); end endmodule\n"},
    {"oswing",  // the branch a charge's current goes to depends on the bias (EKV)
     "module oswing(d, g, s); inout d, g, s; electrical d, g, s; real qd, qs, iq, is; analog begin qd = 1e-12 * V(g) * "
     "V(d); qs = 2e-12 * V(g) * V(s); iq = ddt(qd); is = ddt(qs);\n"
     "    if (V(d, s) > 0) begin I(d) <+ iq; I(s) <+ is; end else begin I(s) <+ iq; I(d) <+ is; end I(d, s) <+ 1e-3 * "
     "V(d, s) * V(g); end endmodule\n"},
    {"ochain",  // shorts in a chain, one of them between two terminals; the card decides under @(initial_step)
     "module ochain(d, b, s, t); inout d, b, s, t; electrical d, b, s, t, di, si, dm; parameter real rd = 0.0; "
     "parameter real rs = 1.0; parameter integer heat = 0; integer hot;\n"
     "  analog begin @(initial_step) hot = heat; if (rd > 0.0) begin I(d, dm) <+ V(d, dm) / rd; I(dm, di) <+ V(dm, di) "
     "/ rd; end else begin V(d, dm) <+ 0.0; V(dm, di) <+ 0.0; end\n"
     "    if (rs > 0.0) I(s, si) <+ V(s, si) / rs + white_noise(1e-20 / rs, \"rs\"); else V(s, si) <+ 0.0;\n"
     "    if (hot != 0) begin I(t) <+ V(t) - V(di, si) * V(b); end else V(t) <+ 0.0; I(di, si) <+ 1e-3 * V(di, si) * "
     "V(b) * (1 + V(t)) + ddt(1e-12 * V(di, si)); end endmodule\n"},
    // iterations that converge long before the last turn, by a flag, by themselves and not at all; counters read
    // afterwards
    {"onewton",
     "module onewton(a, c); inout a, c; electrical a, c; parameter integer most = 40; real x, f, df, y, e, w, z, big; "
     "integer k, n, done, sum;\n"
     "  analog begin x = 0.3; done = 0; sum = 0;\n"
     "    for (k = 1; k <= most + 1; k = k + 1) begin f = x + 0.5 * exp(x) - V(a, c); df = 1.0 + 0.5 * exp(x); if "
     "(done == 0) begin w = f / df; x = x - w; if (abs(w) < 1e-9) done = 1; end end\n"
     "    y = 1.0; for (n = most; n > 0; n = n - 1) begin e = 1.0 + V(a, c) * V(a, c); if (y > 0) y = 0.5 * (y + e / "
     "y) + 0.0 * sin(y); else y = sqrt(e) + 0.0 * cos(e); end\n"
     "    z = V(a, c); big = 1.0; for (sum = -1; sum < 30; sum = sum + 1) begin z = 1.01 * z + 1e-3 * sin(z) + ln(2.0 "
     "+ cos(z)) * 1e-3; big = big + z; end\n"
     "    I(a, c) <+ 1e-3 * (x + y + 1e-3 * (big + k + 2 * n + 3 * sum)) + ddt(1e-12 * (x + w + f + e)); end "
     "endmodule\n"},
    {"oloops",  // what a loop assigns, and a function with a loop
     "module oloops(a, c); inout a, c; electrical a, c; real x, y, t, s, last; integer i, n; parameter integer N = 5;\n"
     "  analog function real f; input x; output z; real x, z, u; integer k; begin u = 1; for (k = 0; k < 3; k = k + 1) "
     "begin u = u * x; if (u > 10) u = 10; end z = u; f = u + k; end endfunction\n"
     "  analog begin s = 0.1 * last; i = 0; t = V(a, c); while (i < N) begin s = s + t * i; t = t * 0.5; if (i == 2) n "
     "= i; y = f(t, x); s = s + x; i = i + 1; end last = s;\n"
     "    if (t > 0) begin t = 1; for (i = 0; i < 2; i = i + 1) t = t + V(a, c); end else t = t + 1; I(a, c) <+ 1e-3 * "
     "(s + t + y + n) + ddt(1e-12 * t); end endmodule\n"},
};

// Modules that print: under conditions of the card and of the bias, what is known before a run and what is not, lines
// that come at once and at the end, next to tasks that keep them where they are.
const char* const kTellingModels[][2] = {
    {"twarn",
     "module twarn(a, c); inout a, c; electrical a, c; parameter real w = 2.0; parameter integer bad = 1; real g, v; "
     "integer k; (* desc=\"v\" *) real out;\n"
     "  analog begin g = 1e-3 * w; v = V(a, c); if (w > 1.0) $strobe(\"w = %g is large\", w); if (bad) begin "
     "$display(\"bad\"); $write(\"%m\"); $write(\" at %g\\n\", $temperature); end\n"
     "    @(initial_step) $strobe(\"first %g\", 2 * w); for (k = 0; k < 2; k = k + 1) $strobe(\"turn %d\", k); if (v > "
     "0.5) $strobe(\"high %g at %g\", v * g, $abstime);\n"
     "    if (w < 0) $finish(0); out = v; I(a, c) <+ g * v + ddt(1e-12 * v) + white_noise(1e-20 * g, \"n\"); end "
     "endmodule\n"},
    {"tmixed",
     "module tmixed(a, c); inout a, c; electrical a, c; parameter real w = 2.0; real old;\n"
     "  analog begin $display(\"now %g\", w); $strobe(\"card %g\", w); if (V(a, c) > 0.9) $warning(\"over %g\", V(a, "
     "c)); $strobe(\"old %g\", old); old = old + V(a, c); $debug(\"d %g\", old);\n"
     "    I(a, c) <+ w * V(a, c) + flicker_noise(1e-20, 1.0); end endmodule\n"},
    {"thistory",  // the text needs an operator with a history: it stays in the evaluation
     "module thistory(a, c); inout a, c; electrical a, c; parameter real w = 2.0; analog begin $strobe(\"idt %g\", "
     "idt(V(a, c), 0.0)); if (w > 1) $strobe(\"w\"); I(a, c) <+ w * V(a, c); end endmodule\n"},
    {"tparam",
     "module tparam(a, c); inout a, c; electrical a, c; parameter real w = 2.0; analog begin if (w > 1) $strobe(\"gmin "
     "%g iteration %d\", $simparam(\"gmin\", 1.0), $simparam(\"iteration\", 0));\n"
     "    I(a, c) <+ w * V(a, c) + $simparam(\"gmin\", 1.0) * V(a, c); end endmodule\n"},
    {"tinitial",
     "module tinitial(a, c); inout a, c; electrical a, c; parameter real w = 2.0; analog initial $strobe(\"begin\"); "
     "analog begin $strobe(\"w %g\", w); I(a, c) <+ w * V(a, c); end endmodule\n"},
};

// Models whose card decides which entries of the matrix are 0: by branches, choices and factors, in the current, the
// charge and the equation of a flow; at the default card those of the resistors and of the heat are.
const char* const kPatternModels[][2] = {
    {"pfet",
     "module pfet(d, g, s, t); inout d, g, s, t; electrical d, g, s, t, di, si; parameter real rd = 0.0; parameter "
     "real rs = 0.0; parameter integer heat = 0; parameter real cg = 1e-12;\n"
     "  parameter real k = 0.0; parameter integer flip = 0; real i, q, gd, w; analog begin gd = rd > 0.0 ? 1.0 / rd : "
     "1e3; if (rs > 0.0) I(s, si) <+ V(s, si) / rs; else I(s, si) <+ 1e3 * V(s, si);\n"
     "    if (rd > 0.0) I(d, di) <+ gd * V(d, di) * (1 + V(g, s)); else I(d, di) <+ gd * V(d, di); w = V(di, si); if "
     "(heat != 0) w = w * (1.0 + 1e-2 * V(t));\n"
     "    i = 1e-3 * exp(V(g, si)) * w + k * V(t) * V(g); if (V(g, si) > 0.3) i = i + k * V(d) * V(t); q = cg * V(g, "
     "si) * (flip ? V(g, di) : 1.0);\n"
     "    I(di, si) <+ i; I(g, si) <+ ddt(q); I(g, di) <+ ddt(cg * k * V(g, di) * V(t)); if (heat != 0) I(t) <+ 1e-3 * "
     "V(t) - i * V(di, si); else I(t) <+ 1e-3 * V(t); end endmodule\n"},
    {"pflow",
     "module pflow(a, b, c); inout a, b, c; electrical a, b, c; parameter real l = 0.0; parameter real m = 0.0; "
     "parameter integer kind = 0; branch (a, b) x; analog begin\n"
     "    if (kind == 1) V(x) <+ l * ddt(I(x)) + m * V(c) * I(x); else I(x) <+ 1e-3 * V(x) + m * V(b, c) * V(a); if "
     "(kind == 2) I(b, c) <+ 1e-3 * tanh(V(a, c)) + ddt(m * V(b, c)); I(b) <+ 1e-3 * V(b); end endmodule\n"},
};

// Models that heat themselves: what follows from the card, the temperature and V(t) alone, through branches the card
// decides, or the temperature, or the bias (both sides are needed then), choices, integers, a loop, and read in every
// kind of place.
const char* const kWarmModels[][2] = {
    {"wheat",
     "module wheat(d, g, s, t); inout d, g, s, t; electrical d, g, s, t; parameter integer sh = 1; parameter integer "
     "mode = 0; parameter real tnom = 300.0; parameter real ute = 1.5; parameter real cth = 1e-9;\n"
     "  real dt, tk, r, vt, mu, vth, isat, x, i, q, lim, u, w, a[0:3]; integer k, hot; analog begin if (sh != 0) dt = "
     "V(t); else dt = 0.0; tk = $temperature + dt; r = tk / tnom; vt = 8.617e-5 * tk; hot = tk > 301.0;\n"
     "    mu = pow(r, -ute); vth = 0.4 - 1e-3 * (tk - tnom); if (mode == 1) isat = exp(1.1 * (r - 1.0) / vt) * pow(r, "
     "3.0); else if (mode == 2) begin if (r > 1.001) isat = ln(1.0 + r); else isat = r * r + dt; end else isat = 1.0;\n"
     "    lim = hot ? sqrt(r) : 1.0 / r; for (k = 0; k < 4; k = k + 1) a[k] = 1e-3 * k * r; x = V(g, s) - vth; if "
     "(V(d, s) > 0.2) begin u = exp(-dt / 50.0) + (mode == 1 ? tanh(r) : r); w = u * lim; end else begin u = sin(r); w "
     "= u + vth * mu; end\n"
     "    i = 1e-3 * mu * x * V(d, s) * w + 1e-9 * isat * (limexp(V(d, s) / vt) - 1.0) + a[2] * V(d, s) + (hot ? 1e-6 "
     "* V(g, s) : 0.0) + V(t) * 1e-7; q = 1e-12 * V(g, s) * (1.0 + 1e-3 * dt) * vt;\n"
     "    I(d, s) <+ i + white_noise(4.0 * 1.38e-23 * tk * 1e-3 * mu, \"th\"); I(g, s) <+ ddt(q); if (sh != 0) I(t) <+ "
     "1e-3 * V(t) - i * V(d, s) + ddt(cth * V(t)); else V(t) <+ 0.0; end endmodule\n"},
};

struct Host {
  void* lib = nullptr;
  const OsdiDescriptor* d = nullptr;
  std::vector<double> model, inst;  // doubles: aligned to 8, and to 16 as malloc gives them
  std::vector<double> solution, rhs, G, C, prev, next, noise;
  std::string log;
};
Host* logging = nullptr;
void onLog(void*, const char* text, uint32_t level) {
  if (logging) logging->log += std::to_string(level) + ":" + text;
}
char* at(std::vector<double>& blob, size_t offset) {
  return reinterpret_cast<char*>(blob.data()) + offset;
}

std::array<char*, 4> gNames{const_cast<char*>("gmin"), const_cast<char*>("needed"), const_cast<char*>("iteration"),
                            nullptr};
std::array<double, 3> gValues{1e-9, 5.0, 1.0};
std::array<char*, 2> gTexts{const_cast<char*>("module"), nullptr};
std::array<char*, 1> gTextValues{const_cast<char*>("top.x1")};
OsdiSimParas paras() {
  return {gNames.data(), gValues.data(), gTexts.data(), gTextValues.data()};
}

std::vector<std::pair<std::string, double>> gCard;  // parameters setUp gives the model

bool setUp(Host& h, double mfactor, double temperature, bool every = false) {
  const OsdiDescriptor& d = *h.d;
  const size_t n = d.num_nodes;
  OsdiInitInfo info{};
  OsdiSimParas p = paras();
  logging = &h;
  for (uint32_t k = 0; k < d.num_params; ++k)
    for (const auto& [name, value] : gCard)
      if (name == d.param_opvar[k].name[0]) {
        void* at = d.access(nullptr, h.model.data(), k, ACCESS_FLAG_SET);
        if ((d.param_opvar[k].flags & PARA_TY_MASK) == PARA_TY_INT)
          *static_cast<int32_t*>(at) = static_cast<int32_t>(value);
        else
          *static_cast<double*>(at) = value;
      }
  d.setup_model(nullptr, h.model.data(), &p, &info);
  if (info.flags) return false;
  if (mfactor == mfactor)
    *static_cast<double*>(d.access(h.inst.data(), h.model.data(), d.num_instance_params - 1,
                                   ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE)) = mfactor;
  d.setup_instance(nullptr, h.inst.data(), h.model.data(), temperature, d.num_terminals, &p, &info);
  if (info.flags) return false;
  auto* map = reinterpret_cast<uint32_t*>(at(h.inst, d.node_mapping_offset));
  for (uint32_t k = 0; k < n; ++k) map[k] = k + 1;
  const bool* collapsed = reinterpret_cast<const bool*>(at(h.inst, d.collapsed_offset));
  // as ngspice does it: two groups become one, the lower number stays
  for (uint32_t k = 0; k < d.num_collapsible; ++k) {
    if (!collapsed[k]) continue;
    const uint32_t a = map[d.collapsible[k].node_1],
                   b = d.collapsible[k].node_2 == OSDI_NO_OFFSET ? 0 : map[d.collapsible[k].node_2];
    std::replace(map, map + n, std::max(a, b), std::min(a, b));
  }
  auto** slot = reinterpret_cast<double**>(at(h.inst, d.jacobian_ptr_resist_offset));
  for (uint32_t k = 0; k < d.num_jacobian_entries; ++k) {  // one slot in seven is not wanted
    const OsdiJacobianEntry& e = d.jacobian_entries[k];
    const size_t where = size_t(map[e.nodes.node_1]) * (n + 1) + map[e.nodes.node_2];
    slot[k] = where % 7 == 5 && !every ? nullptr : &h.G[where];
    if (e.react_ptr_off != OSDI_NO_OFFSET)
      *reinterpret_cast<double**>(at(h.inst, e.react_ptr_off)) = where % 7 == 3 && !every ? nullptr : &h.C[where];
  }
  for (uint32_t k = 0; k < d.num_states; ++k) reinterpret_cast<uint32_t*>(at(h.inst, d.state_idx_off))[k] = 2 * k + 1;
  std::ranges::fill(h.prev, 0.0), std::ranges::fill(h.next, 0.0);
  return true;
}

void release(Host& h) {
  // VAMS_OSDI_RELEASE_ID
  if (h.d && !h.inst.empty()) h.d->access(h.inst.data(), h.model.data(), 0xFFFFFFFFu, 0x80000000u);
}

// The device of `text` through the compiler with these options and up to its descriptor; false: reported.
bool load(Host& h, const fs::path& dir, const std::string& name, const std::string& text,
          std::vector<std::string> options = {}) {
  const std::string source = (dir / (name + ".va")).string(),
                    lib = (dir / std::format("{}{}.osdi", name, options.size())).string();
  std::ofstream(source) << kPrelude << text;
  options.insert(options.end(), {"--emit=osdi", "--no-cache", "-w", "-o", lib, source});
  std::string out, err;
  if (runCompiler(parseArgs(options).value(), out, err) != 0)
    return ut::fail(__FILE__, __LINE__, name + ": " + err), false;
  h.lib = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!h.lib) return ut::fail(__FILE__, __LINE__, dlerror()), false;
  h.d = static_cast<const OsdiDescriptor*>(dlsym(h.lib, "OSDI_DESCRIPTORS"));
  *static_cast<osdi_log_ptr*>(dlsym(h.lib, "osdi_log")) = onLog;
  const size_t n = h.d->num_nodes;
  h.model.assign(h.d->model_size / 8 + 2, 0.0), h.inst.assign(h.d->instance_size / 8 + 2, 0.0);
  h.solution.assign(n + 1, 0.0), h.rhs = h.solution, h.G.assign((n + 1) * (n + 1) + h.d->num_jacobian_entries, 0.0),
                                 h.C = h.G;
  h.prev.assign(2 * h.d->num_states + 2, 0.0), h.next = h.prev, h.noise.assign(h.d->num_noise_src + 1, 0.0);
  return true;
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

// `looks`: the host asks for the noise and the op-vars at every step.
// `ordered`: their entries have the same numbers.
void live(std::array<Host, 2>& h, Judge& j, int life, bool looks = true, bool ordered = true) {
  const OsdiDescriptor& d = *h[0].d;
  const size_t n = d.num_nodes, cells = (n + 1) * (n + 1);
  for (Host& x : h)
    if (!setUp(x, life == 1 ? 2.5 : 1.0, 300.15 + 25.0 * life))
      return ut::fail(__FILE__, __LINE__, j.name + ": set-up failed: " + x.log);
  std::mt19937 rng(static_cast<unsigned>(17 + life));
  std::uniform_real_distribution<double> unit(-1.0, 1.0);
  static constexpr uint32_t kAll = CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN |
                                   CALC_REACT_JACOBIAN | CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS;
  static constexpr uint32_t kCalc[] = {kAll, CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN, 0,
                                       CALC_REACT_JACOBIAN | CALC_REACT_RESIDUAL, kAll};
  static constexpr uint32_t kAnalysis[] = {
      ANALYSIS_DC | ANALYSIS_STATIC, ANALYSIS_TRAN, ANALYSIS_AC, ANALYSIS_TRAN, ANALYSIS_NOISE,
      ANALYSIS_IC | ANALYSIS_STATIC};
  double time = 0.0;
  for (int step = 0; step < 1500; ++step) {
    const uint32_t kind = static_cast<uint32_t>(step / 60) % 6;
    const bool accept = step % 3 == 2;
    uint32_t flags = kAnalysis[kind] | kCalc[rng() % 5] | (step % 60 == 0 ? INIT_LIM : rng() % 6 ? ENABLE_LIM : 0u);
    if (life == 2 && accept) flags |= CALC_OP;  // a host that marks its accepted points
    if (step % 60 == 0) time = 0.0;
    if ((flags & ANALYSIS_TRAN) && step % 3 == 0) time += 0.7e-9;
    for (size_t k = 1; k <= n; ++k)
      h[0].solution[k] = h[1].solution[k] = step % 5 ? h[0].solution[k] + 0.05 * unit(rng) : 1.2 * unit(rng);
    if (step % 4 == 1) {  // a node at ground, as a collapsed one is
      const size_t k = 1 + rng() % n;
      h[0].solution[k] = h[1].solution[k] = rng() % 3 ? 0.0 : -0.0;
    }
    gValues[2] = 1 + step % 3, gValues[0] = step % 400 < 200 ? 1e-9 : 1e-12,
    gTextValues[0] = const_cast<char*>(step % 500 < 250 ? "top.x1" : "top.x2");
    const double alpha = step % 11 ? 1e9 * (1.0 + unit(rng)) : 0.0;
    std::array<uint32_t, 2> answer{};
    for (int w = 0; w < 2; ++w) {
      logging = &h[w];
      std::ranges::fill(h[w].rhs, 0.0), std::ranges::fill(h[w].G, 0.0), std::ranges::fill(h[w].C, 0.0);
      OsdiSimInfo info{};
      info.paras = paras(), info.abstime = time, info.flags = flags, info.prev_solve = h[w].solution.data();
      // life 3: one vector for both, as ngspice 47 has it
      info.prev_state = life == 3 ? h[w].next.data() : h[w].prev.data(), info.next_state = h[w].next.data();
      answer[w] = d.eval == nullptr ? 0 : h[w].d->eval(nullptr, h[w].inst.data(), h[w].model.data(), &info);
    }
    j.same("eval", answer[0], answer[1], step);
    j.same("next_state", h[0].next.data(), h[1].next.data(), h[0].next.size(), step);
    if (d.bound_step_offset != OSDI_NO_OFFSET)
      j.same("bound_step", reinterpret_cast<double*>(at(h[0].inst, d.bound_step_offset)),
             reinterpret_cast<double*>(at(h[1].inst, h[1].d->bound_step_offset)), 1, step);
    if (h[0].log != h[1].log && j.wrong++ == 0)
      j.first = std::format("step {}: the log is\n{}\nthe general one's\n{}", step, h[0].log, h[1].log);
    for (size_t k = 0; k < n; ++k)
      for (uint32_t OsdiNode::*offset : {&OsdiNode::resist_residual_off, &OsdiNode::react_residual_off,
                                         &OsdiNode::resist_limit_rhs_off, &OsdiNode::react_limit_rhs_off})
        if (d.nodes[k].*offset != OSDI_NO_OFFSET)
          j.same("a value of the instance", reinterpret_cast<double*>(at(h[0].inst, d.nodes[k].*offset)),
                 reinterpret_cast<double*>(at(h[1].inst, h[1].d->nodes[k].*offset)), 1, step);
    auto both = [&](const char* what, auto&& call) {
      for (Host& x : h) call(*x.d, x, static_cast<void*>(x.inst.data()), static_cast<void*>(x.model.data()));
      j.same(what, h[0].rhs.data(), h[1].rhs.data(), n + 1, step);
      j.same(what, h[0].G.data(), h[1].G.data(), cells, step);
      j.same(what, h[0].C.data(), h[1].C.data(), cells, step);
    };
    both("load_residual_resist",
         [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_residual_resist(i, m, x.rhs.data()); });
    both("load_residual_react",
         [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_residual_react(i, m, x.rhs.data()); });
    both("load_limit_rhs_resist",
         [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_limit_rhs_resist(i, m, x.rhs.data()); });
    both("load_limit_rhs_react",
         [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.load_limit_rhs_react(i, m, x.rhs.data()); });
    both("load_spice_rhs_dc", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) {
      o.load_spice_rhs_dc(i, m, x.rhs.data(), x.solution.data());
    });
    both("load_spice_rhs_tran", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) {
      o.load_spice_rhs_tran(i, m, x.rhs.data(), x.solution.data(), alpha);
    });
    both("load_jacobian_resist",
         [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_resist(i, m); });
    both("load_jacobian_react",
         [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_react(i, m, alpha); });
    both("load_jacobian_tran",
         [&](const OsdiDescriptor& o, Host&, void* i, void* m) { o.load_jacobian_tran(i, m, alpha); });
    for (Host& x : h) std::ranges::fill(x.G, 0.0), std::ranges::fill(x.C, 0.0);
    if (ordered)
      both("write_jacobian_array_resist", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) {
        o.write_jacobian_array_resist(i, m, x.G.data());
      });
    if (ordered)
      both("write_jacobian_array_react",
           [&](const OsdiDescriptor& o, Host& x, void* i, void* m) { o.write_jacobian_array_react(i, m, x.C.data()); });
    if (looks)
      both("load_noise", [&](const OsdiDescriptor& o, Host& x, void* i, void* m) {
        o.load_noise(i, m, 1e3 * (1 + step % 4), x.noise.data());
      });
    if (looks) j.same("noise", h[0].noise.data(), h[1].noise.data(), d.num_noise_src, step);
    for (uint32_t k = 0; looks && k < d.num_opvars; ++k)
      j.same("an op-var",
             static_cast<double*>(h[0].d->access(h[0].inst.data(), h[0].model.data(), d.num_params + k, 0)),
             static_cast<double*>(h[1].d->access(h[1].inst.data(), h[1].model.data(), d.num_params + k, 0)), 1, step);
    if (accept && life != 3)
      for (Host& x : h) x.prev = x.next;
  }
}

// Each model compiled as it is and with the environment variable `without`, through the same lives: the same bits and
// lines. The number of bytes logged.
size_t sameLives(const std::vector<std::pair<std::string, std::string>>& models, const char* without, const char* value,
                 bool looks = true) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-direct-" + std::to_string(getpid()));
  fs::create_directories(dir);
  size_t lines = 0;
  for (const auto& [name, text] : models) {
    std::array<Host, 2> h;
    bool ok = load(h[0], dir, name + "_own", text);
    setenv(without, value, 1);
    ok = ok && load(h[1], dir, name + "_other", text);
    unsetenv(without);
    if (ok) {
      Judge j;
      j.name = name;
      for (int life = 0; life < 4; ++life) live(h, j, life, looks);
      if (j.wrong)
        ut::fail(__FILE__, __LINE__,
                 std::format("{} against {}={}: {} of {} values differ; {}", name, without, value, j.wrong, j.values,
                             j.first));
      lines += h[0].log.size();
    }
    logging = nullptr;
    for (Host& x : h) {
      release(x);
      if (x.lib) dlclose(x.lib);
    }
  }
  fs::remove_all(dir);
  return lines;
}

}  // namespace

// The entries a card makes 0 stand behind the others and are neither stored nor added (kernel/card_pattern.h):
// for every card the sums are those of a library that stores all of them. One instance is set up with card after card.
TEST(an_osdi_library_leaves_out_only_entries_that_are_zero) {
  using Card = std::vector<std::pair<std::string, double>>;
  const std::vector<Card> cards = {{},
                                   {{"rd", 10}},
                                   {{"heat", 1}},
                                   {{"k", 1e-3}},
                                   {{"rs", 5}, {"cg", 0}},
                                   {{"flip", 1}},
                                   {{"cg", 0}, {"k", 1}},
                                   {{"rd", 1}, {"rs", 1}, {"heat", 1}, {"k", 1e-4}, {"flip", 1}},
                                   {},
                                   {{"kind", 1}},
                                   {{"kind", 1}, {"l", 1e-9}},
                                   {{"kind", 1}, {"l", 1e-9}, {"m", 0.1}},
                                   {{"kind", 2}},
                                   {{"kind", 2}, {"m", 1e-3}},
                                   {{"m", 1e-3}},
                                   {}};
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-pattern-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kPatternModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kOsdiModels)
    if (std::string_view(name) == "ochain" || std::string_view(name) == "oswing" || std::string_view(name) == "oshort")
      models.emplace_back(name, text);
  size_t moved = 0;
  for (const auto& [name, text] : models) {
    std::array<Host, 2> h;
    setenv("VERA_CARD_PATTERN", "1", 1);
    bool ok = load(h[0], dir, name + "_split", text);
    setenv("VERA_CARD_PATTERN", "0", 1);
    ok = ok && load(h[1], dir, name + "_whole", text);
    unsetenv("VERA_CARD_PATTERN");
    CHECK(ok && h[0].d->num_jacobian_entries == h[1].d->num_jacobian_entries);
    if (ok) {
      for (uint32_t k = 0; k < h[0].d->num_jacobian_entries; ++k)
        moved += h[0].d->jacobian_entries[k].nodes.node_1 != h[1].d->jacobian_entries[k].nodes.node_1 ||
                 h[0].d->jacobian_entries[k].nodes.node_2 != h[1].d->jacobian_entries[k].nodes.node_2;
      Judge j;
      for (size_t c = 0; c < cards.size(); ++c) {
        gCard = cards[c];
        for (Host& x : h) release(x), std::ranges::fill(x.model, 0.0);
        j.name = std::format("{} with card {}", name, c);
        live(h, j, static_cast<int>(c % 4), true, false);
        if (j.wrong)
          ut::fail(__FILE__, __LINE__,
                   std::format("{}: {} of {} values differ; {}", j.name, j.wrong, j.values, j.first)),
              j.wrong = 0;
      }
      gCard.clear();
    }
    logging = nullptr;
    for (Host& x : h) {
      release(x);
      if (x.lib) dlclose(x.lib);
    }
  }
  CHECK(moved > 10);  // there are groups
  fs::remove_all(dir);
}

// The values of one potential against ground (the heat node's) are read from the set-up where it is 0, and computed by
// a function of their own where it is not (kernel/setup_plan.h, SetupPlan::warm): the bits are those of a library that does
// neither.
TEST(an_osdi_library_keeps_the_values_of_a_cold_node) {
  using Card = std::vector<std::pair<std::string, double>>;
  const std::vector<Card> cards = {{},
                                   {{"sh", 0}},
                                   {{"mode", 1}},
                                   {{"mode", 2}},
                                   {{"mode", 2}, {"tnom", 310}},
                                   {{"sh", 0}, {"mode", 1}, {"ute", 0}},
                                   {{"heat", 1}, {"k", 1e-3}},
                                   {{"hot", 1}}};
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-warm-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kWarmModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kPatternModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kOsdiModels) models.emplace_back(name, text);
  for (const auto& [name, text] : models) {
    std::array<Host, 2> h;
    setenv("VERA_WARM", "1", 1);
    bool ok = load(h[0], dir, name + "_warm", text);
    setenv("VERA_WARM", "0", 1);
    ok = ok && load(h[1], dir, name + "_plain", text);
    unsetenv("VERA_WARM");
    CHECK(ok);
    for (size_t c = 0; ok && c < cards.size(); ++c) {
      gCard = cards[c];
      Judge j;
      j.name = std::format("{} with card {}", name, c);
      for (Host& x : h) release(x), std::ranges::fill(x.model, 0.0);
      live(h, j, static_cast<int>(c % 4), c % 2 == 0);
      if (j.wrong)
        ut::fail(__FILE__, __LINE__, std::format("{}: {} of {} values differ; {}", j.name, j.wrong, j.values, j.first));
    }
    gCard.clear();
    logging = nullptr;
    for (Host& x : h) {
      release(x);
      if (x.lib) dlclose(x.lib);
    }
  }
  fs::remove_all(dir);
}

// What an accepted point prints is made at that point (observers.h, tasksToldLater), not at every iterate; the hosts
// see the same lines at the same calls, whether they look at the instance in between or not.
TEST(an_osdi_library_prints_what_its_evaluations_would) {
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kTellingModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kEnvModels) models.emplace_back(name, text);
  CHECK(sameLives(models, "VERA_TOLD_LATER", "0", true) > 10000);
  CHECK(sameLives(models, "VERA_TOLD_LATER", "0", false) > 10000);
}

// A loop that is left when it has settled (src/lower/settle.h) gives the bits of all its turns.
TEST(a_settled_loop_gives_what_all_its_turns_give) {
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kOsdiModels)
    if (std::string_view(name) == "onewton" || std::string_view(name) == "oloops") models.emplace_back(name, text);
  sameLives(models, "VERA_SETTLED_LOOPS", "0");
}

TEST(an_osdi_library_does_what_the_general_callbacks_do) {
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kKernelModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kEnvModels) models.emplace_back(name, text);
  for (const auto& [name, text] : kOsdiModels) models.emplace_back(name, text);
  {  // a device of some 400 entries, resistive and reactive ones mixed: the callbacks over tables
    std::string cells;
    for (int k = 0; k < 100; ++k)
      cells += std::format("I(n[{0}], n[{1}]) <+ V(n[{0}], n[{1}]) / r + {2}e-3 * tanh(V(n[{1}]));{3}\n", k, k + 1,
                           k % 7 + 1,
                           k % 3 ? "" : std::format(" I(n[{0}], b) <+ ddt(1e-12 * V(n[{0}], b) * V(n[{0}]));", k));
    models.emplace_back("oladder",
                        "module oladder(a, b); inout a, b; electrical a, b; electrical [0:100] n; parameter real r = "
                        "10.0;\n analog begin I(a, n[0]) <+ V(a, n[0]) / r;\n" +
                            cells + "end endmodule\n");
  }
  for (const auto& [name, text] : kTellingModels) models.emplace_back(name, text);
  CHECK(sameLives(models, "VERA_OSDI_GENERAL", "1") > 1000);  // the models that print did
}

// What the published compact models and ngspice 47 need of a library, on small models of ours.
// The ac analysis of a simulator: (G + j omega C) x = b at the operating point, with V(in) = 1 imposed and
// every other unknown solved for, against the closed form of the transfer function.
TEST(an_osdi_library_has_the_small_signal_of_the_laplace_filters) {
  using cplx = std::complex<double>;
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-ac-" + std::to_string(getpid()));
  fs::create_directories(dir);
  constexpr double w0 = 6.283185307179586e6;
  const auto root = [](cplx s, cplx r) {
    return 1.0 - s / r;
  };
  struct Case {
    const char *name, *call;
    std::vector<std::string> options;
    std::function<cplx(cplx)> h;
    double dc;  // the gain of the operating point; NaN: none, the filter integrates and no loop is around it
  };
  const cplx j(0.0, 1.0);
  const auto pade = [](int n, cplx x) {
    cplx up = 0.0, down = 0.0, term = 1.0;
    for (int k = 0; k <= n; ++k)
      up += term * (k % 2 ? -1.0 : 1.0), down += term,
          term *= x * (double(n - k) / (double(2 * n - k) * double(k + 1)));
    return up / down;
  };
  const Case cases[] = {
      {"lnd",
       "laplace_nd(V(in), '{1.0}, '{1.0, 1.0 / (0.7 * w0), 1.0 / (w0 * w0)})",
       {},
       [&](cplx s) { return 1.0 / (1.0 + s / (0.7 * w0) + s * s / (w0 * w0)); },
       1.0},
      {"lzp",
       "laplace_zp(V(in), '{-w0 / 10, 0}, '{-w0, w0, -w0, -w0, -3 * w0, 0})",
       {},
       [&](cplx s) {
         return root(s, -w0 / 10) / (root(s, w0 * (-1.0 + j)) * root(s, w0 * (-1.0 - j)) * root(s, -3 * w0));
       },
       1.0},
      {"lpole",
       "laplace_np(V(in), '{w0}, '{0, 0, -10 * w0, 0})",
       {},
       [&](cplx s) { return w0 / (s * root(s, -10 * w0)); },
       std::nan("")},
      {"lzero",
       "laplace_zd(V(in), '{0, 0, -w0, 0}, '{1.0, 2.0 / w0, 3.0 / (w0 * w0), 1.0 / (w0 * w0 * w0)}) / w0",
       {},
       [&](cplx s) {
         return s / w0 * root(s, -w0) / (1.0 + 2.0 * s / w0 + 3.0 * s * s / (w0 * w0) + s * s * s / (w0 * w0 * w0));
       },
       0.0},
      {"limproper",
       "laplace_nd(V(in), '{1.0, 2.0 / w0, 1.0 / (w0 * w0)}, '{1.0, 0.1 / w0})",
       {},
       [&](cplx s) { return root(s, -w0) * root(s, -w0) / (1.0 + 0.1 * s / w0); },
       1.0},
      {"lcommon",
       "laplace_nd(V(in), '{0.0, 2.0 / w0}, '{0.0, 1.0 / w0, 1.0 / (w0 * w0)})",
       {},
       [&](cplx s) { return 2.0 / (1.0 + s / w0); },
       2.0},
      // the last coefficient is 0 on this card
      {"ltop",
       "laplace_nd(V(in), '{3.0}, '{1.5, 1.5 / w0, off})",
       {},
       [&](cplx s) { return 2.0 / (1.0 + s / w0); },
       2.0},
      {"lgain", "laplace_nd(V(in), '{3.0}, '{1.5})", {}, [&](cplx) { return cplx(2.0); }, 2.0},
      {"pade4", "absdelay(V(in), 1.0 / w0)", {"--osdi-absdelay=pade"}, [&](cplx s) { return pade(4, s / w0); }, 1.0},
      {"pade7",
       "absdelay(V(in), 1.0 / w0)",
       {"--osdi-absdelay=pade:7", "-Wno-osdi-ac"},
       [&](cplx s) { return pade(7, s / w0); },
       1.0},
  };
  std::vector<Host> hosts;
  hosts.reserve(std::size(cases));
  for (const Case& c : cases) {
    Host& h = hosts.emplace_back();
    if (!load(h, dir, c.name,
              std::format("module {}(in, out); inout in, out; electrical in, out; parameter real w0 = "
                          "6.283185307179586e6; parameter real off = 0.0;\n"
                          "  analog I(out) <+ V(out) - {}; endmodule\n",
                          c.name, c.call),
              c.options) ||
        !setUp(h, 1.0, 300.15, true)) {
      CHECK(false);
      continue;
    }
    const uint32_t n = h.d->num_nodes, *map = reinterpret_cast<uint32_t*>(at(h.inst, h.d->node_mapping_offset));
    uint32_t in = UINT32_MAX, out = UINT32_MAX;
    for (uint32_t k = 0; k < n; ++k) {
      if (std::string_view(h.d->nodes[k].name) == "in") in = map[k];
      if (std::string_view(h.d->nodes[k].name) == "out") out = map[k];
    }
    std::vector<uint32_t> others;
    for (uint32_t k = 0; k < n; ++k)
      if (map[k] != 0 && map[k] != in && std::ranges::find(others, map[k]) == others.end()) others.push_back(map[k]);
    const size_t m = others.size();
    auto gain = [&](uint32_t flags, double omega) -> cplx {
      OsdiSimInfo info{};
      info.paras = paras(),
      info.flags = flags | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN | CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL;
      info.prev_solve = h.solution.data(), info.prev_state = info.next_state = h.next.data();
      h.d->eval(nullptr, h.inst.data(), h.model.data(), &info);
      std::ranges::fill(h.G, 0.0), std::ranges::fill(h.C, 0.0);
      h.d->load_jacobian_resist(h.inst.data(), h.model.data()),
          h.d->load_jacobian_react(h.inst.data(), h.model.data(), 1.0);
      auto y = [&](uint32_t row, uint32_t col) {
        return cplx(h.G[size_t(row) * (n + 1) + col], omega * h.C[size_t(row) * (n + 1) + col]);
      };
      std::vector<cplx> a(m * (m + 1));
      for (size_t r = 0; r < m; ++r) {
        for (size_t k = 0; k < m; ++k) a[r * (m + 1) + k] = y(others[r], others[k]);
        a[r * (m + 1) + m] = -y(others[r], in);
      }
      for (size_t k = 0; k < m; ++k) {  // Gauss-Jordan with partial pivoting
        size_t best = k;
        for (size_t r = k + 1; r < m; ++r)
          if (std::abs(a[r * (m + 1) + k]) > std::abs(a[best * (m + 1) + k])) best = r;
        for (size_t e = 0; e <= m; ++e) std::swap(a[k * (m + 1) + e], a[best * (m + 1) + e]);
        const cplx pivot = a[k * (m + 1) + k];
        for (size_t e = 0; e <= m; ++e) a[k * (m + 1) + e] /= pivot;
        for (size_t r = 0; r < m; ++r) {
          const cplx f = r == k ? cplx(0.0) : a[r * (m + 1) + k];
          for (size_t e = 0; e <= m && f != cplx(0.0); ++e) a[r * (m + 1) + e] -= f * a[k * (m + 1) + e];
        }
      }
      return a[size_t(std::ranges::find(others, out) - others.begin()) * (m + 1) + m];
    };
    auto near = [&](cplx got, cplx want, double omega) {
      const bool ok = std::abs(got - want) <= 1e-10 * std::max(std::abs(want), 1e-3);
      if (!ok)
        std::fprintf(stderr, "    %s at w0 * %g: %g %+g j, expected %g %+g j\n", c.name, omega / w0, got.real(),
                     got.imag(), want.real(), want.imag());
      return ok;
    };
    const cplx still = gain(ANALYSIS_DC | ANALYSIS_STATIC, 0.0);
    CHECK(std::isnan(c.dc) ? !std::isfinite(std::abs(still)) : near(still, c.dc, 0.0));
    for (double ratio : {1e-3, 0.3, 1.0, 3.0, 100.0})
      CHECK(near(gain(ANALYSIS_AC, ratio * w0), c.h(j * ratio * w0), ratio * w0));
  }
  fs::remove_all(dir);
}

// A circuit whose instances share kernels (src/backend/reroll.h) tells its noise when it is asked for it, as
// straight-line code does.
TEST(an_osdi_circuit_of_repeated_instances_has_its_noise) {
  std::string text =
      "module ncell(a, b, c); inout a, b, c; electrical a, b, c; parameter real r = 10, kf = 1e-12; real i; analog "
      "begin\n"
      "  i = 1e-3 * ln(1 + limexp((V(a, b) - 0.4) / 0.05)); I(a, b) <+ i + V(a, b) / r + ddt(1p * V(a, b));\n"
      "  if (V(b, c) > 0) I(b, c) <+ white_noise(1e-20 * abs(i), \"shot\") - 2 * flicker_noise(kf * i * i, 1.2, "
      "\"flicker\"); I(c, b) <+ V(c, b) * white_noise(1e-20 / r); end endmodule\n"
      "module ncircuit(p, n); inout p, n; electrical p, n; electrical [0:12] w; analog begin I(p, w[0]) <+ V(p, w[0]); "
      "I(w[12], n) <+ V(w[12], n); end\n";
  for (int k = 0; k < 12; ++k) text += std::format("  ncell #(.r({})) c{}(w[{}], w[{}], n);\n", 100 + k, k, k, k + 1);
  setenv("VERA_REROLL", "all", 1);
  sameLives({{"ncircuit", text + "endmodule\n"}}, "VERA_REROLL", "0");
}

// A simulator evaluates the instances of a model on several threads: each instance is its own.
TEST(instances_of_one_model_are_evaluated_on_several_threads) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-threads-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<std::pair<std::string, std::string>> models;
  for (const auto& [name, text] : kKernelModels)
    if (std::string(name) == "krare") models.emplace_back(name, text);
  for (const auto& [name, text] : kEnvModels) models.emplace_back(name, text);  // $limit, noise, text, $simparam
  constexpr int kThreads = 4, kEach = 6, kSteps = 300;
  for (const auto& [name, text] : models) {
    std::array<std::vector<Host>, 2> all;
    bool good = true;
    for (auto& hosts : all) hosts.resize(kThreads * kEach);
    if (!load(all[0][0], dir, name, text)) continue;
    for (auto& hosts : all)
      for (Host& h : hosts) {
        const Host& from = all[0][0];
        if (&h != &from) h = from;  // the same library, a blob of its own
      }
    for (auto& hosts : all)
      for (Host& h : hosts) good = good && setUp(h, 1.0, 300.15);
    logging = nullptr;  // the messages have no order between threads
    CHECK(good);
    auto run = [](Host& h, unsigned seed) {
      std::mt19937 rng(seed);
      std::uniform_real_distribution<double> bias(-1.0, 1.0);
      std::vector<double> sums(h.rhs.size() + h.G.size() + h.C.size(), 0.0);
      for (int step = 0; step < kSteps; ++step) {
        for (size_t k = 1; k < h.solution.size(); ++k) h.solution[k] = bias(rng);
        OsdiSimInfo info{};
        info.paras = paras(), info.abstime = 1e-9 * (1 + step / 3), info.prev_solve = h.solution.data(),
        info.prev_state = h.prev.data(), info.next_state = h.next.data();
        info.flags = ANALYSIS_TRAN | ENABLE_LIM | CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN |
                     CALC_REACT_JACOBIAN | CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS;
        h.d->eval(nullptr, h.inst.data(), h.model.data(), &info);
        std::ranges::fill(h.rhs, 0.0), std::ranges::fill(h.G, 0.0);
        h.d->load_spice_rhs_tran(h.inst.data(), h.model.data(), h.rhs.data(), h.solution.data(), 1e9);
        h.d->load_jacobian_tran(h.inst.data(), h.model.data(), 1e9);
        size_t at = 0;
        for (const std::vector<double>* v : {&h.rhs, &h.G})
          for (double x : *v) sums[at++] += x;
        h.prev = h.next;
      }
      return sums;
    };
    std::array<std::vector<std::vector<double>>, 2> results;
    for (auto& r : results) r.resize(kThreads * kEach);
    for (int k = 0; k < kThreads * kEach; ++k) results[0][k] = run(all[0][k], k);
    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t)
      threads.emplace_back([&, t] {
        // neighbours on different threads
        for (int k = t; k < kThreads * kEach; k += kThreads) results[1][k] = run(all[1][k], k);
      });
    for (std::thread& t : threads) t.join();
    size_t wrong = 0;
    for (int k = 0; k < kThreads * kEach; ++k)
      wrong += std::memcmp(results[0][k].data(), results[1][k].data(), 8 * results[0][k].size()) != 0;
    if (wrong) ut::fail(__FILE__, __LINE__, std::format("{}: {} instances differ from one thread's", name, wrong));
    for (auto& hosts : all)
      for (Host& h : hosts) release(h);
    dlclose(all[0][0].lib);
  }
  fs::remove_all(dir);
}

// What instances share and compute late (runtime/vams_device.h, vams_osdi.h) shows nowhere: many instances in one piece
// of memory, set up on two threads, freed without a word as OSDI has it, others in their place; alike and unlike cards;
// more parameters than have slots inside; op-vars and noise read at some points, op-vars also through an address kept
// from before. Against a library that computes everything at every evaluation, with an instance of its own for each.
TEST(instances_come_and_go_and_share_their_set_up) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-share-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string many =
      "module oshare(a, c); inout a, c; electrical a, c, i; parameter real w = 1.0 from (0:inf); parameter real twice "
      "= 2 * w; parameter integer n = 1; parameter string kind = \"one\";\n";
  for (int k = 0; k < 12; ++k) many += std::format("  parameter real p{0} = {0}.5;\n", k);
  many +=
      "  (* desc=\"conductance\" *) real gm; (* desc=\"highest\" *) real top; (* desc=\"now and then\" *) real held; "
      "real peak, t, vth, x; integer k;\n"
      "  analog begin @(initial_step) vth = 0.1 * w; t = w; if (n > 1) t = t * exp(p1); x = 1e-3 * t * (V(a, i) - "
      "vth); for (k = 0; k < n; k = k + 1) x = x + 1e-6 * p2 * V(a, i);\n"
      "    if (V(a, i) > peak) peak = V(a, i); top = peak; if (V(a, i) > 0.3) held = V(a, i) * twice; gm = ddx(x, "
      "V(a)); if (kind == \"two\") x = 2 * x;\n"
      "    I(a, i) <+ x + 1e-5 * peak + p11 * 1e-9 + ddt(1e-12 * t * V(a, i)) + white_noise(abs(gm) * 1e-20, "
      "\"white\"); I(a, i) <+ flicker_noise(1e-22 * abs(x), 1.0 + 0.01 * n, \"pink\");\n"
      "    I(i, c) <+ 1e-3 * V(i, c); end endmodule\n";
  Host lazy, eager;
  bool ok = load(lazy, dir, "oshare", many);
  setenv("VERA_OSDI_EAGER", "1", 1);
  ok = ok && load(eager, dir, "oshare_eager", many);
  unsetenv("VERA_OSDI_EAGER");
  if (!ok) return;
  logging = nullptr;
  const OsdiDescriptor* d[2] = {lazy.d, eager.d};
  const uint32_t n = d[0]->num_nodes, entries = d[0]->num_jacobian_entries, opvars = d[0]->num_opvars,
                 sources = d[0]->num_noise_src;
  CHECK_EQ(opvars, 3u);
  CHECK_EQ(sources, 2u);
  CHECK(d[0]->instance_size < d[1]->instance_size + 64);
  auto param = [&](const char* name) {
    for (uint32_t i = 0; i < d[0]->num_params; ++i)
      if (std::string_view(d[0]->param_opvar[i].name[0]) == name) return i;
    return 0u;
  };
  const uint32_t w = param("w"), twice = param("twice"), kind = param("kind"), count = param("n");
  constexpr size_t kThreads = 2, kEach = 8;
  std::array<size_t, kThreads> wrong{};
  std::string first;
  auto work = [&](size_t thread) {
    std::mt19937 rng(static_cast<unsigned>(17 + thread));
    std::uniform_real_distribution<double> bias(-1.0, 1.0);
    std::array<std::vector<double>, 2> cards;
    for (int k = 0; k < 2; ++k) {
      cards[k].assign(d[k]->model_size / 8 + 2, 0.0);
      OsdiSimParas p = paras();
      OsdiInitInfo info{};
      d[k]->setup_model(nullptr, cards[k].data(), &p, &info);
    }
    const size_t size = (d[0]->instance_size + 15) / 16 * 16;
    // where the simulator's allocator puts the library's instances
    std::vector<double> memory((size * (kEach + 1)) / 8 + 2, 0.0);
    char* base = reinterpret_cast<char*>(memory.data());
    base += (16 - reinterpret_cast<uintptr_t>(base) % 16) % 16;
    struct Life {
      char* at[2] = {nullptr, nullptr};
      std::vector<double> own;          // the other library's instance
      std::vector<const double*> kept;  // op-var addresses
      std::array<std::vector<double>, 2> G, C, x;
      double time = 0.0;
    };
    std::array<Life, kEach> lives;
    auto differ = [&](const char* what, double a, double b) {
      if (std::memcmp(&a, &b, 8) == 0) return;
      if (wrong[thread]++ == 0 && thread == 0) first = std::format("{}: {} and {}", what, a, b);
    };
    char two[] = "two";
    size_t shift = 0;  // all of them move now and then: places overlap those of instances that are gone
    for (int step = 0; step < 6000; ++step) {
      if (step % 1500 == 0 && step) {
        shift = size / 16 / 2 * 16 * (step / 1500 % 2);
        for (Life& l : lives) l = Life();
      }
      const size_t slot = rng() % kEach;
      Life& l = lives[slot];
      const bool fresh = !l.at[0] || rng() % 40 == 0;
      if (fresh) {
        l = Life();
        l.at[0] = base + shift + slot * size;
        std::memset(l.at[0], 0, size);
        l.own.assign(d[1]->instance_size / 8 + 2, 0.0);
        l.at[1] = reinterpret_cast<char*>(l.own.data());
      }
      if (fresh || rng() % 60 == 0) {  // set up, again too
        const unsigned variant = rng() % 6;
        const double temperature = variant == 5 ? 350.0 : 300.15;
        for (int k = 0; k < 2; ++k) {
          auto give = [&](uint32_t id) {
            return d[k]->access(l.at[k], cards[k].data(), id, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE);
          };
          if (variant == 1 || variant == 2) *static_cast<double*>(give(w)) = variant;
          if (variant == 2) *static_cast<int32_t*>(give(count)) = 3;
          if (variant == 3) *static_cast<char**>(give(kind)) = two;
          if (variant == 4)
            for (uint32_t p = kind + 1; p < kind + 13; ++p) *static_cast<double*>(give(p)) = 0.25 * p;
          OsdiSimParas p = paras();
          OsdiInitInfo info{};
          d[k]->setup_instance(nullptr, l.at[k], cards[k].data(), temperature, d[k]->num_terminals, &p, &info);
          if (info.flags || info.num_errors) ++wrong[thread];
          auto* map = reinterpret_cast<uint32_t*>(l.at[k] + d[k]->node_mapping_offset);
          for (uint32_t i = 0; i < n; ++i) map[i] = i + 1;
          l.G[k].assign(entries, 0.0), l.C[k].assign(entries, 0.0), l.x[k].assign(n + 1, 0.0);
          for (uint32_t e = 0; e < entries; ++e) {
            reinterpret_cast<double**>(l.at[k] + d[k]->jacobian_ptr_resist_offset)[e] = &l.G[k][e];
            if (const uint32_t to = d[k]->jacobian_entries[e].react_ptr_off; to != OSDI_NO_OFFSET)
              *reinterpret_cast<double**>(l.at[k] + to) = &l.C[k][e];
          }
        }
        l.time = 0.0;
        differ("a default that follows a parameter",
               *static_cast<double*>(d[0]->access(l.at[0], cards[0].data(), twice, ACCESS_FLAG_INSTANCE)),
               *static_cast<double*>(d[1]->access(l.at[1], cards[1].data(), twice, ACCESS_FLAG_INSTANCE)));
        for (uint32_t p = 0; p < d[0]->num_instance_params; ++p)
          if (d[0]->given_flag_instance(l.at[0], p) != d[1]->given_flag_instance(l.at[1], p)) ++wrong[thread];
      }
      const bool tran = rng() % 4 != 0;
      if (tran && rng() % 3 == 0) l.time += 1e-9;
      for (uint32_t i = 1; i <= n; ++i) l.x[0][i] = l.x[1][i] = bias(rng);
      std::array<std::vector<double>, 2> rhs;
      for (int k = 0; k < 2; ++k) {
        OsdiSimInfo info{};
        info.paras = paras(), info.abstime = tran ? l.time : 0.0, info.prev_solve = l.x[k].data();
        double state = 0;
        info.prev_state = info.next_state = &state;
        info.flags = tran ? ANALYSIS_TRAN | CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN |
                                CALC_REACT_JACOBIAN
                          : ANALYSIS_DC | CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN;
        if (d[k]->eval(nullptr, l.at[k], cards[k].data(), &info)) ++wrong[thread];
        rhs[k].assign(n + 1, 0.0);
        std::ranges::fill(l.G[k], 0.0), std::ranges::fill(l.C[k], 0.0);
        if (tran)
          d[k]->load_jacobian_tran(l.at[k], cards[k].data(), 1e9),
              d[k]->load_jacobian_react(l.at[k], cards[k].data(), 1.0),
              d[k]->load_spice_rhs_tran(l.at[k], cards[k].data(), rhs[k].data(), l.x[k].data(), 1e9);
        else
          d[k]->load_jacobian_resist(l.at[k], cards[k].data()),
              d[k]->load_spice_rhs_dc(l.at[k], cards[k].data(), rhs[k].data(), l.x[k].data());
      }
      for (uint32_t i = 0; i <= n; ++i) differ("a right-hand side", rhs[0][i], rhs[1][i]);
      for (uint32_t e = 0; e < entries; ++e)
        differ("the matrix", l.G[0][e], l.G[1][e]), differ("the reactive matrix", l.C[0][e], l.C[1][e]);
      auto opvar = [&](int k, uint32_t v) {
        return static_cast<const double*>(d[k]->access(l.at[k], cards[k].data(), d[k]->num_params + v, 0));
      };
      for (uint32_t v = 0; v < l.kept.size(); ++v) differ("an op-var at its address", *l.kept[v], *opvar(1, v));
      if (rng() % 12 == 0) {
        l.kept.clear();
        for (uint32_t v = 0; v < opvars; ++v)
          l.kept.push_back(opvar(0, v)), differ("an op-var", *l.kept[v], *opvar(1, v));
      }
      if (rng() % 12 == 0) {
        std::vector<double> a(sources), b(sources);
        d[0]->load_noise(l.at[0], cards[0].data(), 1e3, a.data()),
            d[1]->load_noise(l.at[1], cards[1].data(), 1e3, b.data());
        for (uint32_t s = 0; s < sources; ++s) differ("noise", a[s], b[s]);
      }
    }
  };
  std::thread other(work, 1);
  work(0);
  other.join();
  if (wrong[0] + wrong[1])
    ut::fail(__FILE__, __LINE__, std::format("{} values differ; {}", wrong[0] + wrong[1], first));
  dlclose(lazy.lib), dlclose(eager.lib);
  fs::remove_all(dir);
}

// A block of the set-up cache is shared by the instances whose set-up came out the same. A live device is set up again
// by a changed instance parameter, by a temperature step and by ngspice's `.alter` (a parameter of the card, then the
// card and all its instances): it takes another block and starts afresh, and the devices that shared the old one do not
// notice. Three threads do so at once, each with a card and devices of its own, in blocks they share. Against the
// interpreter (`--run`'s device), which holds everything itself: the currents, the matrix and an op-var. Models that
// heat themselves, too: the temperature of each device moves at every iterate, through 0 (either sign), where its
// values are in the shared block.
TEST(a_live_device_set_up_again_is_what_the_interpreter_computes) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-again-" + std::to_string(getpid()));
  fs::create_directories(dir);
  // Few numbers from the set-up, one block; and many, where those of the card alone are a block of their own.
  for (const auto& [many, heats] : {std::pair(0, false), {48, false}, {0, true}, {48, true}}) {
    std::string terms;
    for (int k = 1; k <= many; ++k)
      terms += std::format(
          "    ia = ia + 1e-9 * ((pow(tk / tnom, 0.0{0}) + 1e10 * {0} * is) * V(a, c) + sqrt(w + {0}) * V(a, c) * V(a, "
          "c));\n",
          k);
    const std::string name = std::string("oagain") + (many ? "many" : "") + (heats ? "hot" : ""),
                      pins = heats ? "a, c, t" : "a, c",
                      text =
                          "module " + name + "(" + pins + "); inout " + pins + "; electrical " + pins +
                          "; (* type=\"instance\" *) parameter real w = 1.0 from (0:inf); (* type=\"instance\" *) "
                          "parameter real wide = 2 * w;\n"
                          "  parameter real is = 1e-12 from (0:inf); parameter real tnom = 300.15; parameter integer n "
                          "= 2; parameter string kind = \"plain\";\n"
                          "  (* desc=\"the current\" *) real ia; real peak, first, vte, isat, s, tk; integer k;\n"
                          "  analog begin @(initial_step) first = w * $temperature; tk = $temperature" +
                          (heats ? " + V(t); vte = 8.617e-5 * tk" : "; vte = $vt") +
                          "; isat = is * w * pow(tk / tnom, 3.0) * exp((tk / tnom - 1.0) * 1.1 / vte);\n"
                          "    s = 0.0; for (k = 0; k < n; k = k + 1) s = s + wide * exp(-k); if (kind == \"steep\") "
                          "vte = 0.5 * vte;\n"
                          "    if (V(a, c) > peak) peak = V(a, c); ia = isat * (exp(V(a, c) / vte) - 1.0) + 1e-6 * s * "
                          "V(a, c) + 1e-7 * peak + 1e-9 * first;\n" +
                          terms +
                          "    I(a, c) <+ ia; I(a, c) <+ ddt(1e-12 * wide * V(a, c) * sqrt(1.0 + V(a, c) * V(a, c)));" +
                          (heats ? " I(t) <+ 1e-3 * V(t) - ia * V(a, c); I(t) <+ ddt(1e-12 * V(t));" : "") +
                          " end endmodule\n";
    const size_t nets = heats ? 3 : 2;
    Host h;
    if (heats) setenv("VERA_WARM", "1", 1);
    const bool loaded = load(h, dir, name, text);
    unsetenv("VERA_WARM");
    if (!loaded) return;
    auto compiled = compileText(std::string(kPrelude) + text, {"--run"});
    CHECK(!compiled->diags.hasErrors());
    const OsdiDescriptor& d = *h.d;
    logging = nullptr;
    constexpr size_t kThreads = 3;
    std::array<long, kThreads> wrong{}, values{};
    std::array<std::string, kThreads> first;
    auto live = [&](size_t thread) {
      constexpr size_t kDevices = 6;  // 0 to 3 alike, 4 and 5 wider
      struct Device {
        std::vector<double> inst, G, C;
        std::vector<ParamSetting> own;
        std::unique_ptr<AmirDevice> judge;
      };
      std::array<Device, kDevices> devices;
      std::vector<ParamSetting> card;
      std::vector<double> model(d.model_size / 8 + 2, 0.0);
      auto fail = [&](std::string what) {
        if (wrong[thread]++ == 0) first[thread] = std::move(what);
      };
      double temperature = 300.15;
      // as a simulator gives a parameter; to the card without a device
      auto put = [&](Device* to, const char* name, double value, const char* string = nullptr) {
        uint32_t id = 0;
        while (id < d.num_params && std::string_view(d.param_opvar[id].name[0]) != name) ++id;
        void* at = d.access(to ? to->inst.data() : nullptr, model.data(), id,
                            ACCESS_FLAG_SET | (to ? ACCESS_FLAG_INSTANCE : 0u));
        if (!at) return fail(name);
        if (string)
          *static_cast<char**>(at) = const_cast<char*>(string);
        else
          *static_cast<double*>(at) = value;
        std::vector<ParamSetting>& all = to ? to->own : card;
        std::erase_if(all, [&](const ParamSetting& s) { return s.name == name; });
        all.push_back({name, value, string != nullptr, string ? string : ""});
      };
      auto setUpCard = [&] {
        OsdiSimParas p = paras();
        OsdiInitInfo info{};
        d.setup_model(nullptr, model.data(), &p, &info);
        if (info.flags || info.num_errors) fail("a set-up reports an error");
      };
      auto setUpDevice = [&](Device& v) {
        OsdiSimParas p = paras();
        OsdiInitInfo info{};
        d.setup_instance(nullptr, v.inst.data(), model.data(), temperature, d.num_terminals, &p, &info);
        if (info.flags || info.num_errors) fail("a set-up reports an error");
        std::vector<ParamSetting> all = card;
        all.insert(all.end(), v.own.begin(), v.own.end());
        std::string report;
        v.judge = std::make_unique<AmirDevice>(*compiled, 0);
        if (!v.judge->bind(all, report)) fail(report);
        v.judge->reset();
      };
      auto same = [&](const char* when, size_t device, const char* what, double a, double b) {
        ++values[thread];
        if (std::memcmp(&a, &b, 8) != 0 && a != b)
          fail(std::format("{}, device {}: {} is {}, the interpreter's {}", when, device, what, a, b));
      };
      double time = 0.0;
      static constexpr double kHeat[] = {0.0, 3.5, -0.0, 12.25, 0.0, 0.0, -2.0, 40.0, 1e-9, -0.0, 0.5};
      size_t turn = thread;  // where the devices are in this list: each iterate of each device has the next one
      auto point = [&](const char* when, Device& v, double bias, bool tran, double now, double dt, bool begins) {
        const size_t k = static_cast<size_t>(&v - devices.data());
        std::vector<double> rhs;
        for (int iterate = heats ? 3 : 1; iterate-- > 0;) {
          std::vector<double> x = {bias + 0.01 * iterate, 0.125};
          if (heats) x.push_back(kHeat[turn++ % std::size(kHeat)]);
          std::vector<double> solution = {0.0};
          solution.insert(solution.end(), x.begin(), x.end());
          OsdiSimInfo info{};
          info.paras = paras(), info.abstime = now, info.prev_solve = solution.data();
          info.flags = (tran ? ANALYSIS_TRAN : ANALYSIS_DC | ANALYSIS_STATIC) | CALC_RESIST_RESIDUAL |
                       CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN;
          if (d.eval(nullptr, v.inst.data(), model.data(), &info)) fail("an evaluation reports something");
          rhs.assign(nets + 1, 0.0);
          std::ranges::fill(v.G, 0.0), std::ranges::fill(v.C, 0.0);
          d.load_residual_resist(v.inst.data(), model.data(), rhs.data());
          d.load_jacobian_resist(v.inst.data(), model.data()),
              d.load_jacobian_react(v.inst.data(), model.data(), tran ? 1.0 / dt : 0.0);
          DevicePoint p;
          p.x = x, p.temperature = temperature, p.abstime = now, p.dt = tran ? dt : 0.0,
          p.analysis = tran ? AnalysisKind::Tran : AnalysisKind::Static, p.initialStep = begins;
          DeviceResult r;
          v.judge->eval(p, r);
          for (size_t i = 0; !tran && i < nets; ++i) same(when, k, "a current", rhs[i + 1], r.residual[i]);
          for (uint32_t e = 0; e < d.num_jacobian_entries; ++e) {
            const OsdiNodePair at = d.jacobian_entries[e].nodes;
            same(when, k, tran ? "the transient matrix" : "the matrix", v.G[e] + v.C[e],
                 r.jacobian[at.node_1 * nets + at.node_2]);
          }
        }
        same(when, k, "the op-var", *static_cast<double*>(d.access(v.inst.data(), model.data(), d.num_params, 0)),
             rhs[1]);
        v.judge->accept();
      };
      auto analyse = [&](const char* when) {  // an operating point and a transient from there, the devices in turns
        for (Device& v : devices) point(when, v, 0.55, false, 0.0, 0.0, true);
        time = 0.0;
        for (double bias : {0.7, 0.3, 0.6, -0.2, 0.65}) {
          time += 1e-9;
          for (Device& v : devices)
            point(when, v, bias + 0.01 * static_cast<double>(&v - devices.data()), true, time, 1e-9, false);
        }
      };
      setUpCard();
      for (Device& v : devices) {
        v.inst.assign(d.instance_size / 8 + 2, 0.0), v.G.assign(d.num_jacobian_entries, 0.0), v.C = v.G;
        if (&v - devices.data() >= 4) put(&v, "w", 3.0);
        setUpDevice(v);
        auto* map = reinterpret_cast<uint32_t*>(at(v.inst, d.node_mapping_offset));
        for (uint32_t k = 0; k < d.num_nodes; ++k) map[k] = k + 1;
        for (uint32_t e = 0; e < d.num_jacobian_entries; ++e) {
          reinterpret_cast<double**>(at(v.inst, d.jacobian_ptr_resist_offset))[e] = &v.G[e];
          if (const uint32_t to = d.jacobian_entries[e].react_ptr_off; to != OSDI_NO_OFFSET)
            *reinterpret_cast<double**>(at(v.inst, to)) = &v.C[e];
        }
      }
      auto all = [&] {
        for (Device& v : devices) setUpDevice(v);
      };
      analyse("as first set up");
      // A parameter of one device while the others go on where they are: their memory and their block stay.
      put(&devices[1], "w", 3.0);
      point("given, not set up", devices[1], 0.35, true, time + 1e-9, 1e-9, false);  // as it was
      setUpDevice(devices[1]);
      point("one device wider", devices[1], 0.5, false, 0.0, 0.0, true);
      for (size_t k = 0; k < kDevices; ++k)
        point("one device wider", devices[k], 0.45, true, k == 1 ? 1e-9 : time + 1e-9, 1e-9, false);
      put(&devices[4], "wide", 0.5), setUpDevice(devices[4]);  // and one that no longer follows its default
      setUpDevice(devices[0]);                                 // and one set up again as it was
      for (size_t k : {4u, 0u}) point("one more", devices[k], 0.5, false, 0.0, 0.0, true);
      for (size_t k : {2u, 3u, 5u, 1u})
        point("one more", devices[k], 0.4, true, k == 1 ? 2e-9 : time + 2e-9, 1e-9, false);
      // A temperature step, up and back (ngspice's OSDItemp: the card, then its devices).
      for (double t : {350.0, 233.15, 300.15}) temperature = t, setUpCard(), all(), analyse("a temperature step");
      // `.alter` of the card: a number, a text, a loop's length through a number again, and the first value once more.
      put(nullptr, "is", 4e-12), setUpCard(), all(), analyse(".alter of a number");
      put(nullptr, "kind", 0.0, "steep"), setUpCard(), all(), analyse(".alter of a text");
      put(nullptr, "tnom", 310.0), temperature = 320.0, setUpCard(), all(), analyse(".alter and a temperature");
      put(nullptr, "is", 1e-12), put(nullptr, "kind", 0.0, "plain"), put(nullptr, "tnom", 300.15),
          temperature = 300.15, setUpCard(), all(), analyse("back again");
      for (Device& v : devices) d.access(v.inst.data(), model.data(), 0xFFFFFFFFu, 0x80000000u);
    };
    std::vector<std::thread> others;
    for (size_t k = 1; k < kThreads; ++k) others.emplace_back(live, k);
    live(0);
    for (std::thread& o : others) o.join();
    for (size_t k = 0; k < kThreads; ++k) {
      if (wrong[k])
        ut::fail(__FILE__, __LINE__,
                 std::format("thread {}: {} of {} values differ; {}", k, wrong[k], values[k], first[k]));
      CHECK(values[k] > 1000);
    }
    dlclose(h.lib);
  }
  fs::remove_all(dir);
}

TEST(an_osdi_library_has_what_the_published_models_need) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-models-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<Host> hosts;
  hosts.reserve(16);
  auto device = [&](const char* name, const std::string& text, std::vector<std::string> options = {}) -> Host* {
    Host& h = hosts.emplace_back();
    return load(h, dir, name, text, std::move(options)) ? &h : nullptr;
  };
  auto set = [&](Host& h, std::string_view name, double v) {
    for (uint32_t i = 0; i < h.d->num_params; ++i) {
      const OsdiParamOpvar& p = h.d->param_opvar[i];
      if (name != p.name[0]) continue;
      void* to = h.d->access(h.inst.data(), h.model.data(), i,
                             ACCESS_FLAG_SET | (i < h.d->num_instance_params ? ACCESS_FLAG_INSTANCE : 0u));
      if ((p.flags & PARA_TY_MASK) == PARA_TY_INT)
        *static_cast<int32_t*>(to) = static_cast<int32_t>(v);
      else
        *static_cast<double*>(to) = v;
      return true;
    }
    return false;
  };
  auto node = [&](const Host& h, std::string_view name) {
    for (uint32_t k = 0; k < h.d->num_nodes; ++k)
      if (name == h.d->nodes[k].name) return k;
    return UINT32_MAX;
  };
  auto mapped = [&](Host& h, std::string_view name) {
    return reinterpret_cast<uint32_t*>(at(h.inst, h.d->node_mapping_offset))[node(h, name)];
  };
  double time = 0.0;
  auto evaluate = [&](Host& h, uint32_t flags) {
    OsdiSimInfo info{};
    info.abstime = time;
    info.paras = paras(), info.flags = flags | CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_RESIDUAL |
                                       CALC_REACT_JACOBIAN | CALC_NOISE | CALC_OP;
    info.prev_solve = h.solution.data(), info.prev_state = info.next_state = h.next.data();
    const uint32_t answer = h.d->eval(nullptr, h.inst.data(), h.model.data(), &info);
    std::ranges::fill(h.G, 0.0), std::ranges::fill(h.C, 0.0), std::ranges::fill(h.rhs, 0.0);
    h.d->load_jacobian_resist(h.inst.data(), h.model.data()),
        h.d->load_jacobian_react(h.inst.data(), h.model.data(), 1.0);
    h.d->load_residual_resist(h.inst.data(), h.model.data(), h.rhs.data());
    return answer;
  };
  auto element = [&](Host& h, const std::vector<double>& of, std::string_view row, std::string_view col) {
    return of[size_t(mapped(h, row)) * (h.d->num_nodes + 1) + mapped(h, col)];
  };

  // One noise call in two branches is one generator, on a net of its own.
  if (Host* h = device("correlated", kOsdiModels[8][1]); h && setUp(*h, 1.0, 300.15, true)) {
    CHECK_EQ(h->d->num_noise_src, 1u);
    CHECK_EQ(std::string(h->d->noise_sources[0].name), std::string("common"));
    CHECK_EQ(std::string(h->d->nodes[h->d->noise_sources[0].nodes.node_1].name), std::string("noise(common)"));
    h->solution[mapped(*h, "a")] = 0.5;
    evaluate(*h, ANALYSIS_AC);
    CHECK_EQ(element(*h, h->G, "noise(common)", "noise(common)"), 1.0);
    CHECK_EQ(element(*h, h->G, "a", "noise(common)"), 1.0);
    CHECK_EQ(element(*h, h->G, "b", "noise(common)"), 0.75);
    h->d->load_noise(h->inst.data(), h->model.data(), 1e3, h->noise.data());
    CHECK_EQ(h->noise[0], 4e-21 * 1e-3);
  }
  // idt is an equation: V(y) = ic in a static analysis, ddt(V(y)) = operand in the small signal.
  if (Host* h = device("integral",
                       "module integral(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 1e-3 * idt(1e6 * V(a, "
                       "c), 0.25); endmodule\n");
      h && setUp(*h, 1.0, 300.15, true)) {
    evaluate(*h, ANALYSIS_DC | ANALYSIS_STATIC);
    CHECK_EQ(h->rhs[mapped(*h, "idt0")], -0.25);
    CHECK_EQ(element(*h, h->G, "idt0", "a"), 0.0);
    evaluate(*h, ANALYSIS_AC | ANALYSIS_STATIC);  // (ngspice's small signal: both)
    CHECK_EQ(element(*h, h->G, "idt0", "a"), -1e6);
    CHECK_EQ(element(*h, h->G, "idt0", "idt0"), 0.0);
    CHECK_EQ(element(*h, h->C, "idt0", "idt0"), 1.0);
  }
  // With a reset (LRM 4.5.4) nothing jumps in the charge, and the integral counts from the last accepted point at which the
  // reset held. In steps of 10 ms, as a simulator takes them by backward Euler.
  for (const double early : {0.0, 1.0})  // (a reset that holds from the start)
    if (Host* h = device(early ? "restarted_held" : "restarted",
                         std::string("module restarted") + (early ? "_held" : "") +
                             "(i, r, o); inout i, r, o; electrical i, r, o; analog I(o) <+ V(o) - idt(V(i), 0.25, "
                             "V(r) > 0.5); endmodule\n");
        h && setUp(*h, 1.0, 300.15, true)) {
      double& z = h->solution[mapped(*h, "idt0")];
      const auto integral = [&](double t, uint32_t flags) {
        time = t;
        evaluate(*h, flags);
        return -h->rhs[mapped(*h, "o")];
      };
      h->solution[mapped(*h, "i")] = 1.0, h->solution[mapped(*h, "r")] = early;
      integral(0.0, ANALYSIS_DC | ANALYSIS_STATIC);
      z -= h->rhs[mapped(*h, "idt0")];
      CHECK_EQ(integral(0.0, ANALYSIS_DC | ANALYSIS_STATIC), 0.25);
      integral(0.0, ANALYSIS_TRAN);
      for (int k = 1; k <= 95; ++k) {
        h->solution[mapped(*h, "r")] = k > 50 && k <= 70 ? 1.0 : k <= 10 ? early : 0.0;
        const double before = z;
        integral(0.01 * k, ANALYSIS_TRAN);
        CHECK(element(*h, h->G, "idt0", "idt0") == 0.0 && element(*h, h->C, "idt0", "idt0") == 1.0 &&
              h->rhs[mapped(*h, "idt0")] == -1.0);
        z = before - 0.01 * h->rhs[mapped(*h, "idt0")];
        const double y = integral(0.01 * k, ANALYSIS_TRAN), since = k > 70   ? 70
                                                                    : k > 50 ? k
                                                                    : early  ? std::min(k, 10)
                                                                             : 0;
        CHECK(std::abs(y - (0.25 + 0.01 * (k - since))) < 1e-12);
      }
    }
  // Shorts the card decides: a chain is one node; one between a terminal and ground stays an equation,
  // which is regular when the circuit ties that terminal to ground.
  if (Host* h = device("chain", kOsdiModels[11][1]); h && setUp(*h, 1.0, 300.15, true)) {
    CHECK_EQ(mapped(*h, "di"), mapped(*h, "d"));
    CHECK_EQ(mapped(*h, "dm"), mapped(*h, "d"));
    CHECK(mapped(*h, "si") != mapped(*h, "s"));
    CHECK(mapped(*h, "t") != 0u);
    evaluate(*h, ANALYSIS_DC | ANALYSIS_STATIC);
    CHECK_EQ(element(*h, h->G, "I(t)", "t"), 1.0);
    CHECK(element(*h, h->G, "I(t)", "I(t)") != 0.0);
  }
  // A module that reads $mfactor keeps its output variables, descriptions and units; a parameter nothing
  // reads takes any value, one that is an array's bound does not.
  if (Host* h = device("attributes",
                       "module attributes(a, c); inout a, c; electrical a, c; (* desc=\"conductance\", units=\"S\" *) "
                       "parameter real g = 1e-3; parameter real level = 103; parameter integer n = 2;\n"
                       "  (* desc=\"the current\", units=\"A\" *) real i; real w[0:n]; real m; analog begin w[0] = g; "
                       "m = $mfactor; i = w[0] * V(a, c); I(a, c) <+ i + 0 * m; end endmodule\n")) {
    CHECK_EQ(h->d->num_opvars, 1u);
    CHECK_EQ(std::string(h->d->param_opvar[h->d->num_params].units), std::string("A"));
    for (uint32_t i = 0; i < h->d->num_params; ++i)
      if (std::string_view(h->d->param_opvar[i].name[0]) == "g")
        CHECK_EQ(std::string(h->d->param_opvar[i].description), std::string("conductance"));
    CHECK(set(*h, "level", 69));
    CHECK(setUp(*h, 1.0, 300.15, true));
    CHECK(set(*h, "n", 3));
    CHECK(!setUp(*h, 1.0, 300.15, true));
  }
  // A default that depends on an instance parameter follows the instance's value, and is shown so.
  if (Host* h = device("dependent",
                       "module dependent(a, c); inout a, c; electrical a, c; (* type=\"instance\" *) parameter real l "
                       "= 2.0; (* type=\"instance\" *) parameter real k = l;\n"
                       "  parameter real m = 3 * l; analog I(a, c) <+ (100 * k + m) * V(a, c); endmodule\n")) {
    *static_cast<double*>(h->d->access(h->inst.data(), h->model.data(), 0, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE)) =
        7.0;
    CHECK(setUp(*h, 1.0, 300.15, true));
    evaluate(*h, ANALYSIS_DC | ANALYSIS_STATIC);
    CHECK_EQ(element(*h, h->G, "a", "a"), 721.0);
    CHECK_EQ(*static_cast<double*>(h->d->access(h->inst.data(), h->model.data(), 1, ACCESS_FLAG_INSTANCE)), 7.0);
  }
  // $mfactor on a model card, where there is no instance yet (ngspice: `.model x m=3`).
  if (Host* h = device(
          "copies", "module copies(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 0.5 * V(a, c); endmodule\n")) {
    void* to = h->d->access(nullptr, h->model.data(), h->d->num_instance_params - 1, ACCESS_FLAG_SET);
    CHECK(to != nullptr);
    if (to) *static_cast<double*>(to) = 3.0;
    CHECK(setUp(*h, NAN, 300.15, true));
    evaluate(*h, ANALYSIS_DC | ANALYSIS_STATIC);
    CHECK_EQ(element(*h, h->G, "a", "a"), 1.5);
  }
  // A module of indirect assignments only is a device.
  if (Host* h = device("opamp",
                       "module opamp(out, p, n); inout out, p, n; electrical out, p, n; analog V(out) : V(p, n) == 0; "
                       "endmodule\n")) {
    CHECK(setUp(*h, 1.0, 300.15, true));
    evaluate(*h, ANALYSIS_DC | ANALYSIS_STATIC);
    CHECK_EQ(element(*h, h->G, "I(out)", "p"), 1.0);
  }
  // The versions: each announces its own number; 0.3 has no descriptor size to announce.
  for (const auto& [option, minor, sized] :
       {std::tuple{"--osdi-version=0.3", 3u, false}, std::tuple{"--osdi-version=0.4", 4u, true},
        std::tuple{"--osdi-version=0.5", 5u, true}}) {
    Host* h = device(("version" + std::to_string(minor)).c_str(),
                     "module version(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 1e-3 * V(a, c); endmodule\n",
                     {option});
    if (!h) continue;
    CHECK_EQ(*static_cast<uint32_t*>(dlsym(h->lib, "OSDI_VERSION_MAJOR")), 0u);
    CHECK_EQ(*static_cast<uint32_t*>(dlsym(h->lib, "OSDI_VERSION_MINOR")), minor);
    const auto* size = static_cast<uint32_t*>(dlsym(h->lib, "OSDI_DESCRIPTOR_SIZE"));
    CHECK_EQ(size != nullptr, sized);
    if (size) CHECK_EQ(*size, minor == 5 ? 400u : 352u);
  }
  // A warning that follows from the card is made once per card, and what the model reads of the simulator is
  // current at every evaluation, wherever the simulator keeps it.
  if (Host* h = device("warnings",
                       "module warnings(a, c); inout a, c; electrical a, c; parameter real w = 1; parameter integer "
                       "say = 1; real n;\n"
                       "  analog begin n = $simparam(\"needed\", 0) + 10 * $simparam(\"later\", 7);\n"
                       "    if (say) begin $strobe(\"w is %g at %g\", w, $temperature); if (w > 2) $strobe(\"large\"); "
                       "$strobe(\"V %g w2 %g\", V(a, c), 2 * w); end\n"
                       "    I(a, c) <+ n * V(a, c); end endmodule\n");
      h && setUp(*h, 1.0, 300.15, true)) {
    const uint32_t a = mapped(*h, "a");
    double time = 0.0;
    auto next = [&](double v) {     // the text of a point comes when the next one begins, which accepts it
      evaluate(*h, ANALYSIS_TRAN);  // (what the loads below read)
      for (int k = 0; k < 2; ++k) {
        OsdiSimInfo info{};
        info.paras = paras(), info.flags = ANALYSIS_TRAN | CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN |
                                           CALC_REACT_RESIDUAL | CALC_REACT_JACOBIAN;
        info.abstime = time += 1e-9, info.prev_solve = h->solution.data(),
        info.prev_state = info.next_state = h->next.data();
        h->log.clear(), h->solution[a] = v;
        h->d->eval(nullptr, h->inst.data(), h->model.data(), &info);
      }
      return h->log;
    };
    const std::string one = next(1.0);
    CHECK(one.find("w is 1 at 300.15\nV 1 w2 2\n") != std::string::npos);
    CHECK_EQ(next(1.0), one);
    CHECK_EQ(element(*h, h->G, "a", "a"), 75.0);
    CHECK(next(0.5).find("w is 1 at 300.15\nV 0.5 w2 2\n") != std::string::npos);
    CHECK(set(*h, "w", 3.0) && setUp(*h, 1.0, 310.0, true));
    for (int k = 0; k < 3; ++k) CHECK(next(0.5).find("w is 3 at 310\nlarge\nV 0.5 w2 6\n") != std::string::npos);
    CHECK(set(*h, "say", 0.0) && setUp(*h, 1.0, 310.0, true));
    CHECK_EQ(next(0.5), std::string());
    const auto names = gNames;
    const auto values = gValues;
    gValues[1] = 6.0;  // another value
    next(0.5);
    CHECK_EQ(element(*h, h->G, "a", "a"), 76.0);
    std::swap(gNames[0], gNames[1]), std::swap(gValues[0], gValues[1]);  // another place
    next(0.5);
    CHECK_EQ(element(*h, h->G, "a", "a"), 76.0);
    gNames[1] = const_cast<char*>("later"), gValues[1] = 2.0;  // one the simulator did not have
    next(0.5);
    CHECK_EQ(element(*h, h->G, "a", "a"), 26.0);
    gNames = names, gValues = values;
    next(0.5);
    CHECK_EQ(element(*h, h->G, "a", "a"), 25.0);  // a simulator does not take a name back: the value it had
  }
  // The same of a model that asks for numbers only, which has no run-time context: from a simulator with texts and from
  // one without.
  for (bool texts : {true, false}) {
    Host* h = device(texts ? "numbers" : "numbers2",
                     "module numbers(a, c); inout a, c; electrical a, c; analog I(a, c) <+ ($simparam(\"needed\", 0) + "
                     "10 * $simparam(\"later\", 7) + 100 * $simparam(\"tnom\", 1)) * V(a, c); endmodule\n");
    const auto names = gNames;
    const auto values = gValues;
    char* const text = gTexts[0];
    if (!texts) gTexts[0] = nullptr;
    if (h && setUp(*h, 1.0, 300.15, true)) {
      auto conductance = [&] {
        for (int k = 0; k < 2; ++k) ++gValues[2], evaluate(*h, k ? ANALYSIS_TRAN : ANALYSIS_DC | ANALYSIS_STATIC);
        return element(*h, h->G, "a", "a");
      };
      const double unnamed = conductance() - 75.0;  // tnom: the host's own, as nothing is said of it
      CHECK_EQ(unnamed, 2700.0);
      gValues[1] = 6.0;
      CHECK_EQ(conductance() - unnamed, 76.0);
      std::swap(gNames[0], gNames[1]), std::swap(gValues[0], gValues[1]);
      CHECK_EQ(conductance() - unnamed, 76.0);
      gNames[1] = const_cast<char*>("later"), gValues[1] = 2.0;
      CHECK_EQ(conductance() - unnamed, 26.0);
      gNames[2] = const_cast<char*>("tnom"), gValues[2] = 0.0;  // now every name it asks for is known
      gValues[2] = -2.0;
      CHECK_EQ(conductance(), 26.0);  // (conductance counts it up to 0)
      gValues[0] = 4.0, gValues[2] = -2.0;
      CHECK_EQ(conductance(), 24.0);
      std::array<char*, 4> elsewhere = gNames;
      std::array<double, 4> others{4.0, 1.0, 3.0};
      OsdiSimInfo info{};
      info.paras = {elsewhere.data(), others.data(), gTexts.data(), gTextValues.data()},
      info.prev_solve = h->solution.data(), info.prev_state = info.next_state = h->next.data();
      info.flags = ANALYSIS_DC | CALC_RESIST_JACOBIAN | CALC_RESIST_RESIDUAL;
      h->d->eval(nullptr, h->inst.data(), h->model.data(), &info);
      std::ranges::fill(h->G, 0.0), h->d->load_jacobian_resist(h->inst.data(), h->model.data());
      CHECK_EQ(element(*h, h->G, "a", "a"), 314.0);
    }
    gNames = names, gValues = values, gTexts[0] = text;
  }
  logging = nullptr;
  for (Host& x : hosts) {
    release(x);
    if (x.lib) dlclose(x.lib);
  }
  fs::remove_all(dir);
}
