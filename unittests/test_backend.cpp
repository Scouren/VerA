// Code-generation preparation (if-conversion, binding times, packing) and the LLVM back
// end: objects, a shared library loaded and called through the published ABI.
#include <dlfcn.h>
#include <unistd.h>

#include <cmath>
#include <filesystem>
#include <fstream>

#include "../runtime/vams_model.h"
#include "helpers.h"

using namespace vams;

namespace {

const char* const kModel =
    "module dev(a, b, c);\n"
    "  inout a, b, c;\n"
    "  electrical a, b, c;\n"
    "  parameter real r = 2k from (0:inf);\n"
    "  parameter real is = 1e-14 from (0:inf);\n"
    "  parameter real cap = 3p from [0:inf);\n"
    "  real vd, id, q;\n"
    "  analog begin\n"
    "    vd = V(a, b) - V(c) * 0.5;\n"
    "    id = is * (exp(vd / $vt) - 1.0) + vd / r;\n"
    "    if (vd > 0.3) id = id + 1e-3 * tanh(vd - 0.3) * sqrt(vd + 1.0);\n"
    "    else id = id - 1e-6 * vd * vd;\n"
    "    q = cap * V(a, b) * (1.0 + 0.1 * V(a, b));\n"
    "    I(a, b) <+ id;\n"
    "    I(a, b) <+ ddt(q);\n"
    "    I(c) <+ V(c) / (r * 10.0) + min(vd, 2.0) * 1e-9 + pow(abs(vd) + 1.0, 1.5) * 1e-12;\n"
    "  end\n"
    "endmodule\n";

std::string model() { return std::string(kPrelude) + kModel; }

// C, JR and JQ of the interpreter in the ABI's dense layout.
std::vector<double> reference(const AmirModule& m, const EvalInput& in) {
  EvalOutput out;
  evaluate(m, in, out);
  uint32_t nets = static_cast<uint32_t>(m.nets.size()), contribs = contributionCount(m);
  std::vector<uint32_t> ordinal(m.body.insts.size(), 0);
  for (uint32_t i = 0, n = 0; i < m.body.insts.size(); ++i) {
    AOp op = static_cast<AOp>(m.body.insts[i].op);
    if (op == AOp::ContribFlow || op == AOp::ContribPotential) ordinal[i] = n++;
  }
  std::vector<double> v(contribs + 2 * size_t(contribs) * nets, 0.0);
  for (const auto& k : out.contributions) v[ordinal[k.inst]] += k.value;
  for (const auto& j : out.jacobian) v[contribs + (j.reactive ? size_t(contribs) * nets : 0) + size_t(ordinal[j.contribInst]) * nets + j.net] += j.value;
  return v;
}
bool close(double a, double b, double tolerance = 1e-9) { return std::fabs(a - b) <= tolerance * std::max({1.0, std::fabs(a), std::fabs(b)}); }

}  // namespace

TEST(if_conversion_gives_one_block_with_the_same_values) {
  auto c = compileText(model(), {"--stop-after=opt"}, "t.va");
  CHECK(!c->diags.hasErrors());
  const AmirModule& original = c->amir.modules.at(0);
  CHECK(original.body.blocks.size() > 1);
  AmirModule flat = original;
  DiagSink sink;
  PassContext ctx{sink};
  runIfConvert(flat, ctx);
  runDce(flat, ctx);
  CHECK_EQ(flat.body.blocks.size(), size_t(1));
  CHECK(verifyAmir(flat).has_value());
  for (const ir::Inst& i : flat.body.insts) CHECK(i.op != ir::kOpPhi && i.op != ir::kOpCondBr);
  for (double va : {-0.4, 0.0, 0.29, 0.31, 0.9}) {   // both sides of the branch
    EvalInput in;
    in.netPotentials = {va, 0.05, 0.1};
    in.params = original.paramDefaults;
    in.ddt.assign(original.numStates, 0.25);
    std::vector<double> want = reference(original, in), got = reference(flat, in);
    CHECK_EQ(got.size(), want.size());
    for (size_t i = 0; i < want.size(); ++i) CHECK(close(got[i], want[i], 1e-14));
  }
}

