// Devices of --emit=core (src/backend/core*.cpp), compiled here by VerA's own LLVM and called as a simulator does: the limited
// point and the cold start beside SPICE's rules written out as in its loads, charges kept from point to point, a batch in parts.
// That the numbers are those of --run: vera-test --exe-vs-run, route core.
#include <dlfcn.h>
#include <link.h>
#include <unistd.h>

#include <bit>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <tuple>
#include <regex>
#include <string>
#include <vector>

#include "../runtime/vams_core.h"
#include "../runtime/vams_gm.h"
#include "helpers.h"
#include "kernel_models.h"
#include "vams/backend/codegen.h"
#include "vams/sim/format.h"

using namespace vams;
namespace fs = std::filesystem;

namespace {

// The image of a kernel for a graphics card as an entry `<name>` that a processor runs, `void(args, element)`: the text with the card's four
// words replaced, the calling convention, the address space and the two numbers of a thread.
std::string onProcessor(std::string text, const std::string& name) {
  auto replace = [&](const char* what, const std::string& by) {
    text = std::regex_replace(text, std::regex(what), by);
  };
  replace("target triple = [^\n]*\n", "");
  replace(" addrspace\\(1\\)", "");
  replace("declare [^\n]*@llvm\\.(amdgcn|nvvm)[^\n]*\n", "");
  replace("@llvm\\.amdgcn\\.workitem\\.id\\.x|@llvm\\.nvvm\\.read\\.ptx\\.sreg\\.tid\\.x", "@card.in");
  replace("@llvm\\.amdgcn\\.workgroup\\.id\\.x|@llvm\\.nvvm\\.read\\.ptx\\.sreg\\.ctaid\\.x", "@card.group");
  replace("define (amdgpu_kernel|ptx_kernel) void @[a-z0-9_]*\\(", "define internal void @card.kernel(");
  const size_t open = text.find('{', text.find("@card.kernel(")), close = text.find('}', open);
  const std::string args = text.substr(open, close + 1 - open);
  const bool byAddress = text.contains("ptr byval(");
  return text + std::format(R"(
@number = internal global i64 0
define internal i32 @card.in() {{
  %e = load i64, ptr @number
  %in = urem i64 %e, 128
  %r = trunc i64 %in to i32
  ret i32 %r
}}
define internal i32 @card.group() {{
  %e = load i64, ptr @number
  %group = udiv i64 %e, 128
  %r = trunc i64 %group to i32
  ret i32 %r
}}
define void @{}(ptr %args, i64 %element) {{
  store i64 %element, ptr @number
  {}
  ret void
}}
)",
                            name,
                            byAddress
                                ? std::format("call void @card.kernel(ptr byval({}) align 8 %args)", args)
                                : std::format("%all = load {0}, ptr %args\n  call void @card.kernel({0} %all)", args));
}

// A device with its card, one element at a time.
struct Core {
  void* library = nullptr;
  std::string name, messages, modelText, kernelText, valuesText, amdText, nvidiaText;
  const vams_core_layout* at = nullptr;
  std::vector<double> card, state;

  template <class T>
  T* entry(const char* what) const {
    return reinterpret_cast<T*>(dlsym(library, ("vera_v15_" + name + "__" + what).c_str()));
  }
  // With `shape`, a file's text, a kernel for it stands in the same library, with `images` its images for graphics cards too
  // (onProcessor); with `values`, options, what --values makes with them.
  Core(const std::string& module, const std::string& text, const std::string& shape = "",
       const std::vector<std::string>& values = {}, bool images = false)
      : name(module) {
    const fs::path dir = fs::temp_directory_path() / ("vera-ut-core-" + module + "-" + std::to_string(getpid()));
    fs::create_directories(dir);
    const std::string source = (dir / "m.va").string(), ir = (dir / "m.ll").string(), object = (dir / "m.o").string(),
                      shared = (dir / "m.so").string(), cards = (dir / "m.shape").string();
    std::ofstream(source) << kPrelude << text;
    std::ofstream(cards) << shape;
    std::string objects;
    std::string* const texts[] = {&modelText, &kernelText, &valuesText, &amdText, &nvidiaText};
    for (size_t part = 0; part < 5; ++part) {
      if ((part == 1 && shape.empty()) || (part == 2 && values.empty()) || (part > 2 && !images)) continue;
      std::vector<std::string> args{"--color=never", "--emit=core", "-o", ir, source};
      if (part != 0 && part != 2) args.insert(args.begin(), "--shape=" + cards);
      if (part > 2) args.insert(args.begin(), part == 3 ? "--gpu=amdgcn" : "--gpu=nvptx64");
      if (part == 2) args.insert(args.begin(), values.begin(), values.end());
      std::string out, error;
      if (runCompiler(*parseArgs(args), out, messages) != 0) {
        ut::fail(__FILE__, __LINE__, messages);
        return;
      }
      std::ifstream file(ir);
      texts[part]->assign(std::istreambuf_iterator<char>(file), {});
      if (part > 2) *texts[part] = onProcessor(std::move(*texts[part]), part == 3 ? "window_amd" : "window_nvidia");
      const std::string made = coreObject(*texts[part], *resolveTarget(CodegenOptions{}), 2, error);
      if (!error.empty()) {
        ut::fail(__FILE__, __LINE__, error);
        return;
      }
      std::ofstream(object + std::to_string(part), std::ios::binary) << made;
      objects += " '" + object + std::to_string(part) + "'";
    }
    CHECK_EQ(std::system(("cc -shared -Wl,--no-undefined -o '" + shared + "'" + objects + " -lm").c_str()), 0);
    library = dlopen(shared.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (library) at = entry<const vams_core_layout>("layout");
    fs::remove_all(dir);
    if (!at) ut::fail(__FILE__, __LINE__, "no layout");
    if (!at) return;
    card.resize(at->prepared_words);
    state.assign(at->state_defaults, at->state_defaults + at->state_count);
    entry<vams_core_initialize>("initialize")(card.data());
  }
  void set(const std::string& parameter, double v) {
    CHECK_EQ(int(entry<vams_core_set>("set")(card.data(), parameter.data(), parameter.size(), v)), 0);
  }
  void finish() {
    CHECK_EQ(int(entry<vams_core_finish>("finish")(card.data())), 0);
    entry<vams_core_prepare>("prepare")(card.data());
  }

  // `inputs` of n elements, a column each, elements [first, end) of them.
  std::vector<std::vector<double>> run(const char* what, const std::vector<std::vector<double>>& inputs, size_t outputs,
                                       size_t first, size_t end, uint32_t* flags = nullptr) const {
    std::vector<std::vector<double>> to(outputs, std::vector<double>(end, -7.0));
    std::vector<const double*> in;
    std::vector<double*> out;
    for (const auto& c : inputs) in.push_back(c.data());
    for (auto& c : to) out.push_back(c.data());
    const vams_core_chunk chunk{in.data(), out.data(), card.data(), first, end, 1, nullptr, nullptr, nullptr};
    const uint32_t said = entry<vams_core_evaluate>(what)(&chunk);
    if (flags) *flags = said;
    return to;
  }
  std::vector<double> one(const char* what, const std::vector<double>& inputs, size_t outputs,
                          uint32_t* flags = nullptr) const {
    std::vector<std::vector<double>> columns;
    for (double v : inputs) columns.push_back({v});
    std::vector<double> to;
    for (const auto& c : run(what, columns, outputs, 0, 1, flags)) to.push_back(c[0]);
    return to;
  }
  std::vector<double> limit(std::vector<double> now, const std::vector<double>& before,
                            uint32_t* flags = nullptr) const {
    now.insert(now.end(), before.begin(), before.end());
    now.push_back(1.0);
    return one("limit", now, at->unknown_count, flags);
  }
  // The charge of a site, or its partial.
  double charge(const std::vector<double>& outputs, uint8_t plane, uint8_t site, uint8_t column = 0) const {
    for (uint32_t k = 0; k < at->linearize_count; ++k)
      if (at->outputs[k].plane == plane && at->outputs[k].row == site && at->outputs[k].column == column)
        return outputs[k];
    return NAN;
  }
};

// ngspice's devsup.c, as its text has them.
double pnjlim(double vnew, double vold, double vt, double vcrit) {
  if (vnew > vcrit && std::fabs(vnew - vold) > vt + vt) {
    if (vold <= 0) return vt * std::log(vnew / vt);
    const double arg = (vnew - vold) / vt;
    return arg > 0 ? vold + vt * (2 + std::log(arg - 2)) : vold - vt * (2 + std::log(2 - arg));
  }
  if (vnew < 0) return std::max(vnew, vold > 0 ? -vold - 1 : 2 * vold - 1);
  return vnew;
}
double fetlim(double vnew, double vold, double vto) {
  const double high = std::fabs(2 * (vold - vto)) + 2, low = high / 2 + 2, vtox = vto + 3.5, delv = vnew - vold;
  if (vold >= vto) {
    if (vold >= vtox) {
      if (delv <= 0) return vnew >= vtox ? (-delv > low ? vold - low : vnew) : std::max(vnew, vto + 2);
      return delv >= high ? vold + high : vnew;
    }
    return delv <= 0 ? std::max(vnew, vto - .5) : std::min(vnew, vto + 4);
  }
  if (delv <= 0) return -delv > high ? vold - high : vnew;
  if (vnew <= vto + .5) return delv > low ? vold + low : vnew;
  return vto + .5;
}
double limvds(double vnew, double vold) {
  if (vold >= 3.5) return vnew > vold ? std::min(vnew, 3 * vold + 2) : vnew < 3.5 ? std::max(vnew, 2.0) : vnew;
  return vnew > vold ? std::min(vnew, 4.0) : std::max(vnew, -.5);
}
bool near(double a, double b) {
  return std::fabs(a - b) <= 1e-12 * std::max({1.0, std::fabs(a), std::fabs(b)});
}

}  // namespace

TEST(a_core_device_limits_a_junction_at_its_own_node) {
  Core d("junction", R"(module junction(a, c); inout a, c; electrical a, c, i; branch (a, i) r;
    parameter real rs = 10.0; parameter real crit = 0.7;
    real v;
    analog begin
      v = $limit(V(i, c), "pnjlim", 0.026, crit);
      I(i, c) <+ 1e-14 * (exp(min(v / 0.026, 80.0)) - 1.0);
      if (rs > 0.0) I(r) <+ V(r) / rs; else V(r) <+ 0.0;
    end endmodule)");
  if (!d.at) return;
  d.finish();
  CHECK_EQ(int(d.at->limits), 1);
  CHECK_EQ(d.at->seeds, uint64_t(4));
  CHECK_EQ(d.one("seed", {1.0}, 3)[2], 0.7);
  std::mt19937_64 rng(1);
  std::uniform_real_distribution<double> v(-3.0, 3.0);
  for (int k = 0; k < 500; ++k) {
    const std::vector<double> now{v(rng), v(rng), v(rng)}, before{v(rng), v(rng), v(rng)};
    uint32_t flags = 0;
    const std::vector<double> to = d.limit(now, before, &flags);
    CHECK(to[0] == now[0] && to[1] == now[1]);  // the ports stay
    const double want = pnjlim(now[2] - now[1], before[2] - before[1], 0.026, 0.7);
    CHECK(near(to[2] - to[1], want));
    CHECK_EQ(flags, to[2] == now[2] ? 0u : VAMS_CORE_LIMITED);
  }
}

TEST(a_core_device_limits_a_mos_transistor_as_spice_loads_it) {
  for (const double type : {1.0, -1.0}) {
    Core d(
        "mos",
        R"(module mos(d, g, s, b); inout d, g, s, b; electrical d, g, s, b, di, si; branch (d, di) rd; branch (s, si) rs;
      parameter integer kind = 1; parameter real vto = 0.6;
      real vgs, vgd, vds, vbs, vbd, von;
      analog begin
        von = kind * vto;
        vgs = kind * $limit(V(g, si), "fetlimds", von, kind, von);
        vgd = kind * $limit(V(g, di), "fetlimds", von, kind);
        vds = kind * $limit(V(di, si), "limvds", kind, 0.1);
        vbs = kind * $limit(V(b, si), "pnjlimds", 0.026, 0.8, kind, -1.0);
        vbd = kind * $limit(V(b, di), "pnjlimds", 0.026, 0.8, kind);
        I(di, si) <+ kind * 1e-4 * (vgs * vgs - vgd * vgd);
        I(b, si) <+ kind * 1e-14 * exp(min(vbs, 1.0) / 0.026);
        I(b, di) <+ kind * 1e-14 * exp(min(vbd, 1.0) / 0.026);
        I(rd) <+ V(rd) * 1e-2; I(rs) <+ V(rs) * 1e-2;
      end endmodule)");
    if (!d.at) return;
    d.set("KIND", type);
    d.finish();
    const double von = type * 0.6;
    const std::vector<double> s = d.one("seed", {1.0}, 6);  // d g s b di si
    CHECK_EQ(d.at->seeds, uint64_t(0b111010));
    CHECK(near(type * (s[1] - s[5]), von) && near(type * (s[4] - s[5]), 0.1) && near(type * (s[3] - s[5]), -1.0));
    std::mt19937_64 rng(2);
    std::uniform_real_distribution<double> v(-6.0, 6.0);
    for (int k = 0; k < 2000; ++k) {
      std::vector<double> now(6), before(6);
      for (double& x : now) x = v(rng);
      for (double& x : before) x = v(rng);
      const std::vector<double> to = d.limit(now, before);
      // mos1load.c
      auto across = [&](const std::vector<double>& x, int a, int c) {
        return type * (x[a] - x[c]);
      };
      double vgs = across(now, 1, 5), vds = across(now, 4, 5), vbs = across(now, 3, 5), vgd = vgs - vds,
             vbd = vbs - vds;
      const double vgso = across(before, 1, 5), vdso = across(before, 4, 5), vbso = across(before, 3, 5);
      if (vdso >= 0) {
        vgs = fetlim(vgs, vgso, von), vds = limvds(vgs - vgd, vdso), vgd = vgs - vds;
      } else {
        vgd = fetlim(vgd, vgso - vdso, von), vds = -limvds(-(vgs - vgd), -vdso), vgs = vgd + vds;
      }
      vbs = vds >= 0 ? pnjlim(vbs, vbso, 0.026, 0.8) : pnjlim(vbd, vbso - vdso, 0.026, 0.8) + vds;
      CHECK(near(across(to, 1, 5), vgs) && near(across(to, 4, 5), vds) && near(across(to, 3, 5), vbs));
      CHECK(to[0] == now[0] && to[1] == now[1] && to[2] == now[2]);
    }
  }
}

TEST(core_takes_the_device_that_top_names) {
  const fs::path source = fs::temp_directory_path() / ("vera-ut-top-" + std::to_string(getpid()) + ".va");
  std::ofstream(source) << kPrelude
                        << "module ra(p, n); inout p, n; electrical p, n; analog I(p, n) <+ V(p, n); endmodule\n"
                           "module rb(p, n); inout p, n; electrical p, n; analog I(p, n) <+ 2 * V(p, n); endmodule\n";
  for (const std::string top : {"ra", "rb"}) {
    std::string out, err;
    CHECK_EQ(runCompiler(
                 *parseArgs(std::vector<std::string>{"--color=never", "--emit=core", "--top=" + top, source.string()}),
                 out, err),
             0);
    CHECK(out.contains("_" + top + "__layout"));
    CHECK(!out.contains(top == "ra" ? "_rb__" : "_ra__"));
  }
  std::string out, err;
  CHECK(runCompiler(*parseArgs(std::vector<std::string>{"--color=never", "--emit=core", source.string()}), out, err) !=
        0);
  CHECK(err.contains("--top"));
  fs::remove(source);
}
TEST(a_core_device_names_the_noise_that_it_leaves_out) {
  const Core d("tabled", R"(
module tabled(p, n); inout p, n; electrical p, n;
  analog begin
    I(p, n) <+ V(p, n) + white_noise(1e-20, "thermal");
    I(p, n) <+ noise_table("there/is/no/such.file", "trap");
    I(p, n) <+ noise_table("there/is/no/such.file");
  end
endmodule)");
  if (!d.at) return;
  CHECK_EQ(int(d.at->generator_count), 1);
  CHECK_EQ(int(d.at->omitted_count), 2);
  CHECK_EQ(std::string(d.at->omitted[0]), std::string("trap"));
  CHECK_EQ(std::string(d.at->omitted[1]), std::string("noise_table"));
  CHECK(d.messages.contains("VA0911"));
}
TEST(a_core_device_names_the_limit_that_no_point_meets) {
  Core d("three", R"(module three(d, g, s); inout d, g, s; electrical d, g, s, di, si;
    real vgs, vgd, vds;
    analog begin
      vgs = $limit(V(g, si), "fetlim", 0.5);
      vgd = $limit(V(g, di), "fetlim", 0.5);
      vds = $limit(V(di, si), "limvds");
      I(di, si) <+ 1e-3 * vds * (vgs + vgd);
      I(d, di) <+ V(d, di); I(s, si) <+ V(s, si);
    end endmodule)");
  if (!d.at) return;
  CHECK(d.messages.find("warning[VA0909]") != std::string::npos);
  CHECK(d.messages.find("m.va:") != std::string::npos);  // the third
  d.finish();
  const std::vector<double> now{0, 9, 0, -8, 1}, before{0, 1, 0, 0.3, 0.2}, to = d.limit(now, before);
  CHECK(near(to[1] - to[4], fetlim(8, 0.8, 0.5)) && near(to[1] - to[3], fetlim(17, 0.7, 0.5)));
}

