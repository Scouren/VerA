// Functions of a flow that are one but for constants: the parts of equal instances (the queues of a network of routers)
// do the same at other places of the state. In the versions for unknown bits, which few cycles need, such a family gets
// one body, which finds what is different in a table, and each of its functions is a call with a table of its own. LLVM
// has a third less to compile then. (The fast versions keep their own: with tables a network of 16 routers took 11 % more
// instructions and 8 % more time, although its code no longer went through the instruction cache in every cycle.)
//
// Two functions are compared as they were made, instruction by instruction. A pointer into the state counts as what it
// is an offset from, plus the offset. Constants may differ where a value of the table can stand in for them; those that
// differ in the same way in the whole family are one entry.
#include <algorithm>
#include <map>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <unordered_map>

#include "digital_flow.h"

namespace vams::be::cyc {
namespace {

constexpr size_t kLeast = 100;   // instructions of a body that is worth it
constexpr size_t kFamily = 4;    // functions ...
constexpr size_t kEntries = 16;  // entries of a table

struct Address {
  LLVMValueRef base;
  uint64_t offset;
};
LLVMValueRef constantStep(LLVMValueRef v) {  // the constant that this instruction adds to an address, or null
  if (!LLVMIsAInstruction(v) || LLVMGetInstructionOpcode(v) != LLVMGetElementPtr || LLVMGetNumOperands(v) != 2)
    return nullptr;
  LLVMTypeRef unit = LLVMGetGEPSourceElementType(v);
  if (LLVMGetTypeKind(unit) != LLVMIntegerTypeKind || LLVMGetIntTypeWidth(unit) != 8) return nullptr;
  LLVMValueRef by = LLVMIsAConstantInt(LLVMGetOperand(v, 1));
  return by && LLVMGetIntTypeWidth(LLVMTypeOf(by)) == 64 ? by : nullptr;
}
Address address(LLVMValueRef v) {
  Address a{v, 0};
  while (LLVMValueRef by = constantStep(a.base))
    a.offset += LLVMConstIntGetZExtValue(by), a.base = LLVMGetOperand(a.base, 0);
  return a;
}

struct Body {
  LLVMValueRef fn = nullptr;
  std::vector<LLVMValueRef> ins;  // without those that add a constant to an address
  std::unordered_map<LLVMValueRef, uint32_t> number;
  std::vector<uint32_t> shape;  // the opcodes, and where blocks begin

