// The node-form kernels of an analog module as GPU kernels (docs/notes/gpu.md): PTX text for
// NVIDIA (LLVM's NVPTX target), a code object for AMD (AMDGPU, linked by ld.lld), and the same
// device IR for this machine (`host`, for tests: what every thread computes).
//
// One thread evaluates one instance, of a struct of arrays laid out as eval_nodes_batch has it
// (element k of instance i at X[k * stride + i]). In one LLVM module, per analog module:
//
//   <m>_eval_nodes_lane, <m>_eval_nodes_resist_lane, <m>_setup_lane
//                            the kernels the CPU library has, for the instance `lane`: the planned
//                            ones (llvm_codegen.cpp) or those of the control-flow graph
//                            (cfg_kernel.cpp)
//   <m>_gpu_eval_nodes, <m>_gpu_eval_nodes_resist, <m>_gpu_setup
//                            the entries (runtime/vams_model.h, vams_gpu_image): thread i of the
//                            launch, and nothing for i >= n
//   vamsc_gm_*               the math library's one-lane form (gm_ir.cpp)
//
// Everything but the entries is internal, and nothing may be left without a body: a GPU has no C
// library, and LLVM ends the process over a libm intrinsic. So a module that needs the run-time
// library is refused before any code is made (gpuGap), with the construct and its place.
#include <algorithm>
#include <array>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>

#include <sys/wait.h>
#include <unistd.h>

#include "../../runtime/vams_model.h"
#include "llvm_unit.h"
#include "object_cache.h"
#include "vams/sema/systasks.h"

extern "C" {
// The GPU targets of the LLVM library vamsc runs with, if it was built with them. Weak: a library
// without them still loads, and --gpu says so.
#define VAMS_WEAK_TARGET(name)                                       \
  void LLVMInitialize##name##TargetInfo(void) __attribute__((weak)); \
  void LLVMInitialize##name##Target(void) __attribute__((weak));     \
  void LLVMInitialize##name##TargetMC(void) __attribute__((weak));   \
  void LLVMInitialize##name##AsmPrinter(void) __attribute__((weak));
VAMS_WEAK_TARGET(NVPTX)
VAMS_WEAK_TARGET(AMDGPU)
#undef VAMS_WEAK_TARGET
}

namespace vams {
using namespace be;
namespace {

constexpr unsigned kPtxKernel = 71, kAmdgpuKernel = 91;   // llvm::CallingConv::PTX_Kernel, AMDGPU_KERNEL

void initGpuTargets() {
  static std::once_flag once;
  std::call_once(once, [] {
    if (LLVMInitializeNVPTXTargetInfo && LLVMInitializeNVPTXTarget && LLVMInitializeNVPTXTargetMC && LLVMInitializeNVPTXAsmPrinter) {
      LLVMInitializeNVPTXTargetInfo();
      LLVMInitializeNVPTXTarget();
      LLVMInitializeNVPTXTargetMC();
      LLVMInitializeNVPTXAsmPrinter();
    }
    if (LLVMInitializeAMDGPUTargetInfo && LLVMInitializeAMDGPUTarget && LLVMInitializeAMDGPUTargetMC && LLVMInitializeAMDGPUAsmPrinter) {
      LLVMInitializeAMDGPUTargetInfo();
      LLVMInitializeAMDGPUTarget();
      LLVMInitializeAMDGPUTargetMC();
      LLVMInitializeAMDGPUAsmPrinter();
      // On straight-line kernels with all 256 registers the basic allocator is two to four times
      // faster than the greedy one and spills less (docs/notes/gpu.md). The option is the AMDGPU
      // target's own; no other target reads it.
      unsigned major = 0, minor = 0, patch = 0;
      LLVMGetVersion(&major, &minor, &patch);
      const char* own = std::getenv("VAMSC_LLVM_ARGS");
      if (major <= 20 && !(own && std::strstr(own, "vgpr-regalloc"))) {   // a name LLVM does not know would end the process
        const char* args[] = {"vamsc", "-vgpr-regalloc=basic"};
        LLVMParseCommandLineOptions(2, args, nullptr);
      }
    }
  });
}

TargetInfo targetOf(const GpuTarget& g, const TargetInfo& host) {
  TargetInfo t = host;
  t.vectorWidth = 1;
  t.gpu = t.fma = true;
  t.avx2 = t.avx512 = false;
  if (g.kind == GpuTarget::Nvptx64) t.triple = "nvptx64-nvidia-cuda", t.cpu = g.cpu, t.features = "";
  if (g.kind == GpuTarget::Amdgcn) t.triple = "amdgcn-amd-amdhsa", t.cpu = g.cpu, t.features = "";
  return t;
}

// The options the kernels of a GPU are made with: no packs (a thread is one lane).
CodegenOptions optionsOf(const CodegenOptions& options) {
  CodegenOptions o = options;
  o.emit = EmitKind::StaticLib;   // nothing hidden by Unit::exported
  o.pack = PackMode::Off;
  o.vectorMath = true;
  return o;
}

// ---- one image -------------------------------------------------------------------------------
class ImageBuilder {
 public:
  ImageBuilder(Unit& unit, GpuTarget::Kind kind) : x(unit), b(unit.b), kind_(kind) {}

