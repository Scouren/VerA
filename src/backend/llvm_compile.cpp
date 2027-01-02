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
#include "bits.h"
#include "parity.h"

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
// Everything besides the bitcode that decides what LLVM makes of a module. compileFresh is
// not in it: a change there that changes an object needs a new number in text().
struct ModuleConfig {
  TargetInfo target;
  LLVMCodeGenOptLevel level = LLVMCodeGenLevelDefault;
  std::string pipeline;  // empty: no passes
  bool bitcode = false;  // the result is ThinLTO bitcode (link.cpp), not machine code
  OrderOptions order;    // of compact kernels, after the passes (order.cpp)
  bool digital = false;  // of a Verilog design (Unit::digital)
  std::string text() const {
    return std::format("vera-module-8|{}|{}|{}|{}|{}|cg{}|{}|{}|{}|pic|{}", llvmIdentity(), target.llvmVersion,
                       target.triple, target.cpu, target.features, static_cast<int>(level), pipeline,
                       bitcode ? "thinlto" : "object", order.text(), digital ? "digital" : "default");
  }
};

OrderOptions orderOptions(const CodegenOptions& o) {
  OrderOptions r;
  r.on = o.order && o.optLevel >= 2;
  return r;
}

// The passes over generated code, and what LLVM leaves undone in it: that needs the code as LLVM's first passes leave it. They are those that its
// pipeline begins with, in its order, so that they find little to do the second time. `digital`: what freezeRepeats and freezeDeepBits look for is
// in Verilog designs alone; models get the code they had without them.
std::string optimise(LLVMModuleRef mod, const std::string& pipeline, LLVMTargetMachineRef tm, bool digital) {
  std::string error;
  unsigned major = 0, minor = 0, patch = 0;
  LLVMGetVersion(&major, &minor, &patch);
  const bool parity = hasParity(mod), bits = hasBits(mod);
  if (parity || bits || digital) error = runPasses(mod, "function(simplifycfg,sroa,early-cse)", tm);
  if (error.empty() && digital && loopsOnRepeats(major)) freezeRepeats(mod);
  if (error.empty() && (parity || bits)) {
    error = runPasses(mod, "function(instcombine<no-verify-fixpoint>,simplifycfg)", tm);
    if (error.empty() && parity) foldParity(mod);
    if (error.empty() && bits) foldBits(mod);
#ifdef VAMS_CHECK_PASSES
    if (error.empty()) error = invalidity(mod, "the LLVM IR of rewritten bits");
#endif
  }
  if (error.empty() && digital) freezeDeepBits(mod);
  if (error.empty()) error = runPasses(mod, pipeline.c_str(), tm);
  if (error.empty()) foldParity(mod);
  return error;
}