TEST(binding_times_separate_setup_from_per_iteration_work) {
  auto c = compileText(model(), {"--stop-after=opt"}, "t.va");
  CodegenOptions o;
  o.cpu = "x86-64-v3";
  TargetInfo t = resolveTarget(o).value();
  KernelPlan k = prepareKernel(c->amir.modules.at(0), o, t);
  CHECK(k.error.empty());
  CHECK_EQ(k.bt.size(), k.m.body.insts.size());
  size_t setup = 0;
  for (uint32_t i = 0; i < k.m.body.insts.size(); ++i) {
    const ir::Inst& in = k.m.body.insts[i];
    AOp op = static_cast<AOp>(in.op);
    if (op == AOp::Potential || op == AOp::Ddt) CHECK(k.bt[i] == BindingTime::Bias);
    if (op == AOp::Param) CHECK(k.bt[i] == BindingTime::Param);
    if (op == AOp::Const) CHECK(k.bt[i] == BindingTime::Const);
    if (op == AOp::Mul && k.bt[i] == BindingTime::Param) ++setup;   // r * 10.0
    // No value is earlier than what it is computed from.
    if (kAmirOps[in.op].flags & ir::Pure)
      for (auto [kind, v] : {std::pair{kAmirOps[in.op].a, in.a}, std::pair{kAmirOps[in.op].b, in.b}, std::pair{kAmirOps[in.op].c, in.c}})
        if ((kind == ir::Operand::V || kind == ir::Operand::O) && v != kNone32) CHECK(k.bt[i] >= k.bt[v]);
  }
  CHECK(setup >= 1);

  // --freeze-params: no parameter survives, so nothing is left for setup but temperature.
  o.freezeParams = true;
  KernelPlan frozen = prepareKernel(c->amir.modules.at(0), o, t);
  for (uint32_t i = 0; i < frozen.m.body.insts.size(); ++i) {
    CHECK(static_cast<AOp>(frozen.m.body.insts[i].op) != AOp::Param);
    CHECK(frozen.bt[i] != BindingTime::Param);
  }
  CHECK(frozen.m.body.insts.size() < k.m.body.insts.size());   // r * 10.0 and friends were folded
}

TEST(pack_plans_are_valid_and_respect_the_mode) {
  auto c = compileText(model(), {"--stop-after=opt"}, "t.va");
  CodegenOptions o;
  o.cpu = "x86-64-v3";
  TargetInfo t = resolveTarget(o).value();
  CHECK_EQ(t.vectorWidth, 4u);
  size_t packed[3] = {};
  for (PackMode mode : {PackMode::Off, PackMode::Profitable, PackMode::All}) {
    o.pack = mode;
    KernelPlan k = prepareKernel(c->amir.modules.at(0), o, t);
    CHECK(k.error.empty());
    CHECK(verifyPackPlan(k.m, k.packs).has_value());
    for (const PackPlan::Pack& p : k.packs.packs) {
      CHECK(p.lanes == 2 || p.lanes == 4);
      for (uint32_t l = 0; l < p.lanes; ++l) CHECK(k.bt[k.packs.members[p.first + l]] == BindingTime::Bias);   // only per-iteration math
    }
    packed[idx(mode)] = k.packs.packedInsts;
  }
  CHECK_EQ(packed[idx(PackMode::Off)], size_t(0));
  CHECK(packed[idx(PackMode::All)] >= packed[idx(PackMode::Profitable)]);
  CHECK(packed[idx(PackMode::All)] > 0);

  // The verifier rejects a plan whose lanes are on different levels (they could depend on each other).
  o.pack = PackMode::All;
  KernelPlan k = prepareKernel(c->amir.modules.at(0), o, t);
  PackPlan broken = k.packs;
  uint32_t shallow = broken.members[broken.packs.at(0).first];
  for (uint32_t i = 0; i < k.m.body.insts.size(); ++i)
    if (broken.depth[i] > broken.depth[shallow] && broken.packOf[i] == kNone32 && k.m.body.insts[i].op == k.m.body.insts[shallow].op) {
      broken.members[broken.packs[0].first + 1] = i;
      broken.packOf[i] = 0;
      broken.laneOf[i] = 1;
      CHECK(!verifyPackPlan(k.m, broken).has_value());
      break;
    }
}

