// Code-generation preparation (if-conversion, the node form) and the LLVM back
// end: objects, a shared library loaded and called through the published ABI.
#include <dlfcn.h>
#include <unistd.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <sys/wait.h>
#include <tuple>

#include "../runtime/osdi_0_4.h"
#include "../runtime/vams_model.h"
#include "../runtime/vams_osdi.h"
#include "helpers.h"

// ---- the OSDI 0.4 ABI, pinned -----------------------------------------------------------------
// Sizes and offsets on LP64, as the official headers of OSDI 0.4 and 0.5 compiled with gcc give them.
// A change to runtime/osdi_0_4.h that moves a member stops the build here.
#define OSDI_AT(member, offset) \
  static_assert(offsetof(OsdiDescriptor, member) == offset, "OsdiDescriptor::" #member " moved")
static_assert(sizeof(void*) == 8 && sizeof(size_t) == 8, "the OSDI layout below is the LP64 one");
static_assert(sizeof(OsdiSimParas) == 32 && sizeof(OsdiSimInfo) == 72);
static_assert(sizeof(OsdiInitError) == 8 && sizeof(OsdiInitInfo) == 16);
static_assert(sizeof(OsdiNodePair) == 8 && sizeof(OsdiJacobianEntry) == 16 && sizeof(OsdiNode) == 48);
static_assert(sizeof(OsdiParamOpvar) == 40 && sizeof(OsdiNoiseSource) == 16);
static_assert(sizeof(OsdiNatureRef) == 8 && sizeof(OsdiNature_0_4) == 32 && sizeof(OsdiNature_0_5) == 32 &&
              sizeof(OsdiDiscipline) == 40 && sizeof(OsdiAttribute) == 24);
static_assert(sizeof(OsdiDescriptor) == 352 && alignof(OsdiDescriptor) == 8);
static_assert(sizeof(OsdiDescriptor_0_5) == 400 && alignof(OsdiDescriptor_0_5) == 8 &&
              offsetof(OsdiDescriptor_0_5, tail) == 344);
static_assert(offsetof(OsdiTail_0_5, absdelay_count) == 4 && offsetof(OsdiTail_0_5, absdelays) == 8 &&
              offsetof(OsdiTail_0_5, jacobian_values) == 16 && offsetof(OsdiTail_0_5, accept) == 24 &&
              offsetof(OsdiTail_0_5, transition_count) == 32 && offsetof(OsdiTail_0_5, transitions) == 40 &&
              offsetof(OsdiTail_0_5, discontinuity_offset) == 48);
static_assert(sizeof(OsdiSimInfo_0_5) == 80 && sizeof(OsdiLimFunction) == 24 && sizeof(OsdiJacobianValue) == 16);
OSDI_AT(name, 0);
OSDI_AT(num_nodes, 8);
OSDI_AT(num_terminals, 12);
OSDI_AT(nodes, 16);
OSDI_AT(num_jacobian_entries, 24);
OSDI_AT(jacobian_entries, 32);
OSDI_AT(num_collapsible, 40);
OSDI_AT(collapsible, 48);
OSDI_AT(collapsed_offset, 56);
OSDI_AT(noise_sources, 64);
OSDI_AT(num_noise_src, 72);
OSDI_AT(num_params, 76);
OSDI_AT(num_instance_params, 80);
OSDI_AT(num_opvars, 84);
OSDI_AT(param_opvar, 88);
OSDI_AT(node_mapping_offset, 96);
OSDI_AT(jacobian_ptr_resist_offset, 100);
OSDI_AT(num_states, 104);
OSDI_AT(state_idx_off, 108);
OSDI_AT(bound_step_offset, 112);
OSDI_AT(instance_size, 116);
OSDI_AT(model_size, 120);
OSDI_AT(access, 128);
OSDI_AT(setup_model, 136);
OSDI_AT(setup_instance, 144);
OSDI_AT(eval, 152);
OSDI_AT(load_noise, 160);
OSDI_AT(load_residual_resist, 168);
OSDI_AT(load_residual_react, 176);
OSDI_AT(load_limit_rhs_resist, 184);
OSDI_AT(load_limit_rhs_react, 192);
OSDI_AT(load_spice_rhs_dc, 200);
OSDI_AT(load_spice_rhs_tran, 208);
OSDI_AT(load_jacobian_resist, 216);
OSDI_AT(load_jacobian_react, 224);
OSDI_AT(load_jacobian_tran, 232);
OSDI_AT(given_flag_model, OSDI_0_3_DESCRIPTOR_SIZE);  // 240: where the OSDI 0.3 descriptor ends
OSDI_AT(given_flag_instance, 248);
OSDI_AT(num_resistive_jacobian_entries, 256);
OSDI_AT(num_reactive_jacobian_entries, 260);
OSDI_AT(write_jacobian_array_resist, 264);
OSDI_AT(write_jacobian_array_react, 272);
OSDI_AT(num_inputs, 280);
OSDI_AT(inputs, 288);
OSDI_AT(load_jacobian_with_offset_resist, 296);
OSDI_AT(load_jacobian_with_offset_react, 304);
OSDI_AT(unknown_nature, 312);
OSDI_AT(residual_nature, 320);
OSDI_AT(noise_source_type, 328);
OSDI_AT(load_noise_params, 336);
OSDI_AT(module_flags, 344);
#undef OSDI_AT
static_assert(offsetof(OsdiSimInfo, abstime) == 32 && offsetof(OsdiSimInfo, prev_solve) == 40 &&
              offsetof(OsdiSimInfo, flags) == 64);
static_assert(offsetof(OsdiNode, resist_residual_off) == 24 && offsetof(OsdiNode, is_flow) == 40);
static_assert(offsetof(OsdiJacobianEntry, react_ptr_off) == 8 && offsetof(OsdiJacobianEntry, flags) == 12);
static_assert(offsetof(OsdiParamOpvar, description) == 16 && offsetof(OsdiParamOpvar, flags) == 32 &&
              offsetof(OsdiParamOpvar, len) == 36);
// Flags that share a word are distinct bits.
static_assert((JACOBIAN_ENTRY_RESIST & JACOBIAN_ENTRY_REACT) == 0 && (ACCESS_FLAG_SET & ACCESS_FLAG_INSTANCE) == 0);
static_assert((CALC_RESIST_RESIDUAL | CALC_REACT_RESIDUAL | CALC_RESIST_JACOBIAN | CALC_REACT_JACOBIAN |
               CALC_RESIST_LIM_RHS | CALC_REACT_LIM_RHS) == (1 | 2 | 4 | 8 | 64 | 128));
static_assert((ANALYSIS_DC | ANALYSIS_STATIC) == (2048 | 32768) && ENABLE_LIM == 256 && INIT_LIM == 512);
// VerA's own layout struct is copied by the emitter as an array of uint32_t.
static_assert(sizeof(vams_osdi_layout) == VAMS_OSDI_LAYOUT_WORDS * sizeof(uint32_t) &&
              offsetof(vams_osdi_module, layout) == sizeof(void*) &&
              offsetof(vams_osdi_module, options) == sizeof(void*) + sizeof(vams_osdi_layout));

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

std::string model() {
  return std::string(kPrelude) + kModel;
}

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
  for (const auto& j : out.jacobian)
    v[contribs + (j.reactive ? size_t(contribs) * nets : 0) + size_t(ordinal[j.contribInst]) * nets + j.net] += j.value;
  return v;
}
bool close(double a, double b, double tolerance = 1e-9) {
  return std::fabs(a - b) <= tolerance * std::max({1.0, std::fabs(a), std::fabs(b)});
}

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
  for (double va : {-0.4, 0.0, 0.29, 0.31, 0.9}) {  // both sides of the branch
    EvalInput in;
    in.netPotentials = {va, 0.05, 0.1};
    in.params = original.paramDefaults;
    in.ddt.assign(original.numStates, 0.25);
    std::vector<double> want = reference(original, in), got = reference(flat, in);
    CHECK_EQ(got.size(), want.size());
    for (size_t i = 0; i < want.size(); ++i) CHECK(close(got[i], want[i], 1e-14));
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
    auto options =
        parseArgs(std::vector<std::string>{"--emit=lib", "--target-cpu=x86-64-v3", "--codegen-units=5", "many.va"});
    options->hasSourceText = true;
    options->sourceText = source;
    auto c = std::make_unique<Compilation>(*options);
    runPipeline(*c, pool);
    return c;
  };
  ThreadPool pool(4);
  auto serial = build(nullptr), parallel = build(&pool);
  CHECK(!serial->diags.hasErrors());
  CHECK(serial->objects.size() >= size_t(5));  // a unit is one or more LLVM modules
  CHECK_EQ(serial->modelNames.size(), size_t(12));
  CHECK(serial->objects == parallel->objects);  // byte for byte
  CHECK(
      serial->objects[0].starts_with("\x7f"
                                     "ELF"));
}