// I <+ c(v) ddt(v): no unknown for the derivative; the charge grows by c(v) dv from one accepted point to the next, and only there.
TEST(a_core_device_keeps_the_charge_of_a_capacitance_that_depends_on_the_bias) {
  Core d("meyer", R"(module meyer(a, c); inout a, c; electrical a, c;
    analog I(a, c) <+ 2.0 * (1.0 + V(a, c) * V(a, c)) * ddt(V(a, c)) + 1e-3 * V(a, c); endmodule)");
  if (!d.at) return;
  d.finish();
  CHECK_EQ(int(d.at->unknown_count), 2);
  CHECK_EQ(int(d.at->site_count), 1);
  CHECK_EQ(d.at->state_count, 2u);
  double was = 0.0, q = 0.0;
  for (const double v : {0.5, 1.5, 1.0, -2.0}) {
    std::vector<double> in{v, 0.0, 1.0};
    in.insert(in.end(), d.state.begin(), d.state.end());
    const double c = 2.0 * (1.0 + v * v), now = q + c * (v - was);
    for (int again = 0; again < 2; ++again) {  // an evaluation leaves nothing behind
      const std::vector<double> out = d.one("linearize", in, d.at->linearize_count);
      CHECK(near(d.charge(out, VAMS_CORE_Q, 0), now));
      CHECK(near(d.charge(out, VAMS_CORE_C, 0, 0), c + 4.0 * v * (v - was)));
    }
    d.state = d.one("accept", in, d.at->state_count);
    q = now, was = v;
  }
}

TEST(a_core_device_gives_an_element_the_same_bits_wherever_a_batch_is_cut) {
  Core d("cut", R"(module cut(a, c); inout a, c; electrical a, c; parameter real g = 1e-3; aliasparam cond = g;
    analog begin I(a, c) <+ g * tanh(V(a, c)) + white_noise(g * exp(V(a, c)), "n"); I(a, c) <+ ddt(1e-12 * V(a, c) * V(a, c)); end
    endmodule)");
  if (!d.at) return;
  d.set("cond", 2e-3);
  d.finish();
  constexpr size_t n = 37;
  std::vector<std::vector<double>> in(3, std::vector<double>(n));
  for (size_t i = 0; i < n; ++i)
    in[0][i] = 0.1 * double(i) - 1.7, in[1][i] = 0.01 * double(i), in[2][i] = 1.0 + double(i % 3);
  for (const char* what : {"linearize", "noise"}) {
    const size_t outputs = what[0] == 'l' ? d.at->linearize_count : 2;
    const auto whole = d.run(what, in, outputs, 0, n);
    for (size_t first = 0; first < n; first += 5) {
      const auto part = d.run(what, in, outputs, first, std::min(n, first + 5));
      for (size_t k = 0; k < outputs; ++k)
        for (size_t i = first; i < std::min(n, first + 5); ++i)
          CHECK_EQ(std::bit_cast<uint64_t>(part[k][i]), std::bit_cast<uint64_t>(whole[k][i]));
    }
  }
}

// Four elements go side by side, three as four, the others alone: the bits are the same, whichever way a branch goes in each, with outputs in
// columns of their own or shared, at the iterate or carried there.
// The elements of a chunk by sevens (four and three; at the end two) and one at a time: the same bits, on the card as it is.
static void sameInPieces(Core& d) {
  constexpr size_t n = 23;
  const size_t u = d.at->unknown_count, states = d.at->state_count;
  auto columns = [&](size_t count, double by) {
    std::vector<std::vector<double>> to(count, std::vector<double>(n));
    for (size_t k = 0; k < count; ++k)
      for (size_t i = 0; i < n; ++i) to[k][i] = by * std::sin(double(1 + k) * double(i + 3));
    return to;
  };
  std::vector<std::vector<double>> in = columns(u, 0.9), state = columns(states, 1e-12), there = columns(u, 0.8);
  in.push_back(std::vector<double>(n, 2.0)), in.insert(in.end(), state.begin(), state.end());
  std::vector<std::vector<double>> points = there;
  points.insert(points.end(), in.begin(), in.end());
  std::vector<uint16_t> places;  // each second output into the column of the one before
  for (uint32_t k = 0; k < d.at->linearize_count; ++k) places.push_back(static_cast<uint16_t>(k / 2));
  for (const char* what : {"linearize", "linearize_static", "limit", "accept"})
    for (const bool elsewhere : {false, true}) {
      const bool evaluates = what[0] == 'l' && what[2] == 'n';
      if (elsewhere && !evaluates) continue;
      std::vector<std::vector<std::vector<double>>> results;
      uint32_t flags[2] = {0, 0};
      for (const size_t piece : {size_t(1), size_t(7)}) {  // 7: four and three; the last: two
        std::vector<std::vector<double>> to(std::max({size_t(d.at->linearize_count), u, states}),
                                            std::vector<double>(n, -7.0));
        std::vector<const double*> from, iterate;
        std::vector<double*> out;
        for (const auto& c : what[2] == 'm' ? points : in) from.push_back(c.data());
        for (const auto& c : there) iterate.push_back(c.data());
        for (auto& c : to) out.push_back(c.data());
        for (size_t first = 0; first < n; first += piece) {
          const vams_core_chunk chunk{from.data(),
                                      out.data(),
                                      d.card.data(),
                                      first,
                                      std::min(n, first + piece),
                                      8,
                                      elsewhere ? iterate.data() : nullptr,
                                      elsewhere ? places.data() : nullptr,
                                      nullptr};
          flags[results.size()] |= d.entry<vams_core_evaluate>(what)(&chunk);
        }
        results.push_back(std::move(to));
      }
      CHECK_EQ(flags[0], flags[1]);
      for (size_t k = 0; k < results[0].size(); ++k)
        for (size_t i = 0; i < n; ++i)
          CHECK_EQ(std::bit_cast<uint64_t>(results[0][k][i]), std::bit_cast<uint64_t>(results[1][k][i]));
    }
}

TEST(a_core_device_evaluates_four_elements_as_one_alone) {
  Core d("four",
         R"(module four(a, c); inout a, c; electrical a, c, i; parameter real mode = 1.0; real v, x, y; integer k;
    analog begin
      v = $limit(V(i, c), "pnjlim", 0.02585, 0.6);
      if (mode > 0.5) x = exp(min(v / 0.02585, 40.0)); else x = v;
      if (v > 0.3) begin y = 0.0; for (k = 0; k < 3; k = k + 1) y = y + v / (1.0 + k); end else y = sqrt(1.0 + v * v);
      I(i, c) <+ 1e-14 * (x - 1.0) * y + 1e-12 * (1.0 + v * v) * ddt(v);
      I(a, i) <+ V(a, i) * 1e-2;
    end endmodule)");
  if (!d.at) return;
  CHECK(d.at->state_count != 0 && d.at->limits != 0);
  for (const double mode : {0.0, 1.0}) d.set("mode", mode), d.finish(), sameInPieces(d);
}

// An array that is kept from point to point, at an index that each of four elements has for itself, and outside of it too. The text has no
// `llvm.masked.gather`: LLVM 22 and 23 write its alignment in two ways, and neither takes the other's.
TEST(a_core_device_keeps_an_array_by_a_computed_number) {
  Core d("shelf",
         R"(module shelf(a, c); inout a, c; electrical a, c; real m[0:3]; integer k;
    analog begin
      k = V(a, c) * 4.0;
      if (V(a, c) > 0.25) m[k] = m[k] + V(a, c);
      I(a, c) <+ (1.0 + m[k]) * V(a, c);
    end endmodule)");
  if (!d.at) return;
  CHECK(!d.modelText.contains("llvm.masked."));
  CHECK_EQ(d.at->state_count, 4u);
  sameInPieces(d);
}

// A program in the card, as a source that is an expression has it: every element takes the same way through the loop and through the
// choice in it, so there is nothing to select but where the bias has a say (op 4, op 5).
TEST(a_core_device_runs_the_program_of_its_card_once_for_four_elements) {
  const std::string source = R"(module tape(a, c); inout a, c; electrical a, c; parameter integer n = 0 from [0:8];
    parameter integer op[0:7] = '{8{0}}; parameter integer arg[0:7] = '{8{0}}; parameter real num[0:3] = '{0.5, 1.5, -2.0, 0.0};
    (* vera_scratch *) real st[0:3]; real r; integer k, sp, j;
    analog begin
      sp = 0;
      for (k = 0; k < n; k = k + 1)
        case (op[k])
          0: begin st[sp] = num[arg[k]]; sp = sp + 1; end
          1: begin st[sp] = V(a, c); sp = sp + 1; end
          2: begin sp = sp - 1; st[sp - 1] = st[sp - 1] + st[sp]; end
          3: begin sp = sp - 1; st[sp - 1] = st[sp - 1] * st[sp]; end
          4: st[sp - 1] = (st[sp - 1] < 0.0) ? -st[sp - 1] : exp(st[sp - 1]);
          5: begin j = 0; r = st[sp - 1]; while (j < 9 && r > 0.1) begin r = 0.5 * r; j = j + 1; end st[sp - 1] = r + j; end
          default: begin r = st[sp - 1]; for (j = 1; j < arg[k]; j = j + 1) r = r * st[sp - 1]; st[sp - 1] = r; end
        endcase
      I(a, c) <+ (sp == 0) ? 0.0 : st[0];
    end endmodule)";
  Core d("tape", source);
  if (!d.at) return;
  const std::vector<std::vector<std::pair<int, int>>> programs{
      {},
      {{1, 0}},
      {{1, 0}, {0, 1}, {3, 0}, {4, 0}},
      {{1, 0}, {5, 0}, {1, 0}, {2, 0}},
      {{1, 0}, {6, 3}, {0, 2}, {1, 0}, {3, 0}, {2, 0}, {4, 0}, {5, 0}}};
  for (const auto& program : programs) {
    d.set("n", static_cast<double>(program.size()));
    for (size_t k = 0; k < program.size(); ++k)
      d.set(std::format("opZ5b{}Z5d", k), program[k].first), d.set(std::format("argZ5b{}Z5d", k), program[k].second);
    d.finish(), sameInPieces(d);
  }
  const size_t from = d.modelText.find("define internal i32 @model_four(");
  if (from == std::string::npos) return ut::fail(__FILE__, __LINE__, "no @model_four");
  const std::string four = d.modelText.substr(from, d.modelText.find("\n}\n", from) - from);
  CHECK(four.find("masked.gather") == std::string::npos);  // one place of the tape and of the stack
  size_t selects = 0;
  for (size_t at = 0; (at = four.find("select <4 x i1>", at)) != std::string::npos; ++at) ++selects;
  CHECK(selects < 100);  // (239 when every operation was worked out for every element)
}

// `finish` computes once what the card decides, `$param_given` among it; not `$mfactor`: instances of one card may differ in it.
TEST(a_core_device_keeps_the_multiplier_out_of_its_card) {
  Core d("many", R"(module many(a, c); inout a, c; electrical a, c; parameter real r = 4.0 from (0:inf); parameter real s = 1.0;
    real each, g;
    analog begin
      each = ($mfactor > 1.5) ? 10.0 : 1.0;
      g = ($param_given(s) ? 100.0 : 1.0) * sqrt(r) * exp(-r) * ($port_connected(c) ? 1.0 : 0.0);
      I(a, c) <+ each * g * tanh(V(a, c));
    end endmodule)");
  if (!d.at) return;
  for (const bool given : {false, true}) {
    if (given) d.set("s", 1.0);
    d.finish();
    const auto out = d.run("linearize", {{0.5, 0.5, 0.5}, {0.0, 0.0, 0.0}, {1.0, 3.0, 1.0}}, d.at->linearize_count, 0, 3);
    const double one = (given ? 100.0 : 1.0) * 2.0 * std::exp(-4.0) * std::tanh(0.5);
    CHECK(near(out[0][0], one));
    CHECK(near(out[0][1], 30.0 * one));
    CHECK(near(out[0][2], one));
  }
}

// What $simparam reads is a number of the card. The noise and what `finish` asks are kernels of a part of the module, which
// reads some of the names: each has the number that the whole gives it.
TEST(a_core_device_reads_what_the_simulator_says_by_its_name) {
  Core d("names", R"(module names(a, c); inout a, c; electrical a, c; parameter real big = 10.0; real g;
    analog begin
      g = $simparam("gmin", 1.0) * exp(big);
      if ($simparam("scale", 1.0) > big) $fatal(0, "too large");
      I(a, c) <+ g * V(a, c) + white_noise($simparam("tnom", 5.0), "n");
    end endmodule)");
  if (!d.at) return;
  auto say = [&](const char* name, double v) {
    CHECK_EQ(int(d.entry<vams_core_set>("set_simparam")(d.card.data(), name, std::strlen(name), v)), 0);
  };
  say("scale", 7.0);  // (gmin as it is before the simulator says otherwise)
  for (const double gmin : {1e-12, 1e-3}) {
    if (gmin == 1e-3) say("gmin", gmin), say("tnom", 25.0);
    d.finish();
    CHECK(near(d.one("linearize", {1.0, 0.0, 1.0}, d.at->linearize_count)[0] / (gmin * std::exp(10.0)), 1.0));
    CHECK(near(d.one("noise", {1.0, 0.0, 1.0}, 2)[0], gmin == 1e-3 ? 25.0 : 27.0));
  }
  say("scale", 70.0);
  CHECK_EQ(int(d.entry<vams_core_finish>("finish")(d.card.data())), 4);
}

// A place in the matrix is declared where some card and point can put a number: not for a voltage source's own current in its own
// equation, but for a branch that the card switches.
TEST(a_core_device_declares_no_partial_that_is_always_0) {
  const std::string ports = "(p, n, c); inout p, n, c; electrical p, n, c; parameter integer open = 0; analog ";
  for (const auto& [text, has] : {std::pair<std::string, bool>{"V(p, n) <+ 3.0 * V(c); endmodule", false},
                                  {"if (open) I(p, n) <+ 1e-9 * V(p, n); else V(p, n) <+ 3.0 * V(c) + 2.0 * I(p, n); endmodule", true}}) {
    const std::string name = has ? "switched" : "source";  // (a library of the same name would be the one loaded before)
    Core d(name, "module " + name + ports + text);
    if (!d.at) return;
    CHECK_EQ(int(d.at->unknown_count), 4);
    bool own = false;
    for (uint32_t k = 0; k < d.at->linearize_count; ++k) {
      const vams_core_output& o = d.at->outputs[k];
      own |= o.plane == VAMS_CORE_G && o.row == 3 && o.column == 3;
    }
    CHECK_EQ(own, has);
  }
}

// A `case` over an element of a parameter array, as an interpreter of formulas has it: every number in range, one outside.
TEST(a_core_device_reads_an_array_by_a_computed_number) {
  Core d(
      "pick",
      R"(module pick(a, c); inout a, c; electrical a, c; parameter integer at = 0; parameter integer by = 0; parameter integer what[0:5] = '{3, 1, 4, 1, 5, 9};
    parameter real much[2:7] = '{0.5, 1.5, 2.5, 3.5, 4.5, 5.5}; real f; integer k;
    analog begin
      f = 0.0;
      for (k = at; k < at + 2; k = k + 1)
        case (what[k])
          1: f = f + 10.0 * much[k + 2];
          3: f = f + 100.0;
          4: f = f - V(a, c) * much[k + 2];
          9: f = f + 1000.0;
          default: f = f + 0.25;
        endcase
      case (at % by)
        0: f = f + 1.0e4;
        1: f = f + 2.0e4;
        2: f = f + 3.0e4;
        -1: f = f + 4.0e4;
      endcase
      f = f + 1.0e5 * what[at % by];
      I(a, c) <+ f * V(a, c);
    end endmodule)");
  if (!d.at) return;
  const double what[] = {3, 1, 4, 1, 5, 9}, much[] = {0.5, 1.5, 2.5, 3.5, 4.5, 5.5}, v = 0.7;
  for (int at = -1; at < 6; ++at) {
    d.set("at", at), d.finish();
    double f = 0.0;
    for (int k = at; k < at + 2; ++k) {
      const bool in = k >= 0 && k < 6;  // (outside: the element is 0)
      const double w = in ? what[k] : 0.0, m = in ? much[k] : 0.0;
      f += w == 1 ? 10.0 * m : w == 3 ? 100.0 : w == 4 ? -v * m : w == 9 ? 1000.0 : 0.25;
    }
    for (int by : {0, 3}) {  // (by 0: neither a case nor an element)
      d.set("by", by), d.finish();
      const double rest = by == 0 ? 0.0 : at % 3 < 0 ? 4.0e4 : 1.0e4 * (at % 3 + 1) + 1.0e5 * what[at % 3];
      CHECK(near(d.one("linearize", {v, 0.0, 1.0}, d.at->linearize_count)[0], (f + rest) * v));
    }
  }
}