TEST(llvm_objects_do_not_depend_on_the_thread_count) {
  std::string source(kPrelude);
  for (int m = 0; m < 12; ++m) {
    std::string one(kModel);
    one.replace(one.find("dev"), 3, "dev" + std::to_string(m));
    source += one;
  }
  auto build = [&](ThreadPool* pool) {
    auto options = parseArgs(std::vector<std::string>{"--emit=lib", "--target-cpu=x86-64-v3", "--codegen-units=5", "many.va"});
    options->hasSourceText = true;
    options->sourceText = source;
    auto c = std::make_unique<Compilation>(*options);
    runPipeline(*c, pool);
    return c;
  };
  ThreadPool pool(4);
  auto serial = build(nullptr), parallel = build(&pool);
  CHECK(!serial->diags.hasErrors());
  CHECK_EQ(serial->objects.size(), size_t(5));
  CHECK_EQ(serial->modelNames.size(), size_t(12));
  CHECK(serial->objects == parallel->objects);   // byte for byte
  CHECK(serial->objects[0].starts_with("\x7f" "ELF"));
}

TEST(a_shared_library_can_be_loaded_and_called_through_the_abi) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vamsc-ut-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string src = (dir / "dev.va").string(), lib = (dir / "libdev.so").string(), archive = (dir / "libdev.a").string();
  {
    std::ofstream f(src);
    f << model();
  }
  for (std::vector<std::string> args : {std::vector<std::string>{"--emit=shared", "-o", lib, src}, std::vector<std::string>{"--emit=lib", "-o", archive, src}}) {
    std::string out, err;
    int rc = runCompiler(parseArgs(args).value(), out, err);
    if (rc != 0) std::fprintf(stderr, "%s\n", err.c_str());
    CHECK_EQ(rc, 0);
  }
  CHECK(fs::file_size(archive) > 1000);

  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (handle) {
    const vams_model* m = static_cast<const vams_model*>(dlsym(handle, "vams_model_dev"));
    const uint32_t* count = static_cast<const uint32_t*>(dlsym(handle, "vams_model_count"));
    CHECK(m != nullptr && count != nullptr && *count == 1);
    CHECK_EQ(m->abi_version, VAMS_ABI_VERSION);
    CHECK_EQ(std::string(m->name), std::string("dev"));
    CHECK_EQ(m->num_nets, 3u);
    CHECK_EQ(m->num_params, 3u);
    CHECK_EQ(m->num_contribs, 3u);
    CHECK_EQ(std::string(m->net_names[2]), std::string("c"));
    CHECK_EQ(std::string(m->param_names[0]), std::string("r"));
    CHECK_EQ(m->param_defaults[0], 2000.0);
    CHECK(m->contribs[0].flow == 1 && m->contribs[2].neg == -1);   // I(c): to ground

    auto c = compileText(model(), {"--stop-after=opt"}, "t.va");
    const AmirModule& am = c->amir.modules.at(0);
    EvalInput in;
    in.netPotentials = {0.7, 0.1, 0.2};
    in.params = am.paramDefaults;
    in.ddt.assign(am.numStates, 0.25);
    std::vector<double> want = reference(am, in);

    // Scalar kernel.
    size_t jac = size_t(m->num_contribs) * m->num_nets;
    std::vector<double> cache(m->num_cache + 1), ddt(m->num_states, 0.25), q(m->num_states), C(m->num_contribs), JR(jac), JQ(jac);
    m->setup(in.params.data(), in.temperature, cache.data());
    m->eval(in.netPotentials.data(), in.params.data(), cache.data(), ddt.data(), in.temperature, in.abstime, q.data(), C.data(), JR.data(), JQ.data());
    for (size_t i = 0; i < want.size(); ++i) CHECK(close(i < C.size() ? C[i] : i < C.size() + jac ? JR[i - C.size()] : JQ[i - C.size() - jac], want[i]));

    // Batch kernel: 11 instances, struct of arrays, a stride rounded up to whole vectors.
    size_t n = 11, W = m->vector_width, stride = (n + W - 1) / W * W;
    std::vector<double> bV(m->num_nets * stride), bP(m->num_params * stride), bCache((m->num_cache + 1) * stride), bDdt(m->num_states * stride, 0.25),
        bQ(m->num_states * stride), bC(m->num_contribs * stride), bJR(jac * stride), bJQ(jac * stride);
    for (size_t i = 0; i < stride; ++i) {
      for (size_t k = 0; k < m->num_nets; ++k) bV[k * stride + i] = in.netPotentials[k] + 0.01 * double(i);
      for (size_t k = 0; k < m->num_params; ++k) bP[k * stride + i] = in.params[k];
      for (size_t k = 0; k < m->num_cache; ++k) bCache[k * stride + i] = cache[k];
    }
    m->eval_batch(n, stride, bV.data(), bP.data(), bCache.data(), bDdt.data(), in.temperature, in.abstime, bQ.data(), bC.data(), bJR.data(), bJQ.data());
    for (size_t i = 0; i < n; ++i) {
      EvalInput lane = in;
      for (size_t k = 0; k < m->num_nets; ++k) lane.netPotentials[k] += 0.01 * double(i);
      std::vector<double> ref = reference(am, lane);
      for (size_t k = 0; k < ref.size(); ++k) {
        double got = k < C.size() ? bC[k * stride + i] : k < C.size() + jac ? bJR[(k - C.size()) * stride + i] : bJQ[(k - C.size() - jac) * stride + i];
        CHECK(close(got, ref[k]));
      }
    }
    dlclose(handle);
  }
  fs::remove_all(dir);
}