TEST(an_executable_does_not_embed_the_timing_report) {
  // --time and --stats print to the standard error; the testbench embeds the compiler's
  // diagnostics only, so the executable is the same bytes with and without them.
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-time-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string src = (dir / "tb.va").string(), exe = (dir / "tb").string();
  {
    std::ofstream f(src);
    f << "//! bias V(a) = 1\n"
      << kPrelude << "module tb(a);\n  inout a;\n  electrical a;\n  real unused;\n  analog I(a) <+ V(a);\nendmodule\n";
  }
  auto bytes = [&](std::vector<std::string> extra) {
    std::vector<std::string> args{"--emit=exe", "-O0", "-o", exe, src};
    args.insert(args.begin(), extra.begin(), extra.end());
    std::string out, err;
    int rc = runCompiler(parseArgs(args).value(), out, err);
    if (rc != 0) std::fprintf(stderr, "%s\n", err.c_str());
    CHECK_EQ(rc, 0);
    std::ifstream f(exe, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(f), {});
  };
  std::string plain = bytes({}), timed = bytes({"--time", "--stats"});
  CHECK(!plain.empty());
  CHECK(plain == timed);
  fs::remove_all(dir);
}

TEST(a_program_refuses_a_parameter_that_is_no_number) {
  // As `vera --run --param`: `1k` is not 1 and `abc` is not 0.
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-param-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string bench = "//! bias V(a) = 1\n";
  for (const std::string& head :
       {bench, std::string()}) {  // the testbench's program, and the one that evaluates a point
    const std::string src = (dir / "p.va").string(), exe = (dir / "p").string();
    std::ofstream(src)
        << head << kPrelude
        << "module p(a);\n  inout a;\n  electrical a;\n  parameter real r = 2;\n  analog I(a) <+ V(a)/r;\nendmodule\n";
    std::string out, err;
    const std::vector<std::string> args{"--emit=exe", "-O0", "-o", exe, src};
    CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
    auto status = [&](const std::string& value) {
      const int raw = std::system((exe + (head.empty() ? " r=" : " --param r=") + value + " >/dev/null 2>&1").c_str());
      return WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
    };
    CHECK_EQ(status("4"), 0);
    CHECK_EQ(status("1e3"), 0);
    for (const char* wrong : {"1k", "abc", "", "4x"}) CHECK(status(wrong) > 0);
  }
  fs::remove_all(dir);
}

TEST(a_mixed_program_refuses_a_parameter_its_digital_half_has_read) {
  // The digital half was elaborated with W = 4 when the program was built: another W for the analog half alone is wrong.
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-mixed-param-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string src = (dir / "p.vams").string(), exe = (dir / "p").string();
  std::ofstream(src) << "//! solve\n//! time 0\n"
                     << kPrelude
                     << "module p(a);\n  inout a;\n  electrical a;\n  parameter integer W = 4;\n"
                        "  parameter real r = 2;\n  reg [W-1:0] q;\n  initial q = W;\n"
                        "  analog I(a) <+ V(a)/r + W * q[0];\nendmodule\n";
  std::string out, err;
  const std::vector<std::string> args{"--emit=exe", "-O0", "-o", exe, src};
  CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
  auto status = [&](const std::string& setting) {
    const int raw = std::system((exe + " --param " + setting + " >/dev/null 2>&1").c_str());
    return WIFEXITED(raw) ? WEXITSTATUS(raw) : -1;
  };
  CHECK_EQ(status("W=4"), 0);
  CHECK_EQ(status("r=3"), 0);
  CHECK_EQ(status("W=6"), 2);
  fs::remove_all(dir);
}

