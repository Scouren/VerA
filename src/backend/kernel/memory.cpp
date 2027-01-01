// Memory of a kernel: the contract's arrays (of one instance, or a struct of arrays), locals, buffers of call sites.
#include <algorithm>
#include <utility>
#include <vector>

#include "emitter.h"

namespace vams::be {

// ---- memory -----------------------------------------------------------------------------------
LLVMValueRef KernelEmitter::at(LLVMValueRef base, uint64_t element) {
  if (auto o = local_.find(base); o != local_.end() && o->second.at(element)) return o->second[element];
  return address(base, element);
}

LLVMValueRef KernelEmitter::address(LLVMValueRef base, uint64_t element) {
  if (element == 0 && !soa(base)) return base;  // `gep base, 0` is base
  LLVMValueRef index = x.ci64(element);
  if (soa(base)) index = LLVMBuildAdd(b, LLVMBuildMul(b, index, stride_, ""), lane_, "");
  return LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
}

// In a lane kernel: one of the contract's arrays (a struct of arrays). The elements that --emit=core evaluates side by side have one card.
bool KernelEmitter::soa(LLVMValueRef base) const {
  if (x.core && dense_ && (base == P || base == cache)) return false;
  return lanes_ && base &&
         (base == X || base == P || base == RES || base == CHG || base == JR || base == JQ || base == prev ||
          base == next || base == cache);
}

LLVMValueRef KernelEmitter::element(LLVMValueRef base, uint64_t first, LLVMValueRef k) {
  LLVMValueRef index = LLVMBuildAdd(b, x.ci64(first), k, "");
  if (soa(base)) index = LLVMBuildAdd(b, LLVMBuildMul(b, index, stride_, ""), lane_, "");
  return LLVMBuildGEP2(b, x.f64, base, &index, 1, "");
}

LLVMValueRef KernelEmitter::aligned(LLVMValueRef access) {
  LLVMSetAlignment(access, 8);
  return access;
}

void KernelEmitter::store(LLVMValueRef v, LLVMValueRef ptr) {
  LLVMSetAlignment(LLVMBuildStore(b, v, ptr), LLVMTypeOf(v) == x.i32 ? 4 : 8);
}

void KernelEmitter::copy(LLVMValueRef to, uint64_t toAt, LLVMValueRef from, uint64_t fromAt, uint64_t count) {
  if (x.core && dense_)  // no loop: what LLVM sees element by element it keeps in registers
    for (uint64_t k = 0; k < count; ++k) store(loadAt(from, fromAt + k), at(to, toAt + k));
  else if (count != 0 && (soa(to) || soa(from)))
    elements(count, [&](LLVMValueRef k) { store(load(element(from, fromAt, k)), element(to, toAt, k)); });
  else if (count != 0)
    LLVMBuildMemCpy(b, at(to, toAt), 8, at(from, fromAt), 8, x.ci64(8 * count));
}

void KernelEmitter::clear(LLVMValueRef base, uint64_t first, uint64_t count) {
  if (local_.contains(base) || (x.core && dense_)) {
    for (uint64_t k = first; k < first + count; ++k) store(zero, at(base, k));
    return;
  }
  if (count != 0 && soa(base))
    elements(count, [&](LLVMValueRef k) { store(zero, element(base, first, k)); });
  else if (count != 0)
    LLVMBuildMemSet(b, at(base, first), LLVMConstInt(x.i8, 0, 0), x.ci64(8 * count), 8);
}

LLVMValueRef KernelEmitter::buffer(Buf kind, LLVMTypeRef elem, uint64_t count, const char* name) {
  if (!unwieldy(m)) return entryAlloca(LLVMArrayType2(elem, count), name);
  if (!shared_[kind]) {
    uint64_t most = 2;
    for (const ir::Inst& in : body.insts) {
      AOp op = static_cast<AOp>(in.op);
      if (op != AOp::CallOp && op != AOp::CallN && op != AOp::SysTask) continue;
      uint64_t k = 0;
      for (uint32_t c = in.b; c != kNone32 && c < body.insts.size(); c = body.insts[c].b) ++k;
      most = std::max(most, k);
    }
    shared_[kind] = entryAlloca(LLVMArrayType2(elem, most), name);
  }
  return shared_[kind];
}

LLVMValueRef KernelEmitter::entryAlloca(LLVMTypeRef ty, const char* name) {
  LLVMBuilderRef eb = LLVMCreateBuilderInContext(x.c);
  LLVMPositionBuilderBefore(eb, LLVMGetFirstInstruction(entry_));
  LLVMValueRef a = LLVMBuildAlloca(eb, ty, name);
  LLVMDisposeBuilder(eb);
  return a;
}

// *ptr += v, or -= v (the interpreter's `+= sign * v` with sign = +1 or -1)
void KernelEmitter::add(LLVMValueRef ptr, LLVMValueRef v, bool negative) {
  LLVMValueRef old = load(ptr);
  store(negative ? fsub(old, v) : fadd(old, v), ptr);
}

void KernelEmitter::allocate() {
  valSlot_.assign(body.insts.size(), nullptr);
  tanSlot_.assign(body.insts.size(), {});
  for (uint32_t i = 0; i < body.insts.size(); ++i) {
    if (!spilled_[i]) continue;
    valSlot_[i] = LLVMBuildAlloca(b, valueType(i), "spill");
    for (uint32_t g = 0; g < groups_ && W_ && tanNeeded_[i]; ++g)
      tanSlot_[i].push_back(inGroup(D.dep[i], g) ? LLVMBuildAlloca(b, x.vec(W_), "spill") : nullptr);
    for (size_t k = 0; k < D.dep[i].size() && !W_ && tanNeeded_[i]; ++k) tanSlot_[i].push_back(slot());
  }
  status = LLVMBuildAlloca(b, x.i32, "status");
  passes = LLVMBuildAlloca(b, x.i32, "passes");
  steps_ = LLVMBuildAlloca(b, x.i64, "steps");
  if (!point() && !setup()) {
    auto array = [&](uint64_t n, const char* label) {
      return n ? LLVMBuildAlloca(b, LLVMArrayType2(x.f64, n), label) : nullptr;
    };
    if (D.numLimits) {
      limRhs_ = array(U, "lim_rhs");
      if (reactive()) limQ_ = array(U, "lim_rhs_q");
      for (uint32_t k = 0; k < D.numLimits; ++k) delta_.push_back(slot());
    }
    if (part != Part::Lean && D.numNoise) noiseBuf_ = array(3 * T_->noise.size(), "noise");
    noiseAt_ = SourceIndex(T_->noise), acAt_ = SourceIndex(T_->ac);
    if (D.numDyn) {
      dynCoef_ = array(uint64_t(U) * D.numDyn, "dyn_coef");
      dynSite_ = array(2 * D.numDyn, "dyn_site");
      dynDx_ = array(T_->dyn.size(), "dyn_dx");
    }
    acBuf_ = array(3 * T_->ac.size(), "ac");
    if (!classKernel) flowBuf_ = array(D.flows, "flow_mode");
  }
  if (M != 0) memory = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, M), "memory");
  if (!setup()) {
    lenCells_ = stringCellsOf(m);
    lenOf_ = stringCellOf(m);
    lenBase_ = M;  // both forms: the memory cells, the strings' lengths, then (point form) the ddt history
    if (lenCells_) memLen_ = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, lenCells_), "memory_lengths");
  }
  for (uint32_t v = 0; v < m.memory.size(); ++v) {
    MemVar mv{m.memory[v].first, m.memory[v].count, static_cast<uint32_t>(D.memDep[v].size()), nullptr, {}};
    if (W_) {
      for (uint32_t g = 0; g < groups_; ++g)
        if (inGroup(D.memDep[v], g)) mv.groups.push_back(g);
      mv.deps = static_cast<uint32_t>(mv.groups.size());
    }
    if (mv.deps != 0)
      mv.tangents = LLVMBuildAlloca(b, LLVMArrayType2(W_ ? x.vec(W_) : x.f64, uint64_t(mv.count) * mv.deps), "dmemory");
    mem_.push_back(mv);
  }
  auto sum = [&](const Set& deps, bool withMode) {
    Sum s;
    if (withMode) s.mode = slot();
    if (withMode && flowBuf_) s.live = slot();
    s.value = slot();
    for (size_t u = 0; u < deps.size(); ++u) s.tangent.push_back(slot());
    return s;
  };
  auto groupsOf = [&](const Set& deps, std::vector<LLVMValueRef>& to) {
    for (uint32_t g = 0; g < groups_; ++g)
      to.push_back(inGroup(deps, g) ? LLVMBuildAlloca(b, x.vec(W_), "branch") : nullptr);
  };
  for (uint32_t k = 0; k < D.flows; ++k) {
    Sum s = sum(W_ ? Set{} : D.branchDep[k], true);
    if (W_) groupsOf(D.branchDep[k], s.groups);
    if (reactive() && D.branchHasQ[k]) {
      s.charge = slot();
      if (W_) groupsOf(D.branchQ[k], s.qGroups);
      for (size_t u = 0; u < D.branchQ[k].size() && !W_; ++u) s.qTangent.push_back(slot());
    }
    branch_.push_back(std::move(s));
  }
  for (uint32_t k = 0; k < D.probes.size(); ++k) {
    probe_.push_back(sum(D.probeDep[k], false));
    probe_.back().ok = slot();
    const bool vectors = W_ && D.late[k];
    sum_.push_back(sum(vectors ? Set{} : D.probeDep[k], false));
    if (vectors) groupsOf(D.probeDep[k], sum_.back().groups);
  }
}