// A circuit starts at 0 V, where a root, a power below 1 and an arc sine at 1 are numbers and their slopes are none: 0 there.
TEST(a_core_device_has_a_slope_where_a_root_begins) {
  for (const char* f : {"sqrt(V(a, c))", "pow(V(a, c), 0.5)", "V(a, c) ** p", "pow(V(a, c), p)", "asin(1.0 - V(a, c))",
                        "acosh(1.0 + V(a, c))", "atan2(V(a, c), 2.0 * V(a, c))"}) {
    Core d("root", std::string("module root(a, c); inout a, c; electrical a, c; parameter real p = 0.7; analog I(a, c) "
                               "<+ 2.0 * V(a, c) + ") +
                       f + "; endmodule");
    if (!d.at) return;
    d.finish();
    uint32_t flags = 1;
    std::vector<double> out = d.one("linearize", {0.0, 0.0, 1.0}, d.at->linearize_count, &flags);
    CHECK_EQ(flags, 0u);
    for (uint32_t k = 0; k < d.at->linearize_count; ++k)
      if (d.at->outputs[k].plane == 1) CHECK_EQ(std::fabs(out[k]), 2.0);
    out = d.one("linearize", {0.25, 0.0, 1.0}, d.at->linearize_count);
    for (uint32_t k = 0; k < d.at->linearize_count; ++k)
      if (d.at->outputs[k].plane == 1 && f[0] == 's') CHECK_EQ(std::fabs(out[k]), 3.0);
  }
}

// A gate's three charges that are added up from point to point bound the step, by themselves or beside an overlap; two do not. The
// row of a gate without leakage depends on nothing at rest.
TEST(a_core_device_says_what_bounds_a_step_and_what_a_row_hangs_on) {
  const std::string head =
      "(d, g, s, b); inout d, g, s, b; electrical d, g, s, b; parameter integer leaks = 0; parameter real gox = 1e-9;"
      " parameter real cov = 1e-15; real qs, qd, qb, other;\n analog begin other = V(d, s) + 0.5 * $prev(other);\n"
      " qs = qs + 1e-15 * (V(g, s) - $prev(V(g, s))); qd = qd + 2e-15 * V(g, d); qb = qb + 3e-15 * V(g, b);\n"
      " I(d, s) <+ 1e-3 * V(g, s) * other; I(g, s) <+ ddt(qs); I(g, d) <+ ddt(cov * V(g, d) + qd);\n"
      " if (leaks) I(g, s) <+ gox * V(g, s); I(g, b) <+ 0.0 * V(d, s);\n";
  for (const bool three : {true, false}) {
    const std::string name = three ? "gate3" : "gate2";  // (a library of the same name would be the first again)
    Core d(name, "module " + name + head + (three ? " I(g, b) <+ ddt(qb);" : "") + " end endmodule");
    if (!d.at) return;
    std::set<uint32_t> bounds(std::begin(d.at->bounding_states), std::end(d.at->bounding_states));
    CHECK_EQ(bounds.size(), three ? size_t(3) : size_t(1));
    CHECK(bounds.contains(255) != three);
    for (const bool leaks : {false, true}) {
      d.set("leaks", leaks), d.finish();
      uint64_t rows[8] = {};
      d.entry<vams_core_dc_pattern>("dc_pattern")(d.card.data(), rows);
      CHECK_EQ(rows[1], leaks ? uint64_t(0b0110) : uint64_t(0));
      CHECK_EQ(rows[0], uint64_t(0b0111));
    }
  }
}

// `constant`: a simulator evaluates such a device at 0 and never again. So it is no word for a current that jumps between two straight
// lines, nor for a model that stops at a voltage; one that stops by its card, or only says something, keeps it.
TEST(a_core_device_is_constant_only_if_one_evaluation_says_it_all) {
  const std::string line = " I(p, n) <+ 1e-3 * V(p, n) + ddt(1e-15 * V(p, n));";
  const std::pair<std::string, bool> cases[] = {
      {line, true},
      {"if (most > 3.0) $fatal(0, \"card\");" + line, true},
      {"if (V(p, n) > most) $strobe(\"point\");" + line, true},
      {"V(p, i) <+ 0.0; I(i, n) <+ 3.0 * I(p, i);", true},
      {"V(p, n) <+ ddt(1e-6 * I(p, n));", true},
      {"if (V(p, n) > most) $fatal(0, \"point\");" + line, false},
      {"if (V(p, n) > most) $finish;" + line, false},
      {"if (V(p, n) > most) $stop;" + line, false},
      {"if ($abstime > most) $fatal(0, \"time\");" + line, true},
      {"if ($mfactor > 5.0) $fatal(0, \"instance\");" + line, true},
      {"I(p, n) <+ sin($abstime) + 1e-3 * V(p, n) * $abstime * ($mfactor > 5.0 ? 2.0 : 1.0);", true},
      {"if ($abstime > 0.5) I(p, n) <+ 1e-3 * V(p, n); else I(p, n) <+ 1e-3;", true},
      {"x = 0.0; while (x < $abstime) x = x + 0.25; I(p, n) <+ x * V(p, n);", true},
      {"if (most > 3.0) x = 2.0 * V(p, n); else x = V(p, n) / most; I(p, n) <+ 1e-3 * x + white_noise(1e-20, \"t\");",
       true},
      {"if (V(p, n) > $abstime) I(p, n) <+ 1e-3;" + line, false},
      {"x = V(p, n); while (x > $abstime) x = x - 0.25;" + line, false},
      {"I(p, n) <+ 1e-3 * V(p, n) * V(p, n);", false},
      {"x = x + 1.0; if (x > 5.0) $fatal(0, \"state\");" + line, false},
      {"I(p, n) <+ V(p, n) > most ? 1e-3 : 0.0;" + line, false},
      {"x = 0.0; if (V(p, n) > most) x = 1e-3; I(p, n) <+ x;" + line, false},
      {"if (V(p, n) > most) I(p, n) <+ 1e-3;" + line, false},
      {"j = V(p, n); I(p, n) <+ 1e-3 * j;" + line, false},
      {"I(p, n) <+ ddt(V(p, n) > most ? 1e-15 : 0.0);" + line, false},
      {"V(p, n) <+ 1e3 * I(p, n) + (I(p, n) > 1e-3 ? 1.0 : 0.0);", false},
      {"x = V(p, n); while (x > 0.0) x = x - 1e-9;" + line, false},
  };
  for (size_t k = 0; k < std::size(cases); ++k) {
    const auto& [text, constant] = cases[k];
    const std::string name = std::format("once{}", k);
    Core d(name, "module " + name +
                     "(p, n); inout p, n; electrical p, n, i; parameter real most = 1.0; real x; integer j;\n"
                     " analog begin " +
                     text + " end endmodule");
    if (!d.at) return;
    if ((d.at->constant != 0) != constant) ut::fail(__FILE__, __LINE__, text);
    if (!constant) continue;
    d.finish();
    // By its word: the value at 0 and the partials, at any other point.
    const uint32_t n = d.at->unknown_count;
    std::vector<double> x(n + d.at->field_count, 0.0);
    for (uint32_t f = n; f < x.size(); ++f) x[f] = 0.75;  // the multiplier, the time
    const std::vector<double> rest = d.one("linearize", x, d.at->linearize_count);
    for (uint32_t u = 0; u < n; ++u) x[u] = 3.0 + 7.0 * u;
    uint32_t flags = 1;
    const std::vector<double> there = d.one("linearize", x, d.at->linearize_count, &flags);
    CHECK_EQ(flags, 0u);
    for (uint32_t o = 0; o < d.at->linearize_count; ++o) {
      const vams_core_output& out = d.at->outputs[o];
      double value = rest[o];
      if (out.plane == VAMS_CORE_F || out.plane == VAMS_CORE_Q)
        for (uint32_t g = 0; g < d.at->linearize_count; ++g)
          if (d.at->outputs[g].plane == out.plane + 1 && d.at->outputs[g].row == out.row)
            value += rest[g] * x[d.at->outputs[g].column];
      CHECK(near(there[o], value));
    }
  }
}

// Where a transistor's charges return to, whatever the card has of them and whatever its currents do. Two that have as many: none.
TEST(a_core_device_says_where_its_charges_return_to) {
  const std::pair<std::string, int> cases[] = {
      {"I(g, i) <+ ddt(q); I(d, i) <+ 1e-3 * V(g, i) - 2.0 * ddt(q); if (mid) I(b, i) <+ ddt(q); I(b, d) <+ ddt(q);",
       4},
      {"I(g, i) <+ ddt(q); I(b, d) <+ ddt(q); I(g, d) <+ 1e-3 * V(g, d); I(b, d) <+ 1e-3 * V(b, d);", 255},
      {"I(g, s) <+ ddt(q); I(g, d) <+ ddt(q); I(g, b) <+ ddt(q); I(i, b) <+ ddt(q);", 3},
      {"I(g) <+ ddt(q); I(d) <+ ddt(q); I(b, s) <+ ddt(q);", 2},
      {"I(g) <+ ddt(q); I(d, i) <+ 1e-3 * V(d, i);", 255},
  };
  for (size_t k = 0; k < std::size(cases); ++k) {
    const std::string name = std::format("returns{}", k);
    Core d(name, "module " + name +
                     "(d, g, s, b); inout d, g, s, b; electrical d, g, s, b, i; parameter integer mid = 0; real q;\n"
                     " analog begin q = 1e-15 * V(g, d); I(i, s) <+ V(i, s); " +
                     cases[k].first + " end endmodule");
    if (!d.at) return;
    CHECK_EQ(int(d.at->return_row), cases[k].second);
  }
}

// What stands between two evaluations reads a slope that only an evaluation has: through a $limit no pass can write it down.
const std::string kSlope =
    "(a, c); inout a, c; electrical a, c, i; (* desc = \"slope\", units = \"S\" *) real gm; (* desc = \"point\", units "
    "= \"V\" *) real v;"
    " (* desc = \"no unit\" *) real own; real held, id; analog begin v = $limit(V(i, c), \"pnjlim\", 0.025, 0.6);\n"
    " id = 1e-3 * v * v; gm = ddx(id, V(i)); own = 2.0; held = 0.5 * $prev(gm) + 0.5 * gm;\n"
    " I(i, c) <+ id + 1e-6 * held * V(i, c); I(a, i) <+ V(a, i); end endmodule";
TEST(a_core_device_keeps_a_slope_from_point_to_point) {
  Core d("slope", "module slope" + kSlope);
  if (!d.at) return;
  d.finish();
  CHECK_EQ(int(d.at->state_count), 1);
  CHECK(near(1e3 * d.one("accept", {0.5, 0.0, 0.4, 1.0, 0.0}, 1)[0], 0.8));
}

// `names` and `values`, a text of their own, made of the same files with other macros: nothing of the device is seen in it, and no other
// device links with it.
TEST(a_core_device_hands_out_its_output_variables) {
  std::string source = "module slope2" + kSlope;
  source.replace(source.find("real held"), 0,
                 "\n`ifdef INSIDE\n(* desc = \"twice\", units = \"S\" *) real two;\n`endif\n");
  source.replace(source.find(" own = 2.0;"), 0, "\n`ifdef INSIDE\n two = 2.0 * gm;\n`endif\n");
  Core d("slope2", source, "", {"--values", "-DINSIDE"});
  if (!d.at) return;
  d.finish();
  CHECK(!d.valuesText.contains("define i32 @vera_v15_slope2__linearize") && !d.modelText.contains("slope2__values"));
  auto symbol = [](const std::string& text) {
    const size_t at = text.find("slope2__card_");
    return at == std::string::npos ? "" : text.substr(at, 29);
  };
  CHECK(!symbol(d.modelText).empty() && symbol(d.modelText) == symbol(d.valuesText));
  const Core other("slope2", source + " // changed");
  CHECK(symbol(other.modelText) != symbol(d.modelText));
  const vams_core_names* names = d.entry<const vams_core_names>("names");
  CHECK(names && names->count == 3);
  if (!names || names->count != 3) return;
  const std::vector<double> given = d.one("values", {0.5, 0.0, 0.4, 3.0, 0.0}, 3);  // three devices side by side
  const std::map<std::string, double> right{{"gm", 3.0 * 0.0008}, {"v", 0.4}, {"two", 6.0 * 0.0008}};
  for (uint32_t k = 0; k < 3; ++k) CHECK(near(given[k], right.at(names->list[k])));
}

// A device with its state between accepted points, as a simulator drives it: fields by name.
struct Run : Core {
  using Core::Core;
  std::map<std::string, double> fields;
  void begin() {
    finish();
    state.assign(at->state_defaults, at->state_defaults + at->state_count);
    for (uint32_t f = 0; f < at->field_count; ++f) fields[at->field_names[f]] = at->field_defaults[f];
  }
  std::vector<double> ask(const char* entry, double t, std::vector<double> x, size_t outputs,
                          uint32_t* flags = nullptr) {
    fields["$abstime"] = t;
    for (uint32_t f = 0; f < at->field_count; ++f) x.push_back(fields[at->field_names[f]]);
    x.insert(x.end(), state.begin(), state.end());
    return one(entry, x, outputs, flags);
  }
  double current(double t, const std::vector<double>& x, uint32_t row = 0, uint32_t* flags = nullptr) {
    return ask("linearize", t, x, at->linearize_count, flags)[row];
  }
  // The point is taken; whether an event happened in it.
  bool accept(double t, const std::vector<double>& x) {
    state = ask("accept", t, x, at->state_count);
    return at->jumped != VAMS_CORE_NO_STATE && state[at->jumped] == 1.0;
  }
  double watch(uint8_t kind, double t, const std::vector<double>& x, uint8_t site = 255) {
    const std::vector<double> all = ask("watch", t, x, at->watch_count);
    for (uint32_t w = 0; w < at->watch_count; ++w)
      if (at->watches[w].kind == kind && (site == 255 || at->watches[w].site == site)) return all[w];
    return NAN;
  }
};

// `@(initial_step)` that sets a variable from the card, and nothing else sets it: every evaluation may. Else only the first point.
TEST(a_core_device_sets_itself_up_at_the_initial_step) {
  Core d("start", R"(module start(a, c); inout a, c; electrical a, c; parameter real g = 2.0; real k, kind;
    analog begin
      @(initial_step) begin if (g > 1.0) k = g * $simparam("scale", 3.0); else k = 1.0; kind = 5.0; end
      @(timer(1n)) ;
      I(a, c) <+ (k + kind) * V(a, c);
    end endmodule)");
  if (!d.at) return;
  CHECK_EQ(int(d.at->state_count), 0);
  CHECK_EQ(int(d.at->field_count), 2);  // the time, for the timer
  CHECK_EQ(int(d.at->watch_count), 1);
  CHECK_EQ(int(d.at->watches[0].kind), int(VAMS_CORE_UNTIL));
  CHECK_EQ(d.at->jumped, VAMS_CORE_NO_STATE);
  d.finish();
  CHECK(near(d.one("linearize", {0.5, 0.0, 1.0, 0.0}, d.at->linearize_count)[0], 5.5));
  CHECK(d.one("watch", {0.5, 0.0, 1.0, 0.0}, 1)[0] == 1e-9);
  CHECK(d.one("watch", {0.5, 0.0, 1.0, 1e-9}, 1)[0] == INFINITY);

  Core block("block",
             "module block(a, c); inout a, c; electrical a, c; parameter real g = 2.0; real k; analog initial begin "
             "k = 2 * g; $strobe(\"k is %g\", k); end analog I(a, c) <+ k * V(a, c); endmodule",
             "", {"--messages"});
  if (!block.at) return;
  CHECK_EQ(int(block.at->state_count), 0);
  CHECK_EQ(int(block.entry<vams_core_messages>("messages")->list[0].when), int(VAMS_CORE_ONCE | VAMS_CORE_INITIAL));
  block.finish();
  CHECK(near(block.one("linearize", {0.5, 0.0, 1.0}, block.at->linearize_count)[0], 2.0));

  Core other("first", R"(module first(a, c); inout a, c; electrical a, c; real k, n;
    analog initial n = 3.0;
    analog begin
      @(initial_step) k = V(a, c);
      I(a, c) <+ k * V(a, c) + n;
    end endmodule)");
  if (!other.at) return;
  other.finish();
  Run counts("once",
             "module once(a, c); inout a, c; electrical a, c; integer n; analog begin "
             "@(initial_step) n = n + 1; I(a, c) <+ n; end endmodule");
  if (!counts.at) return;
  counts.begin();
  for (int k = 0; k < 3; ++k) {
    CHECK_EQ(counts.current(k, {0.0, 0.0}), 1.0);
    counts.accept(k, {0.0, 0.0});
  }
  other.state.assign(other.at->state_defaults, other.at->state_defaults + other.at->state_count);
  auto at = [&](const char* entry, double v, double t, size_t outputs) {
    std::vector<double> in{v, 0.0};
    for (uint32_t f = 0; f < other.at->field_count; ++f)
      in.push_back(std::string_view(other.at->field_names[f]) == "$abstime" ? t : 1.0);
    in.insert(in.end(), other.state.begin(), other.state.end());
    return other.one(entry, in, outputs);
  };
  CHECK(near(at("linearize", 2.0, 0.0, other.at->linearize_count)[0],
             7.0));  // k is V at every iterate of the first point
  other.state = at("accept", 2.0, 0.0, other.at->state_count);
  CHECK(near(at("linearize", 5.0, 1e-9, other.at->linearize_count)[0], 13.0));  // ... and stays
}