TEST(a_shared_library_can_be_loaded_and_called_through_the_abi) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string src = (dir / "dev.va").string(), lib = (dir / "libdev.so").string(),
              archive = (dir / "libdev.a").string();
  {
    std::ofstream f(src);
    f << model();
  }
  for (std::vector<std::string> args : {std::vector<std::string>{"--emit=shared", "-o", lib, src},
                                        std::vector<std::string>{"--emit=lib", "-o", archive, src}}) {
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
    CHECK(m->contribs[0].flow == 1 && m->contribs[2].neg == -1);  // I(c): to ground

    auto c = compileText(model(), {"--stop-after=opt"}, "t.va");
    const AmirModule& am = c->amir.modules.at(0);
    EvalInput in;
    in.netPotentials = {0.7, 0.1, 0.2};
    in.params = am.paramDefaults;
    std::vector<double> cache(m->num_cache + 1);
    m->setup(in.params.data(), in.temperature, cache.data());

    // Node form: the sparse entries scattered into dense matrices must be the
    // interpreter's contributions folded into rows (+ at the positive net, - at the negative
    // one), and nothing outside the exported pattern may be non-zero there.
    CHECK_EQ(m->num_terminals, 3u);
    CHECK(m->eval_nodes != nullptr && m->eval_nodes_resist != nullptr && m->eval_nodes_batch != nullptr &&
          m->node_form_missing == nullptr);
    // every current of this model depends on every potential (sparse patterns: the node-form plan test below)
    CHECK_EQ(m->num_jac_entries, 9u);
    CHECK(m->param_info != nullptr && (m->param_info[0].flags & VAMS_PARAM_RANGE) && m->param_info[0].lo == 0.0 &&
          !(m->param_info[0].flags & VAMS_PARAM_LO_INCLUSIVE));
    CHECK((m->param_info[2].flags & VAMS_PARAM_LO_INCLUSIVE) != 0 && std::isinf(m->param_info[2].hi));
    CHECK(!(m->node_form_flags & VAMS_NODES_CONST_RESIST) && !(m->node_form_flags & VAMS_NODES_CONST_REACT));
    for (uint32_t i = 0; i < m->num_nets; ++i)
      CHECK((m->node_flags[i] & VAMS_NODE_TERMINAL) && (m->node_flags[i] & VAMS_NODE_RESIST));
    // the charge flows a -> b
    CHECK((m->node_flags[0] & VAMS_NODE_REACT) && (m->node_flags[1] & VAMS_NODE_REACT) &&
          !(m->node_flags[2] & VAMS_NODE_REACT));
    {
      size_t nets = m->num_nets, entries = m->num_jac_entries;
      EvalOutput ref;  // (every ddt() 0: the resistive part)
      evaluate(am, in, ref);
      std::vector<double> wantI(nets, 0.0), wantQ(nets, 0.0), wantG(nets * nets, 0.0), wantC(nets * nets, 0.0);
      double charge = 0.0;
      auto stamp = [&](std::vector<double>& rows, uint32_t inst, size_t width, size_t column, double value) {
        const ir::Inst& c = am.body.insts[inst];
        if (c.a != kNone32) rows[c.a * width + column] += value;
        if (c.b != kNone32) rows[c.b * width + column] -= value;
      };
      for (const auto& k : ref.contributions) stamp(wantI, k.inst, 1, 0, k.value);
      for (const auto& j : ref.jacobian) stamp(j.reactive ? wantC : wantG, j.contribInst, nets, j.net, j.value);
      for (const auto& k : ref.contributions)  // `I(a, b) <+ ddt(q)`: its charge is the ddt's operand
        if (const ir::Inst& v = am.body.insts[am.body.insts[k.inst].c]; static_cast<AOp>(v.op) == AOp::Ddt)
          stamp(wantQ, k.inst, 1, 0, charge = ref.values[v.a]);
      CHECK(charge != 0.0);
      std::vector<double> RES(nets, 9.0), CHG(nets, 9.0), JR(entries, 0.0), JQ(entries, 0.0), RES2(nets, 9.0),
          JR2(entries, 0.0);
      m->eval_nodes(in.netPotentials.data(), in.params.data(), cache.data(), in.temperature, in.abstime, RES.data(),
                    CHG.data(), JR.data(), JQ.data(), nullptr, nullptr, nullptr);
      m->eval_nodes_resist(in.netPotentials.data(), in.params.data(), cache.data(), in.temperature, in.abstime,
                           RES2.data(), JR2.data(), nullptr, nullptr, nullptr);
      std::vector<double> gotG(nets * nets, 0.0), gotC(nets * nets, 0.0);
      for (size_t k = 0; k < entries; ++k) {
        const vams_jacobian_entry& e = m->jac_entries[k];
        CHECK(e.row < nets && e.col < nets && (e.flags & (VAMS_JAC_RESIST | VAMS_JAC_REACT)) != 0);
        // sorted, no duplicates
        if (k > 0) CHECK(std::pair(m->jac_entries[k - 1].row, m->jac_entries[k - 1].col) < std::pair(e.row, e.col));
        if (e.flags & VAMS_JAC_RESIST) gotG[e.row * nets + e.col] = JR[k];
        if (e.flags & VAMS_JAC_REACT) gotC[e.row * nets + e.col] = JQ[k];
        if (e.flags & VAMS_JAC_RESIST) CHECK(close(JR2[k], JR[k], 1e-12));
        // q is nonlinear in V(a, b)
        if (e.flags & VAMS_JAC_REACT) CHECK_EQ(VAMS_JAC_REACT_TIME(e.flags), VAMS_TIME_BIAS);
      }
      double scaleQ = 0.0;
      for (double v : wantC) scaleQ = std::max(scaleQ, std::fabs(v));
      CHECK(scaleQ > 0.0);
      for (size_t i = 0; i < nets; ++i) {
        CHECK(close(RES[i], wantI[i], 1e-12));
        CHECK(close(RES2[i], RES[i], 1e-12));
        CHECK(std::fabs(CHG[i] - wantQ[i]) <= 1e-9 * std::fabs(charge));
      }
      for (size_t i = 0; i < nets * nets; ++i) {
        CHECK(close(gotG[i], wantG[i], 1e-12));
        CHECK(std::fabs(gotC[i] - wantC[i]) <= 1e-9 * scaleQ);
      }
    }
    dlclose(handle);
  }
  fs::remove_all(dir);
}

