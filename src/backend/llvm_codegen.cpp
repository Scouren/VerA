// AMIR -> LLVM IR -> object code, in memory. See vams/backend/codegen.h for the shape of
// what is emitted and runtime/vams_model.h for the ABI.
//
// This file has what goes into a unit. The kernels are in kernel/ and reroll*.cpp, the descriptor in descriptor.cpp,
// the OSDI interface in osdi.cpp, the table of a library's models in registry.cpp; what they share, in llvm_unit.h.
#include <chrono>
#include <algorithm>
#include <array>
#include <cstring>
#include <format>
#include <mutex>
#include <set>

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../../runtime/vams_device.h"
#include "vams/base/pair_table.h"
#include "descriptor.h"
#include "kernel/deps.h"
#include "llvm_unit.h"
#include "reroll.h"

namespace vams {
namespace be {

void initLlvm() {
  static std::once_flag once;
  std::call_once(once, [] {
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__)
    LLVMInitializeX86TargetInfo();
    LLVMInitializeX86Target();
    LLVMInitializeX86TargetMC();
    LLVMInitializeX86AsmPrinter();
#elif defined(__aarch64__)
    LLVMInitializeAArch64TargetInfo();
    LLVMInitializeAArch64Target();
    LLVMInitializeAArch64TargetMC();
    LLVMInitializeAArch64AsmPrinter();
#else
#error "EXTEND(target): initialise the LLVM target for this host architecture"
#endif
    // $VERA_LLVM_ARGS: LLVM's own options, for looking into the back end
    // (VERA_LLVM_ARGS="-time-passes"). Not for normal use.
    const char* extra = std::getenv("VERA_LLVM_ARGS");
    static std::vector<std::string> words{"vera"};
#if defined(__x86_64__) || defined(_M_X64)
    // A call within a module changes the registers that the callee uses, not all that a call may change (keptMath, gm_ir.cpp).
    if (!extra || !std::string_view(extra).contains("-enable-ipra")) words.push_back("-enable-ipra");
#endif
    if (extra) {
      std::string w;
      for (const char* c = extra;; ++c) {
        if (*c == ' ' || *c == 0) {
          if (!w.empty()) words.push_back(w), w.clear();
          if (*c == 0) break;
        } else {
          w += *c;
        }
      }
    }
    static std::vector<const char*> argv;
    for (const std::string& s : words) argv.push_back(s.c_str());
    if (argv.size() > 1) LLVMParseCommandLineOptions(static_cast<int>(argv.size()), argv.data(), nullptr);
  });
}

const char* mathIntrinsic(Builtin b) {
  return b == Builtin::Sqrt ? "llvm.sqrt" : b == Builtin::Abs ? "llvm.fabs" : nullptr;
}

}  // namespace be

using namespace be;

// The same for two instructions that compute the same from the same places.
static uint64_t textKey(LLVMValueRef v, unsigned depth) {
  const uint64_t itself = reinterpret_cast<uintptr_t>(v);
  if (!depth || !LLVMIsAInstruction(v) || LLVMIsAPHINode(v) || LLVMIsACallInst(v) || LLVMIsAAllocaInst(v))
    return itself;
  uint64_t key = LLVMGetInstructionOpcode(v);
  for (int i = 0, n = LLVMGetNumOperands(v); i < n; ++i)
    key = mix64(key ^ textKey(LLVMGetOperand(v, static_cast<unsigned>(i)), depth - 1));
  return key;
}

LLVMValueRef be::joinedParts(Unit& x, LLVMValueRef word) {
  std::vector<LLVMValueRef> todo{word};
  std::set<uint64_t> seen;
  while (!todo.empty()) {
    LLVMValueRef v = todo.back();
    todo.pop_back();
    if (!LLVMIsAInstruction(v)) continue;
    const LLVMOpcode op = LLVMGetInstructionOpcode(v);
    const bool byConstant = LLVMGetNumOperands(v) == 2 && LLVMIsConstant(LLVMGetOperand(v, 1));
    if (op == LLVMOr) {
      todo.push_back(LLVMGetOperand(v, 1)), todo.push_back(LLVMGetOperand(v, 0));
    } else if (op == LLVMZExt || (op == LLVMShl && byConstant)) {
      todo.push_back(LLVMGetOperand(v, 0));
    } else {
      LLVMTypeRef t = LLVMTypeOf(v);
      if (LLVMGetTypeKind(t) == LLVMVectorTypeKind) t = LLVMGetElementType(t);
      LLVMValueRef mask = op == LLVMAnd && byConstant ? LLVMIsAConstantInt(LLVMGetOperand(v, 1)) : nullptr;
      const bool narrow =
          LLVMGetIntTypeWidth(t) < 8 || (mask && LLVMGetIntTypeWidth(t) <= 64 && LLVMConstIntGetZExtValue(mask) < 0xFF);
      if (!narrow && !seen.insert(textKey(v, 8)).second) return LLVMBuildFreeze(x.b, word, "");
    }
  }
  return word;
}