TEST(a_core_device_says_where_a_step_has_to_end) {
  Run d("counts",
        R"(module counts(in, out); inout in, out; electrical in, out; parameter real vth = 1.0; real q; integer n;
    analog begin
      @(initial_step) q = 0.0;
      @(cross(V(in) - vth, +1, 1n, 1m)) begin q = q + 1.0; n = n + 1; end
      @(cross(V(in) - vth, 0)) q = q + 100.0;
      @(timer(2u, 1u)) q = q + 10.0;
      $bound_step(0.25u);
      I(out) <+ V(out) - q - 1000.0 * n;
    end endmodule)");
  if (!d.at) return;
  d.begin();
  CHECK_EQ(int(d.at->remembers), 3);
  d.fields["$static"] = 1.0;
  CHECK_EQ(d.current(0.0, {0.0, 0.0}), 0.0);
  CHECK(!d.accept(0.0, {0.0, 0.0}));
  d.fields["$static"] = 0.0;
  // Below the level: by how much; the tolerances that the source names; the timer; the longest step.
  CHECK(near(d.watch(VAMS_CORE_LEVEL, 0.0, {0.0, 0.0}, 0), -1.0));
  CHECK_EQ(d.watch(VAMS_CORE_TIME_TOLERANCE, 0.0, {0.0, 0.0}, 0), 1e-9);
  CHECK_EQ(d.watch(VAMS_CORE_VALUE_TOLERANCE, 0.0, {0.0, 0.0}, 0), 1e-3);
  CHECK(std::isnan(d.watch(VAMS_CORE_TIME_TOLERANCE, 0.0, {0.0, 0.0}, 1)));
  CHECK_EQ(d.watch(VAMS_CORE_UNTIL, 0.0, {0.0, 0.0}), 2e-6);
  CHECK_EQ(d.watch(VAMS_CORE_LONGEST, 0.0, {0.0, 0.0}), 0.25e-6);
  // Past the level: an iterate does not see the event, the accepted point does, once.
  CHECK(near(d.watch(VAMS_CORE_LEVEL, 1e-6, {1.5, 0.0}, 0), 0.5));
  CHECK_EQ(d.current(1e-6, {1.5, 0.0}), 0.0);
  CHECK(d.accept(1e-6, {1.5, 0.0}));
  CHECK_EQ(d.current(1e-6, {1.5, 0.0}), -1101.0);
  CHECK(!d.accept(1e-6, {1.5, 0.0}));
  CHECK_EQ(d.current(1e-6, {1.5, 0.0}), -1101.0);
  // On its way down the first has nothing to come, the second has.
  CHECK_EQ(d.watch(VAMS_CORE_LEVEL, 1e-6, {1.5, 0.0}, 0), -INFINITY);
  CHECK(near(d.watch(VAMS_CORE_LEVEL, 1e-6, {1.5, 0.0}, 1), -0.5));
  // A step that was sent to the level and ends a hair short of it fires, and then stands on no side.
  const double above = 1.0 + 1e-13;
  CHECK(!d.accept(1.4e-6, {1.2, 0.0}));
  Run fresh = d;
  CHECK(!fresh.accept(1.5e-6, {above, 0.0}));
  d.fields["$landed"] = 2.0;
  CHECK(d.accept(1.5e-6, {above, 0.0}));
  d.fields["$landed"] = 0.0;
  CHECK_EQ(d.current(1.5e-6, {above, 0.0}), -1201.0);
  CHECK_EQ(d.watch(VAMS_CORE_LEVEL, 1.5e-6, {above, 0.0}, 1), -INFINITY);
  CHECK(!d.accept(1.6e-6, {0.9, 0.0}));
  CHECK(near(d.watch(VAMS_CORE_LEVEL, 1.6e-6, {0.9, 0.0}, 1), -0.1));
  // The timer, and its next time, also where the step ends an ulp short of it.
  const double close = std::nextafter(2e-6, 0.0);
  CHECK(d.accept(close, {0.5, 0.0}));
  CHECK_EQ(d.current(close, {0.5, 0.0}), -1211.0);
  CHECK(near(d.watch(VAMS_CORE_UNTIL, close, {0.5, 0.0}), 3e-6));
  CHECK(!d.accept(2.5e-6, {0.5, 0.0}));
  CHECK(d.accept(4.5e-6, {0.5, 0.0}));  // two times in one step are one event
  CHECK_EQ(d.current(4.5e-6, {0.5, 0.0}), -1221.0);
}

TEST(a_core_device_keeps_waveforms) {
  Run d("waves", R"(module waves(in, out, lim, late); inout in, out, lim, late; electrical in, out, lim, late;
    parameter real td = 0; real q;
    analog begin
      q = V(in) > 0.5 ? 2.0 : 0.0;
      I(out) <+ V(out) - transition(q, 1n, 2n, 4n);
      I(lim) <+ V(lim) - slew(V(in), 1e9, -2e9);
      I(late) <+ V(late) - absdelay(V(in), 3n);
    end endmodule)");
  if (!d.at) return;
  d.begin();
  CHECK_EQ(int(d.at->unknown_count), 5);
  CHECK_EQ(std::string(d.at->unknown_names[4]), std::string("absdelay0"));
  CHECK_EQ(int(d.at->delay_count), 1);
  const vams_core_delay line = d.at->delays[0];
  CHECK_EQ(int(line.unknown), 4);
  auto x = [](double in) {
    return std::vector<double>{in, 0.0, 0.0, 0.0, 0.0};
  };
  auto place = [&](uint8_t unknown) {
    uint32_t k = 0;
    while (d.at->outputs[k].plane != VAMS_CORE_F || d.at->outputs[k].row != unknown) ++k;
    return k;
  };
  const uint32_t out = place(1), lim = place(2), row = place(4);
  d.fields["$static"] = 1.0;
  CHECK_EQ(d.current(0.0, x(1.0), out), -2.0);  // at rest the output is the input
  CHECK_EQ(d.current(0.0, x(1.0), row), -1.0);  // ... of the delay line too: $ahead is 1
  CHECK(!d.accept(0.0, x(0.0)));
  d.fields["$static"] = 0.0;
  // The input moves at 1 ns; the ramp goes from 2 ns to 4 ns.
  CHECK(!d.accept(1e-9, x(1.0)));
  CHECK(near(d.watch(VAMS_CORE_UNTIL, 1e-9, x(1.0)), 2e-9));
  CHECK_EQ(d.current(2e-9, x(1.0), out), 0.0);
  CHECK(near(d.current(3e-9, x(1.0), out), -1.0));
  CHECK_EQ(d.current(4e-9, x(1.0), out), -2.0);
  CHECK(!d.accept(2e-9, x(1.0)));
  CHECK(near(d.watch(VAMS_CORE_UNTIL, 2e-9, x(1.0)), 4e-9));
  // Back at 2.5 ns: at 3.5 ns the output is at 1.5 and turns; it falls with the slope of the whole way, 2 in 4 ns (LRM 4.5.8).
  CHECK(!d.accept(2.5e-9, x(0.0)));
  CHECK(near(d.current(3.5e-9, x(0.0), out), -1.5));
  CHECK(near(d.current(4.5e-9, x(0.0), out), -1.0));
  CHECK(near(d.current(6.5e-9, x(0.0), out), 0.0));
  // The other two: 1 V/ns up from what it was, and the delayed input as the simulator says it, with the present one's share.
  CHECK_EQ(d.watch(VAMS_CORE_DELAY, 3e-9, x(0.7)), 3e-9);
  CHECK_EQ(d.watch(VAMS_CORE_DELAYED, 3e-9, x(0.7)), 0.7);
  d.fields[d.at->field_names[line.delayed]] = 0.25, d.fields[d.at->field_names[line.ahead]] = 0.5;
  CHECK(near(d.current(3e-9, x(0.7), row), -0.6));
  Run slow = d;
  slow.begin(), slow.accept(0.0, x(0.0)), slow.fields["$static"] = 0.0;
  CHECK(near(slow.current(0.5e-9, x(3.0), lim), -0.5));
  CHECK(near(slow.current(0.5e-9, x(0.3), lim), -0.3));
  CHECK(!slow.accept(0.5e-9, x(3.0)));
  CHECK(near(slow.current(0.75e-9, x(-3.0), lim), 0.0));
}

// y = x / 2 + y' / 2 every microsecond from 1 us on; the second has a ramp of 0.2 us behind each sample.
TEST(a_core_device_samples_its_input) {
  for (const bool ramps : {false, true}) {
    const std::string name = ramps ? "ramped" : "held";
    Run d(name, "module " + name + R"((in, out); inout in, out; electrical in, out; parameter real a = 0.5;
    analog I(out) <+ V(out) - zi_nd(V(in), '{0.5}, '{1, -a}, 1u, )" +
                    (ramps ? "0.2u" : "0") + R"(, 1u); endmodule)");
    if (!d.at) return;
    d.begin();
    // (`a` could be 1, a pole at DC, so the output is an unknown of its own)
    const uint32_t own = d.at->unknown_count - 1;
    CHECK_EQ(int(d.at->no_small_signal), 1);
    CHECK(std::string(d.at->unknown_names[own]).starts_with("zi$"));
    auto x = [](double in) {
      return std::vector<double>{in, 0.0, 0.0};
    };
    auto y = [&](double t, double in) {
      for (uint32_t k = 0; k < d.at->linearize_count; ++k)
        if (d.at->outputs[k].plane == VAMS_CORE_F && d.at->outputs[k].row == own) return -d.current(t, x(in), k);
      return double(NAN);
    };
    d.fields["$static"] = 1.0;
    CHECK(near(y(0.0, 3.0), 3.0));
    CHECK(!d.accept(0.0, x(0.0)));
    d.fields["$static"] = 0.0;
    CHECK(near(d.watch(VAMS_CORE_UNTIL, 0.0, x(0.0)), 1e-6));
    CHECK_EQ(y(0.5e-6, 8.0), 0.0);
    CHECK(!d.accept(0.5e-6, x(8.0)));
    CHECK(near(y(1e-6, 8.0), ramps ? 0.0 : 4.0));
    CHECK(d.accept(1e-6, x(8.0)));
    CHECK(near(d.watch(VAMS_CORE_UNTIL, 1e-6, x(8.0)), ramps ? 1.2e-6 : 2e-6));
    CHECK(near(y(1.1e-6, 0.0), ramps ? 2.0 : 4.0));
    CHECK(near(y(1.5e-6, 0.0), 4.0));
    CHECK(d.accept(2e-6, x(0.0)));
    CHECK(near(y(2.5e-6, 9.0), 2.0));
    d.accept(5e-6, x(0.0));  // ... over two samples
    uint32_t flags = 0;
    d.current(5e-6, x(0.0), 0, &flags);
    CHECK((flags & VAMS_CORE_FATAL) != 0);
  }
}

// What the simulator writes in `$analysis` and `$static`, and a trap's voltage that no transient moves (the pattern of HiSIM).
TEST(a_core_device_knows_the_analysis) {
  Run d("trap", R"(module trap(p, n); inout p, n; electrical p, n; real before;
    analog begin
      if (analysis("tran") == 0) before = V(p, n);
      I(p, n) <+ V(p, n) - before + (analysis("ic") ? 10.0 : 0.0) + (analysis("ac", "noise") ? 100.0 : 0.0) +
          (analysis("dc", "nobody") ? 1000.0 : 0.0);
    end endmodule)");
  if (!d.at) return;
  d.begin();
  CHECK_EQ(int(d.at->remembers), 3);
  CHECK_EQ(int(d.at->field_count), 3);
  CHECK_EQ(d.fields["$analysis"], double(VAMS_ANALYSIS_DC));
  auto at = [&](uint8_t analysis, double still, double v) {
    d.fields["$analysis"] = analysis, d.fields["$static"] = still;
    return d.current(0.0, {v, 0.0}, 0);
  };
  CHECK_EQ(at(VAMS_ANALYSIS_DC, 1.0, 2.0), 1000.0);
  CHECK(!d.accept(0.0, {2.0, 0.0}));
  CHECK_EQ(at(VAMS_ANALYSIS_TRAN, 1.0, 5.0), 13.0);
  CHECK(!d.accept(0.0, {5.0, 0.0}));
  CHECK_EQ(at(VAMS_ANALYSIS_TRAN, 0.0, 7.0), 5.0);
  CHECK_EQ(at(VAMS_ANALYSIS_AC, 1.0, 7.0), 100.0);
  CHECK_EQ(at(VAMS_ANALYSIS_NOISE, 0.0, 7.0), 100.0);
  // A step that is bounded in one analysis alone.
  Run paced("paced", R"(module paced(p, n); inout p, n; electrical p, n;
    analog begin
      if (analysis("tran")) $bound_step(1n);
      I(p, n) <+ V(p, n);
    end endmodule)");
  if (!paced.at) return;
  paced.begin();
  paced.fields["$analysis"] = VAMS_ANALYSIS_TRAN;
  CHECK_EQ(paced.watch(VAMS_CORE_LONGEST, 0.0, {1.0, 0.0}), 1e-9);
  paced.fields["$analysis"] = VAMS_ANALYSIS_AC;
  CHECK_EQ(paced.watch(VAMS_CORE_LONGEST, 0.0, {1.0, 0.0}), INFINITY);
  // A state that only a value to be shown reads.
  Run counted("counted", R"(module counted(p, n); inout p, n; electrical p, n; (* desc="steps" *) real steps; real q;
    analog begin
      if (analysis("tran")) q = q + 1.0;
      steps = q;
      I(p, n) <+ V(p, n);
    end endmodule)");
  if (!counted.at) return;
  counted.begin();
  CHECK_EQ(int(counted.at->state_count), 1);
  CHECK_EQ(int(counted.at->remembers), 1);
  for (const uint8_t analysis : {VAMS_ANALYSIS_TRAN, VAMS_ANALYSIS_TRAN, VAMS_ANALYSIS_DC})
    counted.fields["$analysis"] = analysis, counted.accept(0.0, {1.0, 0.0});
  CHECK_EQ(counted.state[0], 2.0);
  // Values to be shown are those of an operating point, and ask nobody.
  Core shown("shown", R"(module shown(p, n); inout p, n; electrical p, n; (* desc="current" *) real op_i;
    analog begin
      if (analysis("static")) begin : OPERATING_POINT op_i = 2.0 * V(p, n); end
      I(p, n) <+ 2.0 * V(p, n);
    end endmodule)");
  if (!shown.at) return;
  CHECK_EQ(int(shown.at->field_count), 1);
  CHECK_EQ(int(shown.at->remembers), 0);
}

TEST(a_core_device_stays_broken_after_a_fault_in_an_event) {
  Run d("breaks", R"(module breaks(in, out); inout in, out; electrical in, out; real q;
    analog begin
      @(cross(V(in) - 1.0, +1)) begin if (V(in) > 5.0) $fatal(1); q = 1.0; end
      I(out) <+ V(out) - q - transition(V(in), 1.0, 1.0);
    end endmodule)");
  if (!d.at) return;
  auto fails = [&](double t) {
    uint32_t flags = 0;
    const double i = d.current(t, {0.0, 0.0}, 0, &flags);
    return std::isnan(i) && (flags & VAMS_CORE_FATAL) != 0;
  };
  for (const bool ramps : {false, true}) {
    d.begin();
    d.accept(0.0, {0.0, 0.0});
    d.fields["$static"] = 0.0;
    if (ramps) {
      for (int k = 1; k <= 8; ++k) d.accept(1e-3 * k, {0.01 * k, 0.0});  // eight ramps under way, none has begun
      CHECK(!fails(9e-3));
      d.accept(9e-3, {0.09, 0.0});
    } else {
      d.accept(1e-3, {6.0, 0.0});
    }
    CHECK(fails(1e-2));
    d.accept(1e-2, {0.0, 0.0});
    CHECK(fails(2e-2));
  }
}

