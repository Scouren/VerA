// A unit's functions as LLVM modules of their own, so that they compile in parallel and are
// cached one by one (docs/backend.md).
//
// The modules are born small: a function moves (its basic blocks, not a copy) into another
// module of the same context, which gets declarations of what the function uses, and only
// those. Each module is then written as bitcode and compiled in a context of its own. What
// a module holds therefore depends on its functions alone, and so does its cache key.
//
//   group    functions that call each other directly stay together (a batch kernel and the
//            vector kernel it calls: the inliner sees what it always saw).
//            Calls to the parts of a cut function (llvm_split.cpp: noinline) join nothing.
//   helper   a small function several groups call (vamsc_pow_i64), or a function of the
//            math library (vamsc_gm_*, gm_ir.cpp): each module that uses it gets a copy.
//   module   consecutive groups of about `target` instructions; a larger group is a module.
//            Where one ends depends on the group there (boundaryAfter), so an edit moves
//            no boundary but its own.
//   data     tables, descriptors, names stay in the unit's own module, image 0, away from
//            the code: a changed parameter default compiles that module only. A constant a
//            function reads is copied into its module.
//
// A local symbol that two modules share becomes a hidden global one with a name of the unit.
#include <algorithm>
#include <format>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm_unit.h"
#include "vams/base/hash.h"

namespace vams::be {
namespace {

std::string_view nameOf(LLVMValueRef v) {
  size_t len = 0;
  const char* n = LLVMGetValueName2(v, &len);
  return {n ? n : "", len};
}
bool isLocal(LLVMValueRef g) {
  LLVMLinkage l = LLVMGetLinkage(g);
  return l == LLVMInternalLinkage || l == LLVMPrivateLinkage;
}
bool isDefined(LLVMValueRef f) {
  return LLVMGetFirstBasicBlock(f) != nullptr;
}

template <class Fn>
void forEachInstruction(LLVMValueRef f, Fn&& fn) {
  for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb))
    for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) fn(i);
}

// What a constant holds, for a function that is to move: nothing of the module, something
// that can be built again in another module, or something that cannot.
enum class Holds : uint8_t { Nothing, Globals, Fixed };

class Constants {
 public:
  Holds of(LLVMValueRef c) {
    if (LLVMIsAGlobalValue(c)) return Holds::Globals;
    auto it = memo_.find(c);
    if (it != memo_.end()) return it->second;
    Holds h = compute(c);
    memo_.emplace(c, h);
    return h;
  }

 private:
  Holds compute(LLVMValueRef c) {
    int n = LLVMGetNumOperands(c);
    if (n == 0) return Holds::Nothing;
    if (LLVMIsABlockAddress(c)) return Holds::Fixed;
    bool any = false;
    for (int k = 0; k < n; ++k) {
      Holds h = of(LLVMGetOperand(c, static_cast<unsigned>(k)));
      if (h == Holds::Fixed) return h;
      any = any || h == Holds::Globals;
    }
    if (!any) return Holds::Nothing;
    if (LLVMIsAConstantExpr(c)) return LLVMGetConstOpcode(c) == LLVMGetElementPtr ? Holds::Globals : Holds::Fixed;
    LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(c));
    return k == LLVMStructTypeKind || k == LLVMArrayTypeKind || k == LLVMVectorTypeKind ? Holds::Globals : Holds::Fixed;
  }
  std::unordered_map<LLVMValueRef, Holds> memo_;
};

// The math library's functions (gm_ir.cpp): every module that calls one has its copy, whatever
// its size, with what it calls itself.
bool isMath(LLVMValueRef f) {
  return nameOf(f).starts_with("vamsc_gm_");
}
constexpr size_t kHelperSize = 64;    // instructions of the largest function that is copied
constexpr uint64_t kCopySize = 4096;  // bytes of the largest constant that is copied

// One module that takes functions of the unit.
class Side {
 public:
  Side(Unit& u, Constants& constants, const std::unordered_set<LLVMValueRef>& helpers, LLVMTargetDataRef td)
      : x(u), constants_(constants), helpers_(helpers), td_(td), mod_(LLVMModuleCreateWithNameInContext("vamsc", u.c)) {
    LLVMSetTarget(mod_, u.target.triple.c_str());
    LLVMSetModuleDataLayout(mod_, td);
  }
  ~Side() { LLVMDisposeModule(mod_); }
  Side(const Side&) = delete;
  LLVMModuleRef module() const { return mod_; }

