// Whole-function vectorisation of a lane kernel: <m>_eval_nodes_batch with one instance per
// SIMD lane for a module compiled from its control-flow graph: branches, loops, the passes of a
// flow probe. (LLVM's loop vectoriser takes no loop inside the instance loop, no call
// and so no kernel that llvm_split.cpp has cut, and adds a scalar copy for the last instances.)
//
// The lane kernel (kernel/, KernelEmitter with `lanes`) computes instance `lane` of a struct
// of arrays: element k of an array at k * stride + lane. vectorizeLaneKernel reads its LLVM
// IR and writes a function that computes W consecutive instances at once, as a SIMT
// processor would: every value is a vector of W lanes, every block runs under a mask (the
// lanes whose path goes through it), both sides of a branch run, a loop runs while some
// lane is still in it, and what a lane leaves a loop with is kept from the turn in which it
// left (the exit masks and the values used after the loop are carried through the turns).
//   * Phis of a block become selects on the masks of the edges they come by.
//   * Memory: an array of the contract (k * stride + lane) is read and written W elements at
//     a time (a write blends the lanes of the mask into what is there); a local variable
//     (alloca) gets W copies; an element of a lane-dependent index is a gather or scatter.
//   * Calls: llvm's simple float intrinsics on vectors; a math function (or the run-time
//     library's pure helpers) once per lane, so that every lane computes what the scalar
//     kernel computes, bit for bit.
//   * Every lane runs the same operations as the scalar kernel on its own values, so the
//     results are the same doubles. A return ends its lanes
//     (they reach nothing after it) and sets their status; the call returns the statuses
//     or'ed. Code the scalar kernel marks unreachable makes the group run again one
//     instance at a time through the scalar kernel.
// What it does not know (a call it cannot prove pure, a store to memory shared by the lanes,
// an irreducible graph, ...) leaves the module with a batch of one instance after the other: `why` says what.
#include <algorithm>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm_unit.h"

namespace vams::be {
namespace {

struct Wfv {
  Unit& x;
  LLVMValueRef F;  // the scalar lane kernel
  unsigned W;
  std::string why;
  LLVMBuilderRef b;
  LLVMTypeRef maskTy;
  LLVMValueRef V = nullptr;  // the vector function

  Wfv(Unit& u, LLVMValueRef f, unsigned w) : x(u), F(f), W(w), b(u.b), maskTy(LLVMVectorType(u.i1, w)) {}
  bool refuse(const std::string& w) {
    if (why.empty()) why = w;
    return false;
  }

  // ---- the scalar graph ----
  std::vector<LLVMBasicBlockRef> blocks;
  std::unordered_map<LLVMBasicBlockRef, uint32_t> index;
  std::vector<std::vector<uint32_t>> succ, pred;
  struct Loop {
    uint32_t header = 0;
    std::vector<uint8_t> in;  // per block
    std::vector<uint32_t> latches;
    int parent = -1;
  };
  std::vector<Loop> loops;
  std::vector<int> innermost;  // per block: its innermost loop, -1 none
  std::vector<int> headerOf;   // per block: the loop it heads, -1 none

  bool graph() {
    for (LLVMBasicBlockRef bb = LLVMGetFirstBasicBlock(F); bb; bb = LLVMGetNextBasicBlock(bb)) {
      index[bb] = static_cast<uint32_t>(blocks.size());
      blocks.push_back(bb);
    }
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    succ.assign(n, {});
    pred.assign(n, {});
    for (uint32_t k = 0; k < n; ++k) {
      LLVMValueRef t = LLVMGetBasicBlockTerminator(blocks[k]);
      if (!t) return refuse("a block without a terminator");
      LLVMOpcode op = LLVMGetInstructionOpcode(t);
      if (!isBranch(op) && op != LLVMRet && op != LLVMUnreachable) return refuse("a switch or another terminator");
      if (isBranch(op))
        for (unsigned s = 0; s < LLVMGetNumSuccessors(t); ++s) {
          uint32_t to = index[LLVMGetSuccessor(t, s)];
          if (std::find(succ[k].begin(), succ[k].end(), to) == succ[k].end())
            succ[k].push_back(to), pred[to].push_back(k);
        }
    }
    // Back edges: to a block on the depth-first stack.
    std::vector<uint8_t> state(n, 0);  // 0 new, 1 on the stack, 2 done
    std::vector<std::pair<uint32_t, uint32_t>> back;
    std::vector<std::pair<uint32_t, size_t>> stack{{0u, size_t(0)}};
    state[0] = 1;
    while (!stack.empty()) {
      auto& [k, i] = stack.back();
      if (i < succ[k].size()) {
        uint32_t s = succ[k][i++];
        if (state[s] == 1)
          back.push_back({k, s});
        else if (state[s] == 0)
          state[s] = 1, stack.push_back({s, size_t(0)});
      } else {
        state[k] = 2;
        stack.pop_back();
      }
    }
    // Natural loops, one per header.
    headerOf.assign(n, -1);
    for (auto [u, h] : back) {
      if (headerOf[h] < 0) {
        headerOf[h] = static_cast<int>(loops.size());
        Loop l;
        l.header = h;
        l.in.assign(n, 0);
        l.in[h] = 1;
        loops.push_back(std::move(l));
      }
      Loop& l = loops[static_cast<size_t>(headerOf[h])];
      l.latches.push_back(u);
      std::vector<uint32_t> work{u};
      while (!work.empty()) {
        uint32_t k = work.back();
        work.pop_back();
        if (l.in[k]) continue;
        l.in[k] = 1;
        for (uint32_t p : pred[k]) work.push_back(p);
      }
    }
    // Every block of a loop is reached from its header only (reducible).
    for (const Loop& l : loops)
      for (uint32_t k = 0; k < n; ++k)
        if (l.in[k] && k != l.header)
          for (uint32_t p : pred[k])
            if (!l.in[p]) return refuse("a loop entered other than at its head");
    auto size = [&](const Loop& l) {
      return std::count(l.in.begin(), l.in.end(), uint8_t(1));
    };
    for (size_t a = 0; a < loops.size(); ++a) {  // the smallest loop that contains another
      long best = -1;
      for (size_t c = 0; c < loops.size(); ++c)
        if (c != a && loops[c].in[loops[a].header] && size(loops[c]) > size(loops[a]) &&
            (best < 0 || size(loops[c]) < size(loops[static_cast<size_t>(best)])))
          best = static_cast<long>(c);
      loops[a].parent = static_cast<int>(best);
    }
    innermost.assign(n, -1);
    for (uint32_t k = 0; k < n; ++k)
      for (size_t l = 0; l < loops.size(); ++l)
        if (loops[l].in[k] && (innermost[k] < 0 || size(loops[l]) < size(loops[static_cast<size_t>(innermost[k])])))
          innermost[k] = static_cast<int>(l);
    return true;
  }
  bool inLoop(uint32_t k, int l) const { return l < 0 || loops[static_cast<size_t>(l)].in[k]; }

  // ---- values ----
  // An integer of address arithmetic: the same in every lane (uniform), or lane 0's value
  // of `first lane + lane` (consecutive). Everything else is a vector of W lanes.
  enum class Shape : uint8_t { Uniform, Lane, Vector };
  std::unordered_map<LLVMValueRef, Shape> shapes;
  std::unordered_map<LLVMValueRef, LLVMValueRef>
      vmap;  // scalar value -> its version in V (vector, or a scalar the same in every lane)
  LLVMValueRef laneArg = nullptr, strideArg = nullptr;
  std::vector<LLVMValueRef> vargs;

