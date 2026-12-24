// From an emitted unit to object files: verification, the cut of huge functions
// (llvm_split.cpp), the partition into modules (llvm_partition.cpp), LLVM's passes and code
// generation, and the object cache around all of it (object_cache.h).
//
//   finish(unit)      unit key (its bitcode as emitted) -> known: every object, from the cache
//                     else cut, partition: one bitcode image per module, one task per image
//   compileImage      module key (the image) -> known: the object
//                     else a context, a target machine, the passes, the object
//
// A module is always compiled from its image, never from the unit it was built in, with a
// cache or without: an object is a function of the bytes its key is the hash of, so cached
// and fresh objects are the same bytes, and any thread may compile any image.
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <format>
#include <mutex>

#include "llvm_unit.h"
#include "object_cache.h"
#include "order.h"

namespace vams {
namespace {
using namespace be;

// Instructions in the largest function of the module.
size_t largestFunction(LLVMModuleRef mod) {
  size_t most = 0;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    if (!wholeFunction(f)) most = std::max(most, instructionCount(f));
  return most;
}
// A unit with a function this large (a module flattened from a hierarchy of hundreds of
// instances) is optimised with the O1 pipeline and compiled to machine code at the `less`
// level: at O2, the SLP vectoriser (superlinear in a block's size; the C API's pass-builder
// option does not turn it off) and the machine passes took most of the time, and both grow
// faster than the hierarchy (docs/notes/backend-lib.md, M7).
constexpr size_t kBigFunction = 40000;

// Functions of more than kSplitLimit instructions are cut into parts of about kSplitChunk
// (llvm_split.cpp).
constexpr size_t kSplitLimit = 8000, kSplitChunk = 128;

// The partition (llvm_partition.cpp), in LLVM instructions of a unit; the measurements are in
// docs/notes/objcache.md.
constexpr size_t kModuleTarget = 5000;   // a module of code
constexpr size_t kWholeUnit = 8000;      // below: all code in one module
constexpr size_t kDataApart = 1500;      // below: one module, tables and code

size_t envSize(const char* name, size_t fallback) {
  const char* v = std::getenv(name);
  return v ? std::strtoull(v, nullptr, 10) : fallback;
}
// The settings above, with their measurement switches (VAMSC_SPLIT_LIMIT=0: no cut;
// VAMSC_SPLIT_MODULES=0: no partition).
struct CutSettings {
  size_t limit = envSize("VAMSC_SPLIT_LIMIT", kSplitLimit);
  size_t chunk = std::max<size_t>(envSize("VAMSC_SPLIT_CHUNK", kSplitChunk), 64);
  size_t big = envSize("VAMSC_BIG_FUNCTION", kBigFunction);
  PartitionOptions partition{envSize("VAMSC_SPLIT_MODULES", kModuleTarget), envSize("VAMSC_SPLIT_WHOLE", kWholeUnit), envSize("VAMSC_SPLIT_APART", kDataApart)};
  std::string text() const { return std::format("{} {} {} {} {} {}", limit, chunk, big, partition.target, partition.whole, partition.apart); }
};

// Everything besides the bitcode that decides what LLVM makes of a module. compileFresh is
// not in it: a change there that changes an object needs a new number in text().
struct ModuleConfig {
  TargetInfo target;
  LLVMCodeGenOptLevel level = LLVMCodeGenLevelDefault;
  std::string pipeline;   // empty: no passes
  bool bitcode = false;   // the result is ThinLTO bitcode (link.cpp), not machine code
  OrderOptions order;     // of compact kernels, after the passes (order.cpp)
  std::string text() const {
    static const std::string llvm = [] {   // LLVM itself: its version, its build, its command line
      const char* extra = std::getenv("VAMSC_LLVM_ARGS");
      return imageIdentity(reinterpret_cast<const void*>(&LLVMGetVersion)) + "|" + (extra ? extra : "");
    }();
    return std::format("vamsc-module-3|{}|{}|{}|{}|{}|cg{}|{}|{}|{}|pic|default", llvm, target.llvmVersion, target.triple, target.cpu, target.features, static_cast<int>(level), pipeline,
                       bitcode ? "thinlto" : "object", order.text());
  }
};

// VAMSC_ORDER=<numbers alive>,<distance to load again>: measurements.
OrderOptions orderOptions(const CodegenOptions& o) {
  OrderOptions r;
  r.on = o.order && o.optLevel >= 2;
  if (const char* v = std::getenv("VAMSC_ORDER")) std::sscanf(v, "%d,%d", &r.live, &r.reload);
  return r;
}

std::string runPasses(LLVMModuleRef mod, const char* pipeline, LLVMTargetMachineRef tm) {
  std::string error;
  LLVMPassBuilderOptionsRef pbo = LLVMCreatePassBuilderOptions();
  if (LLVMErrorRef err = LLVMRunPasses(mod, pipeline, tm, pbo)) {
    char* text = LLVMGetErrorMessage(err);
    error = std::string("LLVM optimisation failed: ") + text;
    LLVMDisposeErrorMessage(text);
  }
  LLVMDisposePassBuilderOptions(pbo);
  return error;
}

LLVMTargetMachineRef targetMachine(const TargetInfo& t, LLVMCodeGenOptLevel level, std::string& error) {
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) {
    error = "LLVM has no target for `" + t.triple + "`: " + takeMessage(message);
    return nullptr;
  }
  return LLVMCreateTargetMachine(target, t.triple.c_str(), t.cpu.c_str(), t.features.c_str(), level, LLVMRelocPIC, LLVMCodeModelDefault);
}

// LLVM before 23 selects a masked vpternlog with its constant inverted for
//   select(m, (a & ~C) | (b & C), a or b)   and   select(m, ((a ^ b) & C) ^ a, a or b)
// (or with the arms the other way round) over 32- and 64-bit elements and a constant C, when the
// target has AVX-512: wrong bits, no diagnostic (found by tools/digital_fuzz.py; which cases:
// docs/notes/llvm-masked-merge.md). The same value as
// a ^ select(m, (a ^ b) & C, 0), where a passes through, is compiled right. The optimiser makes the
// first form of the second, so that one is matched for safety only.
struct BitMerge {
  LLVMValueRef a = nullptr, b = nullptr, c = nullptr;   // a, but the bits of the constant c from b
};
BitMerge bitMerge(LLVMValueRef v) {
  auto is = [](LLVMValueRef x, LLVMOpcode op) { return LLVMIsAInstruction(x) && LLVMGetInstructionOpcode(x) == op; };
  auto masked = [&](LLVMValueRef x, LLVMValueRef& value, LLVMValueRef& c) {   // value & constant
    if (!is(x, LLVMAnd)) return false;
    value = LLVMGetOperand(x, 0), c = LLVMGetOperand(x, 1);
    if (LLVMIsAConstant(value)) std::swap(value, c);
    return LLVMIsAConstant(c) != nullptr;
  };
  auto opposite = [](LLVMValueRef c, LLVMValueRef d) {
    LLVMTypeRef ty = LLVMTypeOf(c);
    for (unsigned i = 0; i < LLVMGetVectorSize(ty); ++i) {
      LLVMValueRef x = LLVMGetAggregateElement(c, i), y = LLVMGetAggregateElement(d, i);
      if (!x || !y || !LLVMIsAConstantInt(x) || !LLVMIsAConstantInt(y)) return false;
      const unsigned w = LLVMGetIntTypeWidth(LLVMGetElementType(ty));
      const unsigned long long all = w >= 64 ? ~0ull : (1ull << w) - 1;
      if (((LLVMConstIntGetZExtValue(x) ^ LLVMConstIntGetZExtValue(y)) & all) != all) return false;
    }
    return true;
  };
  BitMerge r;
  LLVMValueRef d = nullptr;
  if (is(v, LLVMOr) && masked(LLVMGetOperand(v, 0), r.a, d) && masked(LLVMGetOperand(v, 1), r.b, r.c) && opposite(d, r.c)) return r;
  if (is(v, LLVMXor))
    for (unsigned i = 0; i < 2; ++i) {
      LLVMValueRef both = nullptr;
      r.a = LLVMGetOperand(v, i);
      if (!masked(LLVMGetOperand(v, 1 - i), both, r.c) || !is(both, LLVMXor)) continue;
      LLVMValueRef x = LLVMGetOperand(both, 0), y = LLVMGetOperand(both, 1);
      if (x != r.a && y != r.a) continue;
      r.b = x == r.a ? y : x;
      return r;
    }
  return {};
}
void avoidMaskedMerge(LLVMModuleRef mod) {
  unsigned major = 0, minor = 0, patch = 0;
  LLVMGetVersion(&major, &minor, &patch);
  if (!wrongMaskedMerge(major)) return;
  std::vector<LLVMValueRef> selects;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b))
      for (LLVMValueRef v = LLVMGetFirstInstruction(b); v; v = LLVMGetNextInstruction(v))
        if (LLVMGetInstructionOpcode(v) == LLVMSelect && LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind && LLVMGetTypeKind(LLVMGetElementType(LLVMTypeOf(v))) == LLVMIntegerTypeKind)
          selects.push_back(v);
  if (selects.empty()) return;
  LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(mod));
  for (LLVMValueRef v : selects)
    for (unsigned arm = 1; arm <= 2; ++arm) {
      const BitMerge m = bitMerge(LLVMGetOperand(v, arm));
      LLVMValueRef through = LLVMGetOperand(v, 3 - arm);
      if (!m.a || (through != m.a && through != m.b)) continue;
      LLVMPositionBuilderBefore(b, v);
      LLVMValueRef differ = LLVMBuildAnd(b, LLVMBuildXor(b, m.a, m.b, ""), through == m.a ? m.c : LLVMBuildNot(b, m.c, ""), ""), none = LLVMConstNull(LLVMTypeOf(v));
      LLVMValueRef r = LLVMBuildXor(b, through, LLVMBuildSelect(b, LLVMGetOperand(v, 0), arm == 1 ? differ : none, arm == 1 ? none : differ, ""), "");
      LLVMReplaceAllUsesWith(v, r);
      LLVMInstructionEraseFromParent(v);
      break;
    }
  LLVMDisposeBuilder(b);
}