TEST(an_osdi_library_exports_the_osdi_symbols_and_follows_the_parameter_scheme) {
  namespace fs = std::filesystem;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-osdi-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::string src = (dir / "two.va").string(), lib = (dir / "two.osdi").string();
  {
    std::ofstream f(src);
    f << kPrelude
      << "module vres(p, n);\n  inout p, n;\n  electrical p, n;\n"
         "  parameter real r = 1k from (0:inf);\n  parameter integer m = 2 from [1:16];\n"
         "  analog I(p, n) <+ m * V(p, n) / r;\nendmodule\n"
         "module vcap(a, b);\n  inout a, b;\n  electrical a, b, mid;\n  parameter real c = 1p from [0:inf);\n"
         "  analog begin\n    I(a, mid) <+ V(a, mid) * 1m;\n    I(mid, b) <+ ddt(c * V(mid, b));\n  end\nendmodule\n";
  }
  std::string out, err;
  int rc = runCompiler(parseArgs(std::vector<std::string>{"--emit=osdi", "-o", lib, src}).value(), out, err);
  if (rc != 0) std::fprintf(stderr, "%s\n", err.c_str());
  CHECK_EQ(rc, 0);
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (handle) {
    auto u32 = [&](const char* name) {
      const uint32_t* p = static_cast<const uint32_t*>(dlsym(handle, name));
      CHECK(p != nullptr);
      return p ? *p : ~0u;
    };
    CHECK_EQ(u32("OSDI_VERSION_MAJOR"), 0u);
    CHECK_EQ(u32("OSDI_VERSION_MINOR"), 4u);
    CHECK_EQ(u32("OSDI_NUM_DESCRIPTORS"), 2u);  // one per analog module
    CHECK_EQ(u32("OSDI_DESCRIPTOR_SIZE"), 352u);
    CHECK(u32("OSDI_NATURES_LEN") == 2 && u32("OSDI_DISCIPLINES_LEN") == 0);  // Voltage and Current
    const OsdiDescriptor* d = static_cast<const OsdiDescriptor*>(dlsym(handle, "OSDI_DESCRIPTORS"));
    osdi_log_ptr* log = static_cast<osdi_log_ptr*>(dlsym(handle, "osdi_log"));
    CHECK(d != nullptr && log != nullptr && *log == nullptr);
    // Nothing of VerA's own interface leaks out of an OSDI library.
    CHECK(dlsym(handle, "vams_model_vres") == nullptr && dlsym(handle, "vres_eval_nodes") == nullptr &&
          dlsym(handle, "vams_osdi_eval") == nullptr && dlsym(handle, "vres_osdi_eval") == nullptr &&
          dlsym(handle, "vams_models") == nullptr);
    if (d && log) {
      const OsdiDescriptor& res = d[0];
      const OsdiDescriptor& cap = d[1];
      CHECK_EQ(std::string(res.name), std::string("vres"));
      CHECK_EQ(std::string(cap.name), std::string("vcap"));
      // vres: two terminals, a full 2x2 resistive pattern, no charge anywhere.
      CHECK(res.num_nodes == 2 && res.num_terminals == 2 && res.num_jacobian_entries == 4 &&
            res.num_resistive_jacobian_entries == 4 && res.num_reactive_jacobian_entries == 0);
      CHECK(res.nodes[0].react_residual_off == OSDI_NO_OFFSET &&
            res.jacobian_entries[0].react_ptr_off == OSDI_NO_OFFSET &&
            res.jacobian_entries[0].flags == JACOBIAN_ENTRY_RESIST);
      CHECK(!res.nodes[0].is_flow && std::string(res.nodes[1].name) == "n" && std::string(res.nodes[0].units) == "V" &&
            std::string(res.nodes[0].residual_units) == "A");
      // vcap: the internal node comes after the terminals; only the (mid, b) block is reactive.
      CHECK(cap.num_nodes == 3 && cap.num_terminals == 2 && std::string(cap.nodes[2].name) == "mid");
      CHECK(cap.num_jacobian_entries == 7 && cap.num_resistive_jacobian_entries == 4 &&
            cap.num_reactive_jacobian_entries == 4);
      CHECK(cap.nodes[0].react_residual_off == OSDI_NO_OFFSET && cap.nodes[1].react_residual_off != OSDI_NO_OFFSET &&
            cap.nodes[2].react_residual_off != OSDI_NO_OFFSET);
      // The reference compiler's parameter ids: instance side, $mfactor, model side.
      CHECK(res.num_params == 5 && res.num_instance_params == 3 && res.num_opvars == 0);
      CHECK_EQ(std::string(res.param_opvar[0].name[0]), std::string("r"));
      CHECK_EQ(std::string(res.param_opvar[2].name[0]), std::string("$mfactor"));
      CHECK_EQ(std::string(res.param_opvar[4].name[0]), std::string("m"));
      CHECK(res.param_opvar[0].flags == (PARA_TY_REAL | PARA_KIND_INST) &&
            res.param_opvar[1].flags == (PARA_TY_INT | PARA_KIND_INST) && res.param_opvar[4].flags == PARA_TY_INT);
      CHECK(res.param_opvar[0].num_alias == 0 && res.param_opvar[0].len == 0 &&
            std::string(res.param_opvar[2].description) == "multiplicity");
      CHECK(res.num_collapsible == 0 && res.num_noise_src == 0 && res.num_states == 0 &&
            res.bound_step_offset == OSDI_NO_OFFSET);
      CHECK(res.num_inputs == 2 && res.inputs[1].node_1 == 1 && res.inputs[1].node_2 == OSDI_NO_OFFSET &&
            res.load_jacobian_with_offset_resist && res.load_noise_params && res.module_flags == 0);
      const OsdiNature_0_4* natures = static_cast<const OsdiNature_0_4*>(dlsym(handle, "OSDI_NATURES"));
      CHECK(natures && res.unknown_nature[0].ref_type == NATREF_NATURE &&
            std::string(natures[res.unknown_nature[0].index].name) == "Voltage" &&
            std::string(natures[res.residual_nature[1].index].name) == "Current");

      // A simulator's first steps, in process: blobs, access, setup.
      // 8-byte aligned is enough for doubles and pointers
      std::vector<double> modelBlob(res.model_size / 8 + 2, 0.0), instBlob(res.instance_size / 8 + 2, 0.0);
      void* model = modelBlob.data();
      void* inst = instBlob.data();
      CHECK(res.access(inst, model, 5, 0) == nullptr &&
            res.access(nullptr, model, 0, ACCESS_FLAG_INSTANCE) == nullptr &&
            res.access(inst, nullptr, 3, 0) == nullptr);
      // an instance parameter without the instance flag: the model card's value
      CHECK(res.access(inst, model, 0, 0) == res.access(inst, model, 3, 0));
      CHECK(res.access(inst, model, 0, ACCESS_FLAG_INSTANCE) != res.access(inst, model, 3, 0));
      // $mfactor lives in the instance only
      CHECK(res.access(inst, model, 2, 0) == res.access(inst, model, 2, ACCESS_FLAG_INSTANCE));
      // model: r = 500
      *static_cast<double*>(res.access(inst, model, 3, ACCESS_FLAG_SET)) = 500.0;
      // instance: m = 4
      *static_cast<int32_t*>(res.access(inst, model, 1, ACCESS_FLAG_SET | ACCESS_FLAG_INSTANCE)) = 4;
      CHECK(res.given_flag_model(model, 3) == 1 && res.given_flag_model(model, 4) == 0 &&
            res.given_flag_model(model, 0) == 0);
      CHECK(res.given_flag_instance(inst, 1) == 1 && res.given_flag_instance(inst, 0) == 0 &&
            res.given_flag_instance(inst, 3) == 0);
      OsdiSimParas paras{};
      OsdiInitInfo info{7, 7, nullptr};
      int self = 0;
      res.setup_model(&self, model, &paras, &info);
      CHECK(info.flags == 0 && info.num_errors == 0 && info.errors == nullptr);
      // the default was written back into the slot
      CHECK_EQ(*static_cast<int32_t*>(res.access(inst, model, 4, 0)), 2);
      res.setup_instance(&self, inst, model, 300.15, 2, &paras, &info);
      CHECK(info.flags == 0 && info.num_errors == 0);
      // inherited from the model card
      CHECK_EQ(*static_cast<double*>(res.access(inst, model, 0, ACCESS_FLAG_INSTANCE)), 500.0);
      // $mfactor defaults to 1
      CHECK_EQ(*static_cast<double*>(res.access(inst, model, 2, 0)), 1.0);
      // More terminals connected than the device has: fatal, logged through osdi_log.
      static std::string logged;
      logged.clear();
      *log = [](void*, const char* msg, uint32_t lvl) {
        logged += std::to_string(lvl) + ":" + msg;
      };
      res.setup_instance(&self, inst, model, 300.15, 3, &paras, &info);
      CHECK((info.flags & EVAL_RET_FLAG_FATAL) != 0);
      CHECK(logged.starts_with("5:") && logged.ends_with("\n") && logged.find("3 terminals") != std::string::npos);
      // ... and an instance that was not set up is refused by eval.
      std::vector<double> x(3, 0.0);
      OsdiSimInfo sim{};
      sim.prev_solve = x.data();
      CHECK((res.eval(&self, inst, model, &sim) & EVAL_RET_FLAG_FATAL) != 0);
      // Set up again (the simulator may), evaluate: I = m * V / r = 4 * 1 / 500 out of p.
      res.setup_instance(&self, inst, model, 300.15, 2, &paras, &info);
      CHECK(info.flags == 0);
      uint32_t* mapping = reinterpret_cast<uint32_t*>(static_cast<char*>(inst) + res.node_mapping_offset);
      mapping[0] = 1;
      mapping[1] = 2;
      x = {0.0, 1.0, 0.0};
      sim.flags = CALC_RESIST_RESIDUAL | CALC_RESIST_JACOBIAN | ANALYSIS_DC | ANALYSIS_STATIC;
      CHECK_EQ(res.eval(&self, inst, model, &sim), 0u);
      std::vector<double> rhs(3, 0.0);
      res.load_residual_resist(inst, model, rhs.data());
      CHECK(rhs[0] == 0.0 && close(rhs[1], 0.008, 1e-15) && close(rhs[2], -0.008, 1e-15));
      *log = nullptr;
    }
    dlclose(handle);
  }
  // A potential contribution: its branch current is a node of the device (is_flow).
  {
    std::ofstream f(src);
    f << kPrelude << "module vsrc(a, b);\n  inout a, b;\n  electrical a, b;\n  analog V(a, b) <+ 1.5;\nendmodule\n";
  }
  out.clear(), err.clear();
  std::string flowLib = (dir / "flows.osdi").string();  // another file: dlopen may keep the first one
  CHECK_EQ(runCompiler(parseArgs(std::vector<std::string>{"--emit=osdi", "-o", flowLib, src}).value(), out, err), 0);
  if (void* handle = dlopen(flowLib.c_str(), RTLD_NOW | RTLD_LOCAL)) {
    const OsdiDescriptor* d = static_cast<const OsdiDescriptor*>(dlsym(handle, "OSDI_DESCRIPTORS"));
    CHECK(d && d->num_nodes == 3 && d->num_terminals == 2 && d->nodes[2].is_flow &&
          std::string(d->nodes[2].name) == "I(a,b)" && !d->nodes[0].is_flow);
    dlclose(handle);
  } else {
    CHECK(false);
  }
  err.clear();
  CHECK_EQ(runCompiler(parseArgs(std::vector<std::string>{"--emit=lib", "-o", (dir / "libv.a").string(), src}).value(),
                       out, err),
           0);
  // Parameters come from the netlist, so they cannot be frozen into an OSDI library.
  err.clear();
  CHECK_EQ(runCompiler(parseArgs(std::vector<std::string>{"--emit=osdi", "--freeze-params", "-o", lib, src}).value(),
                       out, err),
           2);
  CHECK(err.find("--freeze-params") != std::string::npos);
  fs::remove_all(dir);
}