TEST(emit_options_parse_and_reject_other_kinds) {
  auto ok = parseArgs(std::vector<std::string>{"--emit=shared", "-O3", "--pack=all", "--vector-width=4", "--freeze-params", "--fast-math", "x.va"});
  CHECK(ok.has_value());
  CHECK(ok->emit == EmitKind::SharedLib && ok->codegen.optLevel == 3 && ok->codegen.pack == PackMode::All && ok->codegen.vectorWidth == 4);
  CHECK(ok->codegen.freezeParams && ok->codegen.fastMath);
  auto c = parseArgs(std::vector<std::string>{"--emit=c", "x.va"});
  CHECK(!c.has_value() && c.error().find("exe, lib, shared, osdi or rtlil") != std::string::npos);
  CHECK(!parseArgs(std::vector<std::string>{"--pack=some", "x.va"}).has_value());
  CodegenOptions bad;
  bad.vectorWidth = 3;
  CHECK(!resolveTarget(bad).has_value());
  CHECK_EQ(defaultOutputName(EmitKind::StaticLib, "dir/rc.va"), std::string("librc.a"));
  CHECK_EQ(defaultOutputName(EmitKind::SharedLib, "rc.va"), std::string("librc.so"));
  CHECK_EQ(defaultOutputName(EmitKind::Executable, "rc.va"), std::string("rc"));
}