std::string emitObject(LLVMModuleRef mod, LLVMTargetMachineRef tm, std::string& error) {
  avoidMaskedMerge(mod);
  LLVMMemoryBufferRef buffer = nullptr;
  char* message = nullptr;
  if (LLVMTargetMachineEmitToMemoryBuffer(tm, mod, LLVMObjectFile, &message, &buffer)) {
    error = "LLVM code generation failed: " + takeMessage(message);
    return {};
  }
  std::string object(LLVMGetBufferStart(buffer), LLVMGetBufferSize(buffer));
  LLVMDisposeMemoryBuffer(buffer);
  return object;
}

// The module as ThinLTO bitcode, after the pre-link pipeline. The back ends of an LTO link
// know nothing about the target but what the functions say, so each gets the CPU and the
// features as attributes. The C API has no writer for ThinLTO bitcode (module summary, hash);
// the pass embed-bitcode<thinlto;emit-summary> (clang -ffat-lto-objects) writes it into the
// initialiser of @llvm.embedded.object, which is read back here.
std::string emitThinBitcode(LLVMModuleRef mod, LLVMTargetMachineRef tm, const ModuleConfig& cfg, std::string& error) {
  LLVMContextRef c = LLVMGetModuleContext(mod);
  std::vector<LLVMValueRef> used;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (!LLVMGetFirstBasicBlock(f)) continue;
    auto attribute = [&](std::string_view k, const std::string& v) {
      LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex, LLVMCreateStringAttribute(c, k.data(), static_cast<unsigned>(k.size()), v.data(), static_cast<unsigned>(v.size())));
    };
    attribute("target-cpu", cfg.target.cpu);
    if (!cfg.target.features.empty()) attribute("target-features", cfg.target.features);
    // The masked vector-math variants (cfg_kernel.cpp) are named only in a call's
    // attribute (and they alone call the unmasked ones): the link would delete them before
    // its loop vectoriser looks for them.
    size_t len = 0;
    const char* name = LLVMGetValueName2(f, &len);
    if (std::string_view(name, len).starts_with("vamsc_masked_")) used.push_back(f);
  }
  if (!used.empty()) {
    LLVMTypeRef ptr = LLVMPointerTypeInContext(c, 0);
    LLVMValueRef g = LLVMAddGlobal(mod, LLVMArrayType2(ptr, used.size()), "llvm.used");
    LLVMSetInitializer(g, LLVMConstArray2(ptr, used.data(), used.size()));
    LLVMSetLinkage(g, LLVMAppendingLinkage);
    LLVMSetSection(g, "llvm.metadata");
  }
  // The optimiser, avoidMaskedMerge on what it made, then the writer. What the link makes of it is
  // link.cpp's to look at (maskedTernlog).
  const size_t writer = cfg.pipeline.find(",embed-bitcode");
  error = runPasses(mod, cfg.pipeline.substr(0, writer).c_str(), tm);
  if (error.empty()) avoidMaskedMerge(mod);
  if (error.empty()) error = runPasses(mod, cfg.pipeline.substr(writer + 1).c_str(), tm);
  if (!error.empty()) return {};
  LLVMValueRef g = LLVMGetNamedGlobal(mod, "llvm.embedded.object");
  LLVMValueRef init = g ? LLVMGetInitializer(g) : nullptr;
  if (!init) {
    error = "LLVM wrote no ThinLTO bitcode (a compiler bug)";
    return {};
  }
  size_t n = 0;
  const char* bytes = LLVMGetAsString(init, &n);
  return std::string(bytes, n);
}