// --shared: one library with the entries of the device, its values and its texts. It asks nothing of the process that opens it
// (no library, no symbol, nothing that runs then) and shows nothing but the entries.
TEST(a_core_library_stands_alone) {
  const std::string source = R"(module whole(a, c); inout a, c; electrical a, c;
    parameter real is = 1e-14; parameter real each[0:99] = '{100{0.5}};
    (* desc = "slope", units = "S" *) real gd; (* units = "A" *) real id;
    integer k; real sum;
    analog begin
      sum = 0.0;
      for (k = 0; k < 100; k = k + 1) sum = sum + each[k];
      id = is * (exp(V(a, c) / 0.026) - 1.0) + sum * 1e-3 * V(a, c);
      gd = ddx(id, V(a));
      I(a, c) <+ id + ddt(1e-12 * pow(V(a, c), 2.0));
      $strobe("%g", id);
    end endmodule)";
  Core d("whole", source, "", {"--values"});  // as a simulator makes it from the texts
  if (!d.at) return;
  const fs::path dir = fs::temp_directory_path() / ("vera \u00fc core " + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string model = (dir / "m.va").string(), library = (dir / "m.so").string();
  std::ofstream(model) << kPrelude << source;
  std::string out, err;
  auto make = [&](std::vector<std::string> more) {
    more.insert(more.end(), {"--color=never", "--emit=core", "--shared", "-o", library, model});
    out.clear(), err.clear();
    return runCompiler(*parseArgs(more), out, err);
  };
  CHECK_EQ(make({"--values", "--messages", "--target-cpu=native", "-j3"}), 0);
  CHECK(err.empty() && out.empty());
  void* const opened = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (!opened) return ut::fail(__FILE__, __LINE__, dlerror());
  const link_map* map = nullptr;
  CHECK_EQ(dlinfo(opened, RTLD_DI_LINKMAP, &map), 0);
  const ElfW(Sym)* symbols = nullptr;
  const char* names = nullptr;
  const uint32_t* hash = nullptr;
  for (const ElfW(Dyn)* e = map->l_ld; e->d_tag != DT_NULL; ++e) {
    CHECK(e->d_tag != DT_NEEDED && e->d_tag != DT_INIT && e->d_tag != DT_INIT_ARRAY && e->d_tag != DT_FINI &&
          e->d_tag != DT_FINI_ARRAY && e->d_tag != DT_TEXTREL);
    if (e->d_tag == DT_SYMTAB) symbols = reinterpret_cast<const ElfW(Sym)*>(e->d_un.d_ptr);
    if (e->d_tag == DT_STRTAB) names = reinterpret_cast<const char*>(e->d_un.d_ptr);
    if (e->d_tag == DT_HASH) hash = reinterpret_cast<const uint32_t*>(e->d_un.d_ptr);
  }
  std::set<std::string> seen, wanted;
  const uint32_t count = hash ? hash[1] : 0;  // DT_HASH: how many buckets, how many symbols
  for (uint32_t k = 1; symbols && k < count; ++k) {
    CHECK(symbols[k].st_shndx != SHN_UNDEF);
    seen.insert(names + symbols[k].st_name);
  }
  const std::regex entry(R"((?:^|\n)(?:define (?!internal)[^\n@]*|)@(vera_v15_whole__\w+)(?:\(| = constant))");
  for (const std::string& text : {d.modelText, d.valuesText})
    for (std::sregex_iterator m(text.begin(), text.end(), entry), end; m != end; ++m) wanted.insert((*m)[1]);
  wanted.insert({"vera_v15_whole__messages", "vera_v15_whole__say"});
  CHECK(wanted.size() > 20);
  CHECK(seen == wanted);

  // The same bits, from the same card.
  Core whole = d;
  whole.library = opened, whole.at = whole.entry<const vams_core_layout>("layout");
  CHECK_EQ(whole.entry<vams_core_messages>("messages")->count, 1u);
  for (Core* one : {&d, &whole}) {
    one->entry<vams_core_initialize>("initialize")(one->card.data());
    one->set("is", 3e-15), one->set("each[7]", 2.5), one->finish();
  }
  CHECK(d.card == whole.card);
  std::mt19937_64 rng(3);
  std::uniform_real_distribution<double> v(-1.0, 1.0);
  std::vector<std::vector<double>> inputs(3, std::vector<double>(11, 1.0));
  for (size_t u : {0, 1})
    for (double& x : inputs[u]) x = v(rng);
  const size_t values = whole.entry<vams_core_names>("names")->count;
  CHECK_EQ(values, size_t(2));
  for (const size_t end : {1, 4, 11}) {
    CHECK(d.run("linearize", inputs, d.at->linearize_count, 0, end) ==
          whole.run("linearize", inputs, d.at->linearize_count, 0, end));
    CHECK(d.run("values", inputs, values, 0, end) == whole.run("values", inputs, values, 0, end));
  }
  dlclose(opened);

  // A processor that lacks an instruction is refused, by what it lacks; a feature gives it. Without the options: the device alone.
#ifdef __x86_64__
  CHECK_EQ(make({"--target-cpu=x86-64"}), 1);
  CHECK(err.contains("VA0903") && err.contains("`x86-64`") && err.contains("`fma`"));
  CHECK_EQ(make({"--target-cpu=x86-64,+fma"}), 0);
#else
  CHECK_EQ(make({"--target-cpu=native"}), 0);
#endif
  void* const alone = dlopen(library.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(alone && dlsym(alone, "vera_v15_whole__linearize") && !dlsym(alone, "vera_v15_whole__values") &&
        !dlsym(alone, "vera_v15_whole__say"));
  if (alone) dlclose(alone);
  fs::remove_all(dir);
}

// What LLVM may make of a loop in a text: memset, which the library brings along, and no other function of the C library.
TEST(loops_of_a_core_text_call_memset_alone) {
  auto loop = [](const std::string& name, const std::string& body) {
    return "define void @" + name + R"((ptr noalias %a, ptr noalias %b) {
  br label %l
l:
  %k = phi i64 [ 0, %0 ], [ %m, %l ]
  %m = add nuw nsw i64 %k, 1
  %t = getelementptr inbounds double, ptr %a, i64 %k
)" + body + R"(
  %c = icmp eq i64 %m, 400
  br i1 %c, label %o, label %l
o:
  ret void
}
)";
  };
  const std::string text =
      loop("clears", "  store double 0.0, ptr %t, align 8") +
      loop("copies",
           "  %f = getelementptr inbounds double, ptr %b, i64 %k\n  %v = load double, ptr %f, align 8\n"
           "  store double %v, ptr %t, align 8") +
      loop("shifts",
           "  %f = getelementptr inbounds double, ptr %a, i64 %m\n  %v = load double, ptr %f, align 8\n"
           "  store double %v, ptr %t, align 8");
  std::string error;
  const std::string object = coreObject(text, *resolveTarget(CodegenOptions{}), 2, error);
  CHECK_EQ(error, std::string());
  CHECK(object.contains("memset") && !object.contains("memcpy") && !object.contains("memmove"));
}

// --values of a model that prints: the lines are those of `vera --run`.
TEST(a_core_device_says_what_its_source_prints) {
  Run d("speaks", R"(module speaks(in, out); inout in, out; electrical in, out; integer n; real q;
    analog initial $info("begins with %s", "100%");
    analog begin
      @(cross(V(in) - 1.0)) n = n + 1;
      for (n = n; q < 2.0; q = q + 1.0) $write("%0d;", n + q);
      q = 0.0;
      $strobe("%s: %8.3f and %h of %m", "level", V(in), 255, , n, V(in) > 1.0, "|");
      $strobe("%d|%-d|%b|%o|%5d|%05d|%X", n, n, n, -n, n - 7, n - 7, n + 30);
      if (V(in) > 3.0) $fatal(0, "too much: ", V(in));
      I(out) <+ V(out) - n;
    end endmodule)",
        "", {"--messages"});
  if (!d.at) return;
  CHECK(!d.modelText.contains("core.say"));
  const auto* const all = d.entry<vams_core_messages>("messages");
  auto* const say = d.entry<vams_core_say>("say");
  CHECK_EQ(all->count, 5u);
  d.begin();
  d.fields["$static"] = 0.0;
  // The lines of some points, an element each.
  bool begun = false;
  auto lines = [&](const std::vector<double>& v) {
    std::vector<std::vector<double>> columns{v, std::vector<double>(v.size(), 0.0)};
    for (uint32_t f = 0; f < d.at->field_count; ++f) columns.emplace_back(v.size(), d.fields[d.at->field_names[f]]);
    for (const double s : d.state) columns.emplace_back(v.size(), s);
    std::vector<const double*> in;
    for (const auto& c : columns) in.push_back(c.data());
    const vams_core_chunk chunk{in.data(), nullptr, d.card.data(), 0, v.size(), 1, nullptr, nullptr, nullptr};
    std::vector<double> records(say(&chunk, nullptr, 0), -7.0);
    CHECK_EQ(say(&chunk, records.data(), records.size()), records.size());
    std::string out;
    for (size_t at = 0; at < records.size();) {
      const vams_core_message& m = all->list[static_cast<size_t>(records[at + 1])];
      if (begun && (m.when & VAMS_CORE_ONCE)) {
        at += 2 + m.count;
        continue;
      }
      out += std::format("{}<{}>", records[at], int(m.task)), at += 2;
      std::vector<FormatArg> args;
      for (uint32_t k = 0; k < m.count; ++k, ++at)
        args.push_back(m.kinds[k] ? FormatArg::integer(static_cast<int64_t>(records[at]), m.kinds[k])
                                  : FormatArg::real(records[at]));
      formatString(m.format, args, {.hierName = "top"}, out);
      out += m.task == VAMS_CORE_WRITE ? "" : "\n";
    }
    return out;
  };
  CHECK_EQ(lines({0.5}),
           std::string("0<5>begins with 100%\n0<1>0;0<1>1;0<2>level:    0.500 and 000000ff of top           00|\n"
                       "0<2>          0|0|00000000000000000000000000000000|00000000000|   -7|-0007|0000001E\n"));
  d.accept(0.0, {0.5, 0.0});
  d.fields["$abstime"] = 1.0, begun = true;
  CHECK_EQ(
      lines({0.5, 4.0}),
      std::string(
          "0<1>0;0<1>1;0<2>level:    0.500 and 000000ff of top           00|\n"
          "0<2>          0|0|00000000000000000000000000000000|00000000000|   -7|-0007|0000001E\n"
          "1<1>1;1<1>2;1<2>level:    4.000 and 000000ff of top           11|\n"
          "1<2>          1|1|00000000000000000000000000000001|37777777777|   -6|-0006|0000001F\n1<8>too much: 4\n"));
}

// An iterate that the model takes for no solution: the layout says that there can be one, `linearize` says where.
TEST(a_core_device_rejects_an_iterate) {
  struct Case {
    const char *name, *body;
    int rejects;
  };
  for (const Case& c :
       {Case{"refuses", "if (V(a, c) > 1.0) $discontinuity(-1); I(a, c) <+ V(a, c);", 1},
        {"by_card", "if (n > 0) $discontinuity(-1); I(a, c) <+ V(a, c);", 1},
        {"limits", "I(a, c) <+ 1e-14 * limexp($limit(V(a, c), \"pnjlim\", 0.026, 0.6) / 0.026);", 0},
        {"announces", "if (V(a, c) > 1.0) $discontinuity(0); $discontinuity(1); $discontinuity; I(a, c) <+ V(a, c);",
         0},
        {"never", "if (0) $discontinuity(-1); I(a, c) <+ V(a, c);", 0}}) {
    Core d(c.name, std::string("module ") + c.name +
                       "(a, c); inout a, c; electrical a, c; parameter integer n = 0; analog begin " + c.body +
                       " end endmodule");
    if (!d.at) return;
    d.finish();
    CHECK_EQ(int(d.at->rejects), c.rejects);
    if (std::string_view(c.name) != "refuses") continue;
    std::vector<std::vector<double>> in{
        {0.5, 2.0, 0.5, 0.5, 0.5, 0.5, 0.5}, std::vector<double>(7, 0.0), std::vector<double>(7, 1.0)};
    for (const char* entry : {"linearize", "linearize_static"}) {
      for (size_t e = 0; e < 7; ++e) {  // each alone
        uint32_t flags = 99;
        d.run(entry, in, d.at->linearize_count, e, e + 1, &flags);
        CHECK_EQ(flags, e == 1 ? VAMS_CORE_LIMITED : 0u);
      }
      uint32_t first = 99, rest = 99;  // and in fours
      d.run(entry, in, d.at->linearize_count, 0, 4, &first), d.run(entry, in, d.at->linearize_count, 2, 7, &rest);
      CHECK_EQ(first, VAMS_CORE_LIMITED);
      CHECK_EQ(rest, 0u);
    }
  }
}

// A jump that the model announces: what an event does `jumped` says already, of the rest the compiler says that nobody hears it.
TEST(a_core_device_names_the_jump_that_nobody_hears_of) {
  struct Case {
    const char *name, *body;
    bool lost;
  };
  for (const Case& c : {
           Case{"jumps", "if (V(a, c) > 1.0) $discontinuity(0);", true},
           {"bends", "if (V(a, c) > 1.0) $discontinuity(1);", true},
           {"says_no_degree", "if (V(a, c) > 1.0) $discontinuity;", true},
           {"jumps_behind_an_event", "@(cross(V(a, c) - 1.0, +1)) q = 1.0; if (q > 0.5) $discontinuity(0);", true},
           {"jumps_at_an_event", "@(cross(V(a, c) - 1.0, +1)) begin q = 1.0; $discontinuity(0); end", false},
           {"jumps_at_one_of_two", "@(cross(V(a, c) - 1.0, +1) or timer(1u)) if (q < 0.5) $discontinuity(1);", false},
           {"takes_back", "if (V(a, c) > 1.0) $discontinuity(-1);", false},
           {"never", "if (0) $discontinuity(0);", false},
       }) {
    Run d(c.name, std::string("module ") + c.name + "(a, c); inout a, c; electrical a, c; real q; analog begin " +
                      c.body + " I(a, c) <+ V(a, c); end endmodule");
    if (!d.at) return;
    if (d.messages.contains("VA0913") != c.lost) ut::fail(__FILE__, __LINE__, std::string(c.name) + ": " + d.messages);
    if (!std::string_view(c.name).starts_with("jumps_at")) continue;
    d.begin();
    d.accept(0.0, {0.0, 0.0});
    d.fields["$static"] = 0.0;
    CHECK(!d.accept(0.5e-6, {0.5, 0.0}));
    CHECK(d.accept(0.9e-6, {1.0, 0.0}));
  }
}

// `remembers` beside what the state really does: on every card of two switches the same point with other numbers in the state, NaN among
// them. What the compiler does not see may make the number too high, never too low.
TEST(a_core_device_says_who_reads_its_state) {
  struct Case {
    const char* name;
    std::string body;
    int says, is;
    const char* more = "";
  };
  const std::string open = "m = mode; ", clip = open + "if (m != 0 && m != 1 && m != 2) m = 0; ",
                    set = "if (m == 1) x = V(a, c); else if (m == 2) x = 2.0 * V(a, c); ",
                    read = "if (m != 0) I(a, c) <+ 1e-3 * x; ", charge = "if (m != 0) I(a, c) <+ ddt(1e-12 * x); ";
  for (const Case& c : {
           Case{"clipped", clip + set + read, 1, 1},  // as BSIM4 has it with igcmod
           {"reads_by_the_card", clip + "if (m == 2) x = V(a, c); if (mode == 2) I(a, c) <+ ddt(1e-12 * x);", 1,
            1},  // ... rgatemod
           {"not_clipped", open + set + read, 3, 3},
           {"clipped_above_alone", open + "if (m > 2) m = 0; " + set + read, 3, 3},
           {"read_before", clip + read + set, 3, 3},
           {"in_a_charge", open + set + charge, 2, 2},
           {"chooses",
            open + set + "slope = ddt(1e-12 * V(a, c)); if (m != 0) begin if (x > 0.5) I(a, c) <+ slope; end", 3, 3},
           {"between_two_numbers", "if (mode < 2) x = V(a, c); if (!(mode > 1)) I(a, c) <+ 1e-3 * x;", 1, 1},
           {"past_a_number", "if (mode < 2) x = V(a, c); if (!(mode > 2)) I(a, c) <+ 1e-3 * x;", 3, 3},
           {"by_their_sum", "if (mode + other == 3) x = V(a, c); if (other == 3 - mode) I(a, c) <+ 1e-3 * x;", 3, 1},
           {"only_printed", "if (mode == 1) x = V(a, c); $strobe(\"%g\", x);", 1, 1},
           {"stops", "if (x > 0.5) $fatal(0);", 3, 3},
           {"rounds", "i = 0; while (i < x) i = i - 1;", 3, 3},
           {"no_number", "if (odd < 1) x = V(a, c); if (odd >= 1) x = V(a, c); I(a, c) <+ 1e-3 * x;", 3, 3,
            "parameter integer odd = other % mode;"},
       }) {
    Core d(c.name,
           std::string("module ") + c.name +
               "(a, c); inout a, c; electrical a, c; parameter integer mode = 0; parameter integer other = 3; " +
               c.more + " integer m, i; real x, slope; analog begin I(a, c) <+ 1e-6 * V(a, c); " + c.body +
               " x = 5.0 * V(a, c); end endmodule");
    if (!d.at) return;
    CHECK(d.at->state_count > 0);
    int is = 1;
    for (int mode = -2; mode <= 5; ++mode)
      for (int other = -2; other <= 5; ++other) {
        d.entry<vams_core_initialize>("initialize")(d.card.data());
        d.set("mode", mode), d.set("other", other);
        d.finish();
        std::vector<double> first;
        for (const double content : {0.0, double(NAN), 0.7, -2.0}) {
          std::vector<double> in(d.at->unknown_count, 0.1);
          in[0] = 0.3, in.push_back(1.0);
          in.resize(in.size() + d.at->state_count, content);
          const std::vector<double> out = d.one("linearize", in, d.at->linearize_count);
          if (first.empty()) first = out;
          for (uint32_t k = 0; k < out.size(); ++k)
            if (std::bit_cast<uint64_t>(out[k]) != std::bit_cast<uint64_t>(first[k]))
              is = std::max(is, d.at->outputs[k].plane <= VAMS_CORE_G ? 3 : 2);
        }
      }
    if (int(d.at->remembers) != c.says || is != c.is)
      ut::fail(__FILE__, __LINE__, std::format("{}: says {}, is {}", c.name, int(d.at->remembers), is));
  }
}