// LLVM before 23 selects a masked vpternlog with its constant inverted for
//   select(m, (a & ~C) | (b & C), a or b)   and   select(m, ((a ^ b) & C) ^ a, a or b)
// (or with the arms the other way round) over 32- and 64-bit elements and a constant C, when the
// target has AVX-512: wrong bits, no diagnostic (found by tools/digital_fuzz.py; which cases:
// docs/backend.md). The same value as
// a ^ select(m, (a ^ b) & C, 0), where a passes through, is compiled right. The optimiser makes the
// first form of the second, so that one is matched for safety only.
struct BitMerge {
  LLVMValueRef a = nullptr, b = nullptr, c = nullptr;  // a, but the bits of the constant c from b
};
BitMerge bitMerge(LLVMValueRef v) {
  auto is = [](LLVMValueRef x, LLVMOpcode op) {
    return LLVMIsAInstruction(x) && LLVMGetInstructionOpcode(x) == op;
  };
  auto masked = [&](LLVMValueRef x, LLVMValueRef& value, LLVMValueRef& c) {  // value & constant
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
  if (is(v, LLVMOr) && masked(LLVMGetOperand(v, 0), r.a, d) && masked(LLVMGetOperand(v, 1), r.b, r.c) &&
      opposite(d, r.c))
    return r;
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
        if (LLVMGetInstructionOpcode(v) == LLVMSelect && LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind &&
            LLVMGetTypeKind(LLVMGetElementType(LLVMTypeOf(v))) == LLVMIntegerTypeKind)
          selects.push_back(v);
  if (selects.empty()) return;
  LLVMBuilderRef b = LLVMCreateBuilderInContext(LLVMGetModuleContext(mod));
  for (LLVMValueRef v : selects)
    for (unsigned arm = 1; arm <= 2; ++arm) {
      const BitMerge m = bitMerge(LLVMGetOperand(v, arm));
      LLVMValueRef through = LLVMGetOperand(v, 3 - arm);
      if (!m.a || (through != m.a && through != m.b)) continue;
      LLVMPositionBuilderBefore(b, v);
      LLVMValueRef differ = LLVMBuildAnd(b, LLVMBuildXor(b, m.a, m.b, ""),
                                         through == m.a ? m.c : LLVMBuildNot(b, m.c, ""), ""),
                   none = LLVMConstNull(LLVMTypeOf(v));
      LLVMValueRef r = LLVMBuildXor(
          b, through, LLVMBuildSelect(b, LLVMGetOperand(v, 0), arm == 1 ? differ : none, arm == 1 ? none : differ, ""),
          "");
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
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (!LLVMGetFirstBasicBlock(f)) continue;
    auto attribute = [&](std::string_view k, const std::string& v) {
      LLVMAddAttributeAtIndex(f, LLVMAttributeFunctionIndex,
                              LLVMCreateStringAttribute(c, k.data(), static_cast<unsigned>(k.size()), v.data(),
                                                        static_cast<unsigned>(v.size())));
    };
    attribute("target-cpu", cfg.target.cpu);
    if (!cfg.target.features.empty()) attribute("target-features", cfg.target.features);
  }
  // The optimiser, avoidMaskedMerge on what it made, then the writer. What the link makes of it is
  // link.cpp's to look at (maskedTernlog).
  const size_t writer = cfg.pipeline.find(",embed-bitcode");
  error = optimise(mod, cfg.pipeline.substr(0, writer), tm, cfg.digital);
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
// VERA_TIME_MODULES=1: what each module took, on stderr (measurements).
struct ModuleTimer {
  const bool on = std::getenv("VERA_TIME_MODULES") != nullptr;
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
      if (LLVMGetFirstBasicBlock(f) && instructionCount(f) > 500)
        names += std::format(" {}:{}", std::string_view(name, len), instructionCount(f));
    }
  }
  ~ModuleTimer() {
    if (on)
      std::fprintf(stderr, "vera module: %.3f s, passes %.3f, order %.4f (%zu in %zu blocks, %zu up, %zu down),%s\n",
                   seconds(), passes, ordering, order.items, order.blocks, order.up, order.down, names.c_str());
  }
};