  Shape shapeOf(LLVMValueRef v) {
    if (LLVMIsAConstant(v)) return Shape::Uniform;
    if (v == laneArg) return Shape::Lane;
    if (LLVMIsAArgument(v)) return Shape::Uniform;
    auto it = shapes.find(v);
    return it == shapes.end() ? Shape::Vector : it->second;
  }
  bool isInt(LLVMTypeRef t) const { return LLVMGetTypeKind(t) == LLVMIntegerTypeKind; }
  LLVMTypeRef vecTy(LLVMTypeRef t) const { return LLVMVectorType(t, W); }
  LLVMValueRef splat(LLVMValueRef s) {
    LLVMTypeRef vt = vecTy(LLVMTypeOf(s));
    if (LLVMIsAConstant(s)) {
      std::vector<LLVMValueRef> e(W, s);
      return LLVMConstVector(e.data(), W);
    }
    LLVMValueRef v = LLVMBuildInsertElement(b, LLVMGetPoison(vt), s, x.ci32(0), "");
    return LLVMBuildShuffleVector(b, v, LLVMGetPoison(vt), LLVMConstNull(LLVMVectorType(x.i32, W)), "");
  }
  LLVMValueRef laneIds(LLVMTypeRef ty) {
    std::vector<LLVMValueRef> e;
    for (unsigned j = 0; j < W; ++j) e.push_back(LLVMConstInt(ty, j, 0));
    return LLVMConstVector(e.data(), W);
  }
  // The value in V: constants as they are, arguments as V's.
  LLVMValueRef scalarOf(LLVMValueRef v) {
    if (LLVMIsAConstant(v)) return v;
    auto it = vmap.find(v);
    return it == vmap.end() ? nullptr : it->second;
  }
  // As a vector of W lanes.
  LLVMValueRef vec(LLVMValueRef v) {
    if (LLVMIsAConstant(v)) {
      if (LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind) return v;
      return splat(v);
    }
    LLVMValueRef m = scalarOf(v);
    if (!m) {
      refuse("a value used before it is computed");
      return LLVMGetPoison(vecTy(LLVMTypeOf(v)));
    }
    if (LLVMGetTypeKind(LLVMTypeOf(m)) == LLVMVectorTypeKind) return m;
    if (shapeOf(v) == Shape::Lane) return LLVMBuildAdd(b, splat(m), laneIds(LLVMTypeOf(m)), "");
    return splat(m);
  }

  // ---- memory ----
  struct Ptr {
    enum Kind { Uniform, Lanes, Private, Gather } kind = Uniform;
    LLVMValueRef p = nullptr;     // Uniform: the pointer; Lanes: lane 0's element; Private: the vector alloca
    LLVMTypeRef elem = nullptr;   // the element type
    LLVMValueRef idx = nullptr;   // Private: element index (scalar i64, or a vector of them)
    LLVMValueRef ptrs = nullptr;  // Gather: a vector of pointers
  };
  std::unordered_map<LLVMValueRef, Ptr> ptrs;
  struct Priv {
    LLVMTypeRef elem;
    uint64_t count;
    LLVMValueRef mem;  // [count x <W x elem>]
  };
  std::unordered_map<LLVMValueRef, Priv> privs;

  // The pointers of each lane into a private array at element `idx` (scalar or vector).
  LLVMValueRef privatePtrs(const Priv& pv, LLVMValueRef idx) {
    LLVMValueRef vi = LLVMGetTypeKind(LLVMTypeOf(idx)) == LLVMVectorTypeKind ? idx : splat(idx);
    LLVMValueRef flat = LLVMBuildAdd(b, LLVMBuildMul(b, vi, splat(x.ci64(W)), ""), laneIds(x.i64), "");
    return LLVMBuildGEP2(b, pv.elem, pv.mem, &flat, 1, "");
  }
  LLVMValueRef privateSlot(const Priv& pv, LLVMValueRef idx) {  // scalar idx: the W copies of the element
    LLVMValueRef at = LLVMBuildMul(b, idx, x.ci64(W), "");
    return LLVMBuildGEP2(b, pv.elem, pv.mem, &at, 1, "");
  }
  LLVMValueRef intrinsic(const char* name, std::vector<LLVMTypeRef> over, std::vector<LLVMValueRef> args,
                         LLVMTypeRef ret) {
    LLVMValueRef f =
        LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), over.data(), over.size());
    std::vector<LLVMTypeRef> at;
    for (LLVMValueRef a : args) at.push_back(LLVMTypeOf(a));
    return LLVMBuildCall2(b, LLVMFunctionType(ret, at.data(), static_cast<unsigned>(at.size()), 0), f, args.data(),
                          static_cast<unsigned>(args.size()), "");
  }
  LLVMValueRef loadVec(const Ptr& p, LLVMValueRef mask) {
    LLVMTypeRef vt = vecTy(p.elem);
    switch (p.kind) {
      case Ptr::Uniform: {
        LLVMValueRef s = LLVMBuildLoad2(b, p.elem, p.p, "");
        LLVMSetAlignment(s, 1);
        return splat(s);
      }
      case Ptr::Lanes:
      case Ptr::Private: {
        LLVMValueRef at = p.kind == Ptr::Lanes ? p.p : privateSlot(privs.at(p.p), p.idx);
        LLVMValueRef v = LLVMBuildLoad2(b, vt, at, "");
        LLVMSetAlignment(v, 8);
        return v;
      }
      case Ptr::Gather: return maskedGather(x, b, vt, p.ptrs, 8, mask, LLVMGetPoison(vt));
    }
    return nullptr;
  }
  void storeVec(const Ptr& p, LLVMValueRef v, LLVMValueRef mask) {
    LLVMTypeRef vt = vecTy(p.elem);
    if (p.kind == Ptr::Gather) {
      maskedScatter(x, b, v, p.ptrs, 8, mask);
      return;
    }
    LLVMValueRef at = p.kind == Ptr::Lanes ? p.p : privateSlot(privs.at(p.p), p.idx);
    LLVMValueRef old = LLVMBuildLoad2(b, vt, at, "");
    LLVMSetAlignment(old, 8);
    LLVMValueRef st = LLVMBuildStore(b, LLVMBuildSelect(b, mask, v, old, ""), at);
    LLVMSetAlignment(st, 8);
  }

  // ---- masks ----
  std::map<std::pair<uint32_t, uint32_t>, LLVMValueRef> edge;  // (from, to) -> the lanes that take it
  std::vector<LLVMValueRef> mask;                              // per block, while it is emitted
  LLVMValueRef zeroMask() { return LLVMConstNull(maskTy); }
  LLVMValueRef orM(LLVMValueRef a, LLVMValueRef c) { return !a ? c : !c ? a : LLVMBuildOr(b, a, c, ""); }
  LLVMValueRef anyLane(LLVMValueRef m) { return intrinsic("llvm.vector.reduce.or", {maskTy}, {m}, x.i1); }
  bool isBack(uint32_t from, uint32_t to) const {
    return headerOf[to] >= 0 && loops[static_cast<size_t>(headerOf[to])].in[from];
  }

  // ---- emission ----
  LLVMValueRef first = nullptr, count = nullptr;  // the group's first instance, and how many it has
  LLVMBasicBlockRef bail = nullptr;
  LLVMValueRef result = nullptr;  // the lanes' statuses (an alloca)
  std::vector<LLVMValueRef> fargs;

  LLVMBasicBlockRef newBlock(const char* name) { return LLVMAppendBasicBlockInContext(x.c, V, name); }