  // The kernels of one module. Returns an error (a compiler bug), or nothing.
  std::string add(const ModelInput& in, const StringInterner& strings) {
    const std::string name(strings.str(in.name()));
    auto lanes = emitGpuLaneKernels(x, *in.analog, strings, name);
    if (!lanes) return "module `" + name + "`: " + lanes.error();
    entry(name + "_gpu_eval_nodes", lanes->nodes, Form::Nodes, lanes->cfg);
    entry(name + "_gpu_eval_nodes_resist", lanes->resist, Form::Resist, lanes->cfg);
    if (lanes->setup) entry(name + "_gpu_setup", lanes->setup, Form::Setup, false);
    return {};
  }

  // Everything but the entries internal; a function without a body is a call no GPU can make.
  std::string seal() {
    std::string missing;
    for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
      size_t length = 0;
      const char* text = LLVMGetValueName2(f, &length);
      const std::string_view name(text, length);
      if (LLVMGetFirstBasicBlock(f)) {
        if (std::ranges::find(entries_, f) == entries_.end()) LLVMSetLinkage(f, LLVMInternalLinkage);
        // At most 256 threads in a work group (vams_gpu_image). Unsaid, LLVM allows for 1,024, and to
        // fit those gives each thread 64 of the 256 vector registers: a compact model spills hundreds.
        if (kind_ == GpuTarget::Amdgcn) x.attr(f, "amdgpu-flat-work-group-size", "1,256");
      } else if (!name.starts_with("llvm.") && LLVMGetFirstUse(f)) {
        missing += (missing.empty() ? "`" : ", `") + std::string(name) + "`";
      }
    }
    return missing.empty() ? missing : "a GPU kernel calls " + missing + ", which has no device-side body (a compiler bug)";
  }

 private:
  enum class Form { Nodes, Resist, Setup };

  LLVMValueRef call(const char* text) {
    LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(text, std::strlen(text)), nullptr, 0);
    return LLVMBuildCall2(b, LLVMGlobalGetValueType(f), f, nullptr, 0, "");
  }
  LLVMValueRef wide(LLVMValueRef v) { return LLVMBuildZExt(b, v, x.i64, ""); }

  // The number of the thread in the launch: block * block size + thread in the block.
  LLVMValueRef threadIndex() {
    LLVMValueRef block, size, in;
    if (kind_ == GpuTarget::Nvptx64) {
      block = call("llvm.nvvm.read.ptx.sreg.ctaid.x");
      size = call("llvm.nvvm.read.ptx.sreg.ntid.x");
      in = call("llvm.nvvm.read.ptx.sreg.tid.x");
    } else {
      block = call("llvm.amdgcn.workgroup.id.x");
      in = call("llvm.amdgcn.workitem.id.x");
      // hsa_kernel_dispatch_packet_t: header, setup, workgroup_size_x, 16 bits each
      LLVMValueRef packet = call("llvm.amdgcn.dispatch.ptr"), four = x.ci64(4);
      size = LLVMBuildLoad2(b, LLVMInt16TypeInContext(x.c), LLVMBuildGEP2(b, x.i8, packet, &four, 1, ""), "");
      LLVMSetAlignment(size, 4);
    }
    return LLVMBuildAdd(b, LLVMBuildMul(b, wide(block), wide(size), ""), wide(in), "i");
  }