std::string compileFresh(const ModuleImage& image, const ModuleConfig& cfg, std::string& error) {
  ModuleTimer timer;
  LLVMContextRef c = LLVMContextCreate();
  quietDiagnostics(c);
  LLVMMemoryBufferRef buffer =
      LLVMCreateMemoryBufferWithMemoryRangeCopy(image.bitcode.data(), image.bitcode.size(), "vera");
  LLVMModuleRef mod = nullptr;
  std::string object;
  if (LLVMParseBitcodeInContext2(c, buffer, &mod)) {
    error = "LLVM could not read a module back (a compiler bug)";
  } else {
    for (const ModuleImage::Table& t : image.tables)
      LLVMSetInitializer(LLVMGetNamedGlobal(mod, t.variable.c_str()),
                         LLVMConstStringInContext(c, t.bytes.data(), static_cast<unsigned>(t.bytes.size()), 1));
    error = invalidity(mod, "the LLVM IR of a module");
    LLVMTargetMachineRef tm = error.empty() ? targetMachine(cfg.target, cfg.level, error) : nullptr;
    if (tm) {
      if (cfg.bitcode) {
        object = emitThinBitcode(mod, tm, cfg, error);
      } else {
        timer.read(mod);
        if (!cfg.pipeline.empty()) error = optimise(mod, cfg.pipeline, tm, cfg.digital);
        timer.passes = timer.seconds();
        const unsigned noFloat = LLVMGetEnumAttributeKindForName(kNoVectoriser.data(), kNoVectoriser.size());
        for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f))
          LLVMRemoveEnumAttributeAtIndex(f, LLVMAttributeFunctionIndex, noFloat);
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
std::string compileImage(const ModuleImage& image, const ModuleConfig& cfg, ObjectCache* cache, ObjectCache::Blob& ref,
                         std::string& error) {
  if (!cache) return compileFresh(image, cfg, error);
  Hasher hasher;
  hasher.field(cfg.text()).field(image.bitcode);
  for (const ModuleImage::Table& t : image.tables) hasher.field(t.variable).field(t.bytes);
  const Hash256 key = hasher.finish();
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
  std::vector<ObjectCache::Blob> old;  // --cache-verify: what the cache had
  std::mutex lock;
  std::vector<ObjectCache::Blob> blobs;
  size_t missing = 0;
  void set(size_t i, const ObjectCache::Blob& b) {
    std::lock_guard<std::mutex> guard(lock);
    blobs[i] = b;
    if (--missing != 0) return;
    auto same = [](const ObjectCache::Blob& a, const ObjectCache::Blob& c) {
      return a.hash == c.hash;
    };
    if (!old.empty() && !std::ranges::equal(old, blobs, same)) cache->mismatch("unit " + key.hex());
    cache->putRecord(ObjectCache::Kind::Unit, key, blobs);
  }
};

// Functions that work on vectors wider than the 16 bytes a call keeps the stack aligned to: aligned
// from the start. LLVM finds out about the slots of spilled vectors in register allocation, too late to
// reserve the frame pointer that aligning takes, and then every spill and reload of 64 bytes touched two
// cache lines (docs/backend.md).
void alignWideFrames(Unit& x) {
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f)) {
    size_t length = 0;
    const char* name = LLVMGetValueName2(f, &length);
    if (std::string_view(name, length).starts_with("vera_"))
      continue;  // the math library: small, called often, and spills around rare lanes only
    bool wide = false;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb && !wide; bb = LLVMGetNextBasicBlock(bb))
      for (LLVMValueRef in = LLVMGetFirstInstruction(bb); in && !wide; in = LLVMGetNextInstruction(in)) {
        LLVMTypeRef t = LLVMTypeOf(in);
        if (LLVMGetTypeKind(t) != LLVMVectorTypeKind) continue;
        LLVMTypeRef e = LLVMGetElementType(t);
        const unsigned bits = LLVMGetTypeKind(e) == LLVMDoubleTypeKind    ? 64
                              : LLVMGetTypeKind(e) == LLVMIntegerTypeKind ? LLVMGetIntTypeWidth(e)
                                                                          : 0;
        wide = LLVMGetVectorSize(t) * bits > 128;
      }
    if (wide) x.attr(f, "stackrealign", "");
  }
}

// A target machine and its data layout.
struct Target {
  LLVMTargetMachineRef tm;
  LLVMTargetDataRef layout;
  Target(const TargetInfo& t, LLVMCodeGenOptLevel level, std::string& error)
      : tm(targetMachine(t, level, error)), layout(tm ? LLVMCreateTargetDataLayout(tm) : nullptr) {}
  ~Target() {
    if (!tm) return;
    LLVMDisposeTargetData(layout);
    LLVMDisposeTargetMachine(tm);
  }
  Target(const Target&) = delete;
};