  explicit Body(LLVMValueRef f) : fn(f) {
    auto name = [&](LLVMValueRef v) {
      number.emplace(v, static_cast<uint32_t>(number.size()));
    };
    for (unsigned i = 0; i < LLVMCountParams(f); ++i) name(LLVMGetParam(f, i));
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(f); b; b = LLVMGetNextBasicBlock(b)) {
      name(LLVMBasicBlockAsValue(b)), shape.push_back(0);
      for (LLVMValueRef v = LLVMGetFirstInstruction(b); v; v = LLVMGetNextInstruction(v)) {
        if (constantStep(v)) continue;
        name(v), ins.push_back(v), shape.push_back(LLVMGetInstructionOpcode(v));
      }
    }
  }
  bool same(LLVMValueRef mine, const Body& other, LLVMValueRef its) const {
    if (mine == its) return true;
    const auto a = number.find(mine), b = other.number.find(its);
    return a != number.end() && b != other.number.end() && a->second == b->second;
  }
};

// Everything of two instructions but their operands. False also for what this file does not know.
bool sameKind(LLVMValueRef a, const Body& of, LLVMValueRef b, const Body& other) {
  if (LLVMTypeOf(a) != LLVMTypeOf(b) || LLVMGetNumOperands(a) != LLVMGetNumOperands(b)) return false;
  const LLVMOpcode op = LLVMGetInstructionOpcode(a);
  if (isBranch(op)) return true;
  switch (op) {
    case LLVMRet:
    case LLVMSwitch:
    case LLVMSelect:
    case LLVMTrunc:
    case LLVMZExt:
    case LLVMSExt:
    case LLVMBitCast:
    case LLVMFreeze:
    case LLVMExtractElement:
    case LLVMInsertElement:
    case LLVMCall: return true;
    case LLVMGetElementPtr: return LLVMGetGEPSourceElementType(a) == LLVMGetGEPSourceElementType(b);
    case LLVMAlloca: return LLVMGetAllocatedType(a) == LLVMGetAllocatedType(b);
    case LLVMICmp: return LLVMGetICmpPredicate(a) == LLVMGetICmpPredicate(b);
    case LLVMLoad:
    case LLVMStore: return LLVMGetAlignment(a) == LLVMGetAlignment(b);
    case LLVMShuffleVector: {
      const unsigned n = LLVMGetNumMaskElements(a);
      if (n != LLVMGetNumMaskElements(b)) return false;
      for (unsigned i = 0; i < n; ++i)
        if (LLVMGetMaskValue(a, i) != LLVMGetMaskValue(b, i)) return false;
      return true;
    }
    case LLVMPHI:
      for (unsigned i = 0; i < LLVMCountIncoming(a); ++i)
        if (!of.same(LLVMBasicBlockAsValue(LLVMGetIncomingBlock(a, i)), other,
                     LLVMBasicBlockAsValue(LLVMGetIncomingBlock(b, i))))
          return false;
      return true;
    default: return op >= LLVMAdd && op <= LLVMXor;
  }
}

// Whether a value that is not known before the program runs may stand at this operand.
bool mayVary(LLVMValueRef in, unsigned operand) {
  switch (LLVMGetInstructionOpcode(in)) {
    case LLVMAlloca: return false;
    case LLVMSwitch: return operand == 0;
    case LLVMGetElementPtr: return LLVMGetTypeKind(LLVMGetGEPSourceElementType(in)) != LLVMStructTypeKind;
    case LLVMCall: {
      LLVMValueRef callee = LLVMIsAFunction(LLVMGetCalledValue(in));  // (some operands of an intrinsic are immediate)
      return callee && LLVMCountBasicBlocks(callee);
    }
    default: return true;
  }
}

struct Difference {
  uint32_t instruction, operand;
  auto operator<=>(const Difference&) const = default;
};
using Differences = std::map<Difference, uint64_t>;  // the other's constant; of an address: by how much it is further

std::optional<Differences> compare(const Body& a, const Body& b) {
  if (a.shape != b.shape || LLVMCountParams(a.fn) != LLVMCountParams(b.fn)) return {};
  Differences all;
  for (uint32_t i = 0; i < a.ins.size(); ++i) {
    LLVMValueRef p = a.ins[i], q = b.ins[i];
    if (!sameKind(p, a, q, b)) return {};
    for (unsigned n = 0; n < static_cast<unsigned>(LLVMGetNumOperands(p)); ++n) {
      LLVMValueRef v = LLVMGetOperand(p, n), w = LLVMGetOperand(q, n);
      if (a.same(v, b, w)) continue;
      if (LLVMIsAConstantInt(v) && LLVMIsAConstantInt(w)) {
        if (LLVMTypeOf(v) != LLVMTypeOf(w) || LLVMGetIntTypeWidth(LLVMTypeOf(v)) > 64 || !mayVary(p, n)) return {};
        all[{i, n}] = LLVMConstIntGetZExtValue(w);
        continue;
      }
      const Address x = address(v), y = address(w);
      if (!a.same(x.base, b, y.base)) return {};
      if (x.offset == y.offset) continue;
      if (LLVMIsAPHINode(p)) return {};
      all[{i, n}] = y.offset - x.offset;
    }
  }
  return all;
}

struct Family {
  std::vector<size_t> members;           // the first one's body is the family's
  std::vector<Differences> differences;  // of the others
};

struct Sharing {
  Unit& x;
  const std::vector<Body>& bodies;