  // The parameters of an entry; `lane` takes (V, P, cache, T, t, RES[, CHG], JR[, JQ], prev, next,
  // env, lane, stride[, card - lane]), or (P, T, cache, lane, stride) for the set-up.
  void entry(const std::string& name, LLVMValueRef lane, Form form, bool cfg) {
    const bool host = kind_ == GpuTarget::Host;
    std::vector<LLVMTypeRef> types;
    if (host) types.push_back(x.i64);   // host: (first, count, ...): what threads first .. first + count - 1 do
    types.insert(types.end(), {x.i64, x.i64});
    if (form == Form::Setup) types.insert(types.end(), {x.ptr, x.ptr, x.f64, x.ptr, x.ptr});   // P, card, temperature, temperatures, cache
    else {
      types.insert(types.end(), {x.ptr, x.ptr, x.ptr, x.ptr, x.f64, x.f64, x.ptr});
      for (int k = form == Form::Nodes ? 5 : 3; k > 0; --k) types.push_back(x.ptr);   // [CHG,] JR, [JQ,] prev, next
      types.insert(types.end(), {x.ptr, x.ptr});                                     // status, env
    }
    LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.voidTy, types.data(), static_cast<unsigned>(types.size()), 0));
    if (!host) LLVMSetFunctionCallConv(fn, kind_ == GpuTarget::Nvptx64 ? kPtxKernel : kAmdgpuKernel);
    x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
    entries_.push_back(fn);
    LLVMBasicBlockRef start = block(fn, "entry"), run = block(fn, "instance"), done = block(fn, "done");
    LLVMPositionBuilderAtEnd(b, start);
    LLVMValueRef i, end = nullptr, first = nullptr;
    unsigned at = 0;   // the first parameter after the counts
    if (host) {
      first = LLVMGetParam(fn, 0);
      end = LLVMBuildAdd(b, first, LLVMGetParam(fn, 1), "");
      at = 2;
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, first, end, ""), run, done);
      LLVMPositionBuilderAtEnd(b, run);
      i = LLVMBuildPhi(b, x.i64, "i");
      LLVMAddIncoming(i, &first, &start, 1);
    } else {
      i = threadIndex();
      at = 1;
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, i, LLVMGetParam(fn, 0), ""), run, done);
      LLVMPositionBuilderAtEnd(b, run);
    }
    LLVMValueRef stride = LLVMGetParam(fn, at++);
    std::vector<LLVMValueRef> args;
    LLVMValueRef status = nullptr, move = nullptr;
    // The lane kernels add i to an address: an array of the cards is moved by card - i.
    auto moved = [&](LLVMValueRef base, LLVMValueRef by) { return LLVMBuildGEP2(b, x.f64, base, &by, 1, ""); };
    if (form == Form::Setup) {
      LLVMValueRef cards = LLVMGetParam(fn, at), T = LLVMGetParam(fn, at + 2), own = LLVMGetParam(fn, at + 3);
      move = cardShift(fn, LLVMGetParam(fn, at + 1), i);
      args = {moved(cards, move), temperatureOf(fn, own, T, i), LLVMGetParam(fn, at + 4)};
    } else {
      LLVMValueRef V = LLVMGetParam(fn, at++), P = LLVMGetParam(fn, at++), cache = LLVMGetParam(fn, at++), card = LLVMGetParam(fn, at++), T = LLVMGetParam(fn, at++);
      LLVMValueRef env = LLVMGetParam(fn, static_cast<unsigned>(types.size()) - 1);
      status = LLVMGetParam(fn, static_cast<unsigned>(types.size()) - 2);
      move = cardShift(fn, card, i);
      // An instance with a temperature of its own (vams_lane_env): its cache can be its own as well.
      LLVMBasicBlockRef here = LLVMGetInsertBlock(b), read = block(fn, "env"), go = block(fn, "evaluate");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), go, read);
      LLVMPositionBuilderAtEnd(b, read);
      auto field = [&](size_t offset, LLVMTypeRef ty, unsigned align) {
        LLVMValueRef o = x.ci64(offset), v = LLVMBuildLoad2(b, ty, LLVMBuildGEP2(b, x.i8, env, &o, 1, ""), "");
        LLVMSetAlignment(v, align);
        return v;
      };
      LLVMValueRef ownT = temperatureOf(fn, field(offsetof(vams_lane_env, temperature), x.ptr, 8), T, i);
      LLVMValueRef own = LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, field(offsetof(vams_lane_env, flags), x.i32, 4), x.ci32(VAMS_LANE_OWN_CACHE), ""), x.ci32(0), "");
      LLVMValueRef ownMove = LLVMBuildSelect(b, own, x.ci64(0), move, "");
      LLVMBasicBlockRef readEnd = LLVMGetInsertBlock(b);
      LLVMBuildBr(b, go);
      LLVMPositionBuilderAtEnd(b, go);
      LLVMValueRef temperature = LLVMBuildPhi(b, x.f64, "T"), cacheMove = LLVMBuildPhi(b, x.i64, "cache");
      LLVMAddIncoming(temperature, &T, &here, 1);
      LLVMAddIncoming(temperature, &ownT, &readEnd, 1);
      LLVMAddIncoming(cacheMove, &move, &here, 1);
      LLVMAddIncoming(cacheMove, &ownMove, &readEnd, 1);
      args = {V, moved(P, move), moved(cache, cacheMove), temperature};
      const unsigned rest = form == Form::Nodes ? 7 : 5;   // t, RES[, CHG], JR[, JQ], prev, next
      for (unsigned k = 0; k < rest; ++k) args.push_back(LLVMGetParam(fn, at++));
      args.push_back(cfg ? env : LLVMConstNull(x.ptr));
    }
    args.push_back(i);
    args.push_back(stride);
    if (cfg) args.push_back(move);
    LLVMValueRef result = LLVMBuildCall2(b, LLVMGlobalGetValueType(lane), lane, args.data(), static_cast<unsigned>(args.size()), "");
    if (status) {
      LLVMBasicBlockRef write = block(fn, "status"), on = block(fn, "written");
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, status, LLVMConstNull(x.ptr), ""), on, write);
      LLVMPositionBuilderAtEnd(b, write);
      LLVMBuildStore(b, result, LLVMBuildGEP2(b, x.i32, status, &i, 1, ""));
      LLVMBuildBr(b, on);
      LLVMPositionBuilderAtEnd(b, on);
    }
    if (host) {
      LLVMValueRef next = LLVMBuildAdd(b, i, x.ci64(1), "");
      LLVMBasicBlockRef latch = LLVMGetInsertBlock(b);
      LLVMAddIncoming(i, &next, &latch, 1);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, next, end, ""), run, done);
    } else {
      LLVMBuildBr(b, done);
    }
    LLVMPositionBuilderAtEnd(b, done);
    LLVMBuildRetVoid(b);
  }
  // A value read from element i of `array`, or `fallback` where there is no array.
  LLVMValueRef elementOr(LLVMValueRef fn, LLVMValueRef array, LLVMTypeRef ty, LLVMValueRef i, LLVMValueRef fallback, bool shift) {
    LLVMBasicBlockRef here = LLVMGetInsertBlock(b), read = block(fn, "element"), go = block(fn, "have");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, array, LLVMConstNull(x.ptr), ""), go, read);
    LLVMPositionBuilderAtEnd(b, read);
    LLVMValueRef v = LLVMBuildLoad2(b, ty, LLVMBuildGEP2(b, ty, array, &i, 1, ""), "");
    if (shift) v = LLVMBuildSub(b, wide(v), i, "");
    LLVMBuildBr(b, go);
    LLVMPositionBuilderAtEnd(b, go);
    LLVMValueRef phi = LLVMBuildPhi(b, LLVMTypeOf(fallback), "");
    LLVMAddIncoming(phi, &fallback, &here, 1);
    LLVMAddIncoming(phi, &v, &read, 1);
    return phi;
  }
  // The distance from lane i to its card's: card[i] - i, or 0 where every instance has its own.
  LLVMValueRef cardShift(LLVMValueRef fn, LLVMValueRef card, LLVMValueRef i) { return elementOr(fn, card, x.i32, i, x.ci64(0), true); }
  LLVMValueRef temperatureOf(LLVMValueRef fn, LLVMValueRef own, LLVMValueRef T, LLVMValueRef i) { return elementOr(fn, own, x.f64, i, T, false); }
  LLVMBasicBlockRef block(LLVMValueRef fn, const char* name) { return LLVMAppendBasicBlockInContext(x.c, fn, name); }

  Unit& x;
  LLVMBuilderRef b;
  GpuTarget::Kind kind_;
  std::vector<LLVMValueRef> entries_;
};