  // A phi outside a loop head: per lane, the input of the edge the lane came by.
  LLVMValueRef blendPhi(LLVMValueRef phi, uint32_t k) {
    LLVMValueRef r = nullptr;
    for (unsigned i = 0, n = LLVMCountIncoming(phi); i < n; ++i) {
      uint32_t from = index[LLVMGetIncomingBlock(phi, i)];
      LLVMValueRef v = vec(LLVMGetIncomingValue(phi, i));
      auto e = edge.find({from, k});
      LLVMValueRef em = e == edge.end() ? nullptr : e->second;
      r = !r ? v : em ? LLVMBuildSelect(b, em, v, r, "") : r;
    }
    return r ? r : LLVMGetPoison(vecTy(LLVMTypeOf(phi)));
  }

  bool instruction(LLVMValueRef in, LLVMValueRef m) {
    LLVMOpcode op = LLVMGetInstructionOpcode(in);
    LLVMTypeRef ty = LLVMTypeOf(in);
    auto opnd = [&](unsigned i) {
      return LLVMGetOperand(in, i);
    };
    auto fmf = [&](LLVMValueRef v) {
      if (LLVMCanValueUseFastMathFlags(in) && LLVMCanValueUseFastMathFlags(v))
        LLVMSetFastMathFlags(v, LLVMGetFastMathFlags(in));
      return v;
    };
    switch (op) {
      case LLVMAlloca: return true;  // made in V's entry (allocas())
      case LLVMFNeg: vmap[in] = fmf(LLVMBuildFNeg(b, vec(opnd(0)), "")); return true;
      case LLVMAdd:
      case LLVMSub:
      case LLVMMul:
      case LLVMShl:
      case LLVMLShr:
      case LLVMAShr:
      case LLVMAnd:
      case LLVMOr:
      case LLVMXor:
      case LLVMUDiv:
      case LLVMSDiv:
      case LLVMURem:
      case LLVMSRem: {
        Shape sa = shapeOf(opnd(0)), sb = shapeOf(opnd(1));
        if (LLVMGetIntTypeWidth(ty) == 64 && sa != Shape::Vector &&
            sb != Shape::Vector) {  // address arithmetic: stays scalar
          Shape s = Shape::Vector;
          if (sa == Shape::Uniform && sb == Shape::Uniform)
            s = Shape::Uniform;
          else if (op == LLVMAdd && ((sa == Shape::Lane) != (sb == Shape::Lane)))
            s = Shape::Lane;
          else if (op == LLVMSub && sa == Shape::Lane && sb == Shape::Uniform)
            s = Shape::Lane;
          if (s != Shape::Vector) {
            shapes[in] = s;
            vmap[in] = LLVMBuildBinOp(b, op, scalarOf(opnd(0)), scalarOf(opnd(1)), "");
            return true;
          }
        }
        LLVMValueRef l = vec(opnd(0)), r = vec(opnd(1));
        if (op == LLVMUDiv || op == LLVMSDiv || op == LLVMURem || op == LLVMSRem)
          r = LLVMBuildSelect(b, m, r, splat(LLVMConstInt(ty, 1, 0)), "");  // no trap in a lane that does not divide
        vmap[in] = LLVMBuildBinOp(b, op, l, r, "");
        return true;
      }
      case LLVMFAdd:
      case LLVMFSub:
      case LLVMFMul:
      case LLVMFDiv:
      case LLVMFRem: vmap[in] = fmf(LLVMBuildBinOp(b, op, vec(opnd(0)), vec(opnd(1)), "")); return true;
      case LLVMICmp: vmap[in] = LLVMBuildICmp(b, LLVMGetICmpPredicate(in), vec(opnd(0)), vec(opnd(1)), ""); return true;
      case LLVMFCmp:
        vmap[in] = fmf(LLVMBuildFCmp(b, LLVMGetFCmpPredicate(in), vec(opnd(0)), vec(opnd(1)), ""));
        return true;
      case LLVMSelect: vmap[in] = fmf(LLVMBuildSelect(b, vec(opnd(0)), vec(opnd(1)), vec(opnd(2)), "")); return true;
      case LLVMTrunc:
      case LLVMZExt:
      case LLVMSExt:
      case LLVMFPToUI:
      case LLVMFPToSI:
      case LLVMUIToFP:
      case LLVMSIToFP:
      case LLVMFPTrunc:
      case LLVMFPExt:
      case LLVMBitCast: {
        LLVMTypeRef from = LLVMTypeOf(opnd(0));
        if (LLVMGetTypeKind(from) == LLVMPointerTypeKind || LLVMGetTypeKind(ty) == LLVMPointerTypeKind)
          return refuse("a pointer cast");
        if ((op == LLVMZExt || op == LLVMSExt) && isInt(ty) && LLVMGetIntTypeWidth(ty) == 64 &&
            shapeOf(opnd(0)) == Shape::Uniform) {
          shapes[in] = Shape::Uniform;
          vmap[in] = LLVMBuildCast(b, op, scalarOf(opnd(0)), ty, "");
          return true;
        }
        vmap[in] = LLVMBuildCast(b, op, vec(opnd(0)), vecTy(ty), "");
        return true;
      }
      case LLVMGetElementPtr: {
        if (LLVMGetNumOperands(in) != 2) return refuse("an address of more than one index");
        LLVMValueRef base = opnd(0), idx = opnd(1);
        LLVMTypeRef elem = LLVMGetGEPSourceElementType(in);
        Ptr p;
        p.elem = elem;
        auto bp = ptrs.find(base);
        if (bp != ptrs.end() && bp->second.kind == Ptr::Private) {
          if (LLVMGetTypeKind(elem) != LLVMGetTypeKind(bp->second.elem) ||
              (isInt(elem) && LLVMGetIntTypeWidth(elem) != LLVMGetIntTypeWidth(bp->second.elem)))
            return refuse("a local array read as another type");
          p.kind = Ptr::Private;
          p.p = bp->second.p;
          Shape s = shapeOf(idx);
          LLVMValueRef add = s == Shape::Vector ? vec(idx) : scalarOf(idx);
          if (s == Shape::Lane) add = vec(idx);
          LLVMValueRef base0 = bp->second.idx;
          bool vecBase = LLVMGetTypeKind(LLVMTypeOf(base0)) == LLVMVectorTypeKind,
               vecAdd = LLVMGetTypeKind(LLVMTypeOf(add)) == LLVMVectorTypeKind;
          if (vecBase || vecAdd)
            p.idx = LLVMBuildAdd(b, vecBase ? base0 : splat(base0), vecAdd ? add : splat(add), "");
          else
            p.idx = LLVMBuildAdd(b, base0, add, "");
          if (LLVMGetTypeKind(LLVMTypeOf(p.idx)) == LLVMVectorTypeKind) {  // lanes at different elements
            p.kind = Ptr::Gather;
            p.ptrs = privatePtrs(privs.at(p.p), p.idx);
          }
          ptrs[in] = p;
          return true;
        }
        if (bp != ptrs.end() && bp->second.kind != Ptr::Uniform)
          return refuse("an address computed from a lane's address");
        if (!LLVMIsAArgument(base) && bp == ptrs.end())
          return refuse("an address of something but the arguments and local variables");
        LLVMValueRef sb = bp != ptrs.end() ? bp->second.p : vmap.at(base);
        Shape s = shapeOf(idx);
        if (s == Shape::Uniform) {
          p.kind = Ptr::Uniform;
          LLVMValueRef i = scalarOf(idx);
          p.p = LLVMBuildGEP2(b, elem, sb, &i, 1, "");
        } else if (s == Shape::Lane) {
          if (LLVMGetTypeKind(elem) != LLVMDoubleTypeKind) return refuse("a lane array of something but doubles");
          p.kind = Ptr::Lanes;
          LLVMValueRef i = scalarOf(idx);
          p.p = LLVMBuildGEP2(b, elem, sb, &i, 1, "");
        } else {
          p.kind = Ptr::Gather;
          LLVMValueRef i = vec(idx);
          p.ptrs = LLVMBuildGEP2(b, elem, sb, &i, 1, "");
        }
        ptrs[in] = p;
        return true;
      }
      case LLVMLoad: {
        auto pp = ptrs.find(opnd(0));
        Ptr p;
        if (pp != ptrs.end())
          p = pp->second;
        else if (LLVMIsAArgument(opnd(0)))
          p.kind = Ptr::Uniform, p.p = vmap.at(opnd(0));
        else
          return refuse("a load from an unknown address");
        if (p.kind == Ptr::Private && privs.at(p.p).elem != ty &&
            !(LLVMGetTypeKind(ty) == LLVMGetTypeKind(privs.at(p.p).elem) &&
              (!isInt(ty) || LLVMGetIntTypeWidth(ty) == LLVMGetIntTypeWidth(privs.at(p.p).elem))))
          return refuse("a local variable read as another type");
        p.elem = ty;
        if (LLVMGetTypeKind(ty) == LLVMPointerTypeKind) return refuse("a load of a pointer");
        vmap[in] = loadVec(p, m);
        return true;
      }
      case LLVMStore: {
        LLVMValueRef val = opnd(0), at = opnd(1);
        auto pp = ptrs.find(at);
        if (pp == ptrs.end()) return refuse("a store to an unknown address");
        Ptr p = pp->second;
        if (p.kind == Ptr::Uniform) return refuse("a store to memory the lanes share");
        p.elem = LLVMTypeOf(val);
        if (LLVMGetTypeKind(p.elem) == LLVMPointerTypeKind || LLVMGetTypeKind(p.elem) == LLVMStructTypeKind)
          return refuse("a store of a pointer or a string");
        storeVec(p, vec(val), m);
        return true;
      }
      case LLVMCall: return call(in, m);
      case LLVMPHI: vmap[in] = blendPhi(in, index[LLVMGetInstructionParent(in)]); return true;
      default:
        return refuse("an instruction the vectoriser does not know (opcode " + std::to_string(static_cast<int>(op)) +
                      ")");
    }
  }