KernelEmitter::Cell KernelEmitter::memoryCell(uint32_t i, const ir::Inst& in) {
  const AmirModule::MemoryVar& mv = m.memory[in.a];
  Cell cell;
  cell.fixed = mv.first;
  if (in.b == kNone32) return cell;
  LLVMValueRef index = value(i, in.b);
  if (isInt32(in.b)) {
    index = int32(index);
    cell.inBounds = LLVMBuildICmp(b, LLVMIntULT, index, x.ci32(mv.count), "");
    cell.dynamic = LLVMBuildZExt(b, LLVMBuildSelect(b, cell.inBounds, index, x.ci32(0), ""), x.i64, "");
    return cell;
  }
  cell.inBounds = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOGE, index, zero, ""),
                               less(index, c(static_cast<double>(mv.count))), "");
  cell.dynamic = LLVMBuildFPToUI(b, select(cell.inBounds, index, zero), x.i64, "");
  return cell;
}

// A string variable's cell: pointer bits in the memory cell, the length in its length cell.
LLVMValueRef KernelEmitter::lengthCell(uint32_t var, const Cell& cell) {
  uint32_t first = lenOf_[var];
  if (!cell.dynamic) return at(memLen_, first + (cell.fixed - m.memory[var].first));
  return atDynamic(memLen_, LLVMBuildAdd(b, x.ci64(first), cell.dynamic, ""));
}