// A bitcode image through LLVM, in a context of its own.
// VAMSC_TIME_MODULES=1: what each module took, on stderr (measurements).
struct ModuleTimer {
  const bool on = std::getenv("VAMSC_TIME_MODULES") != nullptr;
  const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
  std::string names;
  double passes = 0, ordering = 0;
  OrderStats order;
  double seconds() const { return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count(); }
  void read(LLVMModuleRef mod) {
    if (!on) return;
    for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
      size_t len = 0;
      const char* name = LLVMGetValueName2(f, &len);
      if (LLVMGetFirstBasicBlock(f) && instructionCount(f) > 500) names += std::format(" {}:{}", std::string_view(name, len), instructionCount(f));
    }
  }
  ~ModuleTimer() {
    if (on) std::fprintf(stderr, "vamsc module: %.3f s, passes %.3f, order %.4f (%zu in %zu blocks, %zu up, %zu down),%s\n", seconds(), passes, ordering, order.items, order.blocks,
                         order.up, order.down, names.c_str());
  }
};

std::string compileFresh(const std::string& image, const ModuleConfig& cfg, std::string& error) {
  ModuleTimer timer;
  LLVMContextRef c = LLVMContextCreate();
  quietDiagnostics(c);
  LLVMMemoryBufferRef buffer = LLVMCreateMemoryBufferWithMemoryRangeCopy(image.data(), image.size(), "vamsc");
  LLVMModuleRef mod = nullptr;
  std::string object;
  if (LLVMParseBitcodeInContext2(c, buffer, &mod)) {
    error = "LLVM could not read a module back (a compiler bug)";
  } else {
    char* message = nullptr;
    if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &message)) error = "the LLVM IR of a module is invalid (a compiler bug): " + takeMessage(message);
    else LLVMDisposeMessage(message);
    LLVMTargetMachineRef tm = error.empty() ? targetMachine(cfg.target, cfg.level, error) : nullptr;
    if (tm) {
      if (cfg.bitcode) {
        object = emitThinBitcode(mod, tm, cfg, error);
      } else {
        timer.read(mod);
        if (!cfg.pipeline.empty()) error = runPasses(mod, cfg.pipeline.c_str(), tm);
        timer.passes = timer.seconds();
        const unsigned noFloat = LLVMGetEnumAttributeKindForName("noimplicitfloat", 15);   // it was for the SLP vectoriser (cfg_kernel.cpp finishKernel)
        for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) LLVMRemoveEnumAttributeAtIndex(f, LLVMAttributeFunctionIndex, noFloat);
        const double before = timer.seconds();
        if (error.empty()) error = orderModule(mod, cfg.target, cfg.order, &timer.order);
        timer.ordering = timer.seconds() - before;
        if (error.empty()) object = emitObject(mod, tm, error);
      }
      LLVMDisposeTargetMachine(tm);
    }
    LLVMDisposeModule(mod);
  }
  LLVMDisposeMemoryBuffer(buffer);
  LLVMContextDispose(c);
  return object;
}