// One device with a multiplier beside that many of one: where the model reads the multiplier for nothing but what it shows, they are the same.
TEST(a_core_device_says_whether_it_is_many_side_by_side) {
  struct Case {
    const char *name, *body;
    int copies;
  };
  for (const Case& c : {
           Case{"reads_none", "", 1},
           {"shows", "shown = sqrt(4e-18 / $mfactor); $strobe(\"%g of %g\", shown, $mfactor);", 1},
           {"through_another", "x = 2.0 * $mfactor; shown = x + V(a, c);", 1},
           {"in_a_current", "I(a, c) <+ 1e-12 / $mfactor * V(a, c);", 0},
           {"in_a_shown_current", "shown = 1e-12 / $mfactor; I(a, c) <+ shown * V(a, c);", 0},
           {"in_a_charge", "I(a, c) <+ ddt(1e-12 * sqrt($mfactor) * V(a, c));", 0},
           {"in_noise", "I(a, c) <+ white_noise(1e-20 / $mfactor);", 0},
           {"decides", "if ($mfactor > 1.5) I(a, c) <+ 1.0;", 0},
           {"decides_what_it_shows", "if ($mfactor > 1.5) shown = 1.0;", 0},  // (a branch is not looked behind)
           {"in_its_state", "x = x + $mfactor; shown = x;", 0},
           {"in_its_step", "$bound_step(1n * $mfactor);", 0},
           {"in_a_limit", "I(a, c) <+ 1e-14 * limexp($limit(V(a, c), \"pnjlim\", 0.026, 0.6 / $mfactor) / 0.026);", 0},
           {"as_an_index", "for (i = 0; i < 2; i = i + 1) y[i] = i; i = $mfactor; shown = y[i];", 0},
           {"as_a_reason_to_stop", "if ($mfactor > 3) $fatal(0, \"too many\");", 0},
           {"as_an_error", "if ($mfactor > 3) $error(\"too many\");", 0},
       }) {
    Core d(c.name,
           std::string("module ") + c.name +
               R"((a, c); inout a, c; electrical a, c; (* desc = "shown", units = "V" *) real shown;
    real x; real y[0:1]; integer i;
    analog begin I(a, c) <+ 1e-3 * V(a, c) + ddt(1e-12 * V(a, c)) + white_noise(1e-20, "thermal"); )" +
               c.body + " end endmodule",
           "", {"--values"});
    if (!d.at) return;
    d.finish();
    if (int(d.at->copies) != c.copies) ut::fail(__FILE__, __LINE__, std::string(c.name) + ": copies");
    if (!c.copies) continue;
    for (const auto& [entry, outputs, scaled] :
         {std::tuple{"linearize", d.at->linearize_count, d.at->linearize_count}, {"noise", 2u, 1u}}) {
      const std::vector<double> one = d.one(entry, {0.7, 0.1, 1.0}, outputs),
                                four = d.one(entry, {0.7, 0.1, 4.0}, outputs);
      for (uint32_t k = 0; k < outputs; ++k) CHECK_EQ(four[k], (k < scaled ? 4.0 : 1.0) * one[k]);
    }
    if (std::string_view(c.name) == "shows")  // ... and in `values` it is that of all four
      CHECK(d.one("values", {0.7, 0.1, 1.0}, 1)[0] == 2e-9 && d.one("values", {0.7, 0.1, 4.0}, 1)[0] == 1e-9);
  }
}

TEST(a_core_device_gives_a_table_of_noise) {
  for (const bool log : {false, true}) {
    const std::string name = log ? "tabled_log" : "tabled_lin";
    Core d(name,
           "module " + name + R"((p, n); inout p, n; electrical p, n; parameter real top = 1e3; parameter real s = 2.0;
    analog begin
      I(p, n) <+ V(p, n) + white_noise(1e-20, "thermal");
      I(p, n) <+ s * )" +
               (log ? "noise_table_log" : "noise_table") + R"(('{top, 1e-22, 1, 1e-20, 10, 4e-21 * top / 1e3}, "trap");
    end endmodule)");
    if (!d.at) return;
    d.finish();
    CHECK_EQ(int(d.at->omitted_count), 0);
    CHECK_EQ(int(d.at->generator_count), 2);
    CHECK_EQ(int(d.at->generators[1].kind), int(log ? VAMS_CORE_TABLE_LOG : VAMS_CORE_TABLE));
    CHECK_EQ(std::string(d.at->generators[1].name), std::string("trap"));
    CHECK(near(d.one("noise", {0.0, 0.0, 3.0}, 4)[1], 12.0));  // three devices, the factor squared
    auto* const knots = d.entry<vams_core_noise_knots>("noise_knots");
    CHECK_EQ(knots(d.card.data(), 0, nullptr), 0u);
    CHECK_EQ(knots(d.card.data(), 1, nullptr), 3u);
    std::vector<double> pairs(6);
    d.entry<vams_core_set>("set")(d.card.data(), "top", 3, 2e3);
    d.finish();
    knots(d.card.data(), 1, pairs.data());
    CHECK(pairs == (std::vector<double>{1, 1e-20, 10, 4e-21 * 2e3 / 1e3, 2e3, 1e-22}));
  }
}

// idt is an unknown y: at rest y - ic in its row, else minus what is integrated; its charge is y in both, so that the first step of a
// transient starts from it. Without an initial condition the simulator has nothing to say.
TEST(a_core_device_integrates_by_an_unknown) {
  for (const bool condition : {true, false}) {
    const std::string name = condition ? "sum_ic" : "sum";
    Core d(name, "module " + name +
                     "(a, c); inout a, c; electrical a, c; parameter real start = 0.25; analog I(a, c) <+ 1e-3 * "
                     "idt(4.0 * V(a, c)" +
                     (condition ? ", start" : "") + "); endmodule");
    if (!d.at) return;
    d.finish();
    CHECK_EQ(int(d.at->unknown_count), 3);
    CHECK_EQ(int(d.at->field_count), condition ? 2 : 1);
    if (condition) {
      CHECK(std::string(d.at->field_names[1]) == "$static" && d.at->field_defaults[1] == 1.0);
    }
    for (const bool still : {true, false}) {
      std::vector<double> in{0.5, 0.0, 0.7, 1.0};  // a, c, y, one device
      if (condition) in.push_back(still);
      const std::vector<double> out = d.one("linearize", in, d.at->linearize_count);
      double row = NAN, flow = NAN, charge = NAN, by_y = 0.0, by_a = 0.0;
      for (uint32_t k = 0; k < d.at->linearize_count; ++k) {
        const auto [plane, r, column] = d.at->outputs[k];
        if (plane == 0 && r == 2) row = out[k];
        if (plane == 0 && r == 0) flow = out[k];
        if (plane == 1 && r == 2 && column == 2) by_y = out[k];
        if (plane == 1 && r == 2 && column == 0) by_a = out[k];
        if (plane == 2) charge = out[k];
      }
      const bool held = condition && still;
      CHECK(near(row, held ? 0.7 - 0.25 : -2.0));
      CHECK(near(flow, 0.7e-3));
      CHECK(near(charge, 0.7));
      CHECK(near(by_y, held ? 1.0 : 0.0));
      CHECK(near(by_a, held ? 0.0 : -4.0));
    }
  }
}

// With a reset the unknown goes on all the same, and the integral counts from the last accepted point at which the reset held.
TEST(a_core_device_integrates_from_its_reset_on) {
  Run d("restarted",
        "module restarted(i, r, o); inout i, r, o; electrical i, r, o; analog I(o) <+ V(o) - idt(V(i), 0.25, V(r) > "
        "0.5); endmodule");
  if (!d.at) return;
  d.begin();
  CHECK_EQ(int(d.at->unknown_count), 4);
  CHECK_EQ(int(d.at->remembers), 3);
  uint32_t row = 0, flow = 0;
  for (uint32_t k = 0; k < d.at->linearize_count; ++k)
    if (d.at->outputs[k].plane == VAMS_CORE_F) (d.at->outputs[k].row == 3 ? row : flow) = k;
  double z = 0.25;
  CHECK(near(-d.current(0.0, {1.0, 0.0, 0.0, z}, flow), 0.25));
  CHECK_EQ(d.current(0.0, {1.0, 0.0, 0.0, z}, row), 0.0);
  d.accept(0.0, {1.0, 0.0, 0.0, z});
  d.fields["$static"] = 0.0;
  for (int k = 1; k <= 95; ++k) {
    const double t = 0.01 * k, reset = k > 50 && k <= 70;
    CHECK_EQ(d.current(t, {1.0, reset, 0.0, z}, row), -1.0);
    const std::vector<double> x{1.0, reset, 0.0, z += 0.01};
    CHECK(near(-d.current(t, x, flow), 0.25 + 0.01 * (k - (k > 70 ? 70 : k > 50 ? k : 0))));
    d.accept(t, x);
  }
}

// A Laplace filter is nets of its own: at rest a low pass gives what it gets.
TEST(a_core_device_filters_by_nets) {
  Core d("low",
         "module low(a, c); inout a, c; electrical a, c; analog I(a, c) <+ 1e-3 * laplace_nd(V(a, c), '{2.0}, '{1.0, "
         "1e-9}); endmodule");
  if (!d.at) return;
  d.finish();
  CHECK_EQ(int(d.at->unknown_count), 3);
  const std::vector<double> out =
      d.one("linearize", {0.5, 0.0, 0.5, 1.0}, d.at->linearize_count);  // the net at its input
  for (uint32_t k = 0; k < d.at->linearize_count; ++k)
    if (const auto [plane, r, column] = d.at->outputs[k]; plane == 0) {
      CHECK(near(out[k], r == 0 ? 1e-3 : r == 1 ? -1e-3 : 0.0));
    }
}

// Two cards are one by their values, whichever of them were given, and where the model asks that, by what it makes of it.
TEST(two_core_cards_are_one_by_what_they_are) {
  for (const auto& [name, use, one] :
       {std::tuple<std::string, std::string, bool>{"plain", "p", true},
        {"asks", "($param_given(p) ? 100.0 : 1.0) * p", false},
        {"asks_alike", "($param_given(p) ? p : 4.0)", true},
        {"noise_asks", "p; I(a, c) <+ white_noise($param_given(p) ? 1.0 : 2.0)", false}}) {
    Core d(name, "module " + name +
                     "(a, c); inout a, c; electrical a, c; parameter real p = 4.0; analog begin I(a, c) <+ V(a, c) * " +
                     use + "; end endmodule");
    if (!d.at) return;
    auto same = [&](const std::vector<double>& a, const std::vector<double>& b) {
      return d.entry<bool(const double*, const double*)>("same")(a.data(), b.data());
    };
    d.finish();
    const std::vector<double> left = d.card;
    d.set("p", 4.0), d.finish();
    CHECK_EQ(same(left, d.card), one);
    d.set("p", 5.0), d.finish();
    CHECK(!same(left, d.card));
    CHECK(same(d.card, d.card));
  }
}

// The generators stand in the order of the source: those of one name are told apart by it.
TEST(a_core_device_has_its_noise_in_the_order_of_the_source) {
  Core d("order", R"(module order(a, b, c); inout a, b, c; electrical a, b, c; parameter integer sel = 1;
    analog begin
      I(b, c) <+ 1e-3 * V(b, c) + white_noise(1.0, "r");
      if (sel) I(a, c) <+ white_noise(2.0, "r"); else I(a, b) <+ white_noise(3.0, "r");
      I(a, b) <+ white_noise(4.0, "r");
      I(a, c) <+ 1e-3 * V(a, c) + white_noise(5.0, "r");
    end endmodule)");
  if (!d.at) return;
  d.finish();
  const uint32_t n = d.at->generator_count;
  CHECK_EQ(n, 5u);
  const std::vector<double> density = d.one("noise", {0.0, 0.0, 0.0, 1.0}, 2 * n);
  const double expected[] = {1.0, 2.0, 0.0, 4.0, 5.0};
  for (uint32_t k = 0; k < std::min(n, 5u); ++k) CHECK_EQ(density[k], expected[k]);
}

// A card that the model stops at by itself is refused by `finish`, also where a loop finds it out, and no evaluation asks again. What a
// voltage or the state decides an evaluation says.
TEST(a_core_device_stops_where_the_card_or_the_point_does) {
  Core d(
      "stops",
      R"(module stops(a, c); inout a, c; electrical a, c; parameter real x = 2.0; parameter integer watch = 0; real r, sum, last; integer k;
    analog begin
      r = 1.0; k = 0;
      while (abs(r * r - x) > 1e-9 && k < 50) begin r = 0.5 * (r + x / r); k = k + 1; end
      if (r > 3.0) $fatal(0, "the root is too large");
      if (V(a, c) > 5.0) $fatal(0, "burnt");
      last = V(a, c);
      if (watch && $prev(last) > 1.0) $fatal(0, "it was above 1 V");
      I(a, c) <+ r * V(a, c);
    end endmodule)");
  if (!d.at) return;
  auto flags = [&](double v, double before) {
    uint32_t said = 99;
    std::vector<double> in{v, 0.0, 1.0};
    in.insert(in.end(), d.at->state_count, before);
    const double i = d.one("linearize", in, d.at->linearize_count, &said)[0];
    if (said == 0) CHECK(std::fabs(i - std::sqrt(2.0) * v) < 1e-8);
    return said;
  };
  d.finish();
  CHECK_EQ(flags(1.0, 9.0), 0u);
  CHECK_EQ(flags(6.0, 0.0) & 2u, 2u);
  d.set("watch", 1), d.finish();
  CHECK_EQ(flags(0.5, 0.0), 0u);
  CHECK_EQ(flags(0.5, 2.0) & 2u, 2u);
  d.set("x", 16.0);
  CHECK_EQ(int(d.entry<vams_core_finish>("finish")(d.card.data())), 4);
}

// The functions of a device on a processor branch where most arguments go one way: they have the library's bits at the ends as well.
TEST(a_core_device_computes_as_the_library_does) {
  const std::pair<const char*, double (*)(double, double)> functions[] = {{"exp(V(a))",
                                                                           [](double x, double) {
                                                                             return vams_gm_exp(x);
                                                                           }},
                                                                          {"ln(V(a))",
                                                                           [](double x, double) {
                                                                             return vams_gm_log(x);
                                                                           }},
                                                                          {"log(V(a))",
                                                                           [](double x, double) {
                                                                             return vams_gm_log10(x);
                                                                           }},
                                                                          {"pow(V(a), V(b))",
                                                                           [](double x, double y) {
                                                                             return vams_gm_pow(x, y);
                                                                           }},
                                                                          {"(V(a) % V(b))", [](double x, double y) {
                                                                             return vams_gm_fmod(x, y);
                                                                           }}};
  std::string body;
  for (const auto& [text, function] : functions) body += std::format("k = k + 1; if (which == k) y = {};\n", text);
  Core d("works",
         "module works(a, b, c); inout a, b, c; electrical a, b, c; parameter integer which = 1; real y; integer k;\n"
         "analog begin k = 0; y = 0.0;\n" +
             body + "I(c) <+ y; end endmodule");
  if (!d.at) return;
  std::vector<double> values{0.0,      -0.0,      1.0,         -1.0,   2.0,    -2.0,
                             0.5,      3.0,       -3.0,        5e-324, 1e-310, 2.2250738585072014e-308,
                             1e308,    -1e308,    0x1p52,      0x1p53, 0x1p65, 0x1p70,
                             708.0,    709.78,    709.79,      -745.2, -708.5, 1e-9,
                             HUGE_VAL, -HUGE_VAL, std::nan("")};
  std::mt19937_64 rng(3);
  for (int k = 0; k < 60; ++k)
    values.push_back(std::exp(std::uniform_real_distribution(-20.0, 20.0)(rng)) * (k % 4 ? 1 : -1));
  for (size_t which = 0; which < std::size(functions); ++which) {
    d.set("which", static_cast<double>(which + 1)), d.finish();
    std::vector<std::vector<double>> in(4);
    for (double x : values)
      for (double y : values) in[0].push_back(x), in[1].push_back(y), in[2].push_back(0.0), in[3].push_back(1.0);
    size_t at = 0;
    while (at < d.at->linearize_count && d.at->outputs[at].plane != VAMS_CORE_F) ++at;
    const std::vector<double> out = d.run("linearize", in, d.at->linearize_count, 0, in[0].size())[at];
    size_t wrong = 0;
    for (size_t e = 0; e < out.size(); ++e) {
      const double right = functions[which].second(in[0][e], in[1][e]);
      if (std::isnan(right) ? std::isnan(out[e]) : out[e] == right) continue;
      if (wrong++ < 3)
        ut::fail(__FILE__, __LINE__,
                 std::format("{} at {}, {}: {} for {}", functions[which].first, in[0][e], in[1][e], out[e], right));
    }
  }
}

// Integers that follow a voltage are kept as such: they wrap at 32 bits, and an index outside an array reads nothing.
TEST(a_core_device_counts_with_integers) {
  Core d(
      "counts",
      R"(module counts(a, c); inout a, c; electrical a, c; parameter integer most = 2147483647; parameter integer wide = 65537;
    integer k, s, j, t[0:3]; real sum;
    analog begin
      if (V(a, c) > 0.5) k = most; else k = wide;
      s = 0;
      for (j = 0; j < 4; j = j + 1) t[j] = k + j;
      for (j = k; j != k + 3; j = j + 1) s = s + 1;
      sum = 1e-3 * (k + 1) + 1e-6 * (k * k) + 1e-9 * (-k - 3) + s;
      if (k + 1 < k) sum = sum + 0.5;
      sum = sum + 1e-2 * t[k - most + 2] + t[k - most - 1] / 8;
      I(a, c) <+ sum;
    end endmodule)");
  if (!d.at) return;
  d.finish();
  auto expected = [](int32_t k) {
    auto wrap = [](int64_t v) {
      return static_cast<double>(static_cast<int32_t>(static_cast<uint32_t>(v)));
    };
    const int64_t at = static_cast<int32_t>(static_cast<uint32_t>(int64_t(k) - 2147483647 + 2));
    const double cell = at >= 0 && at < 4 ? wrap(int64_t(k) + at) : 0.0;
    return 1e-3 * wrap(int64_t(k) + 1) + 1e-6 * wrap(int64_t(k) * k) + 1e-9 * wrap(-int64_t(k) - 3) + 3.0 +
           (wrap(int64_t(k) + 1) < k ? 0.5 : 0.0) + 1e-2 * cell;
  };
  CHECK(near(d.one("linearize", {1.0, 0.0, 1.0}, d.at->linearize_count)[0], expected(2147483647)));
  CHECK(near(d.one("linearize", {0.0, 0.0, 1.0}, d.at->linearize_count)[0], expected(65537)));
}