TEST(emit_options_parse_and_reject_other_kinds) {
  auto ok = parseArgs(
      std::vector<std::string>{"--emit=shared", "-O3", "--vector-width=4", "--freeze-params", "--fast-math", "x.va"});
  CHECK(ok.has_value());
  CHECK(ok->emit == EmitKind::SharedLib && ok->codegen.optLevel == 3 && ok->codegen.vectorWidth == 4);
  CHECK(ok->codegen.freezeParams && ok->codegen.fastMath);
  auto c = parseArgs(std::vector<std::string>{"--emit=c", "x.va"});
  CHECK(!c.has_value() && c.error().find("exe, lib, shared, osdi, rtlil or core") != std::string::npos);
  auto osdi = parseArgs(std::vector<std::string>{"--emit=osdi", "--osdi-calc=all", "x.va"});
  CHECK(osdi.has_value() && osdi->emit == EmitKind::Osdi && osdi->codegen.osdiCalcAll);
  CHECK(!parseArgs(std::vector<std::string>{"--osdi-calc=some", "x.va"}).has_value());
  CodegenOptions bad;
  bad.vectorWidth = 3;
  CHECK(!resolveTarget(bad).has_value());
  CHECK_EQ(defaultOutputName(EmitKind::StaticLib, "dir/rc.va"), std::string("librc.a"));
  CHECK_EQ(defaultOutputName(EmitKind::SharedLib, "rc.va"), std::string("librc.so"));
  CHECK_EQ(defaultOutputName(EmitKind::Executable, "rc.va"), std::string("rc"));
  CHECK_EQ(defaultOutputName(EmitKind::Osdi, "dir/rc.va"), std::string("rc.osdi"));
}

TEST(the_node_form_classifies_ddt_and_binding_times) {
  auto form = [&](const std::string& body, const char* decls = "") {  // --dump=kernel, from the node form on
    std::string text =
        std::string(kPrelude) +
        "module m(a, b);\n  inout a, b;\n  electrical a, b, i;\n  parameter real g = 1m;\n  parameter real c = 1p;\n" +
        decls + "  analog begin\n" + body + "  end\nendmodule\n";
    auto comp = compileText(text, {"--stop-after=opt"}, "t.va");
    CHECK(!comp->diags.hasErrors());
    std::string out;
    CHECK_EQ(printKernelDump(comp->amir.modules.at(0), CodegenOptions(), comp->strings, out), std::string());
    const size_t at = out.find("  node form:");
    return at == std::string::npos ? std::string() : out.substr(at);
  };
  auto has = [](const std::string& text, const char* part) {
    return text.find(part) != std::string::npos;
  };
  // A linear RC: every entry is known at setup time; the pattern leaves the untouched pairs out.
  const std::string rc = form("I(a, i) <+ g * V(a, i);\n I(i, b) <+ ddt(c * V(i, b));\n");
  CHECK(has(rc,
            "3 nodes (3 nets, 0 branch flows, 0 implicit), 7 Jacobian entries (4 resistive, none depends on the bias, "
            "4 reactive, none depends on the bias)"));
  CHECK(!has(rc, "(a, b)") && !has(rc, "(b, a)") && has(rc, "charge into: b i\n"));
  CHECK(has(rc, "(i, i)  resist:param  react:param\n") && has(rc, "(a, a)  resist:param\n") && !has(rc, "bias\n"));
  // A constant conductance is a compile-time entry; an exponential one depends on the bias.
  const std::string mixed = form("I(a, b) <+ 2.0 * V(a, b);\n I(a, b) <+ exp(V(a));\n");
  CHECK(has(mixed, "(a, b)  resist:const\n") && has(mixed, "(a, a)  resist:bias\n") && !has(mixed, "none depends"));
  // What a condition guards is not known before it is decided; what the temperature enters, at the set-up.
  CHECK(has(form("if (g > 0.5) I(a, b) <+ g * V(a, b);\n"), "(a, a)  resist:bias\n"));
  CHECK(has(form("I(a, b) <+ g * V(a, b) / $vt;\n"), "(a, a)  resist:temp\n"));
  // Linear uses of ddt: scaled by a parameter, negated, under a parameter condition.
  for (const char* body : {"I(a, b) <+ g * V(a, b) - 2.0 * g * ddt(c * V(a, b)) / (c + 1.0);\n",
                           "if (g > 0.5) I(a, b) <+ ddt(c * V(a, b)); else I(a, b) <+ -ddt(V(a, b));\n"})
    CHECK(has(form(body), " 0 implicit)"));
  // Not linear: a bias-dependent factor, a function of the derivative, a derivative of a derivative, a condition of the
  // bias: an unknown of its own.
  for (const char* body : {"I(a, b) <+ V(a, b) * ddt(c * V(a, b));\n", "I(a, b) <+ tanh(ddt(c * V(a, b)));\n",
                           "I(a, b) <+ ddt(ddt(c * V(a, b)));\n", "I(a, b) <+ ddt(c * V(a, b)) / V(a);\n",
                           "x = ddt(c * V(a, b));\n if (V(a) > 0.5) I(a, b) <+ x;\n"})
    CHECK(!has(form(body, "  real x;\n"), " 0 implicit)"));
  // A potential contribution makes the branch's flow an unknown.
  CHECK(has(form("V(a, b) <+ g * V(i);\n"), "1 branch flows"));
}