  // f's body moves here; f becomes a declaration in the unit's module.
  void take(LLVMValueRef f) {
    LLVMValueRef g = global(f);
    std::vector<LLVMBasicBlockRef> blocks;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb)) blocks.push_back(bb);
    for (LLVMBasicBlockRef bb : blocks) {
      LLVMRemoveBasicBlockFromParent(bb);
      LLVMAppendExistingBasicBlock(g, bb);
    }
    for (unsigned i = 0, n = LLVMCountParams(f); i < n; ++i)
      LLVMReplaceAllUsesWith(LLVMGetParam(f, i), LLVMGetParam(g, i));
    LLVMSetLinkage(g, LLVMGetLinkage(f));
    LLVMSetLinkage(f, LLVMExternalLinkage);
    forEachInstruction(g, [&](LLVMValueRef i) { rehome(i); });
  }

 private:
  // The instruction's constants as this module's.
  void rehome(LLVMValueRef inst) {
    for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
      LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
      if (!v || !LLVMIsConstant(v)) continue;
      LLVMValueRef r = constant(v);
      if (r != v) LLVMSetOperand(inst, static_cast<unsigned>(k), r);
    }
  }

  LLVMValueRef constant(LLVMValueRef c) {
    if (LLVMIsAGlobalValue(c)) return global(c);
    if (constants_.of(c) == Holds::Nothing) return c;
    auto it = map_.find(c);
    if (it != map_.end()) return it->second;
    std::vector<LLVMValueRef> ops;
    for (int k = 0, n = LLVMGetNumOperands(c); k < n; ++k)
      ops.push_back(constant(LLVMGetOperand(c, static_cast<unsigned>(k))));
    LLVMTypeRef ty = LLVMTypeOf(c);
    LLVMValueRef r;
    if (LLVMIsAConstantExpr(c)) {
      LLVMTypeRef elem = LLVMGetGEPSourceElementType(c);
      unsigned n = static_cast<unsigned>(ops.size()) - 1;
      r = LLVMIsInBounds(c) ? LLVMConstInBoundsGEP2(elem, ops[0], ops.data() + 1, n)
                            : LLVMConstGEP2(elem, ops[0], ops.data() + 1, n);
    } else if (LLVMGetTypeKind(ty) == LLVMStructTypeKind) {
      r = LLVMConstNamedStruct(ty, ops.data(), static_cast<unsigned>(ops.size()));
    } else if (LLVMGetTypeKind(ty) == LLVMArrayTypeKind) {
      r = LLVMConstArray2(LLVMGetElementType(ty), ops.data(), ops.size());
    } else {
      r = LLVMConstVector(ops.data(), static_cast<unsigned>(ops.size()));
    }
    map_.emplace(c, r);
    return r;
  }

  // The unit's function or variable in this module: a declaration, or a copy.
  LLVMValueRef global(LLVMValueRef g) {
    auto it = map_.find(g);
    if (it != map_.end()) return it->second;
    return LLVMIsAFunction(g) ? function(g) : variable(g);
  }
  LLVMValueRef function(LLVMValueRef f) {
    LLVMValueRef d = LLVMAddFunction(mod_, std::string(nameOf(f)).c_str(), LLVMGlobalGetValueType(f));
    map_.emplace(f, d);
    LLVMSetFunctionCallConv(d, LLVMGetFunctionCallConv(f));
    LLVMSetVisibility(d, LLVMGetVisibility(f));
    LLVMSetUnnamedAddress(d, LLVMGetUnnamedAddress(f));
    auto attributes = [&](LLVMAttributeIndex at) {
      std::vector<LLVMAttributeRef> list(LLVMGetAttributeCountAtIndex(f, at));
      LLVMGetAttributesAtIndex(f, at, list.data());
      for (LLVMAttributeRef a : list) LLVMAddAttributeAtIndex(d, at, a);
    };
    attributes(LLVMAttributeFunctionIndex);
    for (unsigned i = 0, n = LLVMCountParams(f); i <= n; ++i) attributes(i);  // 0: the return value
    if (helpers_.count(f)) copyBody(f, d);
    return d;
  }
  LLVMValueRef variable(LLVMValueRef g) {
    LLVMTypeRef ty = LLVMGlobalGetValueType(g);
    LLVMValueRef init = LLVMGetInitializer(g);
    if (copied(g)) {
      LLVMValueRef d = LLVMAddGlobal(mod_, ty, std::format(".c{}", copies_++).c_str());
      map_.emplace(g, d);
      LLVMSetInitializer(d, constant(init));
      LLVMSetGlobalConstant(d, 1);
      LLVMSetLinkage(d, LLVMPrivateLinkage);
      LLVMSetUnnamedAddress(d, LLVMGlobalUnnamedAddr);
      LLVMSetAlignment(d, LLVMGetAlignment(g));
      return d;
    }
    LLVMValueRef d = LLVMAddGlobal(mod_, ty, std::string(nameOf(g)).c_str());
    map_.emplace(g, d);
    LLVMSetGlobalConstant(d, LLVMIsGlobalConstant(g));
    LLVMSetVisibility(d, LLVMGetVisibility(g));
    LLVMSetUnnamedAddress(d, LLVMGetUnnamedAddress(g));
    LLVMSetAlignment(d, LLVMGetAlignment(g));
    return d;
  }

  // A helper's body: instruction by instruction (the C API clones no function).
  void copyBody(LLVMValueRef from, LLVMValueRef to) {
    LLVMSetLinkage(to, LLVMGetLinkage(from));
    std::unordered_map<LLVMValueRef, LLVMValueRef> local;
    std::unordered_map<LLVMBasicBlockRef, LLVMBasicBlockRef> blocks;
    for (unsigned i = 0, n = LLVMCountParams(from); i < n; ++i) local[LLVMGetParam(from, i)] = LLVMGetParam(to, i);
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(from); bb; bb = LLVMGetNextBasicBlock(bb))
      blocks[bb] = LLVMAppendBasicBlockInContext(x.c, to, "");
    LLVMBuilderRef b = LLVMCreateBuilderInContext(x.c);
    std::vector<std::pair<LLVMValueRef, LLVMValueRef>> phis, others;
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(from); bb; bb = LLVMGetNextBasicBlock(bb)) {
      LLVMPositionBuilderAtEnd(b, blocks[bb]);
      for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) {
        LLVMValueRef c;
        if (LLVMIsAPHINode(i)) {
          c = LLVMBuildPhi(b, LLVMTypeOf(i), "");
          phis.emplace_back(i, c);
        } else {
          c = LLVMInstructionClone(i);
          LLVMInsertIntoBuilder(b, c);
          others.emplace_back(i, c);
        }
        local[i] = c;
      }
    }
    LLVMDisposeBuilder(b);
    auto mapped = [&](LLVMValueRef v) {
      auto it = local.find(v);
      return it != local.end() ? it->second : v;
    };
    for (auto& [i, c] : phis)
      for (unsigned k = 0, n = LLVMCountIncoming(i); k < n; ++k) {
        LLVMValueRef v = mapped(LLVMGetIncomingValue(i, k));
        if (LLVMIsConstant(v)) v = constant(v);
        LLVMBasicBlockRef bb = blocks[LLVMGetIncomingBlock(i, k)];
        LLVMAddIncoming(c, &v, &bb, 1);
      }
    for (auto& [i, c] : others) {
      for (int k = 0, n = LLVMGetNumOperands(c); k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(c, static_cast<unsigned>(k));
        if (!v) continue;
        if (LLVMValueIsBasicBlock(v))
          LLVMSetOperand(c, static_cast<unsigned>(k), LLVMBasicBlockAsValue(blocks[LLVMValueAsBasicBlock(v)]));
        else if (LLVMValueRef r = mapped(v); r != v)
          LLVMSetOperand(c, static_cast<unsigned>(k), r);
      }
      rehome(c);
    }
  }

 public:
  // A constant that nobody can tell from its copy: a local, unnamed_addr table or string.
  static bool copyable(LLVMValueRef g, Constants& constants, LLVMTargetDataRef td) {
    if (!LLVMIsAGlobalVariable(g) || !LLVMGetInitializer(g) || !isLocal(g) || !LLVMIsGlobalConstant(g) ||
        LLVMGetUnnamedAddress(g) != LLVMGlobalUnnamedAddr)
      return false;
    if (LLVMABISizeOfType(td, LLVMGlobalGetValueType(g)) > kCopySize) return false;
    LLVMValueRef init = LLVMGetInitializer(g);
    Holds h = constants.of(init);
    if (h == Holds::Nothing) return true;
    if (h == Holds::Fixed) return false;
    return pointsToCopyable(init, constants, td);
  }

 private:
  static bool pointsToCopyable(LLVMValueRef c, Constants& constants, LLVMTargetDataRef td) {
    if (LLVMIsAGlobalValue(c)) return copyable(c, constants, td);
    if (constants.of(c) == Holds::Nothing) return true;
    for (int k = 0, n = LLVMGetNumOperands(c); k < n; ++k)
      if (!pointsToCopyable(LLVMGetOperand(c, static_cast<unsigned>(k)), constants, td)) return false;
    return true;
  }
  bool copied(LLVMValueRef g) { return copyable(g, constants_, td_); }

  Unit& x;
  Constants& constants_;
  const std::unordered_set<LLVMValueRef>& helpers_;
  LLVMTargetDataRef td_;
  LLVMModuleRef mod_;
  std::unordered_map<LLVMValueRef, LLVMValueRef> map_;  // of the unit's module -> of this one
  unsigned copies_ = 0;
};