// A $simparam without a default is an error where the simulator says nothing: `finish` refuses the card where the card alone decides
// that it is read, an evaluation says so where a voltage does.
TEST(a_core_device_wants_the_numbers_it_has_no_default_for) {
  Core d(
      "wants",
      R"(module wants(a, c); inout a, c; electrical a, c; parameter integer deep = 0; parameter integer far = 0; real g;
    analog begin
      g = exp($simparam("tnom") / 100.0);
      if (deep) g = g * exp($simparam("depth"));
      if (far && V(a, c) > 2.0) g = $simparam("distance");
      I(a, c) <+ g * V(a, c);
    end endmodule)");
  if (!d.at) return;
  auto refused = [&] {
    return int(d.entry<vams_core_finish>("finish")(d.card.data()));
  };
  auto tell = [&](const char* name, double v) {
    CHECK_EQ(int(d.entry<vams_core_set>("set_simparam")(d.card.data(), name, std::strlen(name), v)), 0);
  };
  auto at = [&](double v, uint32_t* flags) {
    d.entry<vams_core_prepare>("prepare")(d.card.data());
    return d.one("linearize", {v, 0.0, 1.0}, d.at->linearize_count, flags)[0];
  };
  uint32_t flags = 9;
  CHECK_EQ(refused(), 0);
  CHECK(near(at(3.0, &flags), 3.0 * std::exp(0.27)));
  CHECK_EQ(flags, 0u);
  d.set("deep", 1);
  CHECK_EQ(refused(), 4);
  tell("depth", 0.5);
  CHECK_EQ(refused(), 0);
  CHECK(near(at(3.0, &flags), 3.0 * std::exp(0.77)));
  CHECK_EQ(flags, 0u);
  d.set("far", 1);
  CHECK_EQ(refused(), 0);
  at(1.0, &flags);
  CHECK_EQ(flags, 0u);
  at(3.0, &flags);
  CHECK_EQ(flags & 2u, 2u);
  tell("distance", 0.25);
  CHECK_EQ(refused(), 0);
  CHECK(near(at(3.0, &flags), 0.75));
  CHECK_EQ(flags, 0u);
}

// `finish` leaves the words behind the card alone: a card that kernels alone read does not have them.
TEST(a_core_device_finishes_a_card_without_the_words_of_prepare) {
  Core d("two", R"(module two(a, c); inout a, c; electrical a, c; parameter real r = 4.0 from (0:inf); parameter integer bad = 0;
    analog begin
      if (bad) $fatal(1, "no such card");
      I(a, c) <+ exp(-r) * sqrt(r) * tanh(V(a, c) / r) + white_noise(exp(-r), "n");
    end endmodule)");
  if (!d.at) return;
  CHECK(d.at->prepared_words > d.at->word_count + 1);
  std::fill(d.card.begin() + d.at->word_count, d.card.end(), -7.0);
  CHECK_EQ(int(d.entry<vams_core_finish>("finish")(d.card.data())), 0);
  const std::vector<double> noise = d.one("noise", {0.5, 0.0, 1.0}, 2);
  CHECK(near(noise[0], std::exp(-4.0)));
  for (size_t k = d.at->word_count; k < d.card.size(); ++k) CHECK_EQ(d.card[k], -7.0);
  d.finish();
  CHECK_EQ(d.card[d.at->word_count], -7.0);  // (the caller's, also after `prepare`)
  d.set("bad", 1);
  CHECK(d.entry<vams_core_finish>("finish")(d.card.data()) != 0);
}

// The elements of a parameter array are set one by one, by either name; the time is a field of its own.
TEST(a_core_device_takes_the_elements_of_an_array_and_the_time) {
  Core d("tape", R"(module tape(a, c); inout a, c; electrical a, c;
    parameter integer n = 0 from [0:3]; parameter real c0[1:3] = '{1.0, 2.0, 3.0}; parameter integer pick[0:2] = '{0, 0, 0};
    real sum; integer k;
    analog begin
      sum = 0.0;
      for (k = 0; k < n; k = k + 1) sum = sum + c0[pick[k] + 1] * pow(10.0, k);
      I(a, c) <+ sum * V(a, c) + $abstime;
    end endmodule)");
  if (!d.at) return;
  CHECK_EQ(int(d.at->field_count), 2);
  CHECK_EQ(std::string(d.at->field_names[1]), std::string("$abstime"));
  d.set("n", 3), d.set("C0[2]", 5.0), d.set("pickZ5b1Z5d", 1), d.set("pick[2]", 2);
  d.finish();
  const std::vector<double> out = d.one("linearize", {2.0, 0.0, 1.0, 0.25}, d.at->linearize_count);
  CHECK(near(out[0], 2.0 * (1.0 + 50.0 + 300.0) + 0.25));
}

// ---- kernels by shape ---------------------------------------------------------------------------
// A transistor with what a straight line has to get right: ends that swap, regions with a root, a logarithm and powers in their
// arms, a root that two regions compute, a loop, a resistance that the card shorts, a junction under $limit, the slope of a
// charge, a value kept.
const std::string kTransistor = R"(module mos(d, g, s, b); inout d, g, s, b; electrical d, g, s, b, di;
  parameter real vt0 = 0.4; parameter real kp = 1e-3; parameter real n = 1.4 from [1:inf); parameter real alpha = 1.7;
  parameter real mj = 0.4; parameter real pj = 0.8; parameter real cj = 1e-13; parameter real is = 1e-15; parameter real rd = 0.0;
  parameter real lam = 0.05; parameter integer parts = 3 from [1:8]; parameter integer type = 1 from [-1:1];
  parameter real w = 1.0; parameter integer how = 0; parameter real len = 1.0; parameter real flat = 1.0;
  parameter real early = 0.0; parameter real xa = 1.3; parameter real xb = 1.3;
  real vds, vgs, vgt, vsat, id, ut, turn, vj, qj, sum, cgs, held, wide, scale, dull, back; integer k;
  analog begin
    // Numbers of the card, chosen by the card: no decision of the shape.
    if ($param_given(w)) wide = w; else wide = 1.0 + 0.1 * how;
    case (how)
      0: scale = 1.0;
      1: scale = 1.0 / len;
      default: begin
        if (len > 2.0) scale = ln(len);
        else begin scale = exp(-len); if (scale < 0.2) scale = 0.2; end
        if (len > 100.0) $fatal(0, "too long");
      end
    endcase
    wide = wide * scale;
    dull = flat * (1.0 + V(g, s) * V(g, s));
    I(g, s) <+ 1e-12 * wide * V(g, s) / (dull * dull);
    // A number that the card chooses, 0 on the shape's cards, times a voltage: another card has it.
    if (early > 0.0) back = 1.0 / early; else back = 0.0;
    I(d, g) <+ 1e-6 * back * V(d, g) + 1e-9 * 0.5 * (1.0 + xa / xb) * V(d, g);
    ut = $vt; turn = 1.0;
    vds = type * V(di, s); vgs = type * V(g, s);
    if (vds < 0.0) begin turn = -1.0; vgs = vgs - vds; vds = -vds; end
    vgt = vgs - vt0;
    if (vgt > 0.0 && vds > 0.0) begin
      vsat = sqrt(vgt) * pow(vgt, alpha - 1.0) / (1.0 + lam);
      if (vds < vsat) id = wide * kp * vgt * (2.0 - vds / vsat) * vds / vsat;
      else id = wide * kp * vgt * (1.0 + lam * ln(1.0 + (vds - vsat) / vsat));
    end else id = kp * ut * exp(vgt / (n * ut)) * (1.0 - exp(-vds / ut));
    sum = 0.0;
    for (k = 1; k <= parts; k = k + 1) sum = sum + tanh(vgs * k) / k;
    I(di, s) <+ type * turn * id;
    I(d, g) <+ 1e-9 * sum;
    // One root in two places, of a negative number where neither is.
    if (vgs > 0.4 && vds > 0.4) I(di, s) <+ 1e-6 * sqrt(vds * vgs - 0.1);
    if (vgs > 1.0 && vds > 0.2) I(di, s) <+ 1e-6 * sqrt(vds * vgs - 0.1) * vgs;
    vj = $limit(V(b, di), "pnjlim", ut, ut * ln(ut / (sqrt(2.0) * is)));
    I(b, di) <+ is * (limexp(vj / ut) - 1.0) + 1e-12 * V(b, di);
    if (vj < 0.5 * pj) qj = cj * pj / (1.0 - mj) * (1.0 - pow(1.0 - vj / pj, 1.0 - mj));
    else qj = cj * pj / (1.0 - mj) * (1.0 - pow(0.5, 1.0 - mj)) + cj * pow(0.5, -mj) * (vj - 0.5 * pj);
    I(b, di) <+ ddt(qj);
    cgs = 1e-14 * (1.0 + ddx(id, V(g)));
    held = 0.5 * $prev(cgs) + 0.5 * cgs;
    I(g, s) <+ ddt(held * V(g, s)); I(g, di) <+ ddt(1e-16 * V(g, s));
    if (rd > 0.0) I(d, di) <+ V(d, di) / rd; else V(d, di) <+ 0.0;
  end endmodule)";
const std::string kTransistorShape = R"(model mos
kernel mos_n
reference s
flags

card
temperature 300.15
p type 1
p kp 0.002

card
temperature 350
p kp 0.001
p vt0 0.35
p alpha 1.5
)";

// Every output of the kernel beside the model's, by the kernel's unknowns: d, g, s, b, for di is d on these cards.
struct Planes {
  double f[4] = {}, q[4] = {}, g[4][4] = {}, c[4][4] = {};
};
Planes planesOf(const vams_core_layout& at, const std::vector<std::vector<double>>& out, size_t e) {
  Planes p;
  auto place = [](uint8_t u) { return u == 4 ? 0 : u; };
  for (uint32_t k = 0; k < at.linearize_count; ++k) {
    const auto [plane, row, column] = at.outputs[k];
    if (plane == 0) p.f[place(row)] += out[k][e];
    if (plane == 1) p.g[place(row)][place(column)] += out[k][e];
    for (uint32_t s = 0; plane > 1 && s < at.q_stamp_count; ++s)
      if (const auto& to = at.q_stamps[s]; to.site == row)
        (plane == 2 ? p.q[place(to.row)] : p.c[place(to.row)][place(column)]) += to.minus ? -out[k][e] : out[k][e];
  }
  if (at.reference == 255) return p;
  for (uint8_t r = at.reference, i = 0; i < 4; ++i)
    for (uint8_t j = 0; j < 4; ++j)
      if (i != r && j != r) p.g[i][r] -= p.g[i][j], p.c[i][r] -= p.c[i][j];
  for (uint8_t r = at.reference, i = 0; i < 4; ++i) {
    if (i == r) continue;
    p.f[r] -= p.f[i], p.c[r][r] -= p.c[i][r];  // (the stamps have put the other partials of the charges there)
    for (uint8_t j = 0; j < 4; ++j) p.g[r][j] -= p.g[i][j];
  }
  return p;
}

TEST(a_kernel_by_shape_is_its_model) {
  Core m("mos", kTransistor, kTransistorShape);
  if (!m.at) return;
  Core k = m;
  k.name = "mos_n", k.at = m.entry<const vams_core_layout>("layout");
  k.at = k.entry<const vams_core_layout>("layout");
  if (!k.at) return ut::fail(__FILE__, __LINE__, "no kernel");
  CHECK_EQ(int(k.at->unknown_count), 4);
  CHECK_EQ(int(k.at->reference), 2);
  CHECK_EQ(int(m.at->return_row), 4);
  CHECK_EQ(int(k.at->return_row), 0);  // the card has `di` at the drain
  CHECK_EQ(int(k.at->state_count), 1);
  const size_t words = m.at->word_count;
  auto admit = [&] {
    k.card.assign(m.card.begin(), m.card.begin() + static_cast<std::ptrdiff_t>(words));
    k.card.resize(words + 1 + k.at->word_count);
    return k.entry<vams_core_admit>("admit")(k.card.data(), k.card.data() + words + 1);
  };
  CHECK_EQ(int(k.entry<vams_core_example>("example")(m.card.data())), 0);
  m.entry<vams_core_prepare>("prepare")(m.card.data());
  CHECK(admit());

  std::mt19937_64 rng(7);
  constexpr size_t n = 203;
  const double ties[] = {0.0, 0.35, 0.7, 1.2};
  auto compare = [&](const char* card) {
    std::vector<std::vector<double>> x(4, std::vector<double>(n)), in;
    for (auto& column : x)
      for (size_t e = 0; e < n; ++e) column[e] = e % 2 ? ties[rng() % 4] : std::uniform_real_distribution(-1.5, 1.5)(rng);
    const std::vector<double> times(n, 2.0), before(n, 1.5e-14);
    const auto whole = m.run("linearize", {x[0], x[1], x[2], x[3], x[0], times, before}, m.at->linearize_count, 0, n);
    in = {x[0], x[1], x[2], x[3], times, before};
    const auto ours = k.run("linearize", in, k.at->linearize_count, 0, n);
    for (size_t e = 0; e < n; ++e) {
      const Planes a = planesOf(*k.at, ours, e), b = planesOf(*m.at, whole, e);
      double most[4] = {};
      for (int i = 0; i < 4; ++i) {
        most[0] = std::max(most[0], std::fabs(b.f[i])), most[1] = std::max(most[1], std::fabs(b.q[i]));
        for (int j = 0; j < 4; ++j)
          most[2] = std::max(most[2], std::fabs(b.g[i][j])), most[3] = std::max(most[3], std::fabs(b.c[i][j]));
      }
      for (int i = 0; i < 4; ++i) {
        const auto is = [&](double p, double q, double size) { return std::fabs(p - q) <= 1e-12 * size + 1e-25; };
        bool same = is(a.f[i], b.f[i], most[0]) && is(a.q[i], b.q[i], most[1]);
        for (int j = 0; j < 4; ++j) same = same && is(a.g[i][j], b.g[i][j], most[2]) && is(a.c[i][j], b.c[i][j], most[3]);
        if (!same)
          return ut::fail(__FILE__, __LINE__, std::format("{}: row {} at {} {} {} {}", card, i, x[0][e], x[1][e], x[2][e], x[3][e]));
      }
    }
    // Any width, and a card a lane, have the bits of one element alone.
    std::vector<double> lanes(4 * size_t(k.at->word_count) + 4);
    double* mixed = lanes.data() + (32 - reinterpret_cast<uintptr_t>(lanes.data()) % 32) % 32 / 8;
    for (size_t w = 0; w < 4 * size_t(k.at->word_count); ++w) mixed[w] = k.card[words + 1 + w / 4];
    for (const uint32_t width : {2u, 4u, 8u, 0u}) {
      std::vector<std::vector<double>> to(k.at->linearize_count, std::vector<double>(n, -7.0));
      std::vector<const double*> from;
      std::vector<double*> out;
      for (const auto& c : in) from.push_back(c.data());
      for (auto& c : to) out.push_back(c.data());
      const size_t first = 3, end = width ? n - 2 : 6;
      const vams_core_chunk chunk{from.data(), out.data(), k.card.data(), first, end, width ? width : 4, nullptr, nullptr, width ? nullptr : mixed};
      CHECK_EQ(k.entry<vams_core_evaluate>("linearize")(&chunk), 0u);
      for (size_t c = 0; c < to.size(); ++c)
        for (size_t e = 0; e < n; ++e)
          CHECK_EQ(std::bit_cast<uint64_t>(to[c][e]), std::bit_cast<uint64_t>(e < first || e >= end ? -7.0 : ours[c][e]));
    }
    // The state after a point, and the limited junction.
    const auto after = m.run("accept", {x[0], x[1], x[2], x[3], x[0], times, before}, 1, 0, n), own = k.run("accept", in, 1, 0, n);
    const auto limited = m.run("limit", {x[0], x[1], x[2], x[3], x[0], x[1], x[2], x[3], x[0], x[1], times}, 5, 0, n);
    size_t moves = 0;
    const auto kept = k.run("limit", {x[0], x[1], x[2], x[3], x[1], x[2], x[3], x[0], times}, 4, 0, n);
    for (size_t e = 0; e < n; ++e) {
      CHECK(std::fabs(after[0][e] - own[0][e]) <= 1e-12 * std::fabs(after[0][e]));
      for (int u = 0; u < 4; ++u) CHECK(near(u ? limited[u][e] : limited[4][e], kept[u][e]));  // di moves, and d is with it
      moves += limited[4][e] != x[0][e];
    }
    CHECK(moves > 10);
  };
  compare("the shape's card");
  auto card = [&](std::vector<std::pair<const char*, double>> settings) {
    m.entry<vams_core_initialize>("initialize")(m.card.data());
    for (const auto& [name, v] : settings) m.set(name, v);
    m.finish();
    return admit();
  };
  CHECK(card({{"kp", 5e-3}, {"cj", 3e-13}, {"alpha", 1.9}, {"n", 2.0}}));
  compare("a card with other numbers");
  // Nobody is told of an output that is no number, so a potential that is none has to show in every current, where an exponential that
  // ends at some number would hide it.
  for (const double none : {std::nan(""), HUGE_VAL, -HUGE_VAL})
    for (size_t u = 0; u < 4; ++u)
      for (const uint32_t width : {1u, 4u, 8u}) {
        std::vector<std::vector<double>> in(6, std::vector<double>(8, 0.6)),
            to(k.at->linearize_count, std::vector<double>(8, 0.0));
        in[u][5] = none;
        std::vector<const double*> from;
        std::vector<double*> out;
        for (const auto& c : in) from.push_back(c.data());
        for (auto& c : to) out.push_back(c.data());
        const vams_core_chunk chunk{from.data(), out.data(), k.card.data(), 0, 8, width, nullptr, nullptr, nullptr};
        for (const char* entry : {"linearize", "linearize_static"}) {
          CHECK_EQ(k.entry<vams_core_evaluate>(entry)(&chunk), 0u);
          for (size_t c = 0; c < to.size(); ++c)
            for (size_t e = 0; e < 8 && k.at->outputs[c].plane == VAMS_CORE_F; ++e)
              CHECK(std::isfinite(to[c][e]) == (e != 5));
        }
      }
  CHECK(card({{"mj", 0.0}}) == false);     // no card of the shape has a whole exponent
  CHECK(card({{"rd", 10.0}}) == false);    // an unknown more
  CHECK(card({{"parts", 4.0}}) == false);  // a turn of the loop more
  CHECK(card({{"type", -1.0}}));           // a number like others, without `units`
  compare("the other type");
  CHECK(card({{"w", 3.0}}));
  compare("a parameter that is given");
  CHECK(card({{"how", 1.0}, {"len", 0.3}}));
  compare("another case of the set-up");
  for (const double len : {0.5, 1.9, 7.0}) {
    CHECK(card({{"how", 2.0}, {"len", len}}));
    compare("a case with choices in it");
  }
  CHECK(card({{"early", 40.0}}));
  compare("a number that the shape's cards have at 0");
  CHECK(card({{"how", 1.0}, {"len", 0.0}}) == false);  // a number of the card that is none
  CHECK(card({{"flat", 1e-200}}) == false);            // no number at any point
}