// A Verilog-AMS library, as a user builds it (no --testbench-device): the digital behaviour of
// each module is what `vera --run` simulates, x and z included, whether the module has an
// analog part too or not. (Until ABI 17 it was a two-state model: `q <= ~q` counted from 0.)
TEST(a_mixed_signal_library_serves_the_analog_and_the_digital_side) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-ms-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string modules =
      std::string(kPrelude) +
      "module mixed(clk, en, out, flag, gated);\n"
      "  input clk, en;\n  inout out;\n  output flag, gated;\n"
      "  electrical out;\n  reg flag;\n  wire gated;\n"
      "  analog I(out) <+ V(out) / 50.0;\n"
      "  assign gated = flag & en;\n"
      "  always @(posedge clk) flag <= ~flag;\n"
      "endmodule\n"
      "module counter(clk, q);\n  input clk;\n  output q;\n  reg q;\n  always @(negedge clk) q <= ~q;\nendmodule\n"
      "module bus(clk, en, rst, q, b);\n  input clk, en, rst;\n  output [2:0] q;\n  output b;\n  reg [2:0] q;\n  "
      "assign b = en ? q[1] : 1'bz;\n"
      "  always @(posedge clk) q <= rst ? 3'd6 : q + 1;\nendmodule\n"
      "module order(clk, d, a, c);\n  input clk, d;\n  output a, c;\n  reg a, c;\n  wire g;\n  assign g = clk & d;\n"
      "  always @(posedge clk) a <= d;\n  always @(posedge g) c <= a;\nendmodule\n";
  auto compile = [&](std::vector<std::string> args, const std::string& text, const char* file, std::string& out) {
    const std::string path = (dir / file).string();
    std::ofstream(path) << text;
    args.push_back(path);
    std::string err;
    const int rc = runCompiler(parseArgs(args).value(), out, err);
    if (rc != 0) std::fprintf(stderr, "%s\n", err.c_str());
    CHECK_EQ(rc, 0);
  };
  const std::string lib = (dir / "libmixed.so").string();
  std::string none;
  compile({"--emit=shared", "-o", lib}, modules, "modules.vams", none);
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (!handle) return;
  CHECK_EQ(*static_cast<const uint32_t*>(dlsym(handle, "vams_model_count")), 4u);
  CHECK(dlsym(handle, "vams_library_mixed") == nullptr);  // nothing here is shared between the halves
  auto model = [&](const std::string& name) {
    return static_cast<const vams_model*>(dlsym(handle, ("vams_model_" + name).c_str()));
  };
  const vams_model* m = model("mixed");
  CHECK(m && m->digital && m->eval_nodes && m->contract && m->num_contribs == 1);  // one descriptor, both parts
  CHECK(model("counter") && model("counter")->digital && !model("counter")->eval_nodes && !model("counter")->contract);
  if (m && m->eval_nodes) {  // I(out) = V(out) / 50, the current out of node `out` into the device
    std::vector<double> V(m->num_nets, 0.0), P(m->num_params + 1), cache(m->num_cache + 1), RES(m->num_nets, 9.0),
        CHG(m->num_nets, 9.0), JR(m->num_jac_entries + 1), JQ(m->num_jac_entries + 1);
    uint32_t outNode = 0;
    for (uint32_t i = 0; i < m->num_nets; ++i)
      if (std::string(m->net_names[i]) == "out") V[outNode = i] = 2.5;
    if (m->setup) m->setup(P.data(), 300.15, cache.data());
    m->eval_nodes(V.data(), P.data(), cache.data(), 300.15, 0.0, RES.data(), CHG.data(), JR.data(), JQ.data(), nullptr,
                  nullptr, nullptr);
    CHECK(close(RES[outNode], 0.05));
    CHECK(m->num_jac_entries == 1 && m->jac_entries[0].row == outNode && m->jac_entries[0].col == outNode &&
          close(JR[0], 0.02));
  }
  // The same steps through the library and through a bench under --run, which runs it to its end
  // when nothing is analog: the modules without the analog line and its net. A step: inputs, one time unit apart.
  struct Case {
    const char* module;
    std::vector<const char*> inputs, outputs;
    std::vector<std::string> steps;  // a character per input
  };
  const Case cases[] = {
      {"mixed", {"clk", "en"}, {"flag", "gated"}, {"00", "10", "00", "11", "01", "10", "z1", "11"}},
      {"counter", {"clk"}, {"q"}, {"0", "1", "0", "1", "0", "x", "0"}},
      {"bus",
       {"clk", "en", "rst"},
       {"q", "b"},
       {"000", "110", "001", "111", "010", "110", "010", "100", "0x0", "110", "010"}},
      {"order", {"clk", "d"}, {"a", "c"}, {"00", "10", "01", "11", "00", "11", "01", "11", "10", "11"}}};
  std::string digital = modules;
  for (const std::string line : {"  analog I(out) <+ V(out) / 50.0;\n", "  electrical out;"})
    digital.erase(digital.find(line), line.size());
  for (const Case& t : cases) {
    std::string bench = digital + "module bench;\n", list, ports, format, values, viaLibrary, viaRun;
    const vams_digital* d = model(t.module) ? model(t.module)->digital : nullptr;
    CHECK(d != nullptr);
    if (!d) continue;
    auto port = [&](const std::string& name) {
      for (uint32_t p = 0; p < d->num_ports; ++p)
        if (name == d->port_names[p]) return p;
      ut::fail(__FILE__, __LINE__, name + " is no port of the library's " + t.module);
      return 0u;
    };
    for (const char* i : t.inputs)
      bench += std::string("  reg ") + i + ";\n", ports += std::string(ports.empty() ? "." : ", .") + i + "(" + i + ")";
    for (const char* o : t.outputs) {
      bench += std::format("  wire [{}:0] {};\n", d->port_width[port(o)] - 1, o);
      ports += std::format(", .{}({})", o, o), format += "%b ", values += std::string(", ") + o;
    }
    bench += std::string("  ") + t.module + " u(" + ports + ");\n  initial begin\n";
    void* inst = d->create(d);
    uint64_t now = 0;
    for (const std::string& step : t.steps) {
      for (size_t i = 0; i < t.inputs.size(); ++i) {
        const uint64_t a = step[i] == '1' || step[i] == 'x', b = step[i] == 'x' || step[i] == 'z';
        d->set(inst, port(t.inputs[i]), &a, &b, now);
        bench += std::format("    {} = 1'b{};\n", t.inputs[i], step[i]);
      }
      d->run_until(inst, now++);
      bench += "    #1 $display(\"" + format + "\"" + values + ");\n";
      for (const char* o : t.outputs) {
        uint64_t a = 0, b = 0;
        d->get(inst, port(o), &a, &b);
        for (uint32_t bit = d->port_width[port(o)]; bit-- > 0;)
          viaLibrary += "01zx"[(a >> bit & 1) | (b >> bit & 1) << 1];
        viaLibrary += ' ';
      }
      viaLibrary += '\n';
    }
    d->destroy(inst);
    compile({"--run", "-w"}, bench + "  end\nendmodule\n", "bench.vams", viaRun);
    CHECK_EQ(viaLibrary, viaRun);
    CHECK(viaRun.find('x') != std::string::npos);
  }
  dlclose(handle);
  fs::remove_all(dir);
}