TEST(a_mixed_signal_library_serves_the_analog_and_the_digital_side) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vamsc-ut-ms-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string src = (dir / "mixed.vams").string(), lib = (dir / "libmixed.so").string();
  {
    std::ofstream f(src);
    f << kPrelude
      << "module mixed(clk, en, out, flag, gated);\n"
         "  input clk, en;\n  inout out;\n  output flag, gated;\n"
         "  electrical out;\n  reg flag;\n  wire gated;\n"
         "  analog I(out) <+ V(out) / 50.0;\n"
         "  assign gated = flag & en;\n"
         "  always @(posedge clk) flag <= ~flag;\n"
         "endmodule\n"
         "module counter(clk, q);\n  input clk;\n  output q;\n  reg q;\n  always @(negedge clk) q <= ~q;\nendmodule\n";
  }
  std::string out, err;
  int rc = runCompiler(parseArgs(std::vector<std::string>{"--emit=shared", "-o", lib, src}).value(), out, err);
  if (rc != 0) std::fprintf(stderr, "%s\n", err.c_str());
  CHECK_EQ(rc, 0);
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (handle) {
    const vams_model* m = static_cast<const vams_model*>(dlsym(handle, "vams_model_mixed"));
    const vams_model* counter = static_cast<const vams_model*>(dlsym(handle, "vams_model_counter"));
    CHECK(m != nullptr && counter != nullptr);
    CHECK_EQ(*static_cast<const uint32_t*>(dlsym(handle, "vams_model_count")), 2u);

    // One descriptor, both parts.
    CHECK_EQ(m->num_contribs, 1u);
    CHECK_EQ(m->num_signals, 5u);
    CHECK(m->eval != nullptr && m->digital_eval != nullptr && m->digital_eval_batch != nullptr);
    CHECK(m->digital_state_bytes > m->num_signals);   // previous clk, the shadow slots of `flag`
    CHECK_EQ(std::string(m->signal_names[3]), std::string("flag"));
    CHECK_EQ(unsigned(m->signal_flags[0]), VAMS_SIGNAL_INPUT);
    CHECK_EQ(unsigned(m->signal_flags[3]), VAMS_SIGNAL_REG | VAMS_SIGNAL_OUTPUT);
    // A purely digital module has no analog kernels.
    CHECK(counter->eval == nullptr && counter->num_contribs == 0 && counter->digital_eval != nullptr);

    // Analog side: I(out) = V(out) / 50.
    size_t jac = size_t(m->num_contribs) * m->num_nets;
    std::vector<double> V(m->num_nets, 0.0), P(m->num_params + 1), cache(m->num_cache + 1), ddt(m->num_states + 1), q(m->num_states + 1), C(1), JR(jac), JQ(jac);
    for (uint32_t i = 0; i < m->num_nets; ++i)
      if (std::string(m->net_names[i]) == "out") V[i] = 2.5;
    m->setup(P.data(), 300.15, cache.data());
    m->eval(V.data(), P.data(), cache.data(), ddt.data(), 300.15, 0.0, q.data(), C.data(), JR.data(), JQ.data());
    CHECK(close(C[0], 0.05));

    // Digital side, one instance: flag toggles on each rising clk, gated = flag & en.
    enum { Clk = 0, En = 1, Flag = 3, Gated = 4 };
    std::vector<uint8_t> state(m->digital_state_bytes, 0xAA);
    m->digital_init(state.data());
    CHECK(std::ranges::all_of(state, [](uint8_t b) { return b == 0; }));
    state[En] = 1;
    uint8_t expected = 0;
    for (int edge = 0; edge < 6; ++edge) {
      state[Clk] = edge % 2 == 0;
      m->digital_eval(state.data());
      if (state[Clk]) expected ^= 1;
      CHECK_EQ(unsigned(state[Flag]), unsigned(expected));
      CHECK_EQ(unsigned(state[Gated]), unsigned(expected));
      m->digital_eval(state.data());   // no input changed: nothing may happen
      CHECK_EQ(unsigned(state[Flag]), unsigned(expected));
    }

    // Digital side, 23 instances as a struct of arrays; instance i sees a clock only if i is odd.
    size_t n = 23, W = m->digital_vector_width, stride = (n + W - 1) / W * W;
    std::vector<uint8_t> columns(size_t(m->digital_state_bytes) * stride, 0);
    for (size_t i = 0; i < n; ++i) columns[En * stride + i] = i % 3 != 0;
    for (int edge = 0; edge < 5; ++edge) {
      for (size_t i = 0; i < n; ++i) columns[Clk * stride + i] = (edge % 2 == 0) && (i % 2 == 1);
      m->digital_eval_batch(n, stride, columns.data());
    }
    for (size_t i = 0; i < n; ++i) {   // three rising edges for odd instances, none for even ones
      unsigned flag = i % 2 == 1 ? 1 : 0;
      CHECK_EQ(unsigned(columns[Flag * stride + i]), flag);
      CHECK_EQ(unsigned(columns[Gated * stride + i]), flag & (i % 3 != 0 ? 1u : 0u));
    }
    dlclose(handle);
  }
  fs::remove_all(dir);
}