  bool call(LLVMValueRef in, LLVMValueRef m) {
    LLVMValueRef callee = LLVMGetCalledValue(in);
    if (!LLVMIsAFunction(callee)) return refuse("an indirect call");
    size_t len = 0;
    const char* nm = LLVMGetValueName2(callee, &len);
    std::string name(nm, len);
    unsigned nargs = LLVMGetNumArgOperands(in);
    LLVMTypeRef ret = LLVMTypeOf(in);
    if (name.starts_with("llvm.memset")) {  // zeroes a local array: the lanes of the mask
      auto pp = ptrs.find(LLVMGetOperand(in, 0));
      LLVMValueRef val = LLVMGetOperand(in, 1), bytes = LLVMGetOperand(in, 2);
      if (pp == ptrs.end() || pp->second.kind != Ptr::Private || !LLVMIsAConstantInt(bytes) ||
          !LLVMIsAConstantInt(val) || LLVMConstIntGetZExtValue(val) != 0)
        return refuse("a memset of something but a local array to zero");
      const Priv& pv = privs.at(pp->second.p);
      uint64_t size =
                   LLVMGetTypeKind(pv.elem) == LLVMDoubleTypeKind ? 8 : std::max(1u, LLVMGetIntTypeWidth(pv.elem) / 8),
               n = LLVMConstIntGetZExtValue(bytes) / size;
      for (uint64_t k = 0; k < n; ++k) {
        Ptr e = pp->second;
        e.elem = pv.elem;
        e.idx = LLVMBuildAdd(b, e.idx, x.ci64(k), "");
        storeVec(e, LLVMConstNull(vecTy(pv.elem)), m);
      }
      return true;
    }
    static const char* simple[] = {"llvm.fabs.",   "llvm.trunc.", "llvm.round.",     "llvm.floor.",
                                   "llvm.ceil.",   "llvm.sqrt.",  "llvm.copysign.",  "llvm.minnum.",
                                   "llvm.maxnum.", "llvm.rint.",  "llvm.nearbyint.", "llvm.fma."};
    for (const char* s : simple)
      if (name.starts_with(s)) {
        std::vector<LLVMValueRef> args;
        for (unsigned i = 0; i < nargs; ++i) args.push_back(vec(LLVMGetOperand(in, i)));
        std::string base(s, std::strlen(s) - 1);  // without the type suffix: the vector overload
        LLVMValueRef r = intrinsic(base.c_str(), {vecTy(ret)}, args, vecTy(ret));
        if (LLVMCanValueUseFastMathFlags(in)) LLVMSetFastMathFlags(r, LLVMGetFastMathFlags(in));
        vmap[in] = r;
        return true;
      }
    if (name.starts_with("llvm.fptosi.sat.")) {
      LLVMValueRef v = vec(LLVMGetOperand(in, 0));
      vmap[in] = intrinsic("llvm.fptosi.sat", {vecTy(ret), LLVMTypeOf(v)}, {v}, vecTy(ret));
      return true;
    }
    if (name.starts_with("llvm.ctlz.")) {
      vmap[in] = intrinsic("llvm.ctlz", {vecTy(ret)}, {vec(LLVMGetOperand(in, 0)), LLVMGetOperand(in, 1)}, vecTy(ret));
      return true;
    }
    if (std::string_view fn = mathCallee(name); !fn.empty()) {  // the math library: its function of W lanes (gm_ir.cpp)
      vmap[in] = callMath(x, fn, vec(LLVMGetOperand(in, 0)), nargs == 2 ? vec(LLVMGetOperand(in, 1)) : nullptr, W);
      return true;
    }
    // Pure functions, once per lane: the C library's math, the run-time library's integer
    // power, vamsc's own helpers: every lane computes what the scalar kernel computes.
    bool pure = name == "vams_dev_pow_int32" || name.starts_with("vamsc_") || !name.starts_with("vams");
    if (!pure || name.starts_with("llvm.")) return refuse("a call of `" + name + "`");
    if (LLVMGetTypeKind(ret) == LLVMVoidTypeKind) return refuse("a call of `" + name + "` without a result");
    for (unsigned i = 0; i < nargs; ++i) {
      LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(LLVMGetOperand(in, i)));
      if (k != LLVMDoubleTypeKind && k != LLVMIntegerTypeKind)
        return refuse("a call of `" + name + "` with an argument that is no number");
    }
    std::vector<LLVMValueRef> vargsv;
    std::vector<LLVMTypeRef> types;
    for (unsigned i = 0; i < nargs; ++i)
      vargsv.push_back(vec(LLVMGetOperand(in, i))), types.push_back(LLVMTypeOf(LLVMGetOperand(in, i)));
    LLVMTypeRef fty = LLVMFunctionType(ret, types.data(), nargs, 0);
    LLVMValueRef target = callee;
    LLVMValueRef r = LLVMGetPoison(vecTy(ret));
    for (unsigned j = 0; j < W; ++j) {
      std::vector<LLVMValueRef> a;
      for (LLVMValueRef v : vargsv) a.push_back(LLVMBuildExtractElement(b, v, x.ci32(j), ""));
      LLVMValueRef one = LLVMBuildCall2(b, fty, target, a.data(), nargs, "");
      r = LLVMBuildInsertElement(b, r, one, x.ci32(j), "");
    }
    (void)m;
    vmap[in] = r;
    return true;
  }

  // The instructions of block k under its mask (phis of a loop head excepted: emitLoop),
  // then the masks of its outgoing edges.
  bool block(uint32_t k) {
    LLVMValueRef m = mask[k];
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in)) {
      LLVMOpcode op = LLVMGetInstructionOpcode(in);
      if (op == LLVMPHI && headerOf[k] >= 0) continue;
      if (isBranch(op)) {
        if (LLVMGetNumSuccessors(in) == 1) {
          edge[{k, index[LLVMGetSuccessor(in, 0)]}] = m;
        } else {
          LLVMValueRef c = vec(LLVMGetCondition(in));
          uint32_t t = index[LLVMGetSuccessor(in, 0)], f = index[LLVMGetSuccessor(in, 1)];
          if (t == f) {
            edge[{k, t}] = m;
          } else {
            edge[{k, t}] = LLVMBuildAnd(b, m, c, "");
            edge[{k, f}] = LLVMBuildAnd(b, m, LLVMBuildNot(b, c, ""), "");
          }
        }
        return true;
      }
      if (op == LLVMRet) {  // these lanes are done (a return has no successor): their status
        LLVMValueRef st = vec(LLVMGetOperand(in, 0));
        LLVMValueRef old = LLVMBuildLoad2(b, LLVMTypeOf(st), result, "");
        LLVMBuildStore(b, LLVMBuildSelect(b, m, st, old, ""), result);
        return true;
      }
      if (op == LLVMUnreachable) {  // the scalar kernel would not get here: one lane at a time decides
        LLVMBasicBlockRef go = newBlock("on");
        LLVMBuildCondBr(b, anyLane(m), bail, go);
        LLVMPositionBuilderAtEnd(b, go);
        return true;
      }
      if (!instruction(in, m)) return false;
    }
    return refuse("a block without a terminator");
  }

  LLVMValueRef entryMask(uint32_t k) {
    LLVMValueRef m = nullptr;
    for (uint32_t p : pred[k]) {
      if (isBack(p, k)) continue;
      auto e = edge.find({p, k});
      if (e != edge.end()) m = orM(m, e->second);
    }
    return m ? m : zeroMask();
  }

  // The blocks of a region (the function, or a loop's body without its head's loop) in an
  // order where every edge but a back edge goes forward; an inner loop is one unit.
  bool order(int region, std::vector<std::pair<bool, uint32_t>>& out) {
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    auto unitOf = [&](uint32_t k) -> std::pair<bool, uint32_t> {  // (is a loop, which)
      int l = innermost[k];
      int child = -1;
      while (l >= 0 && l != region) child = l, l = loops[static_cast<size_t>(l)].parent;
      if (l != region) return {false, kNone32};
      if (child >= 0) return {true, static_cast<uint32_t>(child)};
      return {false, k};
    };
    std::vector<std::pair<bool, uint32_t>> units;
    std::map<std::pair<bool, uint32_t>, uint32_t> id;
    for (uint32_t k = 0; k < n; ++k) {
      if (!inLoop(k, region)) continue;
      auto u = unitOf(k);
      if (u.second == kNone32) continue;
      if (!id.count(u)) id[u] = static_cast<uint32_t>(units.size()), units.push_back(u);
    }
    std::vector<std::vector<uint32_t>> next(units.size());
    std::vector<uint32_t> indeg(units.size(), 0);
    for (uint32_t k = 0; k < n; ++k) {
      if (!inLoop(k, region)) continue;
      auto from = id.find(unitOf(k));
      if (from == id.end()) continue;
      for (uint32_t s : succ[k]) {
        if (!inLoop(s, region) || (region >= 0 && s == loops[static_cast<size_t>(region)].header)) continue;
        auto to = id.find(unitOf(s));
        if (to == id.end() || to->second == from->second) continue;
        next[from->second].push_back(to->second);
        ++indeg[to->second];
      }
    }
    std::vector<uint32_t> ready;
    for (uint32_t u = 0; u < units.size(); ++u)
      if (!indeg[u]) ready.push_back(u);
    while (!ready.empty()) {
      auto it = std::min_element(ready.begin(),
                                 ready.end());  // the earliest first: the scalar kernel's own order where it can
      uint32_t u = *it;
      ready.erase(it);
      out.push_back(units[u]);
      for (uint32_t v : next[u])
        if (--indeg[v] == 0) ready.push_back(v);
    }
    if (out.size() != units.size()) return refuse("an irreducible control-flow graph");
    return true;
  }

  // ---- regions that no lane may enter -------------------------------------------------------------
  // A compact model runs a tenth of its blocks: its card switches the rest off, for every lane alike. So the units
  // (blocks, and loops as wholes) are laid out with what a unit dominates right after it, and the units i .. guard[i],
  // where one side of a branch leads to them and they cost enough, are run only if some lane goes there.
  static constexpr uint64_t kNoGuard = ~uint64_t(0), kSkipCost = 50;
  using Unit1 = std::pair<bool, uint32_t>;  // a loop, or a block
  std::vector<uint8_t> unitBlocks(const Unit1& u) const {
    if (u.first) return loops[u.second].in;
    std::vector<uint8_t> in(blocks.size(), 0);
    in[u.second] = 1;
    return in;
  }
  uint64_t blockCost(uint32_t k) const {
    uint64_t c = 0;
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in)) {
      const LLVMOpcode op = LLVMGetInstructionOpcode(in);
      if (op == LLVMPHI || op == LLVMGetElementPtr || isBranch(op)) continue;
      size_t n = 0;
      const char* callee = op == LLVMCall ? LLVMGetValueName2(LLVMGetCalledValue(in), &n) : nullptr;
      c += op == LLVMFDiv                                               ? 8
           : op != LLVMCall                                             ? 1
           : callee && std::string_view(callee, n).starts_with("llvm.") ? 2
                                                                        : 40;
    }
    return c;
  }
  bool plan(int region, std::vector<std::pair<bool, uint32_t>>& out, std::vector<uint64_t>& guard) {
    std::vector<std::pair<bool, uint32_t>> first;
    if (!order(region, first)) return false;
    guard.assign(first.size(), kNoGuard);
    const uint32_t n = static_cast<uint32_t>(first.size());
    std::vector<uint32_t> unitOfBlock(blocks.size(), kNone32);
    std::vector<uint64_t> cost(n, 0);
    for (uint32_t u = 0; u < n; ++u) {
      const std::vector<uint8_t> in = unitBlocks(first[u]);
      for (uint32_t k = 0; k < blocks.size(); ++k)
        if (in[k]) unitOfBlock[k] = u, cost[u] += blockCost(k) * (first[u].first ? 4 : 1);
    }
    const uint32_t head = region >= 0 ? loops[static_cast<size_t>(region)].header : 0;
    std::vector<std::vector<uint32_t>> up(n), down(n);
    std::vector<uint32_t> edges(n, 0), only(n, kNone32);
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      if (unitOfBlock[k] == kNone32) continue;
      for (uint32_t s : succ[k]) {
        if (unitOfBlock[s] == kNone32 || s == head || unitOfBlock[s] == unitOfBlock[k]) continue;
        up[unitOfBlock[s]].push_back(unitOfBlock[k]), down[unitOfBlock[k]].push_back(unitOfBlock[s]);
        ++edges[unitOfBlock[s]], only[unitOfBlock[s]] = k;
      }
    }
    // `first` is a topological order: immediate dominators in one pass.
    std::vector<uint32_t> idom(n, kNone32), depth(n, 0);
    for (uint32_t u = 0; u < n; ++u) {
      uint32_t d = kNone32;
      bool none = up[u].empty();
      for (uint32_t p : up[u]) {
        if (p != 0 && idom[p] == kNone32) {
          none = true;
          break;
        }
        if (d == kNone32) {
          d = p;
          continue;
        }
        uint32_t a = d;
        while (a != p)
          if (depth[a] >= depth[p])
            a = idom[a];
          else
            p = idom[p];
        d = a;
      }
      if (!none) idom[u] = d, depth[u] = depth[d] + 1;
    }
    std::vector<uint64_t> total = cost;
    std::vector<uint32_t> size(n, 1);
    for (uint32_t u = n; u-- > 1;)
      if (idom[u] != kNone32) total[idom[u]] += total[u], size[idom[u]] += size[u];
    auto inside = [&](uint32_t u, uint32_t top) {
      while (u != kNone32 && depth[u] > depth[top]) u = idom[u];
      return u == top;
    };
    std::vector<uint32_t> waiting(n, 0), ready;
    for (uint32_t u = 0; u < n; ++u) {
      waiting[u] = static_cast<uint32_t>(up[u].size());
      if (!waiting[u]) ready.push_back(u);
    }
    std::vector<std::pair<uint32_t, uint32_t>> open;  // (top unit, units still to come)
    while (!ready.empty()) {
      auto it = ready.end();
      for (auto r = ready.begin(); r != ready.end(); ++r)
        if ((open.empty() || inside(*r, open.back().first)) && (it == ready.end() || *r < *it)) it = r;
      if (it == ready.end()) return refuse("regions out of order");
      const uint32_t u = *it, at = static_cast<uint32_t>(out.size());
      ready.erase(it);
      out.push_back(first[u]);
      for (auto& [top, left] : open) --left;
      if (size[u] > 1 && idom[u] != kNone32) open.push_back({u, size[u] - 1});
      while (!open.empty() && open.back().second == 0) open.pop_back();
      if (idom[u] != kNone32 && edges[u] == 1 && succ[only[u]].size() == 2 && total[u] >= kSkipCost)
        guard[at] = at + size[u] - 1;
      for (uint32_t v : down[u])
        if (--waiting[v] == 0) ready.push_back(v);
    }
    return true;
  }
  bool skips = false;  // some region is skipped if no lane enters it
  struct Skip {
    uint64_t last;
    LLVMBasicBlockRef pre, join;
    std::vector<uint8_t> in;
  };
  void enterSkip(std::vector<Skip>& open, uint64_t from, uint64_t last, const std::vector<Unit1>& units) {
    skips = true;
    const uint32_t h = units[from].first ? loops[units[from].second].header : units[from].second;
    Skip s{last, LLVMGetInsertBlock(b), nullptr, std::vector<uint8_t>(blocks.size(), 0)};
    LLVMValueRef any = anyLane(entryMask(h));
    LLVMBasicBlockRef body = newBlock("some");
    s.join = newBlock("on");
    LLVMBuildCondBr(b, any, body, s.join);
    LLVMPositionBuilderAtEnd(b, body);
    for (uint64_t i = from; i <= last; ++i) {
      const std::vector<uint8_t> in = unitBlocks(units[i]);
      for (size_t k = 0; k < in.size(); ++k) s.in[k] |= in[k];
    }
    open.push_back(std::move(s));
  }
  void leaveSkip(const Skip& s) {
    LLVMBasicBlockRef end = LLVMGetInsertBlock(b);
    LLVMBuildBr(b, s.join);
    LLVMPositionBuilderAtEnd(b, s.join);
    auto meet = [&](LLVMValueRef v) {
      LLVMValueRef p = LLVMBuildPhi(b, LLVMTypeOf(v), ""), none = LLVMConstNull(LLVMTypeOf(v));
      LLVMBasicBlockRef from = s.pre;
      LLVMAddIncoming(p, &v, &end, 1), LLVMAddIncoming(p, &none, &from, 1);
      return p;
    };
    for (auto& [at, m] : edge)
      if (s.in[at.first] && !s.in[at.second]) m = meet(m);
    std::vector<LLVMValueRef> outs;
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      if (!s.in[k]) continue;
      for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in)) {
        if (LLVMGetTypeKind(LLVMTypeOf(in)) == LLVMVoidTypeKind || !vmap.count(in) || LLVMIsAConstant(vmap[in]))
          continue;
        bool out = false;
        for (LLVMUseRef u = LLVMGetFirstUse(in); u && !out; u = LLVMGetNextUse(u))
          if (LLVMIsAInstruction(LLVMGetUser(u))) out = !s.in[index[LLVMGetInstructionParent(LLVMGetUser(u))]];
        if (out) outs.push_back(in);
      }
    }
    for (LLVMValueRef v : outs) vmap[v] = meet(vmap[v]);
  }

  bool region(int r) {
    std::vector<std::pair<bool, uint32_t>> units;
    std::vector<uint64_t> guard;
    std::vector<Skip> open;
    if (!plan(r, units, guard)) return false;
    for (uint64_t i = 0; i < units.size(); ++i) {
      auto [isLoop, which] = units[i];
      if (!isLoop && (r >= 0 ? which == loops[static_cast<size_t>(r)].header : which == 0))
        continue;  // emitted by loop(), run()
      if (guard[i] != kNoGuard) enterSkip(open, i, guard[i], units);
      if (isLoop) {
        if (!loop(which)) return false;
      } else {
        mask[which] = entryMask(which);
        if (!block(which)) return false;
      }
      while (!open.empty() && open.back().last == i) leaveSkip(open.back()), open.pop_back();
    }
    return true;
  }

  bool loop(uint32_t li) {
    const Loop& L = loops[li];
    const uint32_t h = L.header, n = static_cast<uint32_t>(blocks.size());
    LLVMValueRef enter = entryMask(h);
    // What the head's phis take from outside, blended now.
    std::vector<LLVMValueRef> headPhis;
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[h]); in && LLVMGetInstructionOpcode(in) == LLVMPHI;
         in = LLVMGetNextInstruction(in))
      headPhis.push_back(in);
    // A counter that every lane starts at one value and steps by a constant is one number for all the lanes still in.
    auto counter = [&](LLVMValueRef phi) {
      if (!isInt(LLVMTypeOf(phi)) || LLVMGetIntTypeWidth(LLVMTypeOf(phi)) != 64) return false;
      LLVMValueRef start = nullptr, next = nullptr;
      for (unsigned i = 0, c = LLVMCountIncoming(phi); i < c; ++i) {
        LLVMValueRef v = LLVMGetIncomingValue(phi, i), &to = L.in[index[LLVMGetIncomingBlock(phi, i)]] ? next : start;
        if (to && to != v) return false;
        to = v;
      }
      return start && next && LLVMIsAConstantInt(start) && LLVMIsAInstruction(next) &&
             LLVMGetInstructionOpcode(next) == LLVMAdd && LLVMGetOperand(next, 0) == phi &&
             LLVMIsAConstantInt(LLVMGetOperand(next, 1));
    };
    std::vector<uint8_t> uniform;
    for (LLVMValueRef phi : headPhis) uniform.push_back(counter(phi));
    std::vector<LLVMValueRef> outside;
    for (LLVMValueRef phi : headPhis) {
      LLVMValueRef r = nullptr;
      if (uniform[outside.size()]) {
        for (unsigned i = 0, c = LLVMCountIncoming(phi); i < c; ++i)
          if (!L.in[index[LLVMGetIncomingBlock(phi, i)]]) r = LLVMGetIncomingValue(phi, i);
        outside.push_back(r);
        continue;
      }
      for (unsigned i = 0, c = LLVMCountIncoming(phi); i < c; ++i) {
        uint32_t from = index[LLVMGetIncomingBlock(phi, i)];
        if (L.in[from]) continue;
        LLVMValueRef v = vec(LLVMGetIncomingValue(phi, i));
        auto e = edge.find({from, h});
        r = !r ? v : (e != edge.end() ? LLVMBuildSelect(b, e->second, v, r, "") : r);
      }
      outside.push_back(r ? r : LLVMGetPoison(vecTy(LLVMTypeOf(phi))));
    }
    // Exit edges, and the values used outside the loop.
    std::vector<std::pair<uint32_t, uint32_t>> exits;
    for (uint32_t k = 0; k < n; ++k)
      if (L.in[k])
        for (uint32_t s : succ[k])
          if (!L.in[s]) exits.push_back({k, s});
    std::vector<LLVMValueRef> liveOut;
    for (uint32_t k = 0; k < n; ++k) {
      if (!L.in[k]) continue;
      for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in)) {
        LLVMTypeKind tk = LLVMGetTypeKind(LLVMTypeOf(in));
        if (tk == LLVMVoidTypeKind || tk == LLVMPointerTypeKind || LLVMGetInstructionOpcode(in) == LLVMAlloca) continue;
        bool out = false;
        for (LLVMUseRef u = LLVMGetFirstUse(in); u && !out; u = LLVMGetNextUse(u)) {
          LLVMValueRef user = LLVMGetUser(u);
          if (!LLVMIsAInstruction(user)) continue;
          uint32_t ub = index[LLVMGetInstructionParent(user)];
          if (LLVMGetInstructionOpcode(user) == LLVMPHI) {  // used on an edge from the loop
            for (unsigned i = 0, c = LLVMCountIncoming(user); i < c && !out; ++i)
              if (LLVMGetIncomingValue(user, i) == in && !L.in[ub]) out = true;
          } else if (!L.in[ub]) {
            out = true;
          }
        }
        if (out) liveOut.push_back(in);
      }
    }
    LLVMBasicBlockRef pre = LLVMGetInsertBlock(b), headBB = newBlock("loop"), after = newBlock("after");
    LLVMBuildBr(b, headBB);
    LLVMPositionBuilderAtEnd(b, headBB);
    LLVMValueRef mphi = LLVMBuildPhi(b, maskTy, "lanes");
    std::vector<LLVMValueRef> vphis;
    for (LLVMValueRef phi : headPhis) {
      const bool one = uniform[vphis.size()];
      LLVMValueRef p = LLVMBuildPhi(b, one ? LLVMTypeOf(phi) : vecTy(LLVMTypeOf(phi)), "");
      vphis.push_back(p);
      vmap[phi] = p;
      if (one) shapes[phi] = Shape::Uniform;
    }
    std::vector<LLVMValueRef> accs, outs;
    for (size_t e = 0; e < exits.size(); ++e) accs.push_back(LLVMBuildPhi(b, maskTy, "exit"));
    for (LLVMValueRef v : liveOut) outs.push_back(LLVMBuildPhi(b, vecTy(LLVMTypeOf(v)), "out"));
    mask[h] = mphi;
    if (!block(h)) return false;
    if (!region(static_cast<int>(li))) return false;
    // The end of a turn: who goes round again, who left and with what.
    LLVMValueRef backMask = nullptr;
    for (uint32_t l : L.latches) backMask = orM(backMask, edge.at({l, h}));
    std::vector<LLVMValueRef> backVals;
    for (LLVMValueRef phi : headPhis) {
      LLVMValueRef r = nullptr;
      for (unsigned i = 0, c = LLVMCountIncoming(phi); i < c; ++i) {
        uint32_t from = index[LLVMGetIncomingBlock(phi, i)];
        if (!L.in[from]) continue;
        LLVMValueRef v =
            uniform[backVals.size()] ? scalarOf(LLVMGetIncomingValue(phi, i)) : vec(LLVMGetIncomingValue(phi, i));
        r = !r || uniform[backVals.size()] ? v : LLVMBuildSelect(b, edge.at({from, h}), v, r, "");
      }
      backVals.push_back(r);
    }
    LLVMValueRef leaving = nullptr;
    std::vector<LLVMValueRef> accNext;
    for (size_t e = 0; e < exits.size(); ++e) {
      LLVMValueRef now = edge.count(exits[e]) ? edge.at(exits[e]) : zeroMask();
      leaving = orM(leaving, now);
      accNext.push_back(LLVMBuildOr(b, accs[e], now, ""));
    }
    if (!leaving) leaving = zeroMask();
    std::vector<LLVMValueRef> outNext;
    for (size_t i = 0; i < liveOut.size(); ++i)
      outNext.push_back(LLVMBuildSelect(b, leaving, vec(liveOut[i]), outs[i], ""));
    LLVMBasicBlockRef end = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, anyLane(backMask), headBB, after);
    LLVMAddIncoming(mphi, &enter, &pre, 1);
    LLVMAddIncoming(mphi, &backMask, &end, 1);
    for (size_t i = 0; i < vphis.size(); ++i) {
      LLVMAddIncoming(vphis[i], &outside[i], &pre, 1);
      LLVMAddIncoming(vphis[i], &backVals[i], &end, 1);
    }
    LLVMValueRef none = zeroMask();
    for (size_t e = 0; e < exits.size(); ++e) {
      LLVMAddIncoming(accs[e], &none, &pre, 1);
      LLVMAddIncoming(accs[e], &accNext[e], &end, 1);
    }
    for (size_t i = 0; i < liveOut.size(); ++i) {
      LLVMValueRef poison = LLVMGetPoison(vecTy(LLVMTypeOf(liveOut[i])));
      LLVMAddIncoming(outs[i], &poison, &pre, 1);
      LLVMAddIncoming(outs[i], &outNext[i], &end, 1);
    }
    LLVMPositionBuilderAtEnd(b, after);
    for (size_t e = 0; e < exits.size(); ++e) edge[exits[e]] = accNext[e];
    for (size_t i = 0; i < liveOut.size(); ++i) vmap[liveOut[i]] = outNext[i], shapes.erase(liveOut[i]);
    return true;
  }

  // The body of `into`: a loop over the groups. Its last block goes round again, so LLVM does not take it for the end of
  // the function, where it would move everything that is used there alone (InstCombine's sinking: the derivatives of a
  // straight-line model, all of them alive at once).
  bool run(const LaneBatch& to) {
    if (!graph()) return false;
    const unsigned np = LLVMCountParams(F);
    if (np < 2) return refuse("a lane kernel without lane and stride");
    V = to.fn;
    laneArg = LLVMGetParam(F, np - 2);
    strideArg = LLVMGetParam(F, np - 1);
    for (unsigned i = 0; i < np; ++i) vmap[LLVMGetParam(F, i)] = to.arguments[i];
    LLVMBasicBlockRef entry = newBlock("entry");
    bail = newBlock("bail");
    LLVMPositionBuilderAtEnd(b, entry);
    // Local variables: W copies of each.
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[0]); in; in = LLVMGetNextInstruction(in)) {
      if (LLVMGetInstructionOpcode(in) != LLVMAlloca) continue;
      LLVMTypeRef t = LLVMGetAllocatedType(in);
      Priv pv{t, 1, nullptr};
      if (LLVMGetTypeKind(t) == LLVMArrayTypeKind) pv.elem = LLVMGetElementType(t), pv.count = LLVMGetArrayLength2(t);
      LLVMTypeKind ek = LLVMGetTypeKind(pv.elem);
      if (ek != LLVMDoubleTypeKind && ek != LLVMIntegerTypeKind) return refuse("a local variable of another type");
      pv.mem = LLVMBuildAlloca(b, LLVMArrayType2(pv.elem, pv.count * W), "");
      LLVMSetAlignment(pv.mem, 64);
      privs[pv.mem] = pv;
      Ptr p;
      p.kind = Ptr::Private;
      p.p = pv.mem;
      p.elem = pv.elem;
      p.idx = x.ci64(0);
      ptrs[in] = p;
    }
    for (LLVMBasicBlockRef bb : blocks)
      for (LLVMValueRef in = LLVMGetFirstInstruction(bb); in; in = LLVMGetNextInstruction(in))
        if (LLVMGetInstructionOpcode(in) == LLVMAlloca && bb != blocks[0])
          return refuse("a local variable outside the entry block");
    // The statuses of the lanes, set where each returns.
    LLVMTypeRef stTy = vecTy(x.i32);
    result = LLVMBuildAlloca(b, stTy, "statuses");
    LLVMBasicBlockRef group = newBlock("group"), kernel = newBlock("kernel"), next = newBlock("next"),
                      done = newBlock("done");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, to.instances, x.ci64(0), ""), done, group);
    LLVMPositionBuilderAtEnd(b, group);
    first = LLVMBuildPhi(b, x.i64, "i");
    LLVMValueRef before = LLVMBuildPhi(b, x.i32, "status");
    vmap[laneArg] = first;
    LLVMPositionBuilderAtEnd(b, kernel);
    LLVMValueRef left = LLVMBuildSub(b, to.instances, first, "");
    count = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, left, x.ci64(W), ""), left, x.ci64(W), "");
    LLVMBuildStore(b, LLVMConstNull(stTy), result);
    mask.assign(blocks.size(), nullptr);
    // The lanes of instances. Without a loop every lane runs, the padding too (the batch's contract:
    // it holds finite numbers, and its results are ignored), so that no store has to keep what a lane
    // had; a loop could keep the padding busy for long.
    LLVMValueRef valid = LLVMBuildICmp(b, LLVMIntULT, laneIds(x.i64), splat(count), "");
    LLVMValueRef start = loops.empty() ? LLVMConstAllOnes(LLVMTypeOf(valid)) : valid;
    // The entry block runs under the valid lanes; the order puts it first (no edge into it).
    if (headerOf[0] >= 0) return refuse("a loop at the entry");
    mask[0] = start;
    if (!block(0)) return false;
    if (!region(-1)) return false;
    LLVMValueRef own =
        intrinsic("llvm.vector.reduce.or", {stTy},
                  {LLVMBuildSelect(b, valid, LLVMBuildLoad2(b, stTy, result, ""), LLVMConstNull(stTy), "")}, x.i32);
    std::vector<LLVMValueRef> ends{own};
    std::vector<LLVMBasicBlockRef> from{LLVMGetInsertBlock(b)};
    LLVMBuildBr(b, next);
    // bail: every lane through the scalar kernel, if anything goes there.
    LLVMPositionBuilderAtEnd(b, bail);
    if (!LLVMGetFirstUse(LLVMBasicBlockAsValue(bail))) {
      LLVMDeleteBasicBlock(bail);
    } else {
      LLVMBasicBlockRef loopBB = newBlock("one");
      LLVMBuildBr(b, loopBB);  // (a group has an instance)
      LLVMPositionBuilderAtEnd(b, loopBB);
      LLVMValueRef j = LLVMBuildPhi(b, x.i64, "j"), st = LLVMBuildPhi(b, x.i32, "st");
      std::vector<LLVMValueRef> a;
      std::vector<LLVMTypeRef> at;
      for (unsigned i = 0; i < np; ++i) {
        LLVMValueRef p = i == np - 2 ? LLVMBuildAdd(b, first, j, "") : vmap.at(LLVMGetParam(F, i));
        a.push_back(p);
        at.push_back(LLVMTypeOf(p));
      }
      LLVMValueRef one = LLVMBuildCall2(b, LLVMFunctionType(x.i32, at.data(), np, 0), F, a.data(), np, "");
      LLVMValueRef j1 = LLVMBuildAdd(b, j, x.ci64(1), ""), st1 = LLVMBuildOr(b, st, one, "");
      LLVMValueRef z64 = x.ci64(0), z32 = x.ci32(0);
      LLVMAddIncoming(j, &z64, &bail, 1);
      LLVMAddIncoming(j, &j1, &loopBB, 1);
      LLVMAddIncoming(st, &z32, &bail, 1);
      LLVMAddIncoming(st, &st1, &loopBB, 1);
      LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, j1, count, ""), loopBB, next);
      ends.push_back(st1), from.push_back(loopBB);
    }
    if (!why.empty()) return false;
    LLVMPositionBuilderAtEnd(b, next);
    LLVMValueRef mine = LLVMBuildPhi(b, x.i32, "");
    LLVMAddIncoming(mine, ends.data(), from.data(), static_cast<unsigned>(ends.size()));
    LLVMValueRef status = LLVMBuildOr(b, before, mine, ""), later = LLVMBuildAdd(b, first, x.ci64(W), ""),
                 zero64 = x.ci64(0), zero32 = x.ci32(0);
    LLVMAddIncoming(first, &zero64, &entry, 1);
    LLVMAddIncoming(first, &later, &next, 1);
    LLVMAddIncoming(before, &zero32, &entry, 1);
    LLVMAddIncoming(before, &status, &next, 1);
    LLVMValueRef latch = LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, later, to.instances, ""), group, done);
    if (skips) {  // LLVM moves nothing out of the loop: the addresses of columns that only skipped regions read would be made for every call
      std::array<LLVMMetadataRef, 1> off{LLVMMDStringInContext2(x.c, "llvm.licm.disable", 17)};
      std::array<LLVMMetadataRef, 2> loop{
          off[0], LLVMMDNodeInContext2(x.c, off.data(), 1)};  // a loop's node names itself first
      LLVMValueRef id = LLVMMetadataAsValue(x.c, LLVMMDNodeInContext2(x.c, loop.data(), 2));
      LLVMReplaceMDNodeOperandWith(id, 0, LLVMValueAsMetadata(id));
      LLVMSetMetadata(latch, LLVMGetMDKindIDInContext(x.c, "llvm.loop", 9), id);
    }
    prefetchColumns(x, V, {group, kernel, to.total, first, vmap.at(strideArg)});
    LLVMPositionBuilderAtEnd(b, done);
    LLVMValueRef r = LLVMBuildPhi(b, x.i32, "result");
    LLVMAddIncoming(r, &zero32, &entry, 1);
    LLVMAddIncoming(r, &status, &next, 1);
    LLVMBuildRet(b, r);
    return true;
  }
};

}  // namespace

bool vectorizeLaneKernel(Unit& x, LLVMValueRef lane, unsigned lanes, const LaneBatch& to, std::string& why) {
  Wfv w(x, lane, lanes);
  if (w.run(to)) return true;
  why = w.why.empty() ? "?" : w.why;
  return false;
}

}  // namespace vams::be