// A loop without an end in a library: the instance is finished with 3, a run-time error; the host and the other instances
// go on.
TEST(an_endless_loop_in_a_digital_library_ends_its_instance_only) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-spin-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string lib = (dir / "spin.so").string(), path = (dir / "spin.v").string();
  std::ofstream(path) << "module spin(input clk, input go, output reg [7:0] q);\n  reg [7:0] n;\n  initial q = 0;\n"
                         "  always @(posedge clk) begin\n    n = 1;\n    while (go && n != 0) n = n | 1;\n"
                         "    q <= q + n;\n  end\nendmodule\n";
  std::string out, err;
  const std::vector<std::string> args{"--emit=shared", "-w", "-o", lib, path};
  CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (!handle) return;
  const vams_digital* d = static_cast<const vams_model*>(dlsym(handle, "vams_model_spin"))->digital;
  void* inst[2] = {d->create(d), d->create(d)};
  const uint64_t none = 0, one = 1;
  auto cycle = [&](void* i, uint64_t t, const uint64_t& go) {
    d->set(i, 0, &none, &none, t), d->set(i, 1, &go, &none, t), d->run_until(i, t);
    d->set(i, 0, &one, &none, t + 1), d->run_until(i, t + 1);
  };
  for (uint64_t t = 0; t < 8; t += 2) cycle(inst[0], t, t == 4 ? one : none), cycle(inst[1], t, none);
  uint64_t a = 0, b = 0;
  d->get(inst[1], 2, &a, &b);
  CHECK_EQ(d->finished(inst[0]), 3);
  CHECK_EQ(d->finished(inst[1]), 0);
  CHECK_EQ(a, 4u);
  CHECK(std::string(d->diagnostics(inst[0])).size() > 0);
  for (void* i : inst) d->destroy(i);
  dlclose(handle);
  fs::remove_all(dir);
}

// A primitive with a constant at an input that has edges in its table: in a library every object may move, a constant may not.
TEST(a_library_has_a_primitive_with_a_constant_input) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-udp-" + std::to_string(getpid()));
  fs::create_directories(dir);
  const std::string lib = (dir / "cell.so").string(), path = (dir / "cell.v").string();
  std::ofstream(path)
      << "primitive dffs(q, d, c, s);\n  output q; reg q; input d, c, s;\n  table\n    ? ? 0 : ? : 1;\n"
         "    0 r 1 : ? : 0;\n    1 r 1 : ? : 1;\n    ? n 1 : ? : -;\n    * ? 1 : ? : -;\n    ? ? r : ? : -;\n"
         "  endtable\nendprimitive\n"
         "module cell1(input clk, input s, output q, output p);\n  dffs a(q, 1'b0, clk, s);\n"
         "  dffs b(p, 1'b1, clk, 1'b1);\nendmodule\n";
  std::string out, err;
  const std::vector<std::string> args{"--emit=shared", "-w", "-o", lib, path};
  CHECK_EQ(runCompiler(parseArgs(args).value(), out, err), 0);
  void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
  CHECK(handle != nullptr);
  if (!handle) return;
  const vams_digital* d = static_cast<const vams_model*>(dlsym(handle, "vams_model_cell1"))->digital;
  void* inst = d->create(d);
  const uint64_t none = 0, one = 1;
  const auto at = [&](uint64_t t, const uint64_t& clk, const uint64_t& s) {
    d->set(inst, 0, &clk, &none, t), d->set(inst, 1, &s, &none, t), d->run_until(inst, t);
    uint64_t q[2], p[2];
    d->get(inst, 2, &q[0], &q[1]), d->get(inst, 3, &p[0], &p[1]);
    const auto said = [](const uint64_t v[2]) {
      return v[1] ? 'x' : char('0' + v[0]);
    };
    return std::string{said(q), said(p)};
  };
  CHECK_EQ(at(0, none, none), "1x");
  CHECK_EQ(at(1, none, one), "1x");
  CHECK_EQ(at(2, one, one), "01");
  CHECK_EQ(at(3, none, none), "11");
  d->destroy(inst);
  dlclose(handle);
  fs::remove_all(dir);
}