// The module as bitcode, its large strings beside it (ModuleImage::Table).
void writeImage(LLVMModuleRef mod, ModuleImage& im) {
  constexpr size_t kLarge = 1024;                            // bytes
  std::vector<std::pair<LLVMValueRef, LLVMValueRef>> apart;  // variable, initialiser
  for (LLVMValueRef g = LLVMGetFirstGlobal(mod); g; g = LLVMGetNextGlobal(g)) {
    LLVMValueRef init = LLVMGetInitializer(g);
    if (!init || !LLVMIsAConstantDataArray(init) || nameOf(g).empty()) continue;
    LLVMTypeRef element = LLVMGetElementType(LLVMTypeOf(init));
    if (LLVMGetTypeKind(element) != LLVMIntegerTypeKind || LLVMGetIntTypeWidth(element) != 8) continue;
    size_t size = 0;
    const char* bytes = LLVMGetAsString(init, &size);
    if (size < kLarge) continue;
    im.tables.push_back({std::string(nameOf(g)), std::string(bytes, size)});
    apart.push_back({g, init});
    LLVMSetInitializer(g, LLVMGetPoison(LLVMTypeOf(init)));
  }
  LLVMMemoryBufferRef bc = LLVMWriteBitcodeToMemoryBuffer(mod);
  im.bitcode.assign(LLVMGetBufferStart(bc), LLVMGetBufferSize(bc));
  LLVMDisposeMemoryBuffer(bc);
  for (auto [variable, init] : apart) LLVMSetInitializer(variable, init);
}

