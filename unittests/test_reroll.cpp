// Repeated instances share one kernel (src/backend/reroll.h): the kernels over tables give the
// bits of the straight-line ones (VERA_REROLL=0), at every vector width.
#include <dlfcn.h>
#include <unistd.h>

#include <bit>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <random>

#include "../runtime/vams_model.h"
#include "helpers.h"

using namespace vams;

namespace {
const std::string kHead =
    "nature Current; units = \"A\"; access = I; abstol = 1e-12; endnature\nnature Voltage; units = \"V\"; access = V; "
    "abstol = 1e-6; endnature\n"
    "discipline electrical; potential Voltage; flow Current; enddiscipline\n";
// Two currents, a charge, an `if`: several values are shared by the contributions.
const std::string kCell =
    "module stage(a, b, c);\n  inout a, b, c; electrical a, b, c;\n  parameter real r = 1k from (0:inf), is = 1e-14 "
    "from [0:1), k = r / 500 from (0:inf) exclude 7;\n"
    "  parameter integer m = 1 from [1:100];\n  real vd, id;\n"
    "  analog begin\n    vd = V(a, b);\n    if (vd > 0.2) id = is * (exp(0.2 / $vt) - 1.0) + (vd - 0.2) * 1e-3;\n    "
    "else id = is * (exp(vd / $vt) - 1.0);\n"
    "    I(a, b) <+ m * id + V(a, b) / r;\n    I(b, c) <+ k * id * V(c) + ddt(1p * vd * vd);\n    I(c) <+ ddt(k * 1f * "
    "V(c));\n  end\nendmodule\n";
const std::string kRes =
    "module res(p, n);\n  inout p, n; electrical p, n;\n  parameter real r = 1k;\n  analog I(p, n) <+ V(p, n) / "
    "r;\nendmodule\n";

std::string num(int i) {
  return std::to_string(i);
}

// A chain of cells on one common node (a row of many terms), a resistor grid across it, one
// odd cell, two cells in parallel, an open port, and currents whose constants differ.
std::string chain(int n) {
  std::string s =
      kHead + kCell + kRes +
      "module top(in, com);\n  inout in, com; electrical in, com;\n  parameter real rr = 2k;\n  electrical [0:" +
      num(n) + "] w;\n  genvar i;\n  generate for (i = 0; i < " + num(n) +
      "; i = i + 1) begin : g\n    stage #(.r(rr + i), .m(1 + i % 3)) u(w[i], w[i + 1], com);\n    if (i % 4 == 1) res "
      "#(.r(100 * i)) q(w[i], com);\n"
      "    analog I(w[i]) <+ 1u * (i + 1) * V(w[i]) * V(w[i + 1]);\n  end endgenerate\n";
  s += "  stage odd(in, w[0], in);\n  stage #(.is(0.0)) p1(in, com, w[3]);\n  stage #(.is(0.0)) p2(in, com, w[3]);\n  "
       "res open(in, );\n";
  s += "  analog begin\n    I(in, w[" + num(n) +
       "]) <+ tanh(V(in)) * 1m + 1n * $abstime;\n    I(com) <+ 1n * V(com);\n  end\nendmodule\n";
  return s;
}
// Every parameter depends on those above it, three levels deep.
std::string tree() {
  std::string s = kHead + kCell;
  std::string below = "stage";
  for (int d = 0; d < 3; ++d) {
    std::string name = "h" + num(d);
    s += "module " + name +
         "(a, b, c);\n  inout a, b, c; electrical a, b, c, m, n;\n  parameter real r = " + num(700 + d) + ";\n";
    s += "  " + below + " #(.r(r * 1.5)) u0(a, m, c);\n  " + below + " #(.r(r + 3)) u1(m, n, c);\n  " + below +
         " u2(n, b, c);\n  " + below + " #(.r(r)) u3(b, a, c);\nendmodule\n";
    below = name;
  }
  return s;
}

// Branch flows and ddt()s that are unknowns: voltage sources, inductors, a branch whose
// current another instance and its own contribution read, beside cells that have none. Some lie beside another
// branch over their two nets (LRM 3.12), two of them beside each other.
std::string sources(int n) {
  std::string s =
      kHead + kCell + kRes +
      "module vsrc(p, n);\n  inout p, n; electrical p, n, x;\n  parameter real dc = 1;\n  analog begin V(p, x) <+ dc + "
      "0.1 * tanh(V(p)); I(x, n) <+ V(x, n) / 50; end\nendmodule\n"
      "module plain(p, n);\n  inout p, n; electrical p, n;\n  parameter real dc = 1;\n  analog V(p, n) <+ "
      "dc;\nendmodule\n"
      "module coil(p, n);\n  inout p, n; electrical p, n, x;\n  parameter real l = 1u, r = 1;\n  analog begin V(p, x) "
      "<+ l * ddt(I(p, x)) + r * I(p, x); I(x, n) <+ V(x, n) / 50; end\nendmodule\n"
      "module mirror(p, n, o);\n  inout p, n, o; electrical p, n, o, x;\n  parameter real g = 3;\n  branch (p, x) s;\n "
      " real i;\n"
      "  analog begin\n    V(s) <+ 0;\n    I(x, n) <+ V(x, n) / 50;\n    if (I(s) > 0) i = g * I(s);\n    else i = 0.5 "
      "* I(s) * I(s);\n    I(o) <+ i + V(o) * 1u;\n  end\nendmodule\n"
      "module self(p, n);\n  inout p, n; electrical p, n, x;\n  parameter real g = 2m;\n  analog begin I(p, x) <+ g * "
      "(V(p, x) - 10 * I(p, x)) + ddt(1p * V(p, x)); I(x, n) <+ V(x, n) / 50; end\nendmodule\n"
      "module top(in, com);\n  inout in, com; electrical in, com;\n  electrical [0:" +
      num(n) + "] w;\n  genvar i;\n  generate for (i = 0; i < " + num(n) +
      "; i = i + 1) begin : g\n    stage #(.r(900 + i)) u(w[i], w[i + 1], com);\n    if (i % 5 == 0) vsrc #(.dc(0.1 * "
      "i)) v(w[i], com);\n    if (i % 3 == 0) coil l(w[i + 1], in);\n"
      "    if (i % 4 == 0) mirror m(in, w[i], com);\n    if (i % 4 == 1) self f(w[i], com);\n    res q(w[i], in);\n    "
      "if (i % 5 == 2) plain #(.dc(0.1 * i)) y(w[i], in);\n    if (i % 10 == 2) plain #(.dc(0.1 * i)) z(in, w[i]);\n  "
      "end endgenerate\n  analog V(in, com) <+ 0;\nendmodule\n";
  return s;
}

// Variables that keep their value: each cell reads its own from the last accepted point and leaves another there;
// one is stored and never read, one of the ladder's own is read by no cell; every fifth cell stores under a condition.
std::string counters(int n) {
  std::string s =
      kHead + kRes +
      "module count(p, n);\n  inout p, n; electrical p, n;\n  parameter real r = 1k, k = 0.5;\n  (* desc = \"last\" *) "
      "real last;\n  (* desc = \"seen\" *) real seen;\n"
      "  (* desc = \"turns\" *) integer turns;\n  analog begin\n    I(p, n) <+ V(p, n) / r + 1u * tanh(last) * V(n) + "
      "1n * turns;\n    if (last > 0.3) I(p) <+ 1u * last * V(p) * V(n);\n"
      "    last = k * last + V(p) * V(p, n);\n    seen = V(p, n);\n    turns = turns + 1;\n  end\nendmodule\n"
      "module top(in, com);\n  inout in, com; electrical in, com;\n  electrical [0:" +
      num(n) +
      "] w;\n  genvar i;\n  (* desc = \"x\" *) real x;\n  analog x = 3 * V(in);\n"
      "  generate for (i = 0; i < " +
      num(n) +
      "; i = i + 1) begin : g\n    count #(.r(900 + i), .k(0.1 + i / 100.0)) u(w[i], w[i + 1]);\n    res q(w[i], "
      "com);\n  end endgenerate\nendmodule\n";
  return s;
}

struct Library {
  std::string path;
  void* handle = nullptr;
  const vams_model* model = nullptr;
  Library(const std::string& dir, const std::string& name, const std::string& source, std::vector<std::string> args,
          bool rolled) {
    std::string src = dir + "/" + name + ".va";
    std::ofstream(src) << source;
    static int serial = 0;  // dlclose may keep a library that has C++ in it: every one gets a path of its own
    path = dir + "/" + name + std::to_string(serial++) + (rolled ? ".rolled" : ".plain") + ".so";
    args.insert(args.end(), {"--emit=shared", "-o", path, src});
    setenv("VERA_REROLL", rolled ? "all" : "0", 1);
    std::string out, err;
    if (runCompiler(parseArgs(args).value(), out, err) != 0) std::fprintf(stderr, "%s\n", err.c_str());
    unsetenv("VERA_REROLL");
    handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return;
    auto models = static_cast<const vams_model* const*>(dlsym(handle, "vams_models"));
    const uint32_t count = *static_cast<const uint32_t*>(dlsym(handle, "vams_model_count"));
    for (uint32_t i = 0; i < count; ++i)
      if (!model || models[i]->num_nets > model->num_nets) model = models[i];
  }
  ~Library() {
    if (handle) dlclose(handle);
  }
};

using Vec = std::vector<double>;
bool sameBits(const Vec& a, const Vec& b) {
  for (size_t i = 0; i < a.size(); ++i)
    if (std::memcmp(&a[i], &b[i], sizeof(double)) != 0 && !(std::isnan(a[i]) && std::isnan(b[i]))) {
      std::fprintf(stderr, "element %zu: %.17g and %.17g\n", i, a[i], b[i]);
      return false;
    }
  return true;
}

struct Outputs {
  Vec RES, CHG, JR, JQ;
  explicit Outputs(const vams_model& m, size_t n = 1)
      : RES(m.num_nodes * n, 9.0),
        CHG(m.num_nodes * n, 9.0),
        JR(m.num_jac_entries * n, 9.0),
        JQ(m.num_jac_entries * n, 9.0) {}
  bool operator==(const Outputs& o) const {
    return sameBits(RES, o.RES) && sameBits(CHG, o.CHG) && sameBits(JR, o.JR) && sameBits(JQ, o.JQ);
  }
};

// The point form and the small-signal evaluation. dt, omega: also none; the matrix cleared by the kernel or by a caller.
void comparePoints(const vams_model& p, const vams_model& r, const Vec& V, const Vec& P, double t, double now,
                   int point, const Vec& accepted) {
  const vams_model* models[] = {&p, &r};
  const size_t U = p.num_nets + p.num_flows, cells = p.point_num_state + 1;
  // it was re-rolled: the numbers of the card stand in the cache
  CHECK(!p.point_setup && p.point_num_cache == 0 && r.point_setup && r.point_num_cache > 0);
  if (!r.point_setup) return;
  Vec cache(r.point_num_cache + 1);
  r.point_setup(P.data(), t, cache.data());
  static constexpr uint8_t kAnalyses[] = {VAMS_ANALYSIS_TRAN, VAMS_ANALYSIS_AC, VAMS_ANALYSIS_NOISE, VAMS_ANALYSIS_DC};
  vams_step step{};
  step.abstime = now, step.temperature = t, step.analysis = kAnalyses[point % 4];
  vams_env env{};
  env.step = &step;
  Vec before(cells, 0.0);
  std::copy_n(accepted.begin(), std::min<size_t>(p.num_state, cells), before.begin());
  for (int round = 0; round < 3; ++round) {  // each from the point that the last one left
    const double dt = round == 1 ? 0.0 : 1e-9;
    Vec res[2], jac[2], next[2];
    for (int w = 0; w < 2; ++w) {
      const uint32_t flags = round == 2 ? VAMS_POINT_JACOBIAN_KEPT : 0;
      res[w].assign(U, 9.0), jac[w].assign(U * U, flags ? 0.0 : 9.0), next[w].assign(cells, 9.0);
      CHECK_EQ(models[w]->eval_point(V.data(), P.data(), cache.data(), t, now, dt, flags, before.data(), next[w].data(),
                                     res[w].data(), jac[w].data(), &env),
               0u);
    }
    CHECK(sameBits(res[0], res[1]) && sameBits(jac[0], jac[1]) && sameBits(next[0], next[1]));
    for (int w = 0; w < 2; ++w) {
      jac[w].assign(2 * U * (U + 1), 9.0);
      CHECK_EQ(models[w]->eval_small_signal(V.data(), P.data(), cache.data(), t, now, 6e6 * round, round == 1 ? 2 : 1,
                                            before.data(), next[w].data(), res[w].data(), jac[w].data(), &env),
               0u);
    }
    CHECK(sameBits(res[0], res[1]) && sameBits(jac[0], jac[1]));
    before = next[0];
  }
}

void compare(const std::string& name, const std::string& source, std::vector<std::string> args) {
  args.insert(args.end(), {"--point-kernel", "--small-signal"});
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-reroll-" + std::to_string(getpid()));
  fs::create_directories(dir);
  {
    Library plain(dir.string(), name, source, args, false), rolled(dir.string(), name, source, args, true);
    CHECK(plain.model && rolled.model);
    if (!plain.model || !rolled.model) return;
    const vams_model &p = *plain.model, &r = *rolled.model;
    // it was re-rolled: the numbers of the card stand in the cache, a slot for each cell
    CHECK(p.num_cache < r.num_cache);
    CHECK_EQ(p.num_state, r.num_state);
    CHECK(p.num_nodes == r.num_nodes && p.num_jac_entries == r.num_jac_entries &&
          std::memcmp(p.jac_entries, r.jac_entries, p.num_jac_entries * sizeof *p.jac_entries) == 0);
    std::mt19937 random(7);
    auto uniform = [&](double lo, double hi) {
      return std::uniform_real_distribution<double>(lo, hi)(random);
    };
    Vec accepted(p.num_state + 1);
    for (double& v : accepted) v = uniform(-1, 1);
    for (int point = 0; point < 12; ++point) {
      const double t = point == 0 ? 300.15 : uniform(220, 420), now = point * 1e-9;
      Vec V(p.num_nodes), P(p.param_defaults, p.param_defaults + p.num_params), pc(p.num_cache + 1),
          rc(r.num_cache + 1);
      for (double& v : V) v = point == 0 ? 0.0 : uniform(-1.2, 1.2) * (point % 3 == 0 ? 1e-3 : 1.0);
      if (p.param_setup) {  // a card: some values given, some of them refused
        Vec in(P), pOut(P), rOut(P);
        std::vector<uint8_t> given(p.num_params), pNo(p.num_params), rNo(p.num_params);
        std::vector<const char*> none(p.num_params), text(p.num_params);
        for (uint32_t i = 0; i < p.num_params; ++i)
          given[i] = uniform(0, 1) < 0.1 * point, in[i] = std::floor(P[i] * uniform(-0.2, 4) * 8) / 8;
        for (uint32_t i = 0; i < p.num_params; ++i)
          if (p.param_info[i].flags & VAMS_PARAM_INTEGER) in[i] = std::floor(in[i]);
        CHECK_EQ(p.param_setup(in.data(), none.data(), given.data(), pOut.data(), text.data(), pNo.data()), 0u);
        CHECK(r.param_setup != nullptr);
        CHECK_EQ(r.param_setup(in.data(), none.data(), given.data(), rOut.data(), text.data(), rNo.data()), 0u);
        CHECK(sameBits(pOut, rOut));
        CHECK(pNo == rNo);
        if (point % 2 == 0) P = pOut;
      }
      if (p.setup) p.setup(P.data(), t, pc.data());
      if (r.setup) r.setup(P.data(), t, rc.data());
      Outputs a(p), b(p), a2(p), b2(p);
      Vec pn(accepted.size(), 9.0), rn(pn), pn2(pn), rn2(pn);
      vams_env pe{}, re{};
      std::vector<uint8_t> pm(p.num_flows + 1, 7), rm(p.num_flows + 1, 7);
      pe.flow_mode = pm.data(), re.flow_mode = rm.data();
      Vec pq(3 * p.num_noise + 1, 7.0), rq(pq);
      pe.noise = pq.data(), re.noise = rq.data();
      Vec px(3 * p.num_ac + 1, 7.0), rx(px);
      pe.ac = px.data(), re.ac = rx.data();
      p.eval_nodes(V.data(), P.data(), pc.data(), t, now, a.RES.data(), a.CHG.data(), a.JR.data(), a.JQ.data(),
                   accepted.data(), pn.data(), &pe);
      r.eval_nodes(V.data(), P.data(), rc.data(), t, now, b.RES.data(), b.CHG.data(), b.JR.data(), b.JQ.data(),
                   accepted.data(), rn.data(), &re);
      if (p.eval_nodes_noise) p.eval_nodes_noise(V.data(), P.data(), pc.data(), t, now, accepted.data(), &pe);
      if (r.eval_nodes_noise) r.eval_nodes_noise(V.data(), P.data(), rc.data(), t, now, accepted.data(), &re);
      CHECK(a == b);
      CHECK(sameBits(pn, rn));
      CHECK(pm == rm);
      CHECK(p.num_noise == r.num_noise && sameBits(pq, rq));
      CHECK(p.num_ac == r.num_ac && sameBits(px, rx));
      comparePoints(p, r, V, P, t, now, point, accepted);
      p.eval_nodes_resist(V.data(), P.data(), pc.data(), t, now, a2.RES.data(), a2.JR.data(), accepted.data(),
                          pn2.data(), nullptr);
      r.eval_nodes_resist(V.data(), P.data(), rc.data(), t, now, b2.RES.data(), b2.JR.data(), accepted.data(),
                          rn2.data(), nullptr);
      CHECK(a2 == b2);
      CHECK(sameBits(pn2, rn2) && sameBits(pn, pn2));
      CHECK(!p.eval_noise == !r.eval_noise);
      if (p.eval_noise && r.eval_noise) {  // what each source adds to its branches, and the arguments of the calls
        CHECK(p.num_noise_keys == r.num_noise_keys && p.num_noise_sites == r.num_noise_sites &&
              p.num_noise_cells == r.num_noise_cells);
        for (int probe = -1; probe < int(p.num_noise_sites); probe += 1 + point) {
          Vec sums[2], args[2];
          const vams_model* m[] = {&p, &r};
          for (int w = 0; w < 2; ++w) {
            const size_t U = p.num_nets + p.num_flows;
            Vec next(accepted), res(U + 1), jac(U * U + 1);
            sums[w].assign(p.num_noise_keys, 0.0), args[w].assign(2 * p.num_noise_cells, 0.0);
            CHECK_EQ(m[w]->eval_noise(V.data(), P.data(), t, now, 0.0, 0, accepted.data(), next.data(), res.data(),
                                      jac.data(), nullptr, probe, sums[w].data(), args[w].data()),
                     0u);
            for (uint32_t s = 0; s < p.num_noise_sites; ++s)
              for (uint32_t c = 0; c < m[w]->noise_sites[s].num_cells; ++c)
                // (an address: what it points to)
                if (double& at = args[w][2 * (m[w]->noise_sites[s].first_cell + c)]; m[w]->noise_sites[s].is_string[c])
                  at = double(std::hash<std::string>()(std::string(std::bit_cast<const char*>(at), size_t((&at)[1]))));
          }
          CHECK(sameBits(sums[0], sums[1]) && sameBits(args[0], args[1]));
        }
      }
      std::copy_n(pn.begin(), p.num_state, accepted.begin());
      if (point % 4 != 1) continue;
      const size_t W = r.vector_width, n = 3, stride = (n + W - 1) / W * W;
      Vec bV(V.size() * stride), bP(P.size() * stride), bC(rc.size() * stride), bS(accepted.size() * stride), bN(bS);
      for (size_t i = 0; i < stride; ++i) {
        for (size_t k = 0; k < V.size(); ++k) bV[k * stride + i] = V[k] * (1.0 + 0.1 * double(i));
        for (size_t k = 0; k < P.size(); ++k) bP[k * stride + i] = P[k];
        for (size_t k = 0; k < rc.size(); ++k) bC[k * stride + i] = rc[k];
        for (size_t k = 0; k < accepted.size(); ++k) bS[k * stride + i] = accepted[k] + 0.1 * double(i);
      }
      Outputs all(r, stride);
      r.eval_nodes_batch(n, stride, bV.data(), bP.data(), bC.data(), t, now, all.RES.data(), all.CHG.data(),
                         all.JR.data(), all.JQ.data(), bS.data(), bN.data(), nullptr);
      for (size_t i = 0; i < n; ++i) {
        Vec one(V.size());
        for (size_t k = 0; k < V.size(); ++k) one[k] = bV[k * stride + i];
        Outputs want(r), got(r);
        Vec state(accepted), next(accepted), left(accepted);
        for (size_t k = 0; k < r.num_state; ++k) state[k] = bS[k * stride + i], left[k] = bN[k * stride + i];
        r.eval_nodes(one.data(), P.data(), rc.data(), t, now, want.RES.data(), want.CHG.data(), want.JR.data(),
                     want.JQ.data(), state.data(), next.data(), nullptr);
        for (size_t k = 0; k < got.RES.size(); ++k)
          got.RES[k] = all.RES[k * stride + i], got.CHG[k] = all.CHG[k * stride + i];
        for (size_t k = 0; k < got.JR.size(); ++k)
          got.JR[k] = all.JR[k * stride + i], got.JQ[k] = all.JQ[k * stride + i];
        CHECK(want == got);
        CHECK(sameBits(next, left));
      }
    }
  }
  fs::remove_all(dir);
}
}  // namespace