// How the unit is compiled, for its key: with LTO also which modules leave as bitcode.
std::string configText(const Unit& x, bool lto) {
  const int opt = x.opt.optLevel;
  std::string text =
      ModuleConfig{x.target, codeGenLevel(opt), std::format("O{}", opt), lto, orderOptions(x.opt)}.text();
  if (!lto) return text;
  const BackendServices& services = *x.opt.services;
  std::vector<std::string> names(services.ltoSymbols.begin(), services.ltoSymbols.end());
  std::ranges::sort(names);
  text += services.lto == LtoMode::All ? "|all" : "|auto";
  for (const std::string& n : names) text += "," + n;
  return text;
}

// The numbers and bytes of the unit's large tables (a design's image, its names), out of the module while this lives:
// LLVM's writer of bitcode spends a hundred instructions on every element, the hash three on a byte.
class TablesApart {
 public:
  explicit TablesApart(LLVMModuleRef mod) {
    constexpr size_t kLarge = 1024;  // bytes
    for (LLVMValueRef g = LLVMGetFirstGlobal(mod); g; g = LLVMGetNextGlobal(g)) {
      LLVMValueRef init = LLVMGetInitializer(g);
      size_t size = 0;
      if (!init || !LLVMIsAConstantDataArray(init)) continue;
      const char* bytes = LLVMGetAsString(init, &size);
      if (size < kLarge) continue;
      taken_.push_back({g, init, {bytes, size}});
      LLVMSetInitializer(g, LLVMGetPoison(LLVMTypeOf(init)));
    }
  }
  ~TablesApart() {
    for (const Table& t : taken_) LLVMSetInitializer(t.variable, t.init);
  }
  TablesApart(const TablesApart&) = delete;
  void hash(Hasher& h) const {
    for (const Table& t : taken_) h.field(t.bytes);
  }

 private:
  struct Table {
    LLVMValueRef variable, init;
    std::string_view bytes;
  };
  std::vector<Table> taken_;
};

// The unit as emitted, for the record of what became of it. The cut and the partition are
// VerA's own code, so the key holds VerA's build.
Hash256 unitKey(const Unit& x, bool lto) {
  static const std::string self = imageIdentity(reinterpret_cast<const void*>(&be::partitionUnit));
  Hasher h;
  h.field("vera-unit-3").field(self).field(configText(x, lto)).field(x.tag).field(x.largeBody ? "large" : "");
  const TablesApart tables(x.mod);
  tables.hash(h);
  LLVMMemoryBufferRef bc = LLVMWriteBitcodeToMemoryBuffer(x.mod);
  h.field({LLVMGetBufferStart(bc), LLVMGetBufferSize(bc)});
  LLVMDisposeMemoryBuffer(bc);
  return h.finish();
}

size_t instructionsOf(LLVMModuleRef mod) {
  size_t total = 0;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) total += instructionCount(f);
  return total;
}

// The passes over a module of code. For models it is LLVM's order without what is paid for again and again in
// generated code: InstCombine twice instead of eight times, no loop vectoriser (kernels are vectors already), no passes
// over the whole module but the last. By these names in LLVM 18 to 23; measurements: docs/backend.md.
std::string pipelineOf(const Unit& x) {
  if (x.opt.optLevel <= 0) return {};
  if (x.digital) return std::format("default<O{}>", std::min(x.opt.optLevel, 3));
  return "cgscc(devirt<4>(inline,function-attrs,function<eager-inv;no-rerun>("
         "sroa,early-cse<memssa>,jump-threading,correlated-propagation,simplifycfg,instcombine<no-verify-fixpoint>,"
         "reassociate,loop-mssa(licm),sroa,gvn,sccp,bdce,jump-threading,correlated-propagation,adce,dse,simplifycfg))),"
         "function(loop-mssa(loop-rotate,licm),"
         "simplifycfg<bonus-inst-threshold=1;forward-switch-cond;switch-range-to-icmp;switch-to-lookup;no-keep-loops;"
         "hoist-common-insts;sink-common-insts>,"
         "slp-vectorizer,vector-combine,instcombine<no-verify-fixpoint>,loop-unroll,sroa,loop-sink,instsimplify,"
         "div-rem-pairs,simplifycfg),globaldce";
}