// The object of an image, from the cache or from LLVM; `ref`: what the cache calls it.
std::string compileImage(const std::string& image, const ModuleConfig& cfg, ObjectCache* cache, ObjectCache::Blob& ref, std::string& error) {
  if (!cache) return compileFresh(image, cfg, error);
  Hash256 key = Hasher().field(cfg.text()).field(image).finish();
  std::vector<std::string> known;
  std::vector<ObjectCache::Blob> refs;
  bool hit = cache->get(ObjectCache::Kind::Module, key, known, &refs) && known.size() == 1;
  if (hit && !cache->verifying()) {
    ref = refs[0];
    return std::move(known[0]);
  }
  std::string object = compileFresh(image, cfg, error);
  if (!error.empty()) return object;
  if (hit && known[0] != object) cache->mismatch("module " + key.hex());
  ref = cache->putBlob(object);
  if (!hit || !(refs[0].hash == ref.hash)) cache->putRecord(ObjectCache::Kind::Module, key, {&ref, 1});
  return object;
}

// The unit's record: the objects of its modules, written when the last one is there.
struct UnitRecord {
  ObjectCache* cache = nullptr;
  Hash256 key;
  std::vector<ObjectCache::Blob> old;   // --cache-verify: what the cache had
  std::mutex lock;
  std::vector<ObjectCache::Blob> blobs;
  size_t missing = 0;
  void set(size_t i, const ObjectCache::Blob& b) {
    std::lock_guard<std::mutex> guard(lock);
    blobs[i] = b;
    if (--missing != 0) return;
    auto same = [](const ObjectCache::Blob& a, const ObjectCache::Blob& c) { return a.hash == c.hash; };
    if (!old.empty() && !std::ranges::equal(old, blobs, same)) cache->mismatch("unit " + key.hex());
    cache->putRecord(ObjectCache::Kind::Unit, key, blobs);
  }
};