  // What differs in the same way everywhere is one entry: the operands of each, with every member's value.
  struct Entry {
    std::vector<uint64_t> values;  // per member; of an address: what comes to the first one's offset
    bool isAddress;
    LLVMTypeRef type;
    auto operator<=>(const Entry&) const = default;
  };
  std::map<Entry, std::vector<Difference>> entriesOf(const Family& f) const {
    std::map<Difference, Entry> at;
    const Body& first = bodies[f.members[0]];
    for (size_t m = 0; m < f.differences.size(); ++m)
      for (auto& [where, value] : f.differences[m]) {
        LLVMValueRef mine = LLVMGetOperand(first.ins[where.instruction], where.operand);
        const bool isAddress = !LLVMIsAConstantInt(mine);
        const uint64_t own = isAddress ? 0 : LLVMConstIntGetZExtValue(mine);
        auto [it, isNew] = at.try_emplace(where, Entry{{}, isAddress, LLVMTypeOf(mine)});
        if (isNew) it->second.values.assign(f.members.size(), own);
        it->second.values[m + 1] = value;
      }
    std::map<Entry, std::vector<Difference>> entries;
    for (auto& [where, entry] : at) entries[entry].push_back(where);
    return entries;
  }

  // The first member's blocks become a function with one parameter more, the table.
  LLVMValueRef bodyOf(const Family& f, const std::vector<std::pair<Entry, std::vector<Difference>>>& entries) {
    const Body& first = bodies[f.members[0]];
    LLVMTypeRef result = LLVMGetReturnType(LLVMGlobalGetValueType(first.fn)), params[] = {x.ptr, x.ptr, x.ptr};
    LLVMValueRef fn =
        LLVMAddFunction(x.mod, (nameOf(first.fn) + "_all").c_str(), LLVMFunctionType(result, params, 3, 0));
    LLVMSetLinkage(fn, LLVMInternalLinkage);
    for (const char* a : {"nounwind", "noinline"}) x.attr(fn, LLVMAttributeFunctionIndex, a);
    for (std::string_view a : {kCycleFunction, kSlowCycleFunction})
      if (LLVMGetStringAttributeAtIndex(first.fn, LLVMAttributeFunctionIndex, a.data(),
                                        static_cast<unsigned>(a.size())))
        x.attr(fn, a, "");
    for (unsigned i = 1; i <= 3; ++i) x.attr(fn, i, "noalias");
    while (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(first.fn))
      LLVMRemoveBasicBlockFromParent(b), LLVMAppendExistingBasicBlock(fn, b);
    for (unsigned i = 0; i < 2; ++i) LLVMReplaceAllUsesWith(LLVMGetParam(first.fn, i), LLVMGetParam(fn, i));
    LLVMValueRef start = LLVMGetFirstInstruction(LLVMGetFirstBasicBlock(fn));
    std::map<std::pair<LLVMValueRef, size_t>, LLVMValueRef> bases;  // parameters, moved by an entry
    for (size_t e = 0; e < entries.size(); ++e) {
      const auto& [entry, places] = entries[e];
      LLVMPositionBuilderBefore(x.b, start);
      LLVMValueRef at = x.ci64(e),
                   value = LLVMBuildLoad2(x.b, x.i64,
                                          LLVMBuildInBoundsGEP2(x.b, x.i64, LLVMGetParam(fn, 2), &at, 1, ""), "");
      if (!entry.isAddress && LLVMGetIntTypeWidth(entry.type) < 64) value = LLVMBuildTrunc(x.b, value, entry.type, "");
      for (const Difference& d : places) {
        LLVMValueRef in = first.ins[d.instruction];
        LLVMValueRef put = value;
        if (entry.isAddress) {
          const Address a = address(LLVMGetOperand(in, d.operand));
          LLVMValueRef base = a.base, offset = x.ci64(a.offset);
          LLVMValueRef& moved = bases[{base, e}];
          LLVMPositionBuilderBefore(x.b, LLVMIsAArgument(base) ? start : in);
          if (!moved || !LLVMIsAArgument(base)) moved = LLVMBuildGEP2(x.b, x.i8, base, &value, 1, "");
          LLVMPositionBuilderBefore(x.b, in);
          put = LLVMBuildGEP2(x.b, x.i8, moved, &offset, 1, "");
        }
        LLVMSetOperand(in, d.operand, put);
      }
    }
    return fn;
  }
  static std::string nameOf(LLVMValueRef v) {
    size_t n = 0;
    const char* s = LLVMGetValueName2(v, &n);
    return std::string(s, n);
  }