// ---- ld.lld: AMD's loader takes a shared object, LLVM writes a relocatable one ------------------
std::string findLld() {
  static const std::string found = [] {
    if (const char* env = std::getenv("VAMSC_LD_LLD")) return std::string(env);
    const char* path = std::getenv("PATH");
    for (const char* name : {"ld.lld", "ld.lld-20", "ld.lld-19", "ld.lld-18"}) {
      std::string_view dirs = path ? path : "/usr/bin:/bin";
      while (true) {
        size_t colon = dirs.find(':');
        std::filesystem::path p = std::filesystem::path(dirs.substr(0, colon)) / name;
        if (access(p.c_str(), X_OK) == 0) return p.string();
        if (colon == std::string_view::npos) break;
        dirs.remove_prefix(colon + 1);
      }
    }
    return std::string();
  }();
  return found;
}

std::string linkCodeObject(const std::string& object, std::string& error) {
  namespace fs = std::filesystem;
  const std::string lld = findLld();
  if (lld.empty()) {
    error = "an AMD GPU image needs the linker `ld.lld` (LLVM's lld), which is not on the PATH ($VAMSC_LD_LLD names another place)";
    return {};
  }
  std::string dir = (fs::temp_directory_path() / "vamsc-gpu-XXXXXX").string();
  if (!mkdtemp(dir.data())) {
    error = "cannot make a temporary directory for the link of a GPU image";
    return {};
  }
  const std::string in = dir + "/image.o", out = dir + "/image.hsaco";
  std::ofstream(in, std::ios::binary).write(object.data(), static_cast<std::streamsize>(object.size()));
  std::string result;
  pid_t child = fork();
  if (child == 0) {
    execl(lld.c_str(), "ld.lld", "-shared", in.c_str(), "-o", out.c_str(), static_cast<char*>(nullptr));
    _exit(127);
  }
  int status = 0;
  if (child < 0 || waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    error = "the link of an AMD GPU image with `" + lld + "` failed";
  } else {
    std::ifstream f(out, std::ios::binary);
    result.assign(std::istreambuf_iterator<char>(f), {});
    if (result.empty()) error = "`" + lld + "` wrote no GPU image";
  }
  std::error_code ignored;
  fs::remove_all(dir, ignored);
  return result;
}

}  // namespace