ModuleConfig configOf(const Unit& x, const ModuleImage& image, LLVMCodeGenOptLevel level, bool lto) {
  const int opt = x.opt.optLevel;
  ModuleConfig cfg{x.target, level, pipelineOf(x), false, orderOptions(x.opt), x.digital};
  if (!image.code) cfg.pipeline = "globaldce";
  if (image.cold && opt > 0) {
    cfg.level = LLVMCodeGenLevelNone;
    // default<O1> takes four times as long as the code generation after it, and more than its size for a long function;
    // what it gains is 7 % of a set-up.
    cfg.pipeline = "function(sroa,early-cse,simplifycfg)";
    cfg.order.on = false;
  } else if (image.code && lto && (x.opt.services->lto == LtoMode::All || (image.callsRuntime && !image.compact))) {
    cfg.bitcode = true;
    cfg.pipeline = std::format("thinlto-pre-link<O{}>,embed-bitcode<thinlto;emit-summary>", std::min(opt, 3));
  }
  return cfg;
}

// --dump=llvm-opt: one module, in place.
void optimizeForDump(Unit& x, LLVMTargetMachineRef tm, bool wantObject, ObjectCode& out) {
  if (const std::string passes = pipelineOf(x); !passes.empty()) out.error = optimise(x.mod, passes, tm, x.digital);
  out.ir = textOf(x.mod);
  if (wantObject && out.error.empty()) out.objects.push_back(emitObject(x.mod, tm, out.error));
}

}  // namespace

// ---- LLVM's parts of a compilation (llvm_unit.h) ----

LLVMCodeGenOptLevel be::codeGenLevel(int optLevel) {
  return optLevel <= 0   ? LLVMCodeGenLevelNone
         : optLevel == 1 ? LLVMCodeGenLevelLess
         : optLevel == 2 ? LLVMCodeGenLevelDefault
                         : LLVMCodeGenLevelAggressive;
}

LLVMTargetMachineRef be::targetMachine(const TargetInfo& t, LLVMCodeGenOptLevel level, std::string& error) {
  LLVMTargetRef target = nullptr;
  char* message = nullptr;
  if (LLVMGetTargetFromTriple(t.triple.c_str(), &target, &message)) {
    error = "LLVM has no target for `" + t.triple + "`: " + takeMessage(message);
    return nullptr;
  }
  LLVMTargetMachineRef tm = LLVMCreateTargetMachine(target, t.triple.c_str(), t.cpu.c_str(), t.features.c_str(), level,
                                                    LLVMRelocPIC, LLVMCodeModelDefault);
  if (!tm) error = "LLVM made no target machine for `" + t.triple + "`, processor `" + t.cpu + "`";
  return tm;
}