// Which models a Verilog-AMS library has: the digital half of the one module that shares signals with
// it is vams_library_mixed; everything else that is digital is a model, whichever input it comes from.
TEST(a_mixed_signal_library_holds_one_module_that_shares_signals) {
  namespace fs = std::filesystem;
  const fs::path dir = fs::temp_directory_path() / ("vera-ut-shared-" + std::to_string(getpid()));
  fs::create_directories(dir);
  auto source = [&](const char* name, const std::string& text) {
    std::ofstream(dir / name) << text;
    return (dir / name).string();
  };
  const std::string counter = source(
      "counter.vams",
      "module counter(clk, q);\n  input clk;\n  output q;\n  reg q;\n  always @(posedge clk) q <= ~q;\nendmodule\n");
  const std::string both =
      source("both.vams", std::string(kPrelude) +
                              "module adc(p, q);\n  inout p;\n  electrical p;\n  output q;\n  reg q;\n  always "
                              "@(cross(V(p) - 0.5)) q = V(p) > 0.5;\n  analog I(p) <+ V(p) / 1k;\nendmodule\n"
                              "module dac(d, p);\n  input d;\n  wire d;\n  inout p;\n  electrical p;\n  analog V(p) <+ "
                              "d ? 1.0 : 0.0;\nendmodule\n");
  const std::string alone =
      source("alone.vams", std::string(kPrelude) +
                               "module r(p, clk, q);\n  inout p;\n  electrical p;\n  input clk;\n  output q;\n  reg "
                               "q;\n  always @(posedge clk) q <= 1;\n  analog I(p) <+ V(p) / 1k;\nendmodule\n");
  int libraries = 0;  // each a file of its own: a loaded one may stay loaded
  // `name` (+: with a digital part), then `mixed <model>`
  auto models = [&](std::vector<std::string> args) -> std::string {
    const std::string lib = (dir / ("lib" + std::to_string(++libraries) + ".so")).string();
    args.insert(args.end(), {"--emit=shared", "-o", lib});
    std::string out, err, found;
    if (runCompiler(parseArgs(args).value(), out, err) != 0) return err;
    void* handle = dlopen(lib.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!handle) return dlerror();
    auto table = static_cast<const vams_model* const*>(dlsym(handle, "vams_models"));
    for (uint32_t i = 0; i < *static_cast<const uint32_t*>(dlsym(handle, "vams_model_count")); ++i)
      found += std::string(table[i]->name) + (table[i]->digital ? "+ " : " ");
    if (auto* half = static_cast<const vams_mixed*>(dlsym(handle, "vams_library_mixed")))
      found += std::string("mixed ") + half->model;
    dlclose(handle);
    return found;
  };
  CHECK_EQ(models({counter}), "counter+ ");
  CHECK_EQ(models({alone, counter}), "r+ counter+ ");
  CHECK_EQ(models({counter, alone}), "r+ counter+ ");
  CHECK_EQ(models({"--top=adc", both}), "adc mixed adc");
  CHECK_EQ(models({"--top=dac", both}), "dac mixed dac");
  // it used to leave one without its digital half
  CHECK(models({both}).find("a library holds one module that shares") != std::string::npos);
  CHECK(models({counter, both}).find("a library holds one module that shares") != std::string::npos);
  fs::remove_all(dir);
}

// Every tests/host/*.cva (Verilog-A), *.cvams (Verilog-AMS) and *.cv (Verilog; extensions of their own so that
// vera-test leaves them alone) is built with --emit=shared; each `//@ host[NAME]: ARGS` line runs the host with
// ARGS and compares its stdout with <stem>.NAME.expected (`//@ host: ARGS`:
// <stem>.expected); `//@ host-exit[NAME]: N` is the expected exit status (default 0).
// VERA_BLESS=1 rewrites the expectation files.
TEST(the_device_contract_serves_a_c_host) {
  namespace fs = std::filesystem;
#ifdef VAMS_CONTRACT_HOST
  std::string host = VAMS_CONTRACT_HOST;
#else
  std::string host = "build/vera-contract-host";
#endif
  if (const char* env = std::getenv("VERA_CONTRACT_HOST")) host = env;
  fs::path suite = "tests/host";
  if (!fs::exists(suite) || !fs::exists(host)) {
    std::fprintf(stderr, "    skipped: no %s or no %s (run from the source tree)\n", suite.c_str(), host.c_str());
    return;
  }
  const bool bless = std::getenv("VERA_BLESS") != nullptr;
  fs::path dir = fs::temp_directory_path() / ("vera-ut-contract-" + std::to_string(getpid()));
  fs::create_directories(dir);
  std::vector<fs::path> sources;
  for (const auto& e : fs::directory_iterator(suite))
    // .cv: Verilog (the event-driven digital model)
    if (e.path().extension() == ".cva" || e.path().extension() == ".cv" || e.path().extension() == ".cvams")
      sources.push_back(e.path());
  std::ranges::sort(sources);
  CHECK(!sources.empty());
  int runs = 0;
  for (const fs::path& src : sources) {
    std::ifstream in(src);
    std::string line, text;
    std::vector<std::tuple<std::string, std::string, int>> cases;  // name, args, exit
    std::map<std::string, int> exits;
    while (std::getline(in, line)) {
      auto take = [&](const char* key, std::string& name, std::string& rest) {
        if (!line.starts_with(key)) return false;
        size_t at = std::strlen(key);
        if (at < line.size() && line[at] == '[') {
          size_t close = line.find(']', at);
          name = line.substr(at + 1, close - at - 1);
          at = close + 1;
        }
        if (at >= line.size() || line[at] != ':') return false;
        rest = line.substr(at + 1);
        return true;
      };
      std::string name, rest;
      if (take("//@ host-exit", name, rest))
        exits[name] = std::atoi(rest.c_str());
      else if (take("//@ host", name, rest))
        cases.emplace_back(name, rest, 0);
    }
    std::string lib = (dir / ("lib" + src.stem().string() + ".so")).string();
    std::string out, err;
    int rc = runCompiler(parseArgs(std::vector<std::string>{"--emit=shared", "-x",
                                                            src.extension() == ".cv"      ? "verilog"
                                                            : src.extension() == ".cvams" ? "verilog-ams"
                                                                                          : "verilog-a",
                                                            "-I", "stdlib", "-o", lib, src.string()})
                             .value(),
                         out, err);
    if (rc != 0) std::fprintf(stderr, "    %s: %s\n", src.c_str(), err.c_str());
    CHECK_EQ(rc, 0);
    for (auto& [name, args, want] : cases) {
      if (exits.contains(name)) want = exits[name];
      fs::path golden = suite / (src.stem().string() + (name.empty() ? "" : "." + name) + ".expected");
      std::string command = "'" + host + "' '" + lib + "'";
      std::istringstream words(args);
      for (std::string w; words >> w;) command += " '" + w + "'";
      command += " 2>&1";
      FILE* pipe = popen(command.c_str(), "r");
      CHECK(pipe != nullptr);
      if (!pipe) continue;
      std::string got;
      char buf[4096];
      for (size_t n; (n = std::fread(buf, 1, sizeof buf, pipe)) > 0;) got.append(buf, n);
      int status = pclose(pipe);
      int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      ++runs;
      if (code != want)
        std::fprintf(stderr, "    %s [%s]: exit %d, expected %d\n%s", src.c_str(), name.c_str(), code, want,
                     got.c_str());
      CHECK_EQ(code, want);
      if (bless) {
        std::ofstream(golden, std::ios::binary) << got;
        continue;
      }
      std::ifstream g(golden, std::ios::binary);
      std::string expected((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
      if (got != expected)
        std::fprintf(stderr, "    %s [%s]: output differs from %s:\n%s", src.c_str(), name.c_str(), golden.c_str(),
                     got.c_str());
      CHECK(got == expected);
    }
  }
  CHECK(runs > 0);
  fs::remove_all(dir);
}