// Functions that work on vectors wider than the 16 bytes a call keeps the stack aligned to: aligned
// from the start. LLVM finds out about the slots of spilled vectors in register allocation, too late to
// reserve the frame pointer that aligning takes, and then every spill and reload of 64 bytes touched two
// cache lines (docs/notes/mathlib.md).
void alignWideFrames(Unit& x) {
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
    size_t length = 0;
    const char* name = LLVMGetValueName2(f, &length);
    if (std::string_view(name, length).starts_with("vamsc_")) continue;   // the math library: small, called often, and spills around rare lanes only
    bool wide = false;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb && !wide; bb = LLVMGetNextBasicBlock(bb))
      for (LLVMValueRef in = LLVMGetFirstInstruction(bb); in && !wide; in = LLVMGetNextInstruction(in)) {
        LLVMTypeRef t = LLVMTypeOf(in);
        if (LLVMGetTypeKind(t) != LLVMVectorTypeKind) continue;
        LLVMTypeRef e = LLVMGetElementType(t);
        const unsigned bits = LLVMGetTypeKind(e) == LLVMDoubleTypeKind ? 64 : LLVMGetTypeKind(e) == LLVMIntegerTypeKind ? LLVMGetIntTypeWidth(e) : 0;
        wide = LLVMGetVectorSize(t) * bits > 128;
      }
    if (wide) x.attr(f, "stackrealign", "");
  }
}

}  // namespace