uint32_t contributionCount(const AmirModule& m) {
  uint32_t n = 0;
  for (const ir::Inst& i : m.body.insts)
    n += static_cast<AOp>(i.op) == AOp::ContribFlow || static_cast<AOp>(i.op) == AOp::ContribPotential;
  return n;
}

std::expected<TargetInfo, std::string> resolveTarget(const CodegenOptions& o) {
  initLlvm();
  TargetInfo t;
  t.triple = takeMessage(LLVMGetDefaultTargetTriple());
  unsigned major = 0, minor = 0, patch = 0;
  LLVMGetVersion(&major, &minor, &patch);
  t.llvmVersion = std::format("{}.{}.{}", major, minor, patch);
  const size_t comma = o.cpu.find(',');
  t.cpu = o.cpu.substr(0, comma);
  std::string known;  // EXTEND(target): vector capabilities of other named CPUs
  if (t.cpu.empty() || t.cpu == "native") {
    t.cpu = takeMessage(LLVMGetHostCPUName());
    known = t.features = takeMessage(LLVMGetHostCPUFeatures());
  } else if (t.cpu == "x86-64-v3" || t.cpu == "x86-64-v4") {
    known = t.cpu == "x86-64-v3" ? "+avx2,+fma" : "+avx2,+fma,+avx512f,+avx512dq,+avx512vl";
  }
  if (comma != std::string::npos) {
    t.features += (t.features.empty() ? "" : ",") + o.cpu.substr(comma + 1);
    known += o.cpu.substr(comma);
  }
  auto has = [all = "," + known + ","](const std::string& f) {  // what is said last of it holds, as in LLVM
    const size_t on = all.rfind(",+" + f + ","), off = all.rfind(",-" + f + ",");
    return on != std::string::npos && (off == std::string::npos || on > off);
  };
  t.avx2 = has("avx2"), t.fma = has("fma");
  t.avx512 = has("avx512f") && has("avx512dq") && has("avx512vl");
  if (t.triple.starts_with("aarch64") || t.triple.starts_with("arm64")) t.fma = true;
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message))
    return std::unexpected("LLVM has no target for `" + t.triple + "`: " + takeMessage(message));
  unsigned widest = t.avx512 ? 8 : t.avx2 ? 4 : 2;
  t.vectorWidth = o.vectorWidth != 0 ? o.vectorWidth : widest;
  if (t.vectorWidth != 2 && t.vectorWidth != 4 && t.vectorWidth != 8)
    return std::unexpected(std::format("--vector-width must be 2, 4 or 8 (got {})", t.vectorWidth));
  return t;
}

// Of a processor or a feature that it does not know LLVM tells standard error alone. It goes on without the feature, and without the
// processor it ends the process, or compiles for the plainest one.
std::string targetError(const CodegenOptions& o) {
  if (o.cpu.empty() || o.cpu == "native") return {};
  const auto target = resolveTarget(o);
  if (!target) return target.error();
  std::string error, said;
  const int before = ::fcntl(2, F_DUPFD_CLOEXEC, 3), file = ::memfd_create("vera", MFD_CLOEXEC);
  if (before >= 0 && file >= 0 && ::dup2(file, 2) == 2) {
    if (LLVMTargetMachineRef tm = targetMachine(*target, LLVMCodeGenLevelDefault, error)) LLVMDisposeTargetMachine(tm);
    ::dup2(before, 2);
    said.resize(static_cast<size_t>(std::max<off_t>(::lseek(file, 0, SEEK_END), 0)));
    said.resize(static_cast<size_t>(std::max<ssize_t>(::pread(file, said.data(), said.size(), 0), 0)));
  }
  if (before >= 0) ::close(before);
  if (file >= 0) ::close(file);
  const size_t end = said.find("' is not a recognized "), begin = said.rfind('\'', end == 0 ? 0 : end - 1);
  if (end == std::string::npos || begin >= end) return error;
  return std::format("--target-cpu={}: LLVM {} knows no {} `{}` for {} (`x86-64-v3,+avx512f` is its spelling)", o.cpu,
                     target->llvmVersion,
                     said.substr(end).starts_with("' is not a recognized processor") ? "processor" : "feature",
                     said.substr(begin + 1, end - begin - 1), target->triple);
}

