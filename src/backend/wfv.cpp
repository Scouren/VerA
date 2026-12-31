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
//   * Where the lanes share a card (`--emit=core`, whole groups), what the card alone decides is no matter of lanes: a block
//     that all lanes run together keeps its branches and its loops, with numbers in place of vectors for what they share
//     (findTogether, runTogether). Masks begin at a branch that an instance decides and end where its ways meet again.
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
    findLoops(backEdges());
    // Every block of a loop is reached from its header only (reducible).
    for (const Loop& l : loops)
      for (uint32_t k = 0; k < n; ++k)
        if (l.in[k] && k != l.header)
          for (uint32_t p : pred[k])
            if (!l.in[p]) return refuse("a loop entered other than at its head");
    nestLoops();
    return true;
  }
  // To a block on the depth-first stack.
  std::vector<std::pair<uint32_t, uint32_t>> backEdges() const {
    std::vector<uint8_t> state(blocks.size(), 0);  // 0 new, 1 on the stack, 2 done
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
    return back;
  }
  // Natural loops, one per header.
  void findLoops(const std::vector<std::pair<uint32_t, uint32_t>>& back) {
    headerOf.assign(blocks.size(), -1);
    for (auto [u, h] : back) {
      if (headerOf[h] < 0) {
        headerOf[h] = static_cast<int>(loops.size());
        Loop l;
        l.header = h;
        l.in.assign(blocks.size(), 0);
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
  }
  void nestLoops() {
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
    innermost.assign(blocks.size(), -1);
    for (uint32_t k = 0; k < blocks.size(); ++k)
      for (size_t l = 0; l < loops.size(); ++l)
        if (loops[l].in[k] && (innermost[k] < 0 || size(loops[l]) < size(loops[static_cast<size_t>(innermost[k])])))
          innermost[k] = static_cast<int>(l);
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
    bool one = false;             // Uniform: a local variable of which the lanes have one (Piece)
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
        return s;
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
    if (LLVMIsAConstant(mask) && mask == LLVMConstAllOnes(maskTy)) {
      LLVMSetAlignment(LLVMBuildStore(b, v, at), 8);
      return;
    }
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
    if (LLVMValueRef v = sharedPhi(phi, k)) return v;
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

  // ---- what all lanes share ----
  // Values computed from the arguments alone (a card, a set-up cache), and the branches they decide; dominators of the blocks, and
  // of the graph turned round without its back edges.
  std::unordered_set<LLVMValueRef> shared;
  std::vector<uint32_t> idomOf,
      splitOf;  // splitOf: the block whose lanes are a block's, for all paths from there meet in it; or kNone32
  std::vector<uint8_t> together;  // per block: all lanes run it, or none (findTogether)
  std::vector<uint32_t> meetsIn;  // per block: the next block that all its ways come through; blocks.size(): the end
  bool isShared(LLVMValueRef v) const {
    return LLVMIsAConstant(v) || (LLVMIsAArgument(v) && v != laneArg) || shared.contains(v);
  }
  // As block k reads it: what a loop made whose lanes leave in different turns is each lane's own behind it.
  bool isSharedIn(LLVMValueRef v, uint32_t k) {
    if (!isShared(v)) return false;
    if (!LLVMIsAInstruction(v)) return true;
    for (int l = innermost[index[LLVMGetInstructionParent(v)]]; l >= 0; l = loops[static_cast<size_t>(l)].parent)
      if (const Loop& L = loops[static_cast<size_t>(l)]; !L.in[k] && !together[L.header]) return false;
    return true;
  }
  // A local array holds many variables: the elements that no address joins. One is `one` if it is written shared numbers alone, at
  // shared places, in blocks that the lanes run together: then they have one of it.
  struct Piece {
    LLVMValueRef array = nullptr;  // in F
    uint64_t first = 0, count = 0;
    bool one = true;
    LLVMValueRef mem = nullptr;  // in V, if it is one
  };
  std::vector<Piece> pieces;
  std::unordered_map<LLVMValueRef, uint32_t>
      pieceOf;  // of an address: an alloca of a single element, or its getelementptr
  // The elements that an index can be, [first, last]; false: any.
  static bool rangeOf(LLVMValueRef v, uint64_t& first, uint64_t& last, int depth = 0) {
    if (LLVMIsAConstantInt(v)) return first = last = LLVMConstIntGetZExtValue(v), true;
    if (!LLVMIsAInstruction(v) || depth > 4) return false;
    uint64_t a = 0, b = 0, c = 0, d = 0;
    switch (LLVMGetInstructionOpcode(v)) {
      case LLVMZExt: return rangeOf(LLVMGetOperand(v, 0), first, last, depth + 1);
      case LLVMAdd:
        if (!rangeOf(LLVMGetOperand(v, 0), a, b, depth + 1) || !rangeOf(LLVMGetOperand(v, 1), c, d, depth + 1) ||
            b > 1u << 30 || d > 1u << 30)
          return false;
        return first = a + c, last = b + d, true;
      case LLVMSelect: {  // i < n ? i : another
        LLVMValueRef is = LLVMGetOperand(v, 0), i = LLVMGetOperand(v, 1);
        if (!LLVMIsAInstruction(is) || LLVMGetInstructionOpcode(is) != LLVMICmp ||
            LLVMGetICmpPredicate(is) != LLVMIntULT || LLVMGetOperand(is, 0) != i ||
            !rangeOf(LLVMGetOperand(is, 1), a, b, depth + 1) || b == 0 ||
            !rangeOf(LLVMGetOperand(v, 2), c, d, depth + 1))
          return false;
        return first = 0, last = std::max(b - 1, d), true;
      }
      default: return false;
    }
  }
  void findPieces() {
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[0]); in; in = LLVMGetNextInstruction(in)) {
      if (LLVMGetInstructionOpcode(in) != LLVMAlloca) continue;
      const LLVMTypeRef type = LLVMGetAllocatedType(in);
      if (LLVMGetTypeKind(type) != LLVMArrayTypeKind) {
        pieceOf[in] = static_cast<uint32_t>(pieces.size()), pieces.push_back({in, 0, 1});
        continue;
      }
      const uint64_t n = LLVMGetArrayLength2(type);
      struct Use {
        LLVMValueRef address;
        uint64_t first, last;
      };
      std::vector<Use> uses;
      std::vector<uint8_t> joined(n + 1, 0);  // with the element before it
      bool known = true, direct = false;      // direct: its first element without a getelementptr
      for (LLVMUseRef u = LLVMGetFirstUse(in); u && known; u = LLVMGetNextUse(u)) {
        LLVMValueRef by = LLVMGetUser(u);
        const LLVMOpcode op = LLVMGetInstructionOpcode(by);
        if (op == LLVMLoad || (op == LLVMStore && LLVMGetOperand(by, 1) == in)) {
          direct = true;
          continue;
        }
        Use use{by, 0, n - 1};
        known = LLVMGetInstructionOpcode(by) == LLVMGetElementPtr && LLVMGetNumOperands(by) == 2 &&
                sameType(LLVMGetGEPSourceElementType(by), LLVMGetElementType(type));
        if (known && rangeOf(LLVMGetOperand(by, 1), use.first, use.last) && use.last >= n) known = false;
        for (uint64_t e = use.first + 1; known && e <= use.last; ++e) joined[e] = 1;
        uses.push_back(use);
      }
      if (!known) continue;  // (as a whole, a copy for each lane)
      std::vector<uint32_t> of(n);
      for (uint64_t e = 0; e < n; ++e) {
        if (!joined[e]) pieces.push_back({in, e, 0});
        ++pieces.back().count, of[e] = static_cast<uint32_t>(pieces.size() - 1);
      }
      for (const Use& use : uses) pieceOf[use.address] = of[use.first];
      if (direct) pieces[of[0]].one = false;
    }
  }
  // Whether address `p` is the same for all lanes, read in block `at`.
  bool isSharedPlace(LLVMValueRef p, uint32_t at) {
    const auto piece = pieceOf.find(p);
    if (piece == pieceOf.end()) return isSharedIn(p, at);
    return pieces[piece->second].one && (LLVMIsAAllocaInst(p) || isSharedIn(LLVMGetOperand(p, 1), at));
  }
  // Whether nobody reads what `store` puts into piece `which`: a variable that the source sets before it asks for it still gets
  // the value of the last point at first, which is each instance's own.
  bool isDead(LLVMValueRef store, uint32_t which) {
    if (pieces[which].count != 1) return false;
    std::vector<uint8_t> seen(blocks.size(), 0);
    std::vector<LLVMValueRef> work{LLVMGetNextInstruction(store)};
    while (!work.empty()) {
      LLVMValueRef in = work.back();
      work.pop_back();
      bool over = false;
      for (; !over && !LLVMIsATerminatorInst(in); in = LLVMGetNextInstruction(in)) {
        const LLVMOpcode op = LLVMGetInstructionOpcode(in);
        if (op != LLVMLoad && op != LLVMStore) continue;
        const auto piece = pieceOf.find(LLVMGetOperand(in, op == LLVMLoad ? 0 : 1));
        if (piece == pieceOf.end() || piece->second != which) continue;
        if (op == LLVMLoad) return false;
        over = true;
      }
      if (over) continue;
      for (uint32_t s : succ[index[LLVMGetInstructionParent(in)]])
        if (!seen[s]) seen[s] = 1, work.push_back(LLVMGetFirstInstruction(blocks[s]));
    }
    return true;
  }
  // Takes `one` from the pieces that are not; whether there was any.
  bool checkPieces() {
    bool changed = false;
    for (const auto& [address, which] : pieceOf) {
      if (!pieces[which].one) continue;
      for (LLVMUseRef u = LLVMGetFirstUse(address); u && pieces[which].one; u = LLVMGetNextUse(u)) {
        LLVMValueRef by = LLVMGetUser(u);
        const uint32_t at = index[LLVMGetInstructionParent(by)];
        const LLVMOpcode op = LLVMGetInstructionOpcode(by);
        if (op == LLVMLoad) continue;  // (a lane's own place in it: a gather from what all have)
        pieces[which].one = op == LLVMStore && LLVMGetOperand(by, 1) == address &&
                            ((together[at] && isSharedIn(LLVMGetOperand(by, 0), at) && isSharedPlace(address, at)) ||
                             isDead(by, which));
      }
      changed |= !pieces[which].one;
    }
    return changed;
  }
  // Whether instruction `in` of block `at` is shared if what `shared` has is.
  bool sharesValue(LLVMValueRef in, uint32_t at) {
    const LLVMOpcode op = LLVMGetInstructionOpcode(in);
    switch (op) {
      case LLVMLoad: {
        const LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(in));
        return (k == LLVMDoubleTypeKind || k == LLVMIntegerTypeKind) && isSharedPlace(LLVMGetOperand(in, 0), at);
      }
      case LLVMPHI: {
        const LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(in));
        if (k != LLVMDoubleTypeKind && k != LLVMIntegerTypeKind) return false;
        if (!together[at] && !sharedWays(in, at).condition) return false;
        for (unsigned i = 0, n = LLVMCountIncoming(in); i < n; ++i)
          if (!isSharedIn(LLVMGetIncomingValue(in, i), at)) return false;
        return true;
      }
      case LLVMCall: {
        LLVMValueRef callee = LLVMGetCalledValue(in);
        const LLVMTypeKind k = LLVMGetTypeKind(LLVMTypeOf(in));
        if (LLVMIsAFunction(callee)) {
          size_t len = 0;
          const char* nm = LLVMGetValueName2(callee, &len);
          const std::string_view name(nm, len);
          const auto begins = [&](std::string_view with) {
            return name.starts_with(with);
          };
          if (k == LLVMDoubleTypeKind
                  ? !begins("vera_gm_") && !begins("llvm.f") && !begins("llvm.sqrt") && !begins("llvm.copysign")
                  : k != LLVMIntegerTypeKind ||
                        (!begins("llvm.umin") && !begins("llvm.umax") && !begins("llvm.smin") && !begins("llvm.smax") &&
                         !begins("llvm.abs") && !begins("llvm.fptosi.sat")))
            return false;
        } else if (!LLVMIsAInlineAsm(callee) || k != LLVMIntegerTypeKind || LLVMGetNumArgOperands(in) != 1) {
          return false;  // (that is Unit::opaque)
        }
        for (unsigned i = 0, n = LLVMGetNumArgOperands(in); i < n; ++i)
          if (!isSharedIn(LLVMGetOperand(in, i), at)) return false;
        return true;
      }
      case LLVMFNeg:
      case LLVMAdd:
      case LLVMSub:
      case LLVMMul:
      case LLVMShl:
      case LLVMLShr:
      case LLVMAShr:
      case LLVMAnd:
      case LLVMOr:
      case LLVMXor:
      case LLVMFAdd:
      case LLVMFSub:
      case LLVMFMul:
      case LLVMFDiv:
      case LLVMICmp:
      case LLVMFCmp:
      case LLVMSelect:
      case LLVMTrunc:
      case LLVMZExt:
      case LLVMSExt:
      case LLVMFPToUI:
      case LLVMFPToSI:
      case LLVMUIToFP:
      case LLVMSIToFP:
      case LLVMBitCast:
      case LLVMGetElementPtr:
        for (int i = 0, n = LLVMGetNumOperands(in); i < n; ++i)
          if (!isSharedIn(LLVMGetOperand(in, static_cast<unsigned>(i)), at)) return false;
        return true;
      default: return false;
    }
  }
  static std::vector<uint32_t> dominatorsOf(const std::vector<std::vector<uint32_t>>& from,
                                            const std::vector<std::vector<uint32_t>>& to, uint32_t root) {
    std::vector<uint32_t> post, number(from.size(), kNone32), idom(from.size(), kNone32);
    std::vector<std::pair<uint32_t, uint32_t>> stack{{root, 0}};
    std::vector<uint8_t> seen(from.size(), 0);
    seen[root] = 1;
    while (!stack.empty()) {
      auto& [k, at] = stack.back();
      if (at < from[k].size()) {
        const uint32_t next = from[k][at++];
        if (!seen[next]) seen[next] = 1, stack.push_back({next, 0});
      } else {
        number[k] = static_cast<uint32_t>(post.size()), post.push_back(k), stack.pop_back();
      }
    }
    idom[root] = root;
    for (bool changed = true; changed;) {
      changed = false;
      for (size_t i = post.size() - 1; i-- > 0;) {
        const uint32_t k = post[i];
        uint32_t d = kNone32;
        for (uint32_t p : to[k]) {
          if (idom[p] == kNone32) continue;
          uint32_t a = d == kNone32 ? p : d, c = p;
          while (a != c)
            if (number[a] < number[c])
              a = idom[a];
            else
              c = idom[c];
          d = a;
        }
        if (d != idom[k]) idom[k] = d, changed = true;
      }
    }
    return idom;
  }
  // What the lanes share, and with `whole` groups which blocks they run together: at first everything and all; then goes what
  // hangs on something that is not shared, and the blocks between a branch that hangs on it and the one where its ways meet, until
  // nothing goes any more.
  void findTogether(bool whole) {
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    std::vector<std::vector<uint32_t>> down(n + 1), up(n + 1);  // block n: the end
    for (uint32_t k = 0; k < n; ++k) {
      for (uint32_t t : succ[k])  // (a lane that gives up goes on with the others: what it computes is not asked for)
        if (!givesUp(t)) down[k].push_back(t), up[t].push_back(k);
      if (succ[k].empty()) down[k].push_back(n), up[n].push_back(k);
    }
    meetsIn = dominatorsOf(up, down, n);
    together.assign(n, whole ? 1 : 0);
    std::vector<uint8_t> mixed(n, 0);  // lanes come to it by different ways: its phis are not shared
    std::vector<LLVMValueRef> all;
    std::vector<uint32_t> blockOf;
    shared.clear();
    for (uint32_t k = 0; k < n; ++k)
      for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in))
        if (!LLVMIsATerminatorInst(in)) all.push_back(in), blockOf.push_back(k), shared.insert(in);
    pieces.clear(), pieceOf.clear();
    if (whole) findPieces();
    for (bool changed = true; changed;) {
      changed = checkPieces();
      for (size_t i = 0; i < all.size(); ++i)
        if (shared.contains(all[i]) &&
            ((mixed[blockOf[i]] && LLVMIsAPHINode(all[i])) || !sharesValue(all[i], blockOf[i])))
          shared.erase(all[i]), changed = true;
      if (!whole) continue;
      for (uint32_t k = 0; k < n; ++k) {
        LLVMValueRef t = LLVMGetBasicBlockTerminator(blocks[k]);
        if (succ[k].size() != 2 || isSharedIn(LLVMGetCondition(t), k)) continue;
        const uint32_t to = meeting(k);
        const std::vector<uint8_t> between = waysTo(succ[k], to);
        for (uint32_t s = 0; s < n; ++s)
          if (between[s] && together[s]) together[s] = 0, changed = true;
        if (to == n || mixed[to]) continue;
        uint32_t edges = 0;
        for (uint32_t p : pred[to]) edges += between[p] || p == k;
        if (edges > 1) mixed[to] = 1, changed = true;
      }
    }
  }
  bool givesUp(uint32_t k) const {
    size_t n = 0;
    const char* name = succ[k].empty() ? LLVMGetValueName2(LLVMBasicBlockAsValue(blocks[k]), &n) : "";
    return std::string_view(name, n).starts_with(kRunawayBlock);
  }
  // The next block that all ways from `k` come through and that the lanes run together; blocks.size(): the end.
  uint32_t meeting(uint32_t k) const {
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    do k = meetsIn[k] == kNone32 ? n : meetsIn[k];
    while (k != n && !together[k]);
    return k;
  }
  // The blocks on the ways from `from` to `to`, without `to`.
  std::vector<uint8_t> waysTo(const std::vector<uint32_t>& from, uint32_t to) const {
    std::vector<uint8_t> in(blocks.size(), 0);
    std::vector<uint32_t> work = from;
    while (!work.empty()) {
      const uint32_t k = work.back();
      work.pop_back();
      if (k == to || in[k]) continue;
      in[k] = 1;
      work.insert(work.end(), succ[k].begin(), succ[k].end());
    }
    return in;
  }
  void findShared() {
    idomOf = dominatorsOf(succ, pred, 0);
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    std::vector<std::vector<uint32_t>> down(n + 1), up(n + 1);  // block n: the end, of a turn too
    for (uint32_t k = 0; k < n; ++k) {
      auto edgeTo = [&](uint32_t t) {
        down[k].push_back(t), up[t].push_back(k);
      };
      for (uint32_t t : succ[k]) edgeTo(isBack(k, t) ? n : t);
      if (succ[k].empty()) edgeTo(n);
    }
    const std::vector<uint32_t> after = dominatorsOf(up, down, n);  // the next block that all paths come through
    std::vector<uint32_t> left(n + 1, kNone32);                     // ... and how many of them there are up to the end
    left[n] = 0;
    std::vector<uint32_t> chain;
    for (uint32_t k = 0; k < n; ++k) {
      for (uint32_t p = k; p != kNone32 && left[p] == kNone32; p = after[p]) chain.push_back(p);
      for (; !chain.empty(); chain.pop_back())
        if (const uint32_t p = after[chain.back()]; p != kNone32) left[chain.back()] = left[p] + 1;
    }
    splitOf.assign(n, kNone32);
    for (uint32_t k = 1; k < n; ++k) {
      const uint32_t d = idomOf[k];
      if (headerOf[k] >= 0 || d == kNone32 || innermost[d] != innermost[k] || left[k] == kNone32) continue;
      uint32_t p = d;
      while (p != kNone32 && left[p] != kNone32 && left[p] > left[k]) p = after[p];
      if (p == k) splitOf[k] = d;
    }
  }
  bool dominates(uint32_t d, uint32_t k) const {
    while (k != d && k != 0 && idomOf[k] != kNone32) k = idomOf[k];
    return k == d;
  }
  // The condition of the branch at the end of `k`, if all lanes share it, else null.
  LLVMValueRef sharedCondition(uint32_t k) const {
    LLVMValueRef t = LLVMGetBasicBlockTerminator(blocks[k]);
    if (succ[k].size() != 2 || LLVMGetNumSuccessors(t) != 2) return nullptr;
    LLVMValueRef c = LLVMGetCondition(t);
    return isShared(c) && !LLVMIsAConstant(c) ? c : nullptr;
  }
  // A phi where the two sides of a shared branch meet: the condition, and what it takes if that is true or not. Null: another phi.
  struct Ways {
    LLVMValueRef condition = nullptr, yes = nullptr, no = nullptr;
  };
  Ways sharedWays(LLVMValueRef phi, uint32_t k) {
    const uint32_t d = splitOf[k];
    if (d == kNone32 || LLVMCountIncoming(phi) != 2) return {};
    LLVMValueRef c = sharedCondition(d);
    if (!c) return {};
    const uint32_t yes = index[LLVMGetSuccessor(LLVMGetBasicBlockTerminator(blocks[d]), 0)],
                   no = index[LLVMGetSuccessor(LLVMGetBasicBlockTerminator(blocks[d]), 1)];
    auto side = [&](uint32_t from) -> int {
      if (from == d) return yes == k ? 1 : no == k ? 0 : -1;
      if (yes != k && pred[yes].size() == 1 && dominates(yes, from)) return 1;
      if (no != k && pred[no].size() == 1 && dominates(no, from)) return 0;
      return -1;
    };
    const int a = side(index[LLVMGetIncomingBlock(phi, 0)]), e = side(index[LLVMGetIncomingBlock(phi, 1)]);
    if (a < 0 || e < 0 || a == e) return {};
    return {c, LLVMGetIncomingValue(phi, a ? 0 : 1), LLVMGetIncomingValue(phi, a ? 1 : 0)};
  }
  // ... in V: a value of all lanes or the other.
  LLVMValueRef sharedPhi(LLVMValueRef phi, uint32_t k) {
    const Ways w = sharedWays(phi, k);
    if (!w.condition) return nullptr;
    const bool one = shared.contains(phi);
    LLVMValueRef yes = one ? scalarOf(w.yes) : vec(w.yes), no = one ? scalarOf(w.no) : vec(w.no);
    return LLVMBuildSelect(b, scalarOf(w.condition), yes, no, "");
  }
  bool scalarInstruction(LLVMValueRef in) {
    const LLVMOpcode op = LLVMGetInstructionOpcode(in);
    if (op == LLVMGetElementPtr || op == LLVMLoad || op == LLVMPHI)
      return false;  // address(), loadVec(), sharedPhi() know them
    LLVMValueRef own = LLVMInstructionClone(in);
    for (int i = 0, n = LLVMGetNumOperands(in); i < n; ++i) {
      LLVMValueRef v = LLVMGetOperand(in, static_cast<unsigned>(i));
      if (LLVMIsAConstant(v) || LLVMIsAInlineAsm(v)) continue;
      LLVMValueRef to = scalarOf(v);
      if (!to) return refuse("a value used before it is computed");
      LLVMSetOperand(own, static_cast<unsigned>(i), to);
    }
    LLVMInsertIntoBuilder(b, own);
    vmap[in] = own, shapes[in] = Shape::Uniform;
    return true;
  }

  bool instruction(LLVMValueRef in, LLVMValueRef m) {
    LLVMOpcode op = LLVMGetInstructionOpcode(in);
    if (shared.contains(in) && scalarInstruction(in)) return true;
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
      case LLVMSRem: vmap[in] = integerBinary(in, op, m); return true;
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
      case LLVMBitCast: return cast(in, op);
      case LLVMGetElementPtr: return address(in);
      case LLVMLoad: return load(in, m);
      case LLVMStore: return store(in, m);
      case LLVMCall: return call(in, m);
      case LLVMPHI:
        vmap[in] = blendPhi(in, index[LLVMGetInstructionParent(in)]);
        if (shared.contains(in)) shapes[in] = Shape::Uniform;
        return true;
      default:
        return refuse("an instruction the vectoriser does not know (opcode " + std::to_string(static_cast<int>(op)) +
                      ")");
    }
  }

  LLVMValueRef integerBinary(LLVMValueRef in, LLVMOpcode op, LLVMValueRef m) {
    LLVMValueRef left = LLVMGetOperand(in, 0), right = LLVMGetOperand(in, 1);
    LLVMTypeRef ty = LLVMTypeOf(in);
    const Shape sl = shapeOf(left), sr = shapeOf(right);
    if (LLVMGetIntTypeWidth(ty) == 64 && sl != Shape::Vector && sr != Shape::Vector) {
      // Address arithmetic stays scalar: numbers all lanes share, and the lane's number plus such a one.
      Shape shape = Shape::Vector;
      if (sl == Shape::Uniform && sr == Shape::Uniform)
        shape = Shape::Uniform;
      else if ((op == LLVMAdd && sl != sr) || (op == LLVMSub && sl == Shape::Lane && sr == Shape::Uniform))
        shape = Shape::Lane;
      if (shape != Shape::Vector) {
        shapes[in] = shape;
        return LLVMBuildBinOp(b, op, scalarOf(left), scalarOf(right), "");
      }
    }
    LLVMValueRef l = vec(left), r = vec(right);
    if (op == LLVMUDiv || op == LLVMSDiv || op == LLVMURem || op == LLVMSRem)
      r = LLVMBuildSelect(b, m, r, splat(LLVMConstInt(ty, 1, 0)), "");  // no trap in a lane that does not divide
    return LLVMBuildBinOp(b, op, l, r, "");
  }

  bool cast(LLVMValueRef in, LLVMOpcode op) {
    LLVMValueRef of = LLVMGetOperand(in, 0);
    LLVMTypeRef ty = LLVMTypeOf(in);
    if (LLVMGetTypeKind(LLVMTypeOf(of)) == LLVMPointerTypeKind || LLVMGetTypeKind(ty) == LLVMPointerTypeKind)
      return refuse("a pointer cast");
    if ((op == LLVMZExt || op == LLVMSExt) && isInt(ty) && LLVMGetIntTypeWidth(ty) == 64 &&
        shapeOf(of) == Shape::Uniform) {
      shapes[in] = Shape::Uniform;
      vmap[in] = LLVMBuildCast(b, op, scalarOf(of), ty, "");
      return true;
    }
    vmap[in] = LLVMBuildCast(b, op, vec(of), vecTy(ty), "");
    return true;
  }

  bool sameType(LLVMTypeRef a, LLVMTypeRef c) const {
    if (LLVMGetTypeKind(a) != LLVMGetTypeKind(c)) return false;
    return !isInt(a) || LLVMGetIntTypeWidth(a) == LLVMGetIntTypeWidth(c);
  }

  // base + index: an address all lanes share, one of a column, or one per lane.
  bool address(LLVMValueRef in) {
    if (LLVMGetNumOperands(in) != 2) return refuse("an address of more than one index");
    LLVMValueRef base = LLVMGetOperand(in, 0), idx = LLVMGetOperand(in, 1);
    LLVMTypeRef elem = LLVMGetGEPSourceElementType(in);
    if (const auto known = pieceOf.find(in); known != pieceOf.end() && pieces[known->second].one) {
      const Piece& piece = pieces[known->second];
      const bool same = shapeOf(idx) == Shape::Uniform;
      LLVMValueRef i = same ? scalarOf(idx) : vec(idx), first1 = LLVMConstInt(LLVMTypeOf(idx), piece.first, 0);
      i = LLVMBuildSub(b, i, same ? first1 : splat(first1), "");
      Ptr p;
      p.elem = elem, p.kind = same ? Ptr::Uniform : Ptr::Gather, p.one = same;
      (same ? p.p : p.ptrs) = LLVMBuildGEP2(b, elem, piece.mem, &i, 1, "");
      ptrs[in] = p;
      return true;
    }
    const auto bp = ptrs.find(base);
    if (bp != ptrs.end() && bp->second.kind == Ptr::Private) return privateAddress(in, bp->second, idx, elem);
    if (bp != ptrs.end() && bp->second.kind != Ptr::Uniform) return refuse("an address computed from a lane's address");
    if (!LLVMIsAArgument(base) && bp == ptrs.end())
      return refuse("an address of something but the arguments and local variables");
    LLVMValueRef from = bp != ptrs.end() ? bp->second.p : vmap.at(base);
    const Shape s = shapeOf(idx);
    if (s == Shape::Lane && LLVMGetTypeKind(elem) != LLVMDoubleTypeKind)
      return refuse("a lane array of something but doubles");
    LLVMValueRef i = s == Shape::Vector ? vec(idx) : scalarOf(idx);
    Ptr p;
    p.elem = elem;
    p.kind = s == Shape::Uniform ? Ptr::Uniform : s == Shape::Lane ? Ptr::Lanes : Ptr::Gather;
    (s == Shape::Vector ? p.ptrs : p.p) = LLVMBuildGEP2(b, elem, from, &i, 1, "");
    ptrs[in] = p;
    return true;
  }
  // An element of a local array, of which every lane has a copy.
  bool privateAddress(LLVMValueRef in, const Ptr& base, LLVMValueRef idx, LLVMTypeRef elem) {
    if (!sameType(elem, base.elem)) return refuse("a local array read as another type");
    auto isVector = [](LLVMValueRef v) {
      return LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind;
    };
    LLVMValueRef add = shapeOf(idx) == Shape::Uniform ? scalarOf(idx) : vec(idx);
    Ptr p;
    p.elem = elem;
    p.kind = Ptr::Private;
    p.p = base.p;
    if (isVector(base.idx) || isVector(add))
      p.idx = LLVMBuildAdd(b, isVector(base.idx) ? base.idx : splat(base.idx), isVector(add) ? add : splat(add), "");
    else
      p.idx = LLVMBuildAdd(b, base.idx, add, "");
    if (isVector(p.idx)) {  // lanes at different elements
      p.kind = Ptr::Gather;
      p.ptrs = privatePtrs(privs.at(p.p), p.idx);
    }
    ptrs[in] = p;
    return true;
  }

  bool load(LLVMValueRef in, LLVMValueRef m) {
    LLVMValueRef at = LLVMGetOperand(in, 0);
    LLVMTypeRef ty = LLVMTypeOf(in);
    Ptr p;
    if (auto known = ptrs.find(at); known != ptrs.end())
      p = known->second;
    else if (LLVMIsAArgument(at))
      p.kind = Ptr::Uniform, p.p = vmap.at(at);
    else
      return refuse("a load from an unknown address");
    if (p.kind == Ptr::Private && !sameType(ty, privs.at(p.p).elem))
      return refuse("a local variable read as another type");
    if (LLVMGetTypeKind(ty) == LLVMPointerTypeKind) return refuse("a load of a pointer");
    p.elem = ty;
    vmap[in] = loadVec(p, m);
    if (p.kind == Ptr::Uniform) shapes[in] = Shape::Uniform;
    return true;
  }

  bool store(LLVMValueRef in, LLVMValueRef m) {
    LLVMValueRef val = LLVMGetOperand(in, 0);
    const auto known = ptrs.find(LLVMGetOperand(in, 1));
    if (known == ptrs.end()) return refuse("a store to an unknown address");
    Ptr p = known->second;
    if (p.kind == Ptr::Uniform && !p.one) return refuse("a store to memory the lanes share");
    p.elem = LLVMTypeOf(val);
    if (LLVMGetTypeKind(p.elem) == LLVMPointerTypeKind || LLVMGetTypeKind(p.elem) == LLVMStructTypeKind)
      return refuse("a store of a pointer or a string");
    if (p.one) {
      LLVMValueRef v = scalarOf(val);
      if (!v || LLVMGetTypeKind(LLVMTypeOf(v)) == LLVMVectorTypeKind) return true;  // (isDead: nobody reads it)
      LLVMSetAlignment(LLVMBuildStore(b, v, p.p), 1);
      return true;
    }
    storeVec(p, vec(val), m);
    return true;
  }

  bool call(LLVMValueRef in, LLVMValueRef m) {
    LLVMValueRef callee = LLVMGetCalledValue(in);
    if (LLVMIsAInlineAsm(callee) && LLVMGetNumArgOperands(in) == 1 && isInt(LLVMTypeOf(in))) {  // Unit::opaque
      LLVMValueRef of = LLVMGetArgOperand(in, 0), v = vec(of), r = LLVMGetPoison(LLVMTypeOf(v));
      LLVMTypeRef arg = LLVMTypeOf(of), type = LLVMFunctionType(LLVMTypeOf(in), &arg, 1, 0);
      for (unsigned j = 0; j < W; ++j) {
        LLVMValueRef one = LLVMBuildExtractElement(b, v, x.ci32(j), "");
        r = LLVMBuildInsertElement(b, r, LLVMBuildCall2(b, type, callee, &one, 1, ""), x.ci32(j), "");
      }
      vmap[in] = r;
      return true;
    }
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
    // power, VerA's own helpers: every lane computes what the scalar kernel computes.
    bool pure = name == "vams_dev_pow_int32" || name.starts_with("vera_") || !name.starts_with("vams");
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
    if (const uint32_t d = splitOf[k]; d != kNone32) return mask[d];
    LLVMValueRef m = nullptr;
    for (uint32_t p : pred[k]) {
      if (isBack(p, k)) continue;
      auto e = edge.find({p, k});
      if (e != edge.end()) m = orM(m, e->second);
    }
    return m ? m : zeroMask();
  }

  // Between two blocks that the lanes run together: the blocks that a region is made of alone, and the one with the branch before
  // them, if it is among them (it has been written).
  const std::vector<uint8_t>* scope = nullptr;
  uint32_t scopeFrom = kNone32;
  bool inRegion(uint32_t k, int region) const { return (!scope || (*scope)[k]) && inLoop(k, region); }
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
      if (!inRegion(k, region)) continue;
      auto u = unitOf(k);
      if (u.second == kNone32) continue;
      if (!id.count(u)) id[u] = static_cast<uint32_t>(units.size()), units.push_back(u);
    }
    std::vector<std::vector<uint32_t>> next(units.size());
    std::vector<uint32_t> indeg(units.size(), 0);
    for (uint32_t k = 0; k < n; ++k) {
      if (!inRegion(k, region)) continue;
      auto from = id.find(unitOf(k));
      if (from == id.end()) continue;
      for (uint32_t s : succ[k]) {
        if (!inRegion(s, region) || (region >= 0 && s == loops[static_cast<size_t>(region)].header)) continue;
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
  static constexpr uint64_t kNoGuard = ~uint64_t(0), kSkipCost = 50,
                            kSharedCost = 1;  // (a branch of the card is the same at every call)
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
      if (idom[u] != kNone32 && edges[u] == 1 && succ[only[u]].size() == 2 &&
          total[u] >= (sharedCondition(only[u]) ? kSharedCost : kSkipCost))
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
    LLVMValueRef any = nullptr;
    uint32_t before = kNone32;
    for (uint32_t p : pred[h])
      if (!isBack(p, h)) before = p;
    LLVMValueRef c = sharedCondition(before);
    if (c && splitOf[h] == kNone32) {  // all lanes there take it, or none
      any = scalarOf(c);
      if (index[LLVMGetSuccessor(LLVMGetBasicBlockTerminator(blocks[before]), 0)] != h) any = LLVMBuildNot(b, any, "");
      edge[{before, h}] = mask[before];
    } else {
      any = anyLane(entryMask(h));
    }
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
      if (!isLoop && (which == scopeFrom || (r >= 0 ? which == loops[static_cast<size_t>(r)].header : which == 0)))
        continue;  // emitted by loop(), run(), runTogether()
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

  // A counter that every lane starts at one value and steps by a constant is one number for all the lanes still in.
  bool isCounter(LLVMValueRef phi, const Loop& L) {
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
  }
  // A phi of the loop's head.
  struct HeadPhi {
    LLVMValueRef of;
    bool counter;                     // one number for all lanes
    LLVMValueRef outside, phi, back;  // what it takes from outside; the vector's phi; what a turn hands to the next
  };
  // What a head's phi takes from outside the loop, or from its turns.
  LLVMValueRef incoming(const HeadPhi& p, const Loop& L, bool inside) {
    LLVMValueRef r = nullptr;
    for (unsigned i = 0, c = LLVMCountIncoming(p.of); i < c; ++i) {
      const uint32_t from = index[LLVMGetIncomingBlock(p.of, i)];
      if ((L.in[from] != 0) != inside) continue;
      LLVMValueRef v = LLVMGetIncomingValue(p.of, i);
      if (p.counter) {
        r = inside ? scalarOf(v) : v;
        continue;
      }
      v = vec(v);
      auto e = edge.find({from, L.header});
      r = !r ? v : e != edge.end() ? LLVMBuildSelect(b, e->second, v, r, "") : r;
    }
    return r || inside ? r : LLVMGetPoison(vecTy(LLVMTypeOf(p.of)));
  }
  // Something that lanes take with them when they leave: which of them left by one edge, or a value used outside.
  struct Leaving {
    std::pair<uint32_t, uint32_t> exit = {};
    LLVMValueRef value = nullptr, phi = nullptr, next = nullptr;
  };
  std::vector<Leaving> exitsOf(const Loop& L) const {
    std::vector<Leaving> exits;
    for (uint32_t k = 0; k < blocks.size(); ++k)
      if (L.in[k])
        for (uint32_t s : succ[k])
          if (!L.in[s]) exits.push_back({.exit = {k, s}});
    return exits;
  }
  bool usedOutside(LLVMValueRef in, const Loop& L) {
    for (LLVMUseRef u = LLVMGetFirstUse(in); u; u = LLVMGetNextUse(u)) {
      LLVMValueRef user = LLVMGetUser(u);
      if (LLVMIsAInstruction(user) && !L.in[index[LLVMGetInstructionParent(user)]]) return true;
    }
    return false;
  }
  std::vector<Leaving> valuesOut(const Loop& L) {
    std::vector<Leaving> out;
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      if (!L.in[k]) continue;
      for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]); in; in = LLVMGetNextInstruction(in)) {
        const LLVMTypeKind tk = LLVMGetTypeKind(LLVMTypeOf(in));
        if (tk == LLVMVoidTypeKind || tk == LLVMPointerTypeKind || LLVMGetInstructionOpcode(in) == LLVMAlloca) continue;
        if (usedOutside(in, L)) out.push_back({.value = in});
      }
    }
    return out;
  }
  static void twoWays(LLVMValueRef phi, LLVMValueRef first, LLVMBasicBlockRef pre, LLVMValueRef again,
                      LLVMBasicBlockRef end) {
    LLVMAddIncoming(phi, &first, &pre, 1);
    LLVMAddIncoming(phi, &again, &end, 1);
  }

  // Turns until every lane has left; a lane that has keeps what it left with.
  bool loop(uint32_t li) {
    const Loop& L = loops[li];
    const uint32_t h = L.header;
    LLVMValueRef enter = entryMask(h);
    std::vector<HeadPhi> phis;
    for (LLVMValueRef in = LLVMGetFirstInstruction(blocks[h]); in && LLVMGetInstructionOpcode(in) == LLVMPHI;
         in = LLVMGetNextInstruction(in))
      phis.push_back({in, isCounter(in, L), nullptr, nullptr, nullptr});
    for (HeadPhi& p : phis) p.outside = incoming(p, L, false);
    std::vector<Leaving> exits = exitsOf(L), values = valuesOut(L);

    LLVMBasicBlockRef pre = LLVMGetInsertBlock(b), headBB = newBlock("loop"), after = newBlock("after");
    LLVMBuildBr(b, headBB);
    LLVMPositionBuilderAtEnd(b, headBB);
    LLVMValueRef lanes = LLVMBuildPhi(b, maskTy, "lanes");
    for (HeadPhi& p : phis) {
      const LLVMTypeRef ty = LLVMTypeOf(p.of);
      vmap[p.of] = p.phi = LLVMBuildPhi(b, p.counter ? ty : vecTy(ty), "");
      if (p.counter) shapes[p.of] = Shape::Uniform;
    }
    for (Leaving& e : exits) e.phi = LLVMBuildPhi(b, maskTy, "exit");
    for (Leaving& v : values) v.phi = LLVMBuildPhi(b, vecTy(LLVMTypeOf(v.value)), "out");
    mask[h] = lanes;
    if (!block(h)) return false;
    if (!region(static_cast<int>(li))) return false;

    // The end of a turn: who goes round again, who left and with what.
    LLVMValueRef again = nullptr, leaving = nullptr;
    for (uint32_t l : L.latches) again = orM(again, edge.at({l, h}));
    for (HeadPhi& p : phis) p.back = incoming(p, L, true);
    for (Leaving& e : exits) {
      LLVMValueRef now = edge.count(e.exit) ? edge.at(e.exit) : zeroMask();
      leaving = orM(leaving, now);
      e.next = LLVMBuildOr(b, e.phi, now, "");
    }
    if (!leaving) leaving = zeroMask();
    for (Leaving& v : values) v.next = LLVMBuildSelect(b, leaving, vec(v.value), v.phi, "");
    LLVMBasicBlockRef end = LLVMGetInsertBlock(b);
    LLVMBuildCondBr(b, anyLane(again), headBB, after);

    twoWays(lanes, enter, pre, again, end);
    for (const HeadPhi& p : phis) twoWays(p.phi, p.outside, pre, p.back, end);
    for (const Leaving& e : exits) twoWays(e.phi, zeroMask(), pre, e.next, end);
    for (const Leaving& v : values) twoWays(v.phi, LLVMGetPoison(vecTy(LLVMTypeOf(v.value))), pre, v.next, end);
    LLVMPositionBuilderAtEnd(b, after);
    for (const Leaving& e : exits) edge[e.exit] = e.next;
    for (const Leaving& v : values) vmap[v.value] = v.next, shapes.erase(v.value);
    return true;
  }

  // The body of `into`: a loop over the groups. Its last block goes round again, so LLVM does not take it for the end of
  // the function, where it would move everything that is used there alone (InstCombine's sinking: the derivatives of a
  // straight-line model, all of them alive at once).
  bool run(const LaneBatch& to) {
    if (!graph()) return false;
    const unsigned np = LLVMCountParams(F);
    if (np < 2) return refuse("a lane kernel without lane and stride");
    laneArg = LLVMGetParam(F, np - 2);
    if (headerOf[0] >= 0) return refuse("a loop at the entry");
    findShared();
    findTogether(!to.total);
    if (!to.total) {
      const std::vector<Loop> asTheyAre = loops;
      const std::vector<int> around = innermost;
      if (!findStretches()) loops = asTheyAre, innermost = around, stretches.clear(), findTogether(false);
    }
    V = to.fn;
    laneArg = LLVMGetParam(F, np - 2);
    strideArg = LLVMGetParam(F, np - 1);
    for (unsigned i = 0; i < np; ++i) vmap[LLVMGetParam(F, i)] = to.arguments[i];
    LLVMBasicBlockRef entry = newBlock("entry");
    bail = newBlock("bail");
    LLVMPositionBuilderAtEnd(b, entry);
    if (!allocas()) return false;
    result = LLVMBuildAlloca(b, vecTy(x.i32), "statuses");
    LLVMBasicBlockRef group = newBlock("group"), kernel = newBlock("kernel"), next = newBlock("next"),
                      done = newBlock("done");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, to.instances, x.ci64(0), ""), done, group);
    LLVMPositionBuilderAtEnd(b, group);
    first = LLVMBuildPhi(b, x.i64, "i");
    LLVMValueRef before = LLVMBuildPhi(b, x.i32, "status");
    vmap[laneArg] = first;
    LLVMPositionBuilderAtEnd(b, kernel);
    std::vector<LLVMValueRef> ends;  // the statuses that come to `next`, and from where
    std::vector<LLVMBasicBlockRef> from;
    if (!lanesOfGroup(to, ends, from)) return false;
    LLVMBuildBr(b, next);
    lanesOneByOne(next, ends, from);
    if (!why.empty()) return false;

    LLVMPositionBuilderAtEnd(b, next);
    LLVMValueRef mine = LLVMBuildPhi(b, x.i32, "");
    LLVMAddIncoming(mine, ends.data(), from.data(), static_cast<unsigned>(ends.size()));
    LLVMValueRef status = LLVMBuildOr(b, before, mine, ""), later = LLVMBuildAdd(b, first, x.ci64(W), "");
    twoWays(first, x.ci64(0), entry, later, next);
    twoWays(before, x.ci32(0), entry, status, next);
    LLVMValueRef latch = LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, later, to.instances, ""), group, done);
    if (skips) keepInLoop(latch);
    if (to.total)
      prefetchColumns(x, V, {group, kernel, to.total, first, vmap.at(strideArg)});
    else
      LLVMPositionBuilderAtEnd(b, group), LLVMBuildBr(b, kernel);
    LLVMPositionBuilderAtEnd(b, done);
    LLVMValueRef r = LLVMBuildPhi(b, x.i32, "result");
    twoWays(r, x.ci32(0), entry, status, next);
    LLVMBuildRet(b, r);
    return true;
  }

  // Local variables: W copies of each.
  bool allocas() {
    for (LLVMBasicBlockRef bb : blocks)
      for (LLVMValueRef in = LLVMGetFirstInstruction(bb); in; in = LLVMGetNextInstruction(in)) {
        if (LLVMGetInstructionOpcode(in) != LLVMAlloca) continue;
        if (bb != blocks[0]) return refuse("a local variable outside the entry block");
        LLVMTypeRef t = LLVMGetAllocatedType(in);
        Priv pv{t, 1, nullptr};
        if (LLVMGetTypeKind(t) == LLVMArrayTypeKind) pv.elem = LLVMGetElementType(t), pv.count = LLVMGetArrayLength2(t);
        const LLVMTypeKind ek = LLVMGetTypeKind(pv.elem);
        if (ek != LLVMDoubleTypeKind && ek != LLVMIntegerTypeKind) return refuse("a local variable of another type");
        bool own = true;  // some of it is each lane's
        for (Piece& piece : pieces) {
          if (piece.array != in) continue;
          if (piece.count == pv.count) own = !piece.one;
          if (piece.one) piece.mem = LLVMBuildAlloca(b, LLVMArrayType2(pv.elem, piece.count), "");
          if (piece.one && LLVMGetTypeKind(t) != LLVMArrayTypeKind) {
            Ptr p;
            p.p = piece.mem, p.elem = pv.elem, p.one = true;
            ptrs[in] = p;
          }
        }
        if (!own && ptrs.contains(in)) continue;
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
    return true;
  }

  // ---- blocks that the lanes run together ---------------------------------------------------------------------------
  // What stands between block `from` and `to`, the next that they run together: under masks.
  struct Stretch {
    uint32_t from = 0, to = 0;
    std::vector<uint8_t> in;
    int loop = -1;       // the innermost one around it
    bool split = false;  // `from` ends with a branch that each lane decides for itself; else the lanes go in together
  };
  std::map<std::pair<uint32_t, uint32_t>, Stretch>
      stretches;  // by `from`, and by the first block where they go in together

  // False: one is entered from two sides, or crosses the edge of a loop.
  bool findStretches() {
    if (!together[0]) return false;
    // A block that gives up is no part of the loop it leaves; it is one of what the lanes run together around that.
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      if (!givesUp(k) || together[k] || pred[k].empty()) continue;
      int l = innermost[pred[k][0]];
      while (l >= 0 && !together[loops[static_cast<size_t>(l)].header]) l = loops[static_cast<size_t>(l)].parent;
      innermost[k] = l;
      for (; l >= 0; l = loops[static_cast<size_t>(l)].parent) loops[static_cast<size_t>(l)].in[k] = 1;
    }
    for (uint32_t k = 0; k < blocks.size(); ++k) {
      if (!together[k]) continue;
      const bool split =
          succ[k].size() == 2 && !isSharedIn(LLVMGetCondition(LLVMGetBasicBlockTerminator(blocks[k])), k);
      for (uint32_t s : succ[k]) {
        if (!split && together[s]) continue;
        Stretch w;
        w.from = k, w.split = split;
        w.to = meeting(split ? k : s);
        w.in = split ? waysTo(succ[k], w.to) : waysTo({s}, w.to);
        w.loop = split              ? innermost[k]
                 : headerOf[s] >= 0 ? loops[static_cast<size_t>(headerOf[s])].parent
                                    : innermost[s];
        for (uint32_t i = 0; i < blocks.size(); ++i) {
          if (!w.in[i]) continue;
          if (together[i] || !inLoop(i, w.loop)) return false;
          for (uint32_t p : pred[i])
            if (!w.in[p] && p != k) return false;
        }
        stretches.emplace(std::pair(k, split ? kNone32 : s), std::move(w));
        if (split) break;
      }
    }
    return true;
  }

  // Block k, and what stands between it and the next that the lanes run together.
  struct Coming {
    LLVMValueRef phi, value;
    LLVMBasicBlockRef from;
  };
  std::vector<LLVMBasicBlockRef> own;    // per block that they run together: its first one in V
  std::vector<LLVMBasicBlockRef> ended;  // ... and its last one
  std::vector<Coming> coming;            // by the ways through a stretch, blended
  LLVMBasicBlockRef finish = nullptr;
  LLVMBasicBlockRef blockAt(uint32_t k) { return k == blocks.size() ? finish : own[k]; }

  bool through(const Stretch& w) {
    std::vector<uint8_t> in = w.in;
    if (w.split) in[w.from] = 1;
    scope = &in, scopeFrom = w.split ? w.from : kNone32;
    const bool fine = region(w.loop);
    scope = nullptr, scopeFrom = kNone32;
    if (!fine) return false;
    if (w.to != blocks.size())
      for (LLVMValueRef phi = LLVMGetFirstInstruction(blocks[w.to]); LLVMIsAPHINode(phi);
           phi = LLVMGetNextInstruction(phi)) {
        LLVMValueRef r = nullptr;
        for (unsigned i = 0, n = LLVMCountIncoming(phi); i < n; ++i) {
          const uint32_t from = index[LLVMGetIncomingBlock(phi, i)];
          if (!in[from]) continue;
          LLVMValueRef v = LLVMGetIncomingValue(phi, i);
          v = shared.contains(phi) ? scalarOf(v) : vec(v);
          const auto e = edge.find({from, w.to});
          r = !r ? v : e != edge.end() ? LLVMBuildSelect(b, e->second, v, r, "") : r;
        }
        if (r) coming.push_back({phi, r, LLVMGetInsertBlock(b)});
      }
    LLVMBuildBr(b, blockAt(w.to));
    return true;
  }

  bool oneTogether(uint32_t k) {
    LLVMPositionBuilderAtEnd(b, own[k]);
    mask[k] = LLVMConstAllOnes(maskTy);
    LLVMValueRef in = LLVMGetFirstInstruction(blocks[k]);
    for (; LLVMIsAPHINode(in); in = LLVMGetNextInstruction(in)) {
      const bool one = shared.contains(in);
      vmap[in] = LLVMBuildPhi(b, one ? LLVMTypeOf(in) : vecTy(LLVMTypeOf(in)), "");
      if (one) shapes[in] = Shape::Uniform;
    }
    for (; !LLVMIsATerminatorInst(in); in = LLVMGetNextInstruction(in))
      if (!instruction(in, mask[k])) return false;
    ended[k] = LLVMGetInsertBlock(b);
    if (LLVMGetInstructionOpcode(in) == LLVMUnreachable) return LLVMBuildBr(b, bail), true;
    if (LLVMGetInstructionOpcode(in) == LLVMRet) {
      LLVMBuildStore(b, vec(LLVMGetOperand(in, 0)), result);
      LLVMBuildBr(b, finish);
      return true;
    }
    if (const auto w = stretches.find({k, kNone32}); w != stretches.end()) {
      LLVMValueRef c = vec(LLVMGetCondition(in));
      edge[{k, index[LLVMGetSuccessor(in, 0)]}] = c;
      edge[{k, index[LLVMGetSuccessor(in, 1)]}] = LLVMBuildNot(b, c, "");
      return through(w->second);
    }
    std::vector<std::pair<LLVMBasicBlockRef, const Stretch*>> into;
    const auto target = [&](uint32_t s) {
      const auto w = stretches.find({k, s});
      if (w == stretches.end()) return own[s];
      into.emplace_back(newBlock("lanes"), &w->second);
      edge[{k, s}] = mask[k];
      return into.back().first;
    };
    if (succ[k].size() == 1) {
      LLVMBuildBr(b, target(succ[k][0]));
    } else {
      LLVMBasicBlockRef yes = target(index[LLVMGetSuccessor(in, 0)]), no = target(index[LLVMGetSuccessor(in, 1)]);
      LLVMBuildCondBr(b, scalarOf(LLVMGetCondition(in)), yes, no);
    }
    for (const auto& [at, w] : into) {
      LLVMPositionBuilderAtEnd(b, at);
      if (!through(*w)) return false;
    }
    return true;
  }

  // The function with the lanes together: its blocks in an order where what dominates comes first.
  bool runTogether() {
    const uint32_t n = static_cast<uint32_t>(blocks.size());
    own.assign(n, nullptr), ended.assign(n, nullptr);
    finish = newBlock("finish");
    std::vector<uint32_t> post;
    std::vector<uint8_t> seen(n, 0);
    std::vector<std::pair<uint32_t, uint32_t>> stack{{0, 0}};
    seen[0] = 1;
    while (!stack.empty()) {
      auto& [k, at] = stack.back();
      if (at < succ[k].size()) {
        const uint32_t s = succ[k][at++];
        if (!seen[s]) seen[s] = 1, stack.push_back({s, 0});
      } else {
        post.push_back(k), stack.pop_back();
      }
    }
    std::ranges::reverse(post);
    for (uint32_t k : post)
      if (together[k]) own[k] = newBlock("all");
    LLVMBuildBr(b, own[0]);
    for (uint32_t k : post)
      if (together[k] && !oneTogether(k)) return false;
    // What the phis take from blocks that the lanes run together, too: there now, also from behind.
    for (uint32_t k : post) {
      if (!together[k]) continue;
      for (LLVMValueRef phi = LLVMGetFirstInstruction(blocks[k]); LLVMIsAPHINode(phi);
           phi = LLVMGetNextInstruction(phi)) {
        std::unordered_set<uint32_t> done;
        for (unsigned i = 0, m = LLVMCountIncoming(phi); i < m; ++i) {
          const uint32_t from = index[LLVMGetIncomingBlock(phi, i)];
          if (!together[from] || stretches.contains({from, kNone32}) || !done.insert(from).second) continue;
          LLVMValueRef v = LLVMGetIncomingValue(phi, i);
          LLVMPositionBuilderBefore(b, LLVMGetBasicBlockTerminator(ended[from]));
          v = shared.contains(phi) ? scalarOf(v) : vec(v);
          if (!v) return refuse("a value used before it is computed");
          LLVMAddIncoming(vmap.at(phi), &v, &ended[from], 1);
        }
      }
    }
    for (Coming& c : coming) LLVMAddIncoming(vmap.at(c.phi), &c.value, &c.from, 1);
    LLVMPositionBuilderAtEnd(b, finish);
    return why.empty();
  }

  // The body once, for the instances first ... first + count.
  bool lanesOfGroup(const LaneBatch& to, std::vector<LLVMValueRef>& ends, std::vector<LLVMBasicBlockRef>& from) {
    const LLVMTypeRef statuses = vecTy(x.i32);
    LLVMValueRef left = LLVMBuildSub(b, to.instances, first, "");
    count = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntULT, left, x.ci64(W), ""), left, x.ci64(W), "");
    LLVMBuildStore(b, LLVMConstNull(statuses), result);
    // The lanes of instances. Without a loop every lane runs, the padding too (the batch's contract:
    // it holds finite numbers, and its results are ignored), so that no store has to keep what a lane
    // had; a loop could keep the padding busy for long.
    LLVMValueRef valid = LLVMBuildICmp(b, LLVMIntULT, laneIds(x.i64), splat(count), "");
    mask.assign(blocks.size(), nullptr);
    mask[0] = loops.empty() || !to.total ? LLVMConstAllOnes(LLVMTypeOf(valid)) : valid;
    // (the order puts the entry block first: no edge goes into it)
    if (together[0] ? !runTogether() : !block(0) || !region(-1)) return false;
    LLVMValueRef own = LLVMBuildSelect(b, valid, LLVMBuildLoad2(b, statuses, result, ""), LLVMConstNull(statuses), "");
    ends.push_back(intrinsic("llvm.vector.reduce.or", {statuses}, {own}, x.i32));
    from.push_back(LLVMGetInsertBlock(b));
    return true;
  }

  // `bail`: every lane through the scalar kernel, if anything goes there.
  void lanesOneByOne(LLVMBasicBlockRef next, std::vector<LLVMValueRef>& ends, std::vector<LLVMBasicBlockRef>& from) {
    if (!LLVMGetFirstUse(LLVMBasicBlockAsValue(bail))) return LLVMDeleteBasicBlock(bail);
    LLVMPositionBuilderAtEnd(b, bail);
    LLVMBasicBlockRef one = newBlock("one");
    LLVMBuildBr(b, one);  // (a group has an instance)
    LLVMPositionBuilderAtEnd(b, one);
    LLVMValueRef j = LLVMBuildPhi(b, x.i64, "j"), st = LLVMBuildPhi(b, x.i32, "st");
    const unsigned np = LLVMCountParams(F);
    std::vector<LLVMValueRef> args;
    for (unsigned i = 0; i < np; ++i)
      args.push_back(i == np - 2 ? LLVMBuildAdd(b, first, j, "") : vmap.at(LLVMGetParam(F, i)));
    LLVMValueRef own = LLVMBuildCall2(b, LLVMGlobalGetValueType(F), F, args.data(), np, "");
    LLVMValueRef j1 = LLVMBuildAdd(b, j, x.ci64(1), ""), st1 = LLVMBuildOr(b, st, own, "");
    twoWays(j, x.ci64(0), bail, j1, one);
    twoWays(st, x.ci32(0), bail, st1, one);
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntULT, j1, count, ""), one, next);
    ends.push_back(st1), from.push_back(one);
  }

  // LLVM moves nothing out of the loop over the groups: the addresses of columns that only skipped regions read would be
  // made for every call.
  void keepInLoop(LLVMValueRef latch) {
    LLVMMetadataRef off = LLVMMDStringInContext2(x.c, "llvm.licm.disable", 17);
    std::array<LLVMMetadataRef, 2> loop{off, LLVMMDNodeInContext2(x.c, &off, 1)};  // a loop's node names itself first
    LLVMValueRef id = LLVMMetadataAsValue(x.c, LLVMMDNodeInContext2(x.c, loop.data(), 2));
    LLVMReplaceMDNodeOperandWith(id, 0, LLVMValueAsMetadata(id));
    LLVMSetMetadata(latch, LLVMGetMDKindIDInContext(x.c, "llvm.loop", 9), id);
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