ModuleImage imageOf(LLVMModuleRef mod, const Unit& x) {
  ModuleImage im;
  const std::unordered_set<std::string>* runtime = x.opt.services ? &x.opt.services->ltoSymbols : nullptr;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (isDefined(f))
      im.code = true, im.cold = im.cold || coldFunction(f),
      im.compact = im.compact || (wholeFunction(f) && instructionCount(f) > kCompactKernel);
    else if (runtime && !im.callsRuntime && runtime->contains(std::string(nameOf(f))))
      for (LLVMUseRef u = LLVMGetFirstUse(f); u && !im.callsRuntime; u = LLVMGetNextUse(u))
        im.callsRuntime = LLVMIsACallInst(LLVMGetUser(u)) != nullptr;
  }
  writeImage(mod, im);
  return im;
}

// The unit as modules: read what calls what, group, place each group in a module, move.
class Partition {
 public:
  Partition(Unit& unit, LLVMTargetDataRef td) : x(unit), td_(td) {}

  std::vector<ModuleImage> run() {
    listFunctions();
    std::vector<ModuleImage> out;
    if (!fns_.empty() && total_ >= kDataApart) {  // (a smaller unit gains nothing from more modules than one)
      readCalls();
      findHelpers();
      placeGroups();
      if (modules_ > 0) {
        shareSymbols();
        out = moveFunctions();
        dropUnused();
      }
    }
    out.insert(out.begin(), imageOf(x.mod, x));
    return out;
  }

 private:
  struct Function {
    LLVMValueRef fn;
    size_t size;                     // instructions
    std::vector<size_t> calls = {};  // the unit's functions it calls directly
    bool called = false;
    bool stays = false;   // names something that cannot be built again in another module
    bool helper = false;  // every module that calls it gets a copy
    uint32_t home = 0;    // the module it goes to; 0: it stays
  };