ObjectCode be::finish(Unit& x, IrDump dump, bool wantObject) {
  ObjectCode out;
  const CutSettings cut;
  const int opt = x.opt.optLevel;
  const bool willSplit = cut.limit != 0;
  // A unit whose large functions are cut into parts (below) is compiled as any other.
  const bool big = !willSplit && opt > 1 && largestFunction(x.mod) > cut.big;
  LLVMCodeGenOptLevel level = opt <= 0 || (x.largeBody && !willSplit) ? LLVMCodeGenLevelNone : opt == 1 || big ? LLVMCodeGenLevelLess
                              : opt == 2 ? LLVMCodeGenLevelDefault : LLVMCodeGenLevelAggressive;
  LLVMTargetMachineRef tm = targetMachine(x.target, level, out.error);
  if (!tm) return out;
  LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
  LLVMSetModuleDataLayout(x.mod, layout);
  struct Cleanup {
    LLVMTargetMachineRef& tm;
    LLVMTargetDataRef layout;
    ~Cleanup() {
      LLVMDisposeTargetData(layout);
      LLVMDisposeTargetMachine(tm);
    }
  } cleanup{tm, layout};
  auto print = [&] {
    char* text = LLVMPrintModuleToString(x.mod);
    out.ir = text;
    LLVMDisposeMessage(text);
  };
  auto valid = [&](const char* what) {
    char* message = nullptr;
    if (LLVMVerifyModule(x.mod, LLVMReturnStatusAction, &message)) {
      out.error = std::string(what) + " is invalid (a compiler bug): " + takeMessage(message);
      return false;
    }
    LLVMDisposeMessage(message);
    return true;
  };
  limitMathInlining(x);
  if (!std::getenv("VAMSC_NO_REALIGN")) alignWideFrames(x);   // measurement switch
  if (dump == IrDump::Emitted) print();
  const bool images = wantObject && dump != IrDump::Optimized;   // else: one module, in place, for the dump

  // The unit as emitted, if the cache knows what became of it. The cut and the partition are
  // vamsc's own code, so the key holds vamsc's build; a unit of one module needs no record of
  // its own (its module's key is as good).
  BackendServices* services = x.opt.services;
  ObjectCache* cache = images && services ? services->cache : nullptr;
  const bool lto = images && services && services->lto != LtoMode::Off && opt >= 2 && (x.opt.emit == EmitKind::Executable || x.opt.emit == EmitKind::SharedLib || x.opt.emit == EmitKind::Osdi);
  std::shared_ptr<UnitRecord> record;
  if (cache) {
    size_t total = 0;
    for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) total += instructionCount(f);
    if (total >= cut.partition.apart) {
      static const std::string self = imageIdentity(reinterpret_cast<const void*>(&be::partitionUnit));
      ModuleConfig cfg{x.target, level, std::format("O{}", opt), lto, orderOptions(x.opt)};
      std::string ltoKey;
      if (lto) {   // which modules leave as bitcode
        std::vector<std::string> names(services->ltoSymbols.begin(), services->ltoSymbols.end());
        std::sort(names.begin(), names.end());
        ltoKey = services->lto == LtoMode::All ? "all" : "auto";
        for (const std::string& n : names) ltoKey += "," + n;
      }
      LLVMMemoryBufferRef bc = LLVMWriteBitcodeToMemoryBuffer(x.mod);
      Hash256 key = Hasher().field("vamsc-unit-1").field(self).field(cfg.text()).field(cut.text()).field(x.tag).field(x.largeBody ? "large" : "").field(ltoKey)
                        .field({LLVMGetBufferStart(bc), LLVMGetBufferSize(bc)}).finish();
      LLVMDisposeMemoryBuffer(bc);
      record = std::make_shared<UnitRecord>();
      std::vector<std::string> objects;
      if (cache->get(ObjectCache::Kind::Unit, key, objects, &record->old) && !cache->verifying()) {
        out.objects = std::move(objects);
        return out;
      }
      record->cache = cache;
      record->key = key;
    }
  }

  if (!valid("the generated LLVM IR")) return out;
  // A function too large for LLVM to compile in linear time is cut into parts (llvm_split.cpp).
  if (willSplit && splitLargeFunctions(x, layout, cut.limit, cut.chunk) != 0 && !valid("the LLVM IR of a function cut into parts")) return out;
  // A function left too large by the cut (thousands of small blocks: no long run to cut) in a
  // unit with an unoptimised body: machine code at -O0 for the unit, as before the cut.
  if (willSplit && x.largeBody && opt > 0 && level != LLVMCodeGenLevelNone && largestFunction(x.mod) > cut.limit * 4) level = LLVMCodeGenLevelNone;
  const std::string pipeline = opt > 0 ? std::format("default<O{}>", big ? 1 : std::min(opt, 3)) : std::string();

  if (!images) {
    if (dump != IrDump::Optimized) return out;
    if (!pipeline.empty()) out.error = runPasses(x.mod, pipeline.c_str(), tm);
    print();
    if (wantObject && out.error.empty()) out.objects.push_back(emitObject(x.mod, tm, out.error));
    return out;
  }

  std::vector<ModuleImage> modules = partitionUnit(x, layout, cut.partition);
  out.objects.resize(modules.size());
  if (record) {
    record->blobs.resize(modules.size());
    record->missing = modules.size();
  }
  for (size_t i = 0; i < modules.size(); ++i) {
    ModuleConfig cfg{x.target, level, modules[i].code ? pipeline : std::string("globaldce"), false, orderOptions(x.opt)};
    if (modules[i].cold && opt > 0) {
      cfg.level = LLVMCodeGenLevelNone;
      cfg.pipeline = "default<O1>";
      cfg.order.on = false;
    } else if (modules[i].code && lto && (services->lto == LtoMode::All || (modules[i].callsRuntime && !modules[i].compact))) {
      cfg.bitcode = true;
      cfg.pipeline = std::format("thinlto-pre-link<O{}>,embed-bitcode<thinlto;emit-summary>", std::min(opt, 3));
    }
    out.deferred.push_back({modules[i].bitcode.size(), [image = std::move(modules[i].bitcode), cfg = std::move(cfg), cache, record, i](std::string& error) {
                              ObjectCache::Blob ref;
                              std::string object = compileImage(image, cfg, cache, ref, error);
                              if (record && error.empty()) record->set(i, ref);
                              return object;
                            }});
  }
  return out;
}