// ---- targets and what they refuse --------------------------------------------------------------
std::expected<GpuTarget, std::string> parseGpuTarget(std::string_view text) {
  GpuTarget g;
  const size_t colon = text.find(':');
  const std::string_view name = text.substr(0, colon);
  if (name == "nvptx64") g.kind = GpuTarget::Nvptx64, g.cpu = "sm_75";
  else if (name == "amdgcn") g.kind = GpuTarget::Amdgcn, g.cpu = "gfx906";
  else if (name == "host") g.kind = GpuTarget::Host;
  else return std::unexpected("unknown GPU target `" + std::string(name) + "` (expected nvptx64, amdgcn or host, with `:<processor>` after the first two)");
  if (colon != std::string_view::npos) {
    if (g.kind == GpuTarget::Host || colon + 1 == text.size()) return std::unexpected("--gpu: no processor name belongs in `" + std::string(text) + "`");
    g.cpu = text.substr(colon + 1);
  }
  return g;
}

std::string gpuTargetError(const GpuTarget& g) {
  initLlvm();
  initGpuTargets();
  if (g.kind == GpuTarget::Host) return {};
  const bool nv = g.kind == GpuTarget::Nvptx64;
  if (nv ? !LLVMInitializeNVPTXTarget : !LLVMInitializeAMDGPUTarget)
    return std::string("this LLVM library was built without the ") + (nv ? "NVPTX" : "AMDGPU") + " target";
  // LLVM only warns about a processor it does not know, and compiles for another one.
  if (!g.cpu.starts_with(nv ? "sm_" : "gfx") || g.cpu.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") != std::string::npos)
    return "`" + g.cpu + "` is no " + (nv ? "NVIDIA processor (`sm_75`)" : "AMD processor (`gfx906`)");
  return {};
}

std::vector<GpuGap> gpuGaps(const AmirModule& m, const CodegenOptions& options, const StringInterner& strings) {
  std::vector<GpuGap> gaps;
  auto add = [&](std::string what, uint32_t origin) {
    if (std::ranges::none_of(gaps, [&](const GpuGap& g) { return g.what == what; })) gaps.push_back({std::move(what), origin});
  };
  const CodegenOptions o = optionsOf(options);
  bool needsEnv = false;
  for (size_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& inst = m.body.insts[i];
    const uint32_t origin = i < m.body.origin.size() ? m.body.origin[i] : 0;
    switch (static_cast<AOp>(inst.op)) {
      case AOp::Param:
        if (inst.type == Type::String) add("a string parameter", origin);
        break;
      case AOp::SysTask:
        if (o.skipSysTasks) break;
        [[fallthrough]];
      case AOp::CallOp:   // (ScanItem is a part of the $sscanf, $fscanf or $fgets before it, which is named)
      case AOp::CallN:
        if (static_cast<AOp>(inst.op) == AOp::CallOp && static_cast<Builtin>(inst.a) == Builtin::ScanItem) break;
        if (std::string gap = cfgDeviceGap(m, inst, needsEnv); !gap.empty()) add(std::move(gap), origin);
        break;
      default: break;
    }
  }
  if (!gaps.empty()) return gaps;
  if (std::string gap = cfgKernelGap(m, o.skipSysTasks); !gap.empty()) add(gap, 0);
  (void)strings;
  // What is left of strings: the texts of system tasks are named above. The comparisons first: a
  // value that joins two assignments has no place in the source.
  for (const bool comparisons : {true, false})
    for (size_t i = 0; i < m.body.insts.size() && gaps.empty(); ++i) {
      const ir::Inst& inst = m.body.insts[i];
      const AOp op = static_cast<AOp>(inst.op);
      const uint32_t origin = i < m.body.origin.size() ? m.body.origin[i] : 0;
      const bool compares = op == AOp::CmpEq || op == AOp::CmpNe || op == AOp::CmpLt || op == AOp::CmpLe || op == AOp::CmpGt || op == AOp::CmpGe;
      if (comparisons && compares && m.body.insts[inst.a].type == Type::String) add("a comparison of strings", origin);
      if (!comparisons && inst.type == Type::String && op != AOp::Const && op != AOp::Arg) add("a string value", origin);
    }
  return gaps;
}

// Whether the kernels read vams_lane_env.
static bool gpuNeedsEnv(const AmirModule& m, const CodegenOptions& options) {
  bool needs = false;
  for (const ir::Inst& in : m.body.insts) {
    const AOp op = static_cast<AOp>(in.op);
    if (op == AOp::CallOp || op == AOp::CallN || (op == AOp::SysTask && !options.skipSysTasks)) (void)cfgDeviceGap(m, in, needs);
  }
  return needs;
}

std::string gpuGapText(std::span<const GpuGap> gaps) {
  std::string list;
  for (const GpuGap& g : gaps) list += (list.empty() ? "" : ", ") + g.what;
  return list;
}

// ---- compile -----------------------------------------------------------------------------------
std::string compileGpuImage(std::span<const ModelInput> models, const StringInterner& strings, const CodegenOptions& options, const GpuTarget& gpu, const TargetInfo& host,
                            std::string* ir, std::string& error) {
  if (error = gpuTargetError(gpu); !error.empty()) return {};
  const CodegenOptions o = optionsOf(options);
  const TargetInfo t = targetOf(gpu, host);
  Unit x(o, t);
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) {
    error = "LLVM has no target for `" + t.triple + "`: " + takeMessage(message);
    return {};
  }
  const LLVMCodeGenOptLevel level = o.optLevel <= 0 ? LLVMCodeGenLevelNone : o.optLevel == 1 ? LLVMCodeGenLevelLess : o.optLevel == 2 ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelAggressive;
  LLVMTargetMachineRef tm = LLVMCreateTargetMachine(target, t.triple.c_str(), t.cpu.c_str(), t.features.c_str(), level, LLVMRelocPIC, LLVMCodeModelDefault);
  if (!tm) {
    error = "LLVM made no target machine for `" + t.triple + "`, processor `" + t.cpu + "`";
    return {};
  }
  struct Dispose {
    LLVMTargetMachineRef tm;
    ~Dispose() { LLVMDisposeTargetMachine(tm); }
  } dispose{tm};
  // The data layout first: it decides the address space of a local variable.
  LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
  LLVMSetModuleDataLayout(x.mod, layout);
  LLVMDisposeTargetData(layout);

  ImageBuilder image(x, gpu.kind);
  for (const ModelInput& in : models)
    if (in.analog)
      if (error = image.add(in, strings); !error.empty()) return {};
  if (error = image.seal(); !error.empty()) return {};
  if (gpu.kind == GpuTarget::Amdgcn) {
    const char* key = "amdhsa_code_object_version";
    LLVMAddModuleFlag(x.mod, LLVMModuleFlagBehaviorError, key, std::strlen(key), LLVMValueAsMetadata(x.ci32(500)));
  }
  limitMathInlining(x);
  if (LLVMVerifyModule(x.mod, LLVMReturnStatusAction, &message)) {
    error = "the LLVM IR of a GPU kernel is invalid (a compiler bug): " + takeMessage(message);
    return {};
  }
  LLVMDisposeMessage(message);

  // The cache: the module as emitted, and everything else that decides the bytes.
  ObjectCache* cache = options.services && !ir ? options.services->cache : nullptr;
  Hash256 key;
  std::vector<std::string> known;
  if (cache) {
    static const std::string llvm = [] {
      const char* extra = std::getenv("VAMSC_LLVM_ARGS");
      return imageIdentity(reinterpret_cast<const void*>(&LLVMGetVersion)) + "|" + (extra ? extra : "");
    }();
    LLVMMemoryBufferRef bc = LLVMWriteBitcodeToMemoryBuffer(x.mod);
    key = Hasher().field("vamsc-gpu-2").field(llvm).field(t.triple).field(t.cpu).field(t.features).field(std::format("O{}", o.optLevel))
              .field(gpu.kind == GpuTarget::Amdgcn ? fileIdentity(findLld()) : "").field({LLVMGetBufferStart(bc), LLVMGetBufferSize(bc)}).finish();
    LLVMDisposeMemoryBuffer(bc);
    if (cache->get(ObjectCache::Kind::Module, key, known) && known.size() == 1 && !cache->verifying()) return std::move(known[0]);
  }

  if (o.optLevel > 0) {
    LLVMPassBuilderOptionsRef pbo = LLVMCreatePassBuilderOptions();
    LLVMErrorRef failed = LLVMRunPasses(x.mod, std::format("default<O{}>", std::min(o.optLevel, 3)).c_str(), tm, pbo);
    LLVMDisposePassBuilderOptions(pbo);
    if (failed) {
      char* text = LLVMGetErrorMessage(failed);
      error = std::string("LLVM optimisation failed: ") + text;
      LLVMDisposeErrorMessage(text);
      return {};
    }
  }
  if (ir) {
    char* text = LLVMPrintModuleToString(x.mod);
    *ir += text;
    LLVMDisposeMessage(text);
  }
  LLVMMemoryBufferRef buffer = nullptr;
  if (LLVMTargetMachineEmitToMemoryBuffer(tm, x.mod, gpu.kind == GpuTarget::Nvptx64 ? LLVMAssemblyFile : LLVMObjectFile, &message, &buffer)) {
    error = "LLVM code generation for a GPU failed: " + takeMessage(message);
    return {};
  }
  std::string bytes(LLVMGetBufferStart(buffer), LLVMGetBufferSize(buffer));
  LLVMDisposeMemoryBuffer(buffer);
  if (gpu.kind == GpuTarget::Amdgcn) bytes = linkCodeObject(bytes, error);
  if (!error.empty()) return {};
  if (cache) {
    if (known.size() == 1 && known[0] != bytes) cache->mismatch("GPU image " + key.hex());
    cache->put(ObjectCache::Kind::Module, key, bytes);
  }
  return bytes;
}