  void listFunctions() {
    for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
      if (isDefined(f)) {
        index_[f] = fns_.size();
        fns_.push_back({f, instructionCount(f)});
        total_ += fns_.back().size;
      }
  }

  void readCalls() {
    for (Function& f : fns_)
      forEachInstruction(f.fn, [&](LLVMValueRef inst) {
        for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
          LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
          if (v && LLVMIsConstant(v) && constants_.of(v) == Holds::Fixed) f.stays = true;
        }
        if (LLVMGetInstructionOpcode(inst) != LLVMCall) return;
        LLVMValueRef callee = LLVMGetCalledValue(inst);
        if (auto it = callee ? index_.find(callee) : index_.end(); it != index_.end()) {
          f.calls.push_back(it->second);
          fns_[it->second].called = true;
        }
      });
  }

  void findHelpers() {
    for (Function& f : fns_) {
      const bool small = !f.stays && f.size <= kHelperSize && !x.parts.count(f.fn) && f.calls.empty();
      f.helper = isMath(f.fn) || (small && f.called && LLVMGetLinkage(f.fn) == LLVMInternalLinkage);
      if (f.helper) helpers_.insert(f.fn);
    }
  }

  // Which group each function belongs to, by the group's first function: so the order of the groups is the unit's.
  std::vector<size_t> groups() const {
    std::vector<size_t> parent(fns_.size());  // union-find
    for (size_t i = 0; i < fns_.size(); ++i) parent[i] = i;
    auto find = [&](size_t i) {
      while (parent[i] != i) i = parent[i] = parent[parent[i]];
      return i;
    };
    for (size_t i = 0; i < fns_.size(); ++i)
      for (size_t j : fns_[i].calls) {
        // (a module with a cold function is compiled quickly, all of it)
        if (fns_[j].helper || x.parts.count(fns_[j].fn) || coldFunction(fns_[i].fn) != coldFunction(fns_[j].fn))
          continue;
        const size_t a = find(i), b = find(j);
        if (a != b) parent[std::max(a, b)] = std::min(a, b);
      }
    for (size_t i = 0; i < fns_.size(); ++i) parent[i] = find(i);
    return parent;
  }

  void placeGroups() {
    const std::vector<size_t> group = groups();
    std::vector<size_t> weight(fns_.size(), 0);  // per group, as `stays`
    std::vector<uint8_t> stays(fns_.size(), 0);
    for (size_t i = 0; i < fns_.size(); ++i) {
      weight[group[i]] += fns_[i].size;
      if (fns_[i].stays) stays[group[i]] = 1;
    }
    const bool one = total_ < kWholeUnit && x.parts.empty();  // all code in one module
    size_t filled = 0;
    bool open = false;  // the last module takes another group
    for (size_t i = 0; i < fns_.size(); ++i) {
      Function& f = fns_[i];
      if (f.helper) continue;
      if (group[i] != i) {
        f.home = fns_[group[i]].home;
        continue;
      }
      if (stays[i]) continue;
      if ((!one && weight[i] >= kModuleTarget) || coldFunction(f.fn)) {  // a module of its own; what is open ends here
        f.home = ++modules_;
        open = false;
        continue;
      }
      if (!open) ++modules_, filled = 0, open = true;
      f.home = modules_;
      filled += weight[i];
      if (!one && (filled >= 2 * kModuleTarget || boundaryAfter(nameOf(f.fn), weight[i], kModuleTarget))) open = false;
    }
  }

  // The module that uses a symbol by `user`. kConstant: another constant does, or a helper, which goes to many.
  static constexpr int64_t kConstant = -1;
  int64_t homeOfUser(LLVMValueRef user) const {
    if (!LLVMIsAInstruction(user)) return kConstant;
    auto it = index_.find(LLVMGetBasicBlockParent(LLVMGetInstructionParent(user)));
    if (it == index_.end()) return 0;
    const Function& f = fns_[it->second];
    return f.helper ? kConstant : f.home;
  }
  bool usedOutside(const Function& f) const {
    for (LLVMUseRef u = LLVMGetFirstUse(f.fn); u; u = LLVMGetNextUse(u))
      if (homeOfUser(LLVMGetUser(u)) != f.home) return true;
    return false;
  }
  // Used by code that moves, directly or by a constant that is copied with it.
  bool usedByMovedCode(LLVMValueRef g) {
    std::vector<LLVMValueRef> todo{g};
    std::unordered_set<LLVMValueRef> seen;
    while (!todo.empty()) {
      LLVMValueRef v = todo.back();
      todo.pop_back();
      for (LLVMUseRef u = LLVMGetFirstUse(v); u; u = LLVMGetNextUse(u)) {
        LLVMValueRef user = LLVMGetUser(u);
        if (LLVMIsAInstruction(user)) {
          if (homeOfUser(user) != 0) return true;
        } else if (!LLVMIsAGlobalValue(user) || Side::copyable(user, constants_, td_)) {
          if (seen.insert(user).second) todo.push_back(user);
        }
      }
    }
    return false;
  }
  void share(LLVMValueRef g) {
    std::string name = std::format("vamsc.{}.{}", x.tag, nameOf(g));
    LLVMSetValueName2(g, name.c_str(), name.size());
    LLVMSetLinkage(g, LLVMExternalLinkage);
    LLVMSetVisibility(g, LLVMHiddenVisibility);
  }
  // Local symbols that will be used from another module than their own.
  void shareSymbols() {
    for (const Function& f : fns_)
      if (isLocal(f.fn) && !f.helper && usedOutside(f)) share(f.fn);
    for (LLVMValueRef g = LLVMGetFirstGlobal(x.mod); g; g = LLVMGetNextGlobal(g)) {
      if (!LLVMGetInitializer(g) || !isLocal(g) || LLVMGetLinkage(g) == LLVMAppendingLinkage) continue;
      if (!Side::copyable(g, constants_, td_) && usedByMovedCode(g)) share(g);
    }
  }

  std::vector<ModuleImage> moveFunctions() {
    std::vector<ModuleImage> images;
    for (uint32_t m = 1; m <= modules_; ++m) {
      Side side(x, constants_, helpers_, td_);
      for (const Function& f : fns_)
        if (f.home == m) side.take(f.fn);
      images.push_back(imageOf(side.module(), x));
    }
    return images;
  }

  // What only the functions that left had used goes too: the unit's own module, and with it its key, does not
  // depend on their code.
  void dropUnused() {
    if (std::ranges::none_of(fns_, [](const Function& f) { return f.home == 0 && !f.helper; })) {
      dropFunctions([&](LLVMValueRef f) { return !isDefined(f) || helpers_.count(f); });
      dropFunctions([](LLVMValueRef f) { return !isDefined(f); });  // what only the helpers called
    }
    while (dropGlobals()) {  // what a dropped constant alone pointed to is dropped next
    }
  }
  template <class Fn>
  void dropFunctions(const Fn& which) {
    for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f;) {
      LLVMValueRef next = LLVMGetNextFunction(f);
      if (!LLVMGetFirstUse(f) && which(f)) LLVMDeleteFunction(f);
      f = next;
    }
  }
  bool dropGlobals() {
    bool any = false;
    for (LLVMValueRef g = LLVMGetFirstGlobal(x.mod); g;) {
      LLVMValueRef next = LLVMGetNextGlobal(g);
      if (!LLVMGetFirstUse(g) && (isLocal(g) || !LLVMGetInitializer(g)) && LLVMGetLinkage(g) != LLVMAppendingLinkage) {
        LLVMDeleteGlobal(g);
        any = true;
      }
      g = next;
    }
    return any;
  }

  Unit& x;
  LLVMTargetDataRef td_;
  Constants constants_;
  std::vector<Function> fns_;
  std::unordered_map<LLVMValueRef, size_t> index_;  // into fns_
  std::unordered_set<LLVMValueRef> helpers_;
  size_t total_ = 0;      // instructions
  uint32_t modules_ = 0;  // besides the unit's own
};

}  // namespace

size_t instructionCount(LLVMValueRef f) {
  size_t n = 0;
  forEachInstruction(f, [&](LLVMValueRef) { ++n; });
  return n;
}

std::vector<ModuleImage> partitionUnit(Unit& x, LLVMTargetDataRef td) {
  return Partition(x, td).run();
}

// A boundary after `name` with a probability of weight / target: groups of about `target`
// on average, and the place depends on this member alone (its size to a power of two).
bool boundaryAfter(std::string_view name, size_t weight, size_t target) {
  size_t w = 1;
  while (w * 2 <= weight) w *= 2;
  return mix64(fnv1a(name)) % std::max<size_t>(target, 1) < w + w / 2;
}

}  // namespace vams::be