std::string compileDeferred(ObjectCode& code, const CodegenOptions& options, std::vector<std::string>& objects) {
  std::vector<std::string> errors(code.deferred.size());
  WorkQueue queue;
  for (size_t i = 0; i < code.deferred.size(); ++i)
    queue.add(code.deferred[i].weight, [&, i] { code.objects[i] = code.deferred[i].compile(errors[i]); });
  queue.run(options.services ? options.services->threads : nullptr);
  if (!code.error.empty()) return code.error;
  for (const std::string& e : errors)
    if (!e.empty()) return e;
  for (std::string& o : code.objects) objects.push_back(std::move(o));
  return {};
}

std::string be::compileModuleObject(LLVMModuleRef mod, const TargetInfo& target, int optLevel, std::string& error) {
  LLVMTargetMachineRef tm = targetMachine(target, LLVMCodeGenLevelDefault, error);
  if (!tm) return {};
  LLVMTargetDataRef layout = LLVMCreateTargetDataLayout(tm);
  LLVMSetModuleDataLayout(mod, layout);
  LLVMDisposeTargetData(layout);
  std::string object;
  char* message = nullptr;
  if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &message)) error = "invalid LLVM IR: " + takeMessage(message);
  else LLVMDisposeMessage(message);
  if (error.empty()) error = runPasses(mod, std::format("default<O{}>", optLevel).c_str(), tm);
  if (error.empty()) object = emitObject(mod, tm, error);
  LLVMDisposeTargetMachine(tm);
  return object;
}

// An LTO link that failed (link.cpp) falls back to machine code: the bitcode of a module
// through the rest of the pipeline, here.
std::string be::compileThinBitcode(const std::string& bitcode, const TargetInfo& target, int optLevel, ObjectCache* cache, std::string& error) {
  ModuleConfig cfg{target, optLevel >= 3 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault, std::format("default<O{}>", std::min(optLevel, 3)), false, {.on = optLevel >= 2}};
  ObjectCache::Blob ref;
  return compileImage(bitcode, cfg, cache, ref, error);
}

}  // namespace vams