namespace be {

std::unique_ptr<AmirModule> kernelModule(const AmirModule& m, const CodegenOptions& o) {
  if (!o.freezeParams && !o.fastMath) return nullptr;
  auto k = std::make_unique<AmirModule>(m);
  DiagSink scratch(nullptr);
  PassContext ctx{scratch};
  ctx.fp = o.fastMath ? FpModel::Fast : FpModel::Exact;
  if (o.freezeParams) {
    freezeParams(*k);
    runSimplify(*k, ctx);
    runFoldBranches(*k, ctx);
  }
  runSimplify(*k, ctx);
  runDce(*k, ctx);
  return k;
}

std::string describeNodeTable(const NodeTable& t) {
  static constexpr const char* kNames[] = {"const", "param", "temp", "bias"};
  std::string out, resist, react;
  for (uint32_t i = 0; i < t.size(); ++i) {
    if (t.resist[i]) resist += " " + t.names[i];
    if (t.react[i]) react += " " + t.names[i];
  }
  out += std::format(
      "  node form: {} nodes ({} nets, {} branch flows, {} implicit), {} Jacobian entries ({} resistive{}, {} "
      "reactive{})\n",
      t.size(), t.nets, t.flows, t.implicit, t.entries.size(), t.resistEntries,
      t.resistEntries && t.constResist ? ", none depends on the bias" : "", t.reactEntries,
      t.reactEntries && t.constReact ? ", none depends on the bias" : "");
  if (t.state) out += std::format("    state: {} cells\n", t.state);
  out += "    current into:" + (resist.empty() ? std::string(" -") : resist) + "\n";
  out += "    charge into:" + (react.empty() ? std::string(" -") : react) + "\n";
  for (const NodeEntry& e : t.entries) {
    out += std::format("    ({}, {})", t.names[e.row], t.names[e.col]);
    if (e.resist) out += std::format("  resist:{}", kNames[idx(e.resistTime)]);
    if (e.react) out += std::format("  react:{}", kNames[idx(e.reactTime)]);
    out += "\n";
  }
  return out;
}

}  // namespace be

std::string printKernelDump(const AmirModule& given, const CodegenOptions& o, const StringInterner& strings,
                            std::string& out) {
  const std::unique_ptr<AmirModule> changed = kernelModule(given, o);
  const AmirModule& m = changed ? *changed : given;
  if (const std::string gap = cfgKernelGap(m, o.skipSysTasks); !gap.empty()) return "code generation for " + gap;
  printAmir(m, strings, out);
  out += describeCfgBatch(m, strings, o.skipSysTasks);
  out += describeCfgNodeForm(m, strings);
  return {};
}

std::vector<uint8_t> be::instanceParams(const AmirModule& m, const HModule* hir, const StringInterner& strings) {
  std::vector<uint8_t> is(m.params.size(), 0);
  for (size_t i = 0; hir && i < is.size() && i < hir->params.size(); ++i) is[i] = hir->params[i].instance;
  if (std::ranges::contains(is, 1)) return is;
  static constexpr std::string_view kUsual[] = {"w",   "l",  "nf", "ng", "ad", "as",   "pd", "ps",   "nrd",
                                                "nrs", "sa", "sb", "sd", "sc", "area", "pj", "mult", "dtemp"};
  for (size_t i = 0; i < is.size(); ++i) {
    std::string name(strings.str(m.params[i]));
    for (char& ch : name) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    is[i] = std::ranges::contains(kUsual, name);
  }
  return is;
}

namespace {

// One model of a unit: its kernels, then its descriptor and, in an OSDI library, OSDI's side of it.
class ModelEmitter {
 public:
  ModelEmitter(Unit& unit, const StringInterner& interner, const ModelInput& given)
      : x(unit), strings(interner), in(given), name(std::string(interner.str(given.name())) + unit.opt.symbolSuffix) {}

  std::expected<void, ObjectCode> emit(std::vector<OsdiModel>& osdiModels);

 private:
  std::expected<void, std::string> kernels();
  std::expected<void, std::string> nodeKernels();
  std::expected<void, std::string> pointKernels();
  void cardSetup();

  std::unexpected<ObjectCode> unsupported(const std::string& what) const {
    ObjectCode code;
    code.unimplemented = what + " (module `" + name + "`)";
    return std::unexpected(std::move(code));
  }