// A window of steps, on the host: each instance and step limited from its last point, evaluated, carried back to the iterate. The images for
// graphics cards do the same, bit for bit.
TEST(a_kernel_by_shape_does_a_window_of_steps) {
  const std::string text = std::regex_replace(kTransistor, std::regex("held = [^;]*;"), "held = cgs;");
  Core m("mos", text, kTransistorShape, {}, true);
  if (!m.at) return;
  Core k = m;
  k.name = "mos_n", k.at = k.entry<const vams_core_layout>("layout");
  const vams_core_layout& at = *k.at;
  CHECK_EQ(int(at.state_count), 0);
  const size_t words = m.at->word_count;
  CHECK_EQ(int(k.entry<vams_core_example>("example")(k.card.data())), 0);
  k.card.resize(words + 1 + at.word_count);
  CHECK(k.entry<vams_core_admit>("admit")(k.card.data(), k.card.data() + words + 1));

  constexpr uint32_t kInstances = 5, kLanes = 3, kLive = 2, kSlots = 4, kNets = 6, kFirst = 2;
  std::mt19937_64 rng(3);
  auto volts = [&](size_t n) {
    std::vector<double> v(n);
    for (double& x : v) x = std::uniform_real_distribution(-2.0, 2.0)(rng);
    return v;
  };
  std::vector<double> x = volts(size_t(kNets) * kSlots), last = volts(size_t(kFirst + 4 * kInstances) * kSlots), multiplier{1, 2, 3, 1, 2};
  const std::vector<double> before = last;
  const std::vector<uint32_t> slot{3, 0, 1}, seed{VAMS_CORE_NO_SEED, 2, VAMS_CORE_NO_SEED}, card(kInstances, 0);
  std::vector<uint32_t> rows(kFirst + 4 * kInstances), limited(kLanes, 0);
  for (uint32_t& r : rows) r = static_cast<uint32_t>(rng() % kNets);
  const uint32_t outputs = at.linearize_count;
  std::vector<double> cells(size_t(outputs) * kInstances * kLanes, -7.0);
  std::vector<float> partials(size_t(outputs) * kInstances * kLanes, -7.0f);
  std::vector<std::vector<std::vector<double>>> results;
  vams_core_window_args args{x.data(),
                             last.data(),
                             slot.data(),
                             seed.data(),
                             limited.data(),
                             cells.data(),
                             partials.data(),
                             rows.data(),
                             multiplier.data(),
                             card.data(),
                             k.card.data() + words + 1,
                             kFirst,
                             0,
                             0,
                             kInstances,
                             kLanes,
                             kLive,
                             kSlots};
  for (const char* card : {"window_amd", "window_nvidia", ""}) {  // (the host's last: its results are looked at below)
    std::ranges::fill(cells, -7.0), std::ranges::fill(partials, -7.0f), std::ranges::fill(limited, 0), last = before;
    auto* const window =
        *card ? reinterpret_cast<vams_core_window*>(dlsym(k.library, card)) : k.entry<vams_core_window>("window");
    for (size_t e = 0; e < kInstances * kLanes + 2; ++e) window(&args, e);
    results.push_back({cells, last, std::vector<double>(partials.begin(), partials.end()),
                       std::vector<double>(limited.begin(), limited.end())});
  }
  CHECK(results[0] == results[2]);
  CHECK(results[1] == results[2]);

  std::vector<uint32_t> moved(kLanes, 0);
  for (uint32_t i = 0; i < kInstances; ++i)
    for (uint32_t lane = 0; lane < kLanes; ++lane) {
      std::vector<double> now, was;
      for (uint32_t u = 0; u < 4; ++u) {
        const size_t own = kFirst + size_t(u) * kInstances + i, row = size_t(rows[own]) * kSlots;
        now.push_back(x[row + slot[lane]]);
        was.push_back(seed[lane] == VAMS_CORE_NO_SEED ? before[own * kSlots + slot[lane]] : x[row + seed[lane]]);
      }
      if (lane >= kLive) {
        CHECK_EQ(cells[(i)*kLanes + lane], -7.0);
        continue;
      }
      std::vector<double> in = now;
      in.insert(in.end(), was.begin(), was.end()), in.push_back(multiplier[i]);
      std::vector<double> point = k.one("limit", in, 4);
      for (uint32_t u = 0; u < 4; ++u) {
        moved[lane] |= std::fabs(point[u] - now[u]) > 1e-9;
        CHECK_EQ(last[(kFirst + size_t(u) * kInstances + i) * kSlots + slot[lane]], point[u]);
      }
      std::vector<double> at_point = point;
      at_point.push_back(multiplier[i]);
      std::vector<double> out = k.one("linearize", at_point, outputs);
      auto place = [&](uint8_t plane, uint8_t row) {
        for (uint32_t o = 0;; ++o)
          if (at.outputs[o].plane == plane && at.outputs[o].row == row) return o;
      };
      for (uint32_t o = 0; o < outputs; ++o)
        if (const auto [plane, row, column] = at.outputs[o]; plane % 2)
          out[place(plane - 1, row)] += out[o] * ((now[column] - point[column]) - (now[at.reference] - point[at.reference]));
      for (uint32_t o = 0, cell = 0, partial = 0; o < outputs; ++o)
        if (at.outputs[o].plane % 2)
          CHECK_EQ(partials[(size_t(partial++) * kInstances + i) * kLanes + lane], static_cast<float>(out[o]));
        else
          CHECK_EQ(cells[(size_t(cell++) * kInstances + i) * kLanes + lane], out[o]);
    }
  for (uint32_t lane = 0; lane < kLanes; ++lane) CHECK_EQ(limited[lane], moved[lane]);
  CHECK(moved[0] || moved[1]);
}

// With `units` a number that is 1 on the shape's cards by chance is not folded: a neighbour of the card has another. One that a
// switch makes 1 is. And two kernels link with each other: nothing of a text is seen but its entries.
TEST(a_kernel_by_shape_folds_no_number_that_is_1_by_chance) {
  std::string shape = kTransistorShape;
  shape.replace(shape.find("flags"), 5, "units");
  for (size_t at = 0; (at = shape.find("p kp", at)) != std::string::npos; at += 24)
    shape.insert(at, "p xa 1.3\np xb 1.3\n");
  Core m("mos_u", std::string(kTransistor).replace(kTransistor.find("module mos("), 11, "module mos_u("),
         std::string(shape).replace(shape.find("model mos"), 9, "model mos_u"));
  if (!m.at) return;
  auto admit = [&](std::vector<std::pair<const char*, double>> settings) {
    m.entry<vams_core_initialize>("initialize")(m.card.data());
    for (const auto& [name, v] : settings) m.set(name, v);
    m.finish();
    std::vector<double> table(20000);
    return reinterpret_cast<vams_core_admit*>(dlsym(m.library, "vera_v15_mos_n__admit"))(m.card.data(), table.data());
  };
  CHECK(admit({{"xa", 1.3}, {"xb", 1.3}}));
  CHECK(admit({{"xa", 2.0}, {"xb", 1.3}}));
  CHECK(!admit({{"type", -1.0}}));  // 1 on both cards, and whole
  for (const std::string* text : {&m.modelText, &m.kernelText})
    for (size_t at = 0; (at = text->find("\ndefine ", at)) != std::string::npos; ++at) {
      const std::string line = text->substr(at + 1, text->find('\n', at + 1) - at - 1);
      CHECK(line.contains("define internal ") || line.contains("@vera_v15_"));
    }
}

// Nothing in the compiler knows a name: a device with other names has the same kernel but for them.
TEST(a_kernel_by_shape_does_not_know_the_names) {
  const std::pair<const char*, const char*> renamed[] = {{"mos", "abc"}, {"vt0", "zz1"}, {"alpha", "qwert"}, {"parts", "gmins"}, {"pj", "uv"}, {"vgt", "vds2"}};
  auto other = [&](std::string text) {
    for (const auto& [from, to] : renamed) text = std::regex_replace(text, std::regex("\\b" + std::string(from) + "(?=\\b|_n)"), to);
    return text;
  };
  const Core a("mos", kTransistor, kTransistorShape), b("abc", other(kTransistor), other(kTransistorShape));
  auto plain = [&](const std::string& text, const std::string& module) {
    std::string t = std::regex_replace(text, std::regex("@core\\.text[^\n]*\n|made_[0-9a-f]{16}"), "");
    return std::regex_replace(t, std::regex(module + "(?=_|,)"), "NAME");
  };
  CHECK(!a.kernelText.empty() && plain(a.kernelText, "mos") == plain(b.kernelText, "abc"));
}

// What a shape does not say has the value every card begins with, and each field of an instance its place, also where no arm of the shape
// asks for it: `admit` takes the shape's own card, and the kernel is the model.
TEST(a_kernel_by_shape_reads_its_card_as_the_model_does) {
  const std::string head =
                        "(a, c); inout a, c; electrical a, c, y; parameter real g = 1e-3; parameter integer mode = 0; "
                        "real x, h; integer mode_; analog begin ",
                    shape = "kernel own_k\nreference c\nunits\ncard\ntemperature 300.15\n";
  const std::pair<std::string, std::vector<double>> cases[] = {
      {"if ($simparam(\"gmin\") > 0.0) x = $simparam(\"gmin\"); else x = 1.0; I(a, c) <+ (g + x) * V(a, c);", {}},
      {"I(a, c) <+ (g + 1e9 * $simparam(\"gmin\", 0.0)) * V(a, c);", {}},
      {"h = 0.5 * h + V(a, c); if (mode == 1) V(y, c) <+ idt(V(a, c), 0.0); else I(y, c) <+ V(y, c);"
       " I(a, c) <+ g * V(a, c) * (1.0 + $abstime) + 1e-6 * h;",
       {3.0, 1.0, 0.25}},
      {"h = 0.5 * h + V(a, c); if (mode == 1) V(y, c) <+ idt(V(a, c), 0.0); else I(y, c) <+ V(y, c);"
       " I(a, c) <+ g * V(a, c) + 1e-6 * h;",
       {1.0, 0.25}},
      {"x = V(a, c); mode_ = 0; while (mode_ < 20 && abs(x) > 1e-3) begin x = 0.5 * x; mode_ = mode_ + 1; end I(a, c) "
       "<+ g * V(a, c) + x;",
       {}},
  };
  for (size_t i = 0; i < std::size(cases); ++i) {
    const std::string name = std::format("own{}", i);
    Core m(name, "module " + name + head + cases[i].first + " end endmodule", "model " + name + "\n" + shape);
    if (!m.at) return;
    Core k = m;
    k.name = "own_k", k.at = m.at, k.at = k.entry<const vams_core_layout>("layout");
    k.card.resize(m.at->word_count + 1 + k.at->word_count);
    CHECK_EQ(int(k.entry<vams_core_example>("example")(k.card.data())), 0);
    CHECK(k.entry<vams_core_admit>("admit")(k.card.data(), k.card.data() + m.at->word_count + 1));
    CHECK_EQ(int(k.at->field_count), int(m.at->field_count));
    for (uint32_t f = 0; f < k.at->field_count; ++f) {
      CHECK_EQ(std::string(k.at->field_names[f]), std::string(m.at->field_names[f]));
      CHECK_EQ(k.at->field_defaults[f], m.at->field_defaults[f]);
    }
    m.finish();
    std::vector<double> whole(m.at->unknown_count, 0.0), own(k.at->unknown_count, 0.0);
    whole[0] = own[0] = 0.75, whole[1] = own[1] = 0.25;
    for (std::vector<double>* x : {&whole, &own}) {
      x->push_back(2.0);
      x->insert(x->end(), cases[i].second.begin(), cases[i].second.end());
    }
    const std::vector<double> a = m.one("linearize", whole, m.at->linearize_count),
                              b = k.one("linearize", own, k.at->linearize_count);
    CHECK(a[0] != 0.0 && near(1e3 * a[0], 1e3 * b[0]));
  }
}

// What has no straight line is refused by its name.
TEST(a_shape_without_a_kernel_says_why) {
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-shape-" + std::to_string(getpid()));
  fs::create_directories(dir);
  auto said = [&](const std::string& text, const std::string& shape, std::vector<std::string> more = {}) {
    std::ofstream(dir / "m.va") << kPrelude << text;
    std::ofstream(dir / "m.shape") << shape;
    std::string out, err;
    more.insert(more.end(), {"--color=never", "--emit=core", "--shape=" + (dir / "m.shape").string(), "-o",
                             (dir / "m.ll").string(), (dir / "m.va").string()});
    const auto options = parseArgs(more);
    if (!options) return options.error();
    CHECK(runCompiler(*options, out, err) != 0);
    return err;
  };
  const std::string shape = "model m\nkernel m_k\nreference c\nunits\ncard\np r 0.0\ncard\np r 1.0\n";
  const std::string head = "module m(a, c); inout a, c; electrical a, c; parameter real r = 1.0; ";
  CHECK(said(head + "analog V(a, c) <+ 2.0; endmodule", shape).contains("a voltage source or an inductance"));
  CHECK(said(head + "analog if (r > 0.5) V(a, c) <+ 0.0; else I(a, c) <+ V(a, c); endmodule", shape).contains("between a potential and a flow"));
  CHECK(said(head + "integer k; analog for (k = 0; k < V(a, c); k = k + 1) I(a, c) <+ r; endmodule", shape).contains("loop"));
  // Only the bias ends the first; the second needs more turns than anybody wants as straight code.
  CHECK(said(head + "real x; analog begin x = V(a, c); while (x > 0.0) x = x - 0.1; I(a, c) <+ r * x; end endmodule",
             shape)
            .contains("a loop that the bias ends"));
  CHECK(said(head +
                 "real x; analog begin x = V(a, c); while (abs(x) > 1e-3) x = 0.5 * x; I(a, c) <+ r * x; end endmodule",
             shape)
            .contains("a loop that the bias ends"));
  CHECK(
      said(head + "integer k; analog begin k = (V(a, c) > 0.0) + (V(a, c) > r); I(a, c) <+ k / 2; end endmodule", shape)
          .contains("integer arithmetic"));
  CHECK(said(head + "integer k; analog begin k = 1 + (V(a, c) > r); I(a, c) <+ k ** (0 - 1); end endmodule", shape)
            .contains("integer arithmetic"));
  CHECK(said(head + "analog I(a, c) <+ r * V(a, c); endmodule", shape, {"--testbench-device"})
            .contains("--testbench-device"));
  CHECK(said(head + "analog I(a, c) <+ r * V(a, c); endmodule", "model m\nkernel m_k\ncard\np q 1.0\n").contains("no parameter `q`"));
  CHECK(said(head + "analog I(a, c) <+ r * V(a, c); endmodule", "model m\nkernel m_k\ncard\np r one\n").contains("m.shape:4: `p` takes"));
  fs::remove_all(dir);
}
