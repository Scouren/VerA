// A unit's functions as LLVM modules of their own, so that they compile in parallel and are
// cached one by one (docs/notes/objcache.md).
//
// The modules are born small: a function moves (its basic blocks, not a copy) into another
// module of the same context, which gets declarations of what the function uses, and only
// those. Each module is then written as bitcode and compiled in a context of its own. What
// a module holds therefore depends on its functions alone, and so does its cache key.
//
//   group    functions that call each other directly stay together (a batch kernel and its
//            lane kernel: the inliner and the loop vectoriser see what they always saw).
//            Calls to the parts of a cut function (llvm_split.cpp: noinline) join nothing.
//   helper   a small function several groups call (vamsc_pow_i64), or one named in a
//            call's vector-function-abi-variant attribute (vamsc_masked_*), or a function of
//            the math library (vamsc_gm_*, gm_ir.cpp): each module that uses it gets a copy.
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
bool isDefined(LLVMValueRef f) { return LLVMGetFirstBasicBlock(f) != nullptr; }

template <class Fn>
void forEachInstruction(LLVMValueRef f, Fn&& fn) {
  for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(f); bb; bb = LLVMGetNextBasicBlock(bb))
    for (LLVMValueRef i = LLVMGetFirstInstruction(bb); i; i = LLVMGetNextInstruction(i)) fn(i);
}

constexpr std::string_view kVariantAttr = "vector-function-abi-variant";
// The vector functions a call's variants name: `_ZGV_LLVM_N8v_exp(<name>),...`.
void variantNames(LLVMValueRef call, std::vector<std::string>& out) {
  LLVMAttributeRef a = LLVMGetCallSiteStringAttribute(call, LLVMAttributeFunctionIndex, kVariantAttr.data(), static_cast<unsigned>(kVariantAttr.size()));
  if (!a) return;
  unsigned len = 0;
  const char* text = LLVMGetStringAttributeValue(a, &len);
  std::string_view s(text, len);
  for (size_t at = 0; (at = s.find('(', at)) != std::string_view::npos;) {
    size_t end = s.find(')', at);
    if (end == std::string_view::npos) return;
    out.emplace_back(s.substr(at + 1, end - at - 1));
    at = end;
  }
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

// The math library's functions (gm_ir.cpp) and their variants for the loop vectoriser: every
// module that calls one has its copy, whatever its size, with what it calls itself.
bool isMath(LLVMValueRef f) { return nameOf(f).starts_with("vamsc_gm_") || nameOf(f).starts_with("vamsc_masked_"); }
constexpr size_t kHelperSize = 64;      // instructions of the largest function that is copied
constexpr uint64_t kCopySize = 4096;    // bytes of the largest constant that is copied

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
    for (unsigned i = 0, n = LLVMCountParams(f); i < n; ++i) LLVMReplaceAllUsesWith(LLVMGetParam(f, i), LLVMGetParam(g, i));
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
    if (LLVMGetInstructionOpcode(inst) != LLVMCall) return;
    std::vector<std::string> names;
    variantNames(inst, names);
    for (const std::string& n : names)
      if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, n.c_str())) global(f);
  }

  LLVMValueRef constant(LLVMValueRef c) {
    if (LLVMIsAGlobalValue(c)) return global(c);
    if (constants_.of(c) == Holds::Nothing) return c;
    auto it = map_.find(c);
    if (it != map_.end()) return it->second;
    std::vector<LLVMValueRef> ops;
    for (int k = 0, n = LLVMGetNumOperands(c); k < n; ++k) ops.push_back(constant(LLVMGetOperand(c, static_cast<unsigned>(k))));
    LLVMTypeRef ty = LLVMTypeOf(c);
    LLVMValueRef r;
    if (LLVMIsAConstantExpr(c)) {
      LLVMTypeRef elem = LLVMGetGEPSourceElementType(c);
      unsigned n = static_cast<unsigned>(ops.size()) - 1;
      r = LLVMIsInBounds(c) ? LLVMConstInBoundsGEP2(elem, ops[0], ops.data() + 1, n) : LLVMConstGEP2(elem, ops[0], ops.data() + 1, n);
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
    for (unsigned i = 0, n = LLVMCountParams(f); i <= n; ++i) attributes(i);   // 0: the return value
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
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(from); bb; bb = LLVMGetNextBasicBlock(bb)) blocks[bb] = LLVMAppendBasicBlockInContext(x.c, to, "");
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
        if (LLVMValueIsBasicBlock(v)) LLVMSetOperand(c, static_cast<unsigned>(k), LLVMBasicBlockAsValue(blocks[LLVMValueAsBasicBlock(v)]));
        else if (LLVMValueRef r = mapped(v); r != v) LLVMSetOperand(c, static_cast<unsigned>(k), r);
      }
      rehome(c);
    }
  }

 public:
  // A constant that nobody can tell from its copy: a local, unnamed_addr table or string.
  static bool copyable(LLVMValueRef g, Constants& constants, LLVMTargetDataRef td) {
    if (!LLVMIsAGlobalVariable(g) || !LLVMGetInitializer(g) || !isLocal(g) || !LLVMIsGlobalConstant(g) || LLVMGetUnnamedAddress(g) != LLVMGlobalUnnamedAddr) return false;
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
  std::unordered_map<LLVMValueRef, LLVMValueRef> map_;   // of the unit's module -> of this one
  unsigned copies_ = 0;
};