// The object that carries one image in a library: `vams_gpu_image_<module>_<k>`, which the
// module's descriptor points at (llvm_codegen.cpp).
ObjectCode compileGpuBlob(const ModelInput& in, size_t index, const StringInterner& strings, const CodegenOptions& options, const GpuTarget& gpu, const TargetInfo& host) {
  ObjectCode code;
  const std::string image = compileGpuImage({&in, 1}, strings, options, gpu, host, nullptr, code.error);
  if (!code.error.empty()) {
    code.error = "module `" + std::string(strings.str(in.name())) + "`, " + gpu.name() + ": " + code.error;
    return code;
  }
  Unit x(options, host);
  const std::string name(strings.str(in.name()));
  const bool ptx = gpu.kind == GpuTarget::Nvptx64;
  LLVMValueRef bytes = x.privateConstant(LLVMConstStringInContext(x.c, image.data(), static_cast<unsigned>(image.size()), 0), ".gpu_image");   // NUL-terminated: PTX is text
  LLVMSetAlignment(bytes, 4096);
  LLVMValueRef null = LLVMConstNull(x.ptr);
  const bool setup = gpuHasSetup(*in.analog, optionsOf(options), targetOf(gpu, host));
  std::vector<LLVMValueRef> f{x.ci32(ptx ? VAMS_GPU_NVPTX64 : VAMS_GPU_AMDGCN), x.ci32(ptx ? VAMS_GPU_PTX : VAMS_GPU_HSACO), x.cstring(gpu.cpu), bytes, x.ci64(image.size()),
                              x.cstring(name + "_gpu_eval_nodes"), x.cstring(name + "_gpu_eval_nodes_resist"), setup ? x.cstring(name + "_gpu_setup") : null, x.ci32(gpuNeedsEnv(*in.analog, options) ? VAMS_GPU_NEEDS_ENV : 0u), x.ci32(0)};
  LLVMValueRef init = LLVMConstStructInContext(x.c, f.data(), static_cast<unsigned>(f.size()), 0);
  LLVMValueRef g = LLVMAddGlobal(x.mod, LLVMTypeOf(init), gpuImageSymbol(name, index).c_str());
  LLVMSetInitializer(g, init);
  LLVMSetGlobalConstant(g, 1);
  LLVMSetVisibility(g, LLVMHiddenVisibility);
  code.objects.push_back(compileModuleObject(x.mod, host, 0, code.error));
  return code;
}

std::string be::gpuImageSymbol(std::string_view module, size_t index) { return std::format("vams_gpu_image_{}_{}", module, index); }

}  // namespace vams