std::string be::runPasses(LLVMModuleRef mod, const char* pipeline, LLVMTargetMachineRef tm) {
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

std::string be::invalidity(LLVMModuleRef mod, std::string_view what) {
  char* message = nullptr;
  if (LLVMVerifyModule(mod, LLVMReturnStatusAction, &message))
    return std::string(what) + " is invalid (a compiler bug): " + takeMessage(message);
  LLVMDisposeMessage(message);
  return {};
}

std::string be::textOf(LLVMModuleRef mod) {
  char* text = LLVMPrintModuleToString(mod);
  std::string out = text;
  LLVMDisposeMessage(text);
  return out;
}

const std::string& be::llvmIdentity() {
  static const std::string identity = [] {
    const char* extra = std::getenv("VERA_LLVM_ARGS");
    return imageIdentity(reinterpret_cast<const void*>(&LLVMGetVersion)) + "|" + (extra ? extra : "");
  }();
  return identity;
}

ObjectCode be::finish(Unit& x, IrDump dump, bool wantObject) {
  ObjectCode out;
  const int opt = x.opt.optLevel;
  LLVMCodeGenOptLevel level = codeGenLevel(opt);
  const Target target(x.target, level, out.error);
  if (!target.tm) return out;
  LLVMSetModuleDataLayout(x.mod, target.layout);
  limitMathInlining(x);
  alignWideFrames(x);
  if (dump == IrDump::Emitted) out.ir = textOf(x.mod);
  const bool images = wantObject && dump != IrDump::Optimized;

  const BackendServices* services = x.opt.services;
  ObjectCache* cache = images && services ? services->cache : nullptr;
  const bool lto =
      images && services && services->lto != LtoMode::Off && opt >= 2 &&
      (x.opt.emit == EmitKind::Executable || x.opt.emit == EmitKind::SharedLib || x.opt.emit == EmitKind::Osdi);
  std::shared_ptr<UnitRecord> record;
  if (cache && instructionsOf(x.mod) >= kDataApart) {  // (a unit of one module needs none: its module's key is as good)
    record = std::make_shared<UnitRecord>();
    record->cache = cache;
    record->key = unitKey(x, lto);
    std::vector<std::string> objects;
    if (cache->get(ObjectCache::Kind::Unit, record->key, objects, &record->old) && !cache->verifying()) {
      out.objects = std::move(objects);
      return out;
    }
  }

  if (out.error = invalidity(x.mod, "the generated LLVM IR"); !out.error.empty()) return out;
  // A function too large for LLVM to compile in linear time is cut into parts (llvm_split.cpp).
  if (splitLargeFunctions(x, target.layout) != 0) {
    out.error = invalidity(x.mod, "the LLVM IR of a function cut into parts");
    if (!out.error.empty()) return out;
  }
  if (!images) {
    if (dump == IrDump::Optimized) optimizeForDump(x, target.tm, wantObject, out);
    return out;
  }
  // A function left too large by the cut (thousands of small blocks: no long run to cut) in a
  // unit with an unoptimised body: machine code at -O0 for the unit, as before the cut.
  if (x.largeBody && opt > 0 && largestFunction(x.mod) > kSplitLimit * 4) level = LLVMCodeGenLevelNone;

  std::vector<ModuleImage> modules = partitionUnit(x, target.layout);
  out.objects.resize(modules.size());
  if (record) {
    record->blobs.resize(modules.size());
    record->missing = modules.size();
  }
  for (size_t i = 0; i < modules.size(); ++i) {
    ModuleConfig cfg = configOf(x, modules[i], level, lto);
    const size_t size = modules[i].bitcode.size();
    out.deferred.push_back(
        {size, [image = std::move(modules[i]), cfg = std::move(cfg), cache, record, i](std::string& error) {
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
  error = invalidity(mod, "the LLVM IR of a table");
  if (error.empty()) error = runPasses(mod, std::format("default<O{}>", optLevel).c_str(), tm);
  if (error.empty()) object = emitObject(mod, tm, error);
  LLVMDisposeTargetMachine(tm);
  return object;
}

// An LTO link that failed (link.cpp) falls back to machine code: the bitcode of a module
// through the rest of the pipeline, here.
std::string be::compileThinBitcode(const std::string& bitcode, const TargetInfo& target, const CodegenOptions& options,
                                   ObjectCache* cache, std::string& error) {
  ModuleConfig cfg{target, options.optLevel >= 3 ? LLVMCodeGenLevelAggressive : LLVMCodeGenLevelDefault,
                   std::format("default<O{}>", std::min(options.optLevel, 3)), false, orderOptions(options)};
  ObjectCache::Blob ref;
  ModuleImage image;
  image.bitcode = bitcode;
  return compileImage(image, cfg, cache, ref, error);
}

}  // namespace vams