ModuleImage imageOf(LLVMModuleRef mod, const Unit& x) {
  ModuleImage im;
  const std::unordered_set<std::string>* runtime = x.opt.services ? &x.opt.services->ltoSymbols : nullptr;
  for (LLVMValueRef f = LLVMGetFirstFunction(mod); f; f = LLVMGetNextFunction(f)) {
    if (isDefined(f)) im.code = true, im.cold = im.cold || coldFunction(f), im.compact = im.compact || (wholeFunction(f) && instructionCount(f) > kCompactKernel);
    else if (runtime && !im.callsRuntime && runtime->contains(std::string(nameOf(f))))
      for (LLVMUseRef u = LLVMGetFirstUse(f); u && !im.callsRuntime; u = LLVMGetNextUse(u)) im.callsRuntime = LLVMIsACallInst(LLVMGetUser(u)) != nullptr;
  }
  LLVMMemoryBufferRef bc = LLVMWriteBitcodeToMemoryBuffer(mod);
  im.bitcode.assign(LLVMGetBufferStart(bc), LLVMGetBufferSize(bc));
  LLVMDisposeMemoryBuffer(bc);
  return im;
}

}  // namespace

size_t instructionCount(LLVMValueRef f) {
  size_t n = 0;
  forEachInstruction(f, [&](LLVMValueRef) { ++n; });
  return n;
}