TEST(rerolled_kernels_have_the_bits_of_the_straight_line_ones) {
  compare("chain", chain(37), {});
  compare("tree", tree(), {});
  compare("sources", sources(40), {});
  for (const char* width : {"2", "4", "8"})
    compare("chain", chain(20), {std::string("--vector-width=") + width, "-O1"});
#ifdef __x86_64__
  compare("chain", chain(20), {"--target-cpu=x86-64", "-O1"});
#endif
  for (const char* width : {"2", "4"}) compare("sources", sources(20), {std::string("--vector-width=") + width, "-O1"});
  compare("frozen", chain(20), {"--freeze-params", "-O1"});
}
TEST(rerolled_instances_have_their_own_variables) {
  compare("counters", counters(30), {});
  for (const char* width : {"2", "4", "8"})
    compare("counters", counters(21), {std::string("--vector-width=") + width, "-O1"});
  // One module that writes the cells out, on a variable each, and reads two of the variables before they are assigned.
  std::string s = kHead +
                  "module top(in, com);\n  inout in, com; electrical in, com;\n  electrical [0:30] w;\n  (* desc = "
                  "\"state\" *) real s0";
  for (int i = 1; i < 30; ++i) s += ", s" + num(i);
  s += ";\n  analog begin\n    I(in, w[0]) <+ V(in, w[0]);\n    I(com) <+ 1u * s3 * s7 * V(in);\n";
  for (int i = 0; i < 30; ++i) {
    const std::string v = "V(w[" + num(i) + "], w[" + num(i + 1) + "])";
    s += "    I(w[" + num(i) + "], w[" + num(i + 1) + "]) <+ 1m * " + v + " + " + num(i + 1) + "u * s" + num(i) +
         " * " + v + ";\n    s" + num(i) + " = tanh(" + v + ") + 0." + num(10 + i) + " * s" + num(i) + ";\n";
  }
  compare("reader", s + "  end\nendmodule\n", {"-O1"});
}
// As compact models are written: noise, two named branches over one pair of nets that swap places, $vt of a
// temperature, a charge that a parameter scales (folded) and one that a voltage does (an unknown).
std::string transistors(int n) {
  std::string s = kHead + R"(module tr(d, g, s);
  inout d, g, s; electrical d, g, s;
  parameter real kf = 1e-12;
  parameter integer noisy = 1;
  branch (d, s) fwd, rev;
  real vt, i, q, iq;
  analog begin
    vt = $vt($temperature + 3.0);
    if (V(d, s) >= 0) i = 1u * ln(1 + limexp((V(g, s) - 0.4) / vt)) * tanh(V(d, s)); else i = -1u * ln(1 + exp(V(g, d) / (2 * vt))) * V(s, d);
    q = 1f * V(g, s) * (1 + V(g, d));
    iq = 0.4 * ddt(q);
    if (V(d, s) >= 0) begin I(fwd) <+ i; I(rev) <+ iq; end else begin I(rev) <+ i; I(fwd) <+ iq; end
    I(g, s) <+ ddt(q);
    I(g, d) <+ V(g) * ddt(1f * V(g, d) * V(g, d));
    if (noisy) I(d, s) <+ white_noise(4 * 1.38e-23 * $temperature * abs(i), "thermal") + flicker_noise(kf * i * i, 1.0, "flicker");
  end
endmodule
module top(in); inout in; electrical in; electrical [0:)" +
                  num(n) + "] w;\n  analog I(in, w[0]) <+ V(in, w[0]);\n";
  for (int i = 0; i < n; ++i)
    s += "  tr #(.noisy(" + num(i % 3 != 0) + ")) t" + num(i) + "(w[" + num(i) + "], in, w[" + num(i + 1) + "]);\n";
  return s + "endmodule\n";
}
// Noise as eval_noise has it: of a voltage, in two branches at once, scaled by a potential, under a condition, a table,
// from a variable in memory.
std::string noises(int n) {
  std::string s = kHead + kRes + R"(module hiss(a, b, c);
  inout a, b, c; electrical a, b, c, x;
  parameter real r = 10 from (0:inf), kf = 1e-12;
  (* desc = "last" *) real last;
  real common;
  analog begin
    common = white_noise(1e-20 * exp(V(a, b)), "common");
    V(a, x) <+ r * I(a, x) + white_noise(1e-20 * r * (1 + last * last));
    I(x, c) <+ 1m * V(x, c) + common;
    I(a, c) <+ 1m * V(a, c) + 0.1 * I(a, c) + white_noise(1e-21, "own");
    I(b, c) <+ 0.3 * common * V(b) + noise_table('{1.0, 1e-20, 1e6, 2e-20 * r}, "table") + ddt(1p * V(b, c));
    if (V(b) > 0.1) I(b, c) <+ kf * V(b, c) + flicker_noise(abs(V(b)), 1.0 + kf, "flicker");
    last = V(a, b);
  end
endmodule
module top(in); inout in; electrical in; electrical [0:)" +
                  num(n) +
                  "] w;\n  analog I(in, w[0]) <+ V(in, w[0]) + white_noise(1e-20 * $temperature, \"input\");\n";
  for (int i = 0; i < n; ++i)
    s += "  hiss #(.r(" + num(10 + i) + ")) c" + num(i) + "(w[" + num(i) + "], w[" + num(i + 1) + "], in);\n  res r" +
         num(i) + "(w[" + num(i) + "], in);\n";
  return s + "endmodule\n";
}
TEST(rerolled_noise) {
  compare("noises", noises(20), {});
  compare("noises", noises(20), {"--vector-width=2", "-O1"});
}
// Sources of an ac analysis: of the card, a number, none given, under a condition of the card; beside noise.
std::string stimulated(int n) {
  std::string s = kHead + kCell + kRes + R"(module drive(p, n);
  inout p, n; electrical p, n;
  parameter real mag = 0.5, phase = 0.3, dc = 1;
  parameter integer own = 1;
  analog begin
    V(p, n) <+ dc + 0.1 * I(p, n) + ac_stim("ac", mag, phase);
    if (own) I(n) <+ 2 * ac_stim("ac", 3) + ac_stim("noise", mag) + 1u * V(n) + white_noise(1e-20 * exp(V(n)), "w");
  end
endmodule
module top(in); inout in; electrical in; electrical [0:)" +
                  num(n) +
                  "] w;\n  analog begin I(in, w[0]) <+ V(in, w[0]) + ac_stim(); I(in) <+ ddt(1n * V(in)); end\n";
  for (int i = 0; i < n; ++i) {
    s += "  stage #(.r(900 + " + num(i) + ")) u" + num(i) + "(w[" + num(i) + "], w[" + num(i + 1) + "], in);\n";
    if (i % 5 == 0)
      s += "  drive #(.mag(1 + " + num(i) + "), .own(" + num(i % 2) + ")) d" + num(i) + "(w[" + num(i) + "], in);\n";
  }
  return s + "endmodule\n";
}
TEST(rerolled_circuits_keep_their_ac_sources) {
  compare("stimulated", stimulated(20), {});
  compare("stimulated", stimulated(20), {"--vector-width=2", "-O1"});
}
TEST(rerolled_compact_models) {
  compare("transistors", transistors(20), {});
  for (const char* width : {"2", "4"})
    compare("transistors", transistors(20), {std::string("--vector-width=") + width, "-O1"});
}
TEST(rerolling_does_not_depend_on_where_a_tile_ends) {
  for (const char* tile : {"1", "40", "100000"}) {
    setenv("VERA_ROLL_TILE", tile, 1);
    compare("chain", chain(24), {"-O1"});
    compare("sources", sources(20), {"-O1"});
    compare("counters", counters(24), {"-O1"});
    unsetenv("VERA_ROLL_TILE");
  }
}