  static void clear(LLVMValueRef fn) {
    for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(fn); b; b = LLVMGetNextBasicBlock(b))
      while (LLVMValueRef v = LLVMGetFirstInstruction(b)) {
        if (LLVMGetFirstUse(v)) LLVMReplaceAllUsesWith(v, LLVMGetPoison(LLVMTypeOf(v)));
        LLVMInstructionEraseFromParent(v);
      }
    while (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(fn)) LLVMDeleteBasicBlock(b);
  }

  bool share(const Family& f) {
    const std::map<Entry, std::vector<Difference>> found = entriesOf(f);
    if (found.size() > kEntries) return false;
    // (By their first place: a map of entries has types in it, whose order is not that of the next run.)
    std::vector<std::pair<Entry, std::vector<Difference>>> entries(found.begin(), found.end());
    std::ranges::sort(entries, {}, [](const auto& e) { return e.second[0]; });
    LLVMValueRef all = bodyOf(f, entries);
    LLVMTypeRef type = LLVMGlobalGetValueType(all);
    for (size_t m = 0; m < f.members.size(); ++m) {
      LLVMValueRef fn = bodies[f.members[m]].fn;
      clear(fn);
      std::vector<LLVMValueRef> table{x.ci64(0)};
      if (!entries.empty()) table.clear();
      for (auto& [entry, places] : entries) table.push_back(x.ci64(entry.values[m]));
      LLVMPositionBuilderAtEnd(x.b, LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
      LLVMValueRef args[] = {LLVMGetParam(fn, 0), LLVMGetParam(fn, 1),
                             x.privateConstant(LLVMConstArray2(x.i64, table.data(), table.size()), "vd_share")};
      LLVMValueRef r = LLVMBuildCall2(x.b, type, all, args, 3, "");
      if (LLVMGetReturnType(type) == x.voidTy)
        LLVMBuildRetVoid(x.b);
      else
        LLVMBuildRet(x.b, r);
      const unsigned noinline_ = LLVMGetEnumAttributeKindForName("noinline", 8);
      LLVMRemoveEnumAttributeAtIndex(fn, LLVMAttributeFunctionIndex, noinline_);
      x.attr(fn, LLVMAttributeFunctionIndex, "alwaysinline");
    }
    return true;
  }
};

}  // namespace

void shareEqual(Unit& x, const std::vector<LLVMValueRef>& made) {
  auto isSlow = [](LLVMValueRef f) {
    return LLVMGetStringAttributeAtIndex(f, LLVMAttributeFunctionIndex, kSlowCycleFunction.data(),
                                         static_cast<unsigned>(kSlowCycleFunction.size())) != nullptr;
  };
  std::vector<Body> bodies;
  for (LLVMValueRef f : made) {
    if (LLVMCountParams(f) != 2 || instructionCount(f) < kLeast || !isSlow(f)) continue;
    Body b(f);
    if (b.ins.size() >= kLeast) bodies.push_back(std::move(b));
  }
  std::map<std::vector<uint32_t>, std::vector<Family>> byShape;
  std::vector<std::pair<const std::vector<uint32_t>*, size_t>> order;
  for (size_t i = 0; i < bodies.size(); ++i) {
    std::vector<Family>& same = byShape[bodies[i].shape];
    bool found = false;
    for (Family& f : same)
      if (std::optional<Differences> d = compare(bodies[f.members[0]], bodies[i])) {
        f.members.push_back(i), f.differences.push_back(std::move(*d)), found = true;
        break;
      }
    if (found) continue;
    same.push_back({{i}, {}});
    order.emplace_back(&bodies[i].shape, same.size() - 1);
  }
  size_t shared = 0, families = 0;
  Sharing s{x, bodies};
  for (auto& [shape, n] : order) {
    const Family& f = byShape.at(*shape)[n];
    if (f.members.size() >= kFamily && s.share(f)) ++families, shared += f.members.size();
  }
  if (families && std::getenv("VAMSC_DIG_STATS"))
    std::fprintf(stderr, "vamsc digital: %zu functions have the bodies of %zu\n", shared, families);
}

}  // namespace vams::be::cyc