  void dropUnknownLimits();

  Unit& x;
  const StringInterner& strings;
  ModelInput in;  // `analog`: the module as the kernels compile it (kernelModule)
  const std::string name;
  const CodegenOptions& o = x.opt;
  const bool osdi = o.emit == EmitKind::Osdi;  // the node form only
  std::unique_ptr<AmirModule> changed, whole;  // kernelModule; CfgNodeKernels::whole
  std::vector<std::string> textDefaults;       // per parameter: a string parameter's default
  std::optional<RolledModule> rolled;
  NodeTable nodeTable;
  AnalogPart analog;
  LLVMValueRef observe = nullptr;  // CfgNodeKernels::observe
};

std::expected<void, ObjectCode> ModelEmitter::emit(std::vector<OsdiModel>& osdiModels) {
  x.terminals = kNone32;
  if (in.analog) {
    if (osdi && !o.testbenchDevice && in.hir)
      x.terminals = portCount(in.hir, static_cast<uint32_t>(in.analog->nets.size()));
    if ((changed = kernelModule(*in.analog, o))) in.analog = changed.get();
    if (osdi) dropUnknownLimits();
    if (const std::string gap = cfgKernelGap(*in.analog, o.skipSysTasks); !gap.empty())
      return unsupported("code generation for " + gap);
    if (auto ok = kernels(); !ok) {
      ObjectCode code;
      code.error = "module `" + name + "`: " + ok.error();
      return std::unexpected(std::move(code));
    }
  }
  LLVMValueRef digital = nullptr;
  if (in.digital) {  // defined by its own object (addDigitalModels, digital_exe.cpp)
    digital = LLVMAddGlobal(x.mod, x.i8, digitalPartSymbol(name).c_str());
    LLVMSetVisibility(digital, LLVMHiddenVisibility);
  }
  vams_dev_layout layout{};
  LLVMValueRef descriptor = emitDescriptor(x, name, strings, in.analog ? &analog : nullptr, digital, layout);
  if (!osdi) return {};
  auto model =
      emitOsdiModel(x, name, strings, *analog.source, nodeTable, layout, analog.needsEnv, in, descriptor, observe);
  if (!model) return unsupported(model.error());
  osdiModels.push_back(std::move(*model));
  return {};
}

// $limit with an analog function, or with a name that stands for no function (limitKind): nobody limits, and the call is its first
// argument. Kept, it cost every iterate a cell of the simulator's state, a call and a right-hand side of zeros.
void ModelEmitter::dropUnknownLimits() {
  const AmirModule& m = *in.analog;
  std::vector<uint8_t> unknown(m.body.insts.size(), 0);
  for (uint32_t i = 0; i < unknown.size(); ++i) {
    const ir::Inst& call = m.body.insts[i];
    if (static_cast<AOp>(call.op) != AOp::CallOp || static_cast<Builtin>(call.a) != Builtin::Limit) continue;
    const std::vector<uint32_t> cells = argCellsOf(m, call);
    const std::optional<std::string> function = cells.size() > 1 ? constantText(m, cells[1]) : std::nullopt;
    unknown[i] = !function || limitKind(*function) == VAMS_LIM_NONE;
  }
  if (std::optional<AmirModule> plain = withoutLimits(m, &unknown))
    changed = std::make_unique<AmirModule>(std::move(*plain)), in.analog = changed.get();
}

std::expected<void, std::string> ModelEmitter::kernels() {
  for (uint32_t i = 0; i < in.analog->params.size(); ++i) {
    const HParam* p = in.hir && i < in.hir->params.size() ? &in.hir->params[i] : nullptr;
    textDefaults.push_back(p && p->value.type == Type::String ? std::string(strings.str(p->value.s)) : std::string());
  }
  analog.input = &in;
  analog.source = in.analog;
  analog.nodeTable = &nodeTable;
  analog.needsEnv = cfgNeedsEnv(*in.analog, o.skipSysTasks);
  cardSetup();
  // (An OSDI device leaves to an observer what no equation reads, splitObservers: a circuit with variables does not roll.)
  if (o.gpu.empty() && !(osdi && !in.analog->memory.empty())) rolled = rollModule(x, *in.analog, strings, name, !osdi);
  if (auto ok = nodeKernels(); !ok) return ok;
  return pointKernels();
}

// The parameter set-up code: dependent defaults and range checks at run time. A module whose set-up code needs more than
// the card keeps its constant defaults.
void ModelEmitter::cardSetup() {
  if (in.analog->setup.empty()) return;
  analog.paramSetup = emitRolledParamSetup(x, in.analog->setup[0], name);
  if (analog.paramSetup) return;
  if (auto fn = emitCfgSetupKernel(x, in.analog->setup[0], name)) analog.paramSetup = *fn;
}

std::expected<void, std::string> ModelEmitter::nodeKernels() {
  if (rolled) {
    nodeTable = std::move(rolled->table);
    analog.cache = rolled->kernels.numCache;
    analog.setup = rolled->kernels.setup;
    analog.nodes = rolled->kernels.nodes;
    analog.nodesResist = rolled->kernels.resist;
    analog.nodesBatch = rolled->kernels.batch;
    if (!osdi)
      analog.nodesNoise = rolled->noise.observe, analog.noiseState = !in.analog->memory.empty();
    else if ((observe = rolled->noise.observe))
      nodeTable.observed = 1;  // (it writes no variable)
    return {};
  }
  auto cfg = emitCfgNodeKernels(x, *in.analog, strings, name, !osdi, textDefaults, true,
                                instanceParams(*in.analog, in.hir, strings));
  if (!cfg) return std::unexpected("the node kernels: " + cfg.error());
  nodeTable = std::move(cfg->table);
  observe = cfg->observe;
  if ((whole = std::move(cfg->whole))) analog.source = whole.get();
  analog.cache = nodeTable.cache;
  analog.setup = cfg->setup;
  analog.setupEnv = cfg->setupEnv;
  analog.nodes = cfg->nodes;
  analog.nodesResist = cfg->resist;
  analog.nodesBatch = cfg->batch;
  analog.nodesNoise = cfg->noise, analog.noiseState = cfg->noiseState;
  return {};
}

// The point form, for a runner that integrates in time itself (executables); the small-signal evaluation (an ac
// analysis: complex tangents), for executables and the contract library (vams_contract.small_signal); the noise
// generators (Device::noise), in every kind of output.
std::expected<void, std::string> ModelEmitter::pointKernels() {
  RolledPoint cached;  // the set-up of what is made of loops
  if (!osdi && (o.pointKernel || o.emit == EmitKind::Executable)) {
    if (const auto loops = o.gpu.empty() ? rollPoint(x, *in.analog, strings, name, false, 0) : std::nullopt) {
      analog.point = loops->eval;
      cached = *loops;
    } else {
      auto point = emitCfgPointKernel(x, *in.analog, name, textDefaults);
      if (!point) return std::unexpected("the point kernel: " + point.error());
      analog.point = *point;
    }
    analog.pointState = cfgPointState(*in.analog);
  } else {
    analog.pointMissing = osdi ? "not in an OSDI library" : "not asked for (--point-kernel)";
  }
  if (!osdi && o.smallSignal) {
    const uint32_t from = cached.numCache;
    if (const auto loops = o.gpu.empty() ? rollPoint(x, *in.analog, strings, name, true, from) : std::nullopt) {
      analog.smallSignal = loops->eval;
      setUpAfter(x, cached, *loops, name);
    } else {
      auto smallSignal = emitCfgSmallSignalKernel(x, *in.analog, name, textDefaults);
      if (!smallSignal) return std::unexpected("the small-signal kernel: " + smallSignal.error());
      analog.smallSignal = *smallSignal;
    }
  }
  analog.pointSetup = cached.setup, analog.pointCache = cached.numCache;
  if (rolled) {
    analog.noise = rolled->noise.eval;
    analog.noisePlan = std::move(rolled->noisePlan);
  } else if (NoisePlan plan = cfgNoisePlan(*analog.source, strings); !plan.empty()) {
    auto noise = emitCfgNoiseKernel(x, *analog.source, name, textDefaults, plan, whole ? nodeTable.state : kNone32);
    if (!noise) return std::unexpected("the noise kernel: " + noise.error());
    analog.noise = *noise;
    analog.noisePlan = std::move(plan);
  }
  return {};
}

}  // namespace

ObjectCode compileModels(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& o,
                         const TargetInfo& t, IrDump dump, bool wantObject) {
  initLlvm();
  Unit x(o, t);
  if (!models.empty()) x.tag = std::string(strings.str(models[0].name())) + o.symbolSuffix;
  std::vector<OsdiModel> osdiModels;
  for (const ModelInput& given : models)
    if (auto ok = ModelEmitter(x, strings, given).emit(osdiModels); !ok) return std::move(ok.error());
  ObjectCode code = finish(x, dump, wantObject);
  code.osdi = std::move(osdiModels);
  return code;
}

}  // namespace vams