LLVMValueRef KernelEmitter::loadString(LLVMValueRef cellPtr, LLVMValueRef lenPtr) {
  LLVMValueRef bitsV = LLVMBuildBitCast(b, load(cellPtr), x.i64, "");
  LLVMValueRef s = LLVMConstNull(strTy);
  s = LLVMBuildInsertValue(b, s, LLVMBuildIntToPtr(b, bitsV, x.ptr, ""), 0, "");
  return LLVMBuildInsertValue(b, s, LLVMBuildFPToUI(b, load(lenPtr), x.i64, ""), 1, "");
}

void KernelEmitter::storeString(LLVMValueRef v, LLVMValueRef cellPtr, LLVMValueRef lenPtr) {
  store(LLVMBuildBitCast(b, LLVMBuildPtrToInt(b, LLVMBuildExtractValue(b, v, 0, ""), x.i64, ""), x.f64, ""), cellPtr);
  store(LLVMBuildUIToFP(b, LLVMBuildExtractValue(b, v, 1, ""), x.f64, ""), lenPtr);
}

// Pointer to the tangent of cell (variable `var`, element `element`) for its k-th dependence.
LLVMValueRef KernelEmitter::memTangent(uint32_t var, const Cell& cell, uint32_t k) {
  const MemVar& mv = mem_[var];
  LLVMValueRef index =
      cell.dynamic ? LLVMBuildAdd(b, LLVMBuildMul(b, cell.dynamic, x.ci64(mv.deps), ""), x.ci64(k), "") : x.ci64(k);
  if (W_) return LLVMBuildGEP2(b, x.vec(W_), mv.tangents, &index, 1, "");
  return cell.dynamic ? atDynamic(mv.tangents, index) : at(mv.tangents, k);
}

// tan_ (vec_) of a load: what the cell holds; outside the variable 0.
void KernelEmitter::loadTangents(uint32_t i, uint32_t var, const Cell& cell) {
  const MemVar& mv = mem_[var];
  if (W_) {
    vectors(i, [&](uint32_t g) -> LLVMValueRef {
      auto it = std::ranges::find(mv.groups, g);
      if (it == mv.groups.end()) return nullptr;
      LLVMValueRef t = loadVector(memTangent(var, cell, static_cast<uint32_t>(it - mv.groups.begin())));
      return cell.dynamic ? select(cell.inBounds, t, zeros()) : t;
    });
    return;
  }
  for (uint32_t k = 0; k < mv.deps && tanNeeded_[i]; ++k) {
    LLVMValueRef t = load(memTangent(var, cell, k));
    tan_[i].push_back(cell.dynamic ? select(cell.inBounds, t, zero) : t);
  }
}

}  // namespace vams::be