std::vector<ModuleImage> partitionUnit(Unit& x, LLVMTargetDataRef td, const PartitionOptions& o) {
  std::vector<ModuleImage> out;
  std::vector<LLVMValueRef> fns;
  std::unordered_map<LLVMValueRef, size_t> index;
  size_t total = 0;
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f; f = LLVMGetNextFunction(f))
    if (isDefined(f)) {
      index[f] = fns.size();
      fns.push_back(f);
      total += instructionCount(f);
    }
  // One module: nothing to gain from more.
  if (o.target == 0 || fns.empty() || total < o.apart) {
    out.push_back(imageOf(x.mod, x));
    return out;
  }

  // The direct calls between the unit's functions.
  std::vector<std::vector<size_t>> calls(fns.size());   // caller -> callees
  std::vector<uint8_t> named(fns.size(), 0), called(fns.size(), 0);
  std::vector<size_t> size(fns.size(), 0);
  Constants constants;
  std::vector<uint8_t> stays(fns.size(), 0);   // names something that cannot be built again in another module
  std::vector<std::string> variants;
  for (size_t i = 0; i < fns.size(); ++i)
    forEachInstruction(fns[i], [&](LLVMValueRef inst) {
      ++size[i];
      for (int k = 0, n = LLVMGetNumOperands(inst); k < n; ++k) {
        LLVMValueRef v = LLVMGetOperand(inst, static_cast<unsigned>(k));
        if (v && LLVMIsConstant(v) && constants.of(v) == Holds::Fixed) stays[i] = 1;
      }
      if (LLVMGetInstructionOpcode(inst) != LLVMCall) return;
      LLVMValueRef callee = LLVMGetCalledValue(inst);
      if (auto it = callee ? index.find(callee) : index.end(); it != index.end()) {
        calls[i].push_back(it->second);
        called[it->second] = 1;
      }
      variants.clear();
      variantNames(inst, variants);
      for (const std::string& v : variants)
        if (LLVMValueRef f = LLVMGetNamedFunction(x.mod, v.c_str()))
          if (auto it = index.find(f); it != index.end()) named[it->second] = 1;
    });
  std::unordered_set<LLVMValueRef> helpers;
  for (size_t i = 0; i < fns.size(); ++i) {
    if (isMath(fns[i])) {
      helpers.insert(fns[i]);
      continue;
    }
    LLVMLinkage l = LLVMGetLinkage(fns[i]);
    if (stays[i] || size[i] > kHelperSize || x.parts.count(fns[i]) || !calls[i].empty()) continue;
    if (named[i] ? l != LLVMExternalLinkage : called[i] && l == LLVMInternalLinkage) helpers.insert(fns[i]);
  }
  // Groups: union-find; the root is the group's first function, so the order is the module's.
  std::vector<size_t> parent(fns.size());
  for (size_t i = 0; i < fns.size(); ++i) parent[i] = i;
  auto find = [&](size_t i) {
    while (parent[i] != i) i = parent[i] = parent[parent[i]];
    return i;
  };
  for (size_t i = 0; i < fns.size(); ++i)
    for (size_t j : calls[i]) {
      if (helpers.count(fns[j]) || x.parts.count(fns[j])) continue;
      size_t a = find(i), b = find(j);
      if (a != b) parent[std::max(a, b)] = std::min(a, b);
    }
  std::vector<size_t> weight(fns.size(), 0);
  for (size_t i = 0; i < fns.size(); ++i) {
    weight[find(i)] += size[i];
    if (stays[i]) stays[find(i)] = 1;
  }
  // home[i]: the module function i goes to; 0: it stays.
  std::vector<uint32_t> home(fns.size(), 0);
  uint32_t modules = 0;
  {
    size_t filled = 0;
    bool open = false;
    const bool one = total < o.whole && x.parts.empty();   // all code in one module
    std::vector<uint32_t> of(fns.size(), 0);
    for (size_t i = 0; i < fns.size(); ++i) {
      if (find(i) != i || stays[i] || helpers.count(fns[i])) continue;
      if ((!one && weight[i] >= o.target) || coldFunction(fns[i])) {   // a module of its own; what is open ends here
        of[i] = ++modules;
        open = false;
        continue;
      }
      if (!open) ++modules, filled = 0, open = true;
      of[i] = modules;
      filled += weight[i];
      if (!one && (filled >= 2 * o.target || boundaryAfter(nameOf(fns[i]), weight[i], o.target))) open = false;
    }
    for (size_t i = 0; i < fns.size(); ++i)
      if (!helpers.count(fns[i])) home[i] = of[find(i)];
  }
  if (modules == 0) {
    out.push_back(imageOf(x.mod, x));
    return out;
  }

  // Local symbols that will be used from another module than their own.
  auto homeOfUser = [&](LLVMValueRef user) -> int64_t {   // -1: a constant (a table, another constant)
    if (!LLVMIsAInstruction(user)) return -1;
    LLVMValueRef f = LLVMGetBasicBlockParent(LLVMGetInstructionParent(user));
    auto it = index.find(f);
    return it == index.end() ? 0 : helpers.count(f) ? -1 : home[it->second];
  };
  auto share = [&](LLVMValueRef g) {
    std::string name = std::format("vamsc.{}.{}", x.tag, nameOf(g));
    LLVMSetValueName2(g, name.c_str(), name.size());
    LLVMSetLinkage(g, LLVMExternalLinkage);
    LLVMSetVisibility(g, LLVMHiddenVisibility);
  };
  auto usedOutside = [&](LLVMValueRef g, int64_t own) {
    for (LLVMUseRef u = LLVMGetFirstUse(g); u; u = LLVMGetNextUse(u))
      if (int64_t h = homeOfUser(LLVMGetUser(u)); h != own) return true;
    return false;
  };
  for (size_t i = 0; i < fns.size(); ++i)
    if (isLocal(fns[i]) && !helpers.count(fns[i]) && usedOutside(fns[i], home[i])) share(fns[i]);
  for (LLVMValueRef g = LLVMGetFirstGlobal(x.mod); g; g = LLVMGetNextGlobal(g))
    if (LLVMGetInitializer(g) && isLocal(g) && LLVMGetLinkage(g) != LLVMAppendingLinkage && !Side::copyable(g, constants, td)) {
      // Used by code directly, or by a constant that code may use.
      bool code = false;
      std::vector<LLVMValueRef> todo{g};
      std::unordered_set<LLVMValueRef> seen;
      while (!todo.empty() && !code) {
        LLVMValueRef v = todo.back();
        todo.pop_back();
        for (LLVMUseRef u = LLVMGetFirstUse(v); u && !code; u = LLVMGetNextUse(u)) {
          LLVMValueRef user = LLVMGetUser(u);
          if (LLVMIsAInstruction(user)) code = homeOfUser(user) != 0;
          else if (!LLVMIsAGlobalValue(user) || Side::copyable(user, constants, td))
            if (seen.insert(user).second) todo.push_back(user);
        }
      }
      if (code) share(g);
    }

  std::vector<ModuleImage> sides;
  for (uint32_t m = 1; m <= modules; ++m) {
    Side side(x, constants, helpers, td);
    for (size_t i = 0; i < fns.size(); ++i)
      if (home[i] == m) side.take(fns[i]);
    sides.push_back(imageOf(side.module(), x));
  }
  // What only the functions that left had used goes too: the unit's own module, and with it
  // its key, does not depend on their code.
  bool code = false;
  for (size_t i = 0; i < fns.size(); ++i) code = code || (home[i] == 0 && !helpers.count(fns[i]));
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f;) {
    LLVMValueRef next = LLVMGetNextFunction(f);
    if (!LLVMGetFirstUse(f) && (isDefined(f) ? !code && helpers.count(f) : !code)) LLVMDeleteFunction(f);
    f = next;
  }
  for (LLVMValueRef f = LLVMGetFirstFunction(x.mod); f && !code;) {   // declarations only the helpers used
    LLVMValueRef next = LLVMGetNextFunction(f);
    if (!LLVMGetFirstUse(f) && !isDefined(f)) LLVMDeleteFunction(f);
    f = next;
  }
  for (bool again = true; again;) {   // constants that were copied; and what they alone pointed to
    again = false;
    for (LLVMValueRef g = LLVMGetFirstGlobal(x.mod); g;) {
      LLVMValueRef next = LLVMGetNextGlobal(g);
      if (!LLVMGetFirstUse(g) && (isLocal(g) || !LLVMGetInitializer(g)) && LLVMGetLinkage(g) != LLVMAppendingLinkage) {
        LLVMDeleteGlobal(g);
        again = true;
      }
      g = next;
    }
  }
  out.push_back(imageOf(x.mod, x));
  for (ModuleImage& im : sides) out.push_back(std::move(im));
  return out;
}

// A boundary after `name` with a probability of weight / target: groups of about `target`
// on average, and the place depends on this member alone (its size to a power of two).
bool boundaryAfter(std::string_view name, size_t weight, size_t target) {
  size_t w = 1;
  while (w * 2 <= weight) w *= 2;
  return mix64(fnv1a(name)) % std::max<size_t>(target, 1) < w + w / 2;
}

}  // namespace vams::be
