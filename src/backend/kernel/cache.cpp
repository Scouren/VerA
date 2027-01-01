// What the card decides (SetupPlan): the kernels that compute it into the set-up cache (emitCache, emitWarm), and how the
// other kernels read it.
#include <algorithm>
#include <array>
#include <span>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "emitter.h"

namespace vams::be {

// The set-up of a compact model is cut into parts (llvm_split.cpp), and what one part computes for another goes through
// memory. The parameters all stand at the start of the body: hundreds of loads and stores in a row, on which LLVM's store
// merging takes time by their square. So instruction i reads a parameter from the card again when its last load is far.
void KernelEmitter::readParametersAgain(uint32_t i, std::vector<uint32_t>& loadedAt) {
  constexpr uint32_t kFar = 500;  // instructions
  auto again = [&](uint32_t v) {
    const ir::Inst& in = body.insts[v];
    if (static_cast<AOp>(in.op) != AOp::Param || in.type == Type::String || !val_[v]) return;
    if (i - std::max(v, loadedAt[v]) < kFar) return;
    val_[v] = loadAt(P, in.a);
    loadedAt[v] = i;
  };
  eachOperand(body.insts[i], again);
  if (plan->decides[i] != kNone32) again(plan->decides[i]);
}

// Nothing emitted yet: no value, no tangent. What a straight-through kernel (emitCache, emitWarm) starts from.
void KernelEmitter::startValues() {
  const size_t n = body.insts.size();
  val_.assign(n, nullptr);
  tan_.assign(n, {});
  flag_.assign(n, nullptr);
  tanNeeded_.assign(n, 0);
  live_.assign(n, 0);
  spilled_.assign(n, 0);
  valSlot_.assign(n, nullptr);
  tanSlot_.assign(n, {});
  readIntegers();
}

// <m>_setup_env(P, temperature, cache, env): the plan's values, straight through.
void KernelEmitter::emitCache() {
  const uint32_t n = static_cast<uint32_t>(body.insts.size());
  startValues();
  live_ = plan->needed;
  entry_ = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
  LLVMPositionBuilderAtEnd(b, entry_);
  if (plan->env && x.core) {  // a card of --emit=core has the flags behind its parameters; every port counts as connected
    LLVMValueRef behind = x.ci64(m.params.size());
    given = LLVMBuildGEP2(b, x.f64, P, &behind, 1, "");
    ports = LLVMConstNull(x.ptr);
  } else if (plan->env) {  // no environment: no parameter given, every port connected, one device
    LLVMValueRef none = x.privateConstant(LLVMConstNull(LLVMArrayType2(x.i64, (sizeof(vams_env) + 7) / 8)), ".no_env");
    LLVMSetAlignment(none, 8);
    env = select(LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), none, env);
    given = loadField(env, offsetof(vams_env, param_given), x.ptr);
    ports = loadField(env, offsetof(vams_env, port_connected), x.ptr);
  }
  // The bits: a byte each as they come, packed at the end; the bytes behind an address LLVM does not
  // follow, or it would make one expression of 64 values of every word.
  LLVMValueRef flags = nullptr;
  if (plan->bits) {
    flags = x.opaque(b, LLVMBuildAlloca(b, LLVMArrayType2(LLVMVectorType(x.i8, 64), plan->words), "bits"));
    LLVMBuildMemSet(b, flags, LLVMConstInt(x.i8, 0, 0), x.ci64(64ull * plan->words), 1);
  }
  std::vector<uint32_t> loadedAt(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    if (plan->needed[i]) {
      readParametersAgain(i, loadedAt);
      computeAtSetup(i);
      keepInCache(i, flags);
    } else if (!plan->linear.empty() && plan->linear[i]) {
      linearTangents(i);
    }
  }
  storeCardEntries();
  packFlags(flags);
  if (warmth) storeWarmCells();
  if (pattern) runPattern();
  LLVMBuildRet(b, x.ci32(0));
}

void KernelEmitter::computeAtSetup(uint32_t i) {
  const ir::Inst& in = body.insts[i];
  const AOp op = static_cast<AOp>(in.op);
  if (op == AOp::Phi) {
    const uint32_t cond = plan->decides[i];
    if (cond == kNone32)
      val_[i] = value(i, in.a != kNone32 ? in.a : in.b);
    else
      val_[i] =
          select(truth(i, cond), value(i, plan->whenTrue[i] ? in.b : in.a), value(i, plan->whenTrue[i] ? in.a : in.b));
  } else if (plan->atStart[i] && op == AOp::Load) {
    const std::vector<double>& init = m.memory[in.a].init;
    val_[i] = c(init.empty() ? 0.0 : init[0]);
  } else if (plan->atStart[i] && op == AOp::CallOp) {
    val_[i] = one;  // initial_step
  } else {
    inst(i, in);
  }
}

// A flag into its byte, a number into its cell, and into another its reciprocal where kernels divide by it.
void KernelEmitter::keepInCache(uint32_t i, LLVMValueRef flags) {
  if (plan->isBit(i)) {
    const auto word = std::ranges::lower_bound(plan->wordCells, plan->slot[i] / 64) - plan->wordCells.begin();
    LLVMValueRef k = x.ci64(64ull * static_cast<uint64_t>(word) + plan->slot[i] % 64);
    LLVMSetAlignment(
        LLVMBuildStore(b, LLVMBuildZExt(b, truth(i, i), x.i8, ""), LLVMBuildGEP2(b, x.i8, flags, &k, 1, "")), 1);
  } else if (plan->cached(i)) {
    storeAt(value(i, i), cache, plan->slot[i]);
  }
  if (const uint32_t cell = plan->reciprocalOf(i); cell != kNone32) storeAt(fdiv(one, value(i, i)), cache, cell);
}

// The entries of the matrix that the card decides.
void KernelEmitter::storeCardEntries() {
  if (plan->entries.empty()) return;
  std::vector<std::vector<uint32_t>> into(D.nets);  // per net the flows contributed there
  bool reversed = false;
  for (uint32_t i = 0; i < body.insts.size(); ++i)
    if (const ir::Inst& in = body.insts[i];
        static_cast<AOp>(in.op) == AOp::ContribFlow && D.flowOf(in.a, in.b, &reversed) == kNone32) {
      if (in.a < D.nets) into[in.a].push_back(i);
      if (in.b < D.nets && in.b != in.a) into[in.b].push_back(i);
    }
  for (uint32_t k = 0; k < plan->entries.size(); ++k)
    if (plan->entries[k].same == k)
      storeAt(cardEntry(plan->entries[k], into[plan->entries[k].row]), cache, plan->entries[k].cell);
}

// 64 bytes to a word of the cache.
void KernelEmitter::packFlags(LLVMValueRef flags) {
  const LLVMTypeRef byteWord = LLVMVectorType(x.i8, 64);
  for (uint32_t w = 0; w < plan->words; ++w) {
    LLVMValueRef k = x.ci64(w), v = LLVMBuildLoad2(b, byteWord, LLVMBuildGEP2(b, byteWord, flags, &k, 1, ""), "");
    LLVMSetAlignment(v, 1);
    LLVMValueRef set = LLVMBuildICmp(b, LLVMIntNE, v, LLVMConstNull(byteWord), "");
    storeAt(LLVMBuildBitCast(b, LLVMBuildBitCast(b, set, x.i64, ""), x.f64, ""), cache, plan->wordCells[w]);
  }
}

// SetupPlan::warm at V(pivot) = +0; and the same numbers serve for -0 if they are its, too.
void KernelEmitter::storeWarmCells() {
  LLVMValueRef own = at(cache, plan->card ? plan->card - 1 : 0),
               other = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, plan->count), "minus");
  std::vector<LLVMValueRef> cells;
  for (uint32_t i = 0; i < plan->slot.size(); ++i)
    if (plan->isWarm(i) && plan->cached(i))
      for (uint32_t cell : {plan->slot[i], plan->slope[i]})
        if (cell != kNone32) cells.push_back(x.ci32(cell));
  LLVMValueRef list = x.privateConstant(LLVMConstArray2(x.i32, cells.data(), cells.size()), ".warm_cells"),
               count = x.ci32(static_cast<uint32_t>(cells.size()));
  for (LLVMValueRef to : {cache, other})
    runtime("vams_dev_clear_cells", x.voidTy, {to, list, count});  // what the card does not reach is 0
  callWarm(cache, own, zero, cache);
  callWarm(cache, own, c(-0.0), other);
  LLVMValueRef same = runtime("vams_dev_same_cells", x.i32, {cache, other, list, count});
  LLVMValueRef mask = LLVMBuildSelect(b, LLVMBuildICmp(b, LLVMIntNE, same, x.ci32(0), ""), x.ci64(~uint64_t(0) >> 1),
                                      x.ci64(~uint64_t(0)), "");
  storeAt(LLVMBuildBitCast(b, mask, x.f64, ""), cache, plan->zeros);
}

// Which entries of the matrix this card makes 0 (CardPattern): a program over sets, its answer a bit of the cache.
void KernelEmitter::runPattern() {
  std::vector<LLVMValueRef> words, sets;
  for (const vams_dev_set_op& o : pattern->ops) words.insert(words.end(), {x.ci32(o.what), x.ci32(o.a), x.ci32(o.b)});
  for (uint64_t v : pattern->sets) sets.push_back(x.ci64(v));
  LLVMValueRef program = x.privateConstant(LLVMConstArray2(x.i32, words.data(), words.size()), ".pattern");
  LLVMValueRef named = x.privateConstant(LLVMConstArray2(x.i64, sets.data(), sets.size()), ".pattern_sets");
  LLVMSetAlignment(named, 8);
  LLVMValueRef yes =
      runtime("vams_dev_narrow", x.i32, {cache, program, x.ci32(static_cast<uint32_t>(pattern->ops.size())), named});
  LLVMValueRef cell = at(cache, plan->narrow / 64), old = LLVMBuildBitCast(b, load(cell), x.i64, "");
  LLVMValueRef bit = LLVMBuildShl(b, LLVMBuildZExt(b, yes, x.i64, ""), x.ci64(plan->narrow % 64), "");
  store(LLVMBuildBitCast(b, LLVMBuildOr(b, old, bit, ""), x.f64, ""), cell);
}

void KernelEmitter::potentialTangents(uint32_t i, const ir::Inst& in) {
  tangents(i, [&](uint32_t u) { return c((u == in.a ? 1.0 : 0.0) - (u == in.b ? 1.0 : 0.0)); });
}

// The derivatives of a value of SetupPlan::linear, as inst() has them (the value itself is not known here).
void KernelEmitter::linearTangents(uint32_t i) {
  const ir::Inst& in = body.insts[i];
  tanNeeded_[i] = 1;
  switch (static_cast<AOp>(in.op)) {
    case AOp::Potential: return potentialTangents(i, in);
    case AOp::Neg: return tangents(i, [&](uint32_t u) { return fmul(c(-1.0), tangent(in.a, u)); });
    case AOp::Add: return sum(i, in.a, in.b, false);
    case AOp::Sub: return sum(i, in.a, in.b, true);
    case AOp::Mul: {
      const bool left = !D.dep[in.a].empty();
      return tangents(
          i, [&](uint32_t u) { return scaled(val_[left ? in.b : in.a], tangent(left ? in.a : in.b, u), true); });
    }
    case AOp::Div: {
      LLVMValueRef r = fdiv(one, val_[in.b]);
      return tangents(i, [&](uint32_t u) { return scaled(r, tangent(in.a, u), true); });
    }
    default: return;  // a folded ddt: 0
  }
}

// charge(), its derivative along u
LLVMValueRef KernelEmitter::linearCharge(uint32_t i, uint32_t u) {
  if (!D.lin[i] || !std::ranges::binary_search(D.qdep[i], u)) return zero;
  const ir::Inst& in = body.insts[i];
  switch (static_cast<AOp>(in.op)) {
    case AOp::Ddt: return tangent(in.a, u);
    case AOp::Neg: return fneg(linearCharge(in.a, u));
    case AOp::Add: return plus(linearCharge(in.a, u), linearCharge(in.b, u));
    case AOp::Sub: return plus(linearCharge(in.a, u), linearCharge(in.b, u), true);
    case AOp::Mul:
      return D.lin[in.a] ? fmul(linearCharge(in.a, u), val_[in.b]) : fmul(linearCharge(in.b, u), val_[in.a]);
    default: return fdiv(linearCharge(in.a, u), val_[in.b]);
  }
}

// as stamp() adds up the row's contributions
LLVMValueRef KernelEmitter::cardEntry(const SetupPlan::Entry& e, std::span<const uint32_t> contributions) {
  LLVMValueRef total = zero;
  for (uint32_t i : contributions) {
    const ir::Inst& in = body.insts[i];
    const Set& own = e.react ? D.qdep[in.c] : D.dep[in.c];
    if ((e.react && !D.lin[in.c]) || !std::ranges::binary_search(own, e.col)) continue;
    LLVMValueRef t = e.react ? linearCharge(in.c, e.col) : tangent(in.c, e.col);
    if (in.a == e.row) total = fadd(total, t);
    if (in.b == e.row) total = fsub(total, t);
  }
  return total;
}

// <m>_warm(card, own, temperature, V(pivot), P, to): SetupPlan::warm, straight through, into the cells `to` as the whole
// cache is numbered.
// The body's blocks in their order. A branch that the card or V(pivot) decides is one here; of any other both sides run, one
// after the other (what they compute is needed on one of them), and a loop once: the next block in either case.
void KernelEmitter::emitWarm() {
  const uint32_t n = static_cast<uint32_t>(body.insts.size()), nb = static_cast<uint32_t>(body.blocks.size());
  startValues();
  std::vector<uint8_t> wanted(n, 0);  // not of `warm` itself, but read by it
  for (uint32_t i = 0; i < n; ++i) {
    if (!plan->warmed[i]) continue;
    live_[i] = 1, tanNeeded_[i] = !D.dep[i].empty();
    eachOperand(body.insts[i], [&](uint32_t v) { wanted[v] = 1; });
    if (plan->decides[i] != kNone32) wanted[plan->decides[i]] = 1;
  }
  for (uint32_t k = 0; k < nb; ++k)
    if (warmBranch(k)) wanted[body.insts[body.blocks[k].first + body.blocks[k].count - 1].a] = 1;

  const ir::Dominators dom(body, false);
  entry_ = LLVMAppendBasicBlockInContext(x.c, fn, "entry");
  std::vector<LLVMBasicBlockRef> first;
  for (uint32_t k = 0; k < nb; ++k) first.push_back(block("b"));
  first.push_back(block("done"));
  last_.assign(nb, nullptr);
  LLVMPositionBuilderAtEnd(b, entry_);
  LLVMBuildBr(b, first[0]);
  for (uint32_t k = 0; k < nb; ++k) {
    const ir::Block& blk = body.blocks[k];
    LLVMPositionBuilderAtEnd(b, first[k]);
    warmPhis(blk);
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      if (warmTerminator(k, body.insts[i], first, dom)) break;
      if (plan->warmed[i])
        warmValue(i);
      else if (wanted[i])
        warmInput(i);
    }
    last_[k] = LLVMGetInsertBlock(b);
    if (!LLVMGetBasicBlockTerminator(last_[k])) LLVMBuildBr(b, first[nb]);
  }
  joinWarmPhis();
  LLVMPositionBuilderAtEnd(b, first[nb]);
  LLVMBuildRet(b, x.ci32(0));
}

// Whether block k ends with a branch that the card or V(pivot) decides, forwards.
bool KernelEmitter::warmBranch(uint32_t k) const {
  const ir::Block& blk = body.blocks[k];
  if (blk.count == 0) return false;
  const ir::Inst& in = body.insts[blk.first + blk.count - 1];
  return static_cast<AOp>(in.op) == AOp::CondBr && in.b != in.c && in.b > k && in.c > k &&
         (plan->warmed[in.a] || (plan->is[in.a] && !plan->isWarm(in.a) && body.insts[in.a].type != Type::String));
}

// The branch at the end of block k, if `in` is it. `first`: the blocks, and behind them the end.
bool KernelEmitter::warmTerminator(uint32_t k, const ir::Inst& in, std::span<const LLVMBasicBlockRef> first,
                                   const ir::Dominators& dom) {
  const uint32_t nb = static_cast<uint32_t>(body.blocks.size());
  switch (static_cast<AOp>(in.op)) {
    case AOp::Br: {
      const uint32_t d = in.a < nb ? dom.idom[in.a] : k;
      LLVMBuildBr(b, in.a > k && (d == k || (d < nb && warmBranch(d))) ? first[in.a] : first[k + 1]);
      return true;
    }
    case AOp::CondBr:
      if (warmBranch(k))
        LLVMBuildCondBr(b, truth(k, in.a), first[in.b], first[in.c]);
      else
        LLVMBuildBr(b, first[k + 1]);
      return true;
    case AOp::Ret: LLVMBuildBr(b, first[nb]); return true;
    default: return false;
  }
}

void KernelEmitter::warmPhis(const ir::Block& blk) {
  uint32_t end = blk.first;
  while (end < blk.first + blk.count && body.insts[end].op == ir::kOpPhi) ++end;
  for (uint32_t i = blk.first; i < end; ++i) {
    if (!plan->warmed[i] || plan->decides[i] == kNone32) continue;
    val_[i] = LLVMBuildPhi(b, x.f64, "");
    for (size_t u = 0; u < D.dep[i].size(); ++u) tan_[i].push_back(LLVMBuildPhi(b, x.f64, ""));
  }
  for (uint32_t i = blk.first; i < end; ++i) {  // one way in
    if (!plan->warmed[i] || plan->decides[i] != kNone32) continue;
    const ir::Inst& in = body.insts[i];
    const uint32_t from = in.a != kNone32 ? in.a : in.b;
    val_[i] = value(i, from);
    tangents(i, [&](uint32_t u) { return tangent(from, u); });
  }
}

// ... and what comes to those that are phis here, too.
void KernelEmitter::joinWarmPhis() {
  for (const ir::Block& blk : body.blocks)
    for (uint32_t i = blk.first; i < blk.first + blk.count && body.insts[i].op == ir::kOpPhi; ++i) {
      if (!plan->warmed[i] || plan->decides[i] == kNone32) continue;
      for (int side = 0; side < 2; ++side) {
        const uint32_t source = side == 0 ? body.insts[i].a : body.insts[i].b;
        LLVMBasicBlockRef from = last_[blk.pred[side]];
        LLVMPositionBuilderBefore(b, LLVMGetBasicBlockTerminator(from));
        LLVMValueRef v = value(i, source);
        LLVMAddIncoming(val_[i], &v, &from, 1);
        for (size_t u = 0; u < tan_[i].size(); ++u) {
          LLVMValueRef t = tangent(source, D.dep[i][u]);
          LLVMAddIncoming(tan_[i][u], &t, &from, 1);
        }
      }
    }
}

// What the set-up knows without V(pivot): in the cache, or a constant, a parameter, the temperature.
void KernelEmitter::warmInput(uint32_t i) {
  live_[i] = 1;
  if (body.insts[i].op == ir::kOpPhi && !plan->cached(i)) fail("a set-up value without a cell");
  if (!readCached(i)) inst(i, body.insts[i]);
}

// A value of `warm`, its slope along V(pivot), and both into their cells.
void KernelEmitter::warmValue(uint32_t i) {
  const ir::Inst& in = body.insts[i];
  if (static_cast<AOp>(in.op) == AOp::Potential) {
    const bool up = in.a == plan->pivot;
    val_[i] = up ? fsub(warmAt_, zero) : fsub(zero, warmAt_);
    tan_[i] = {c(up ? 1.0 : -1.0)};
  } else if (in.op != ir::kOpPhi) {
    inst(i, in);
  }
  if (!plan->cached(i)) return;
  storeAt(value(i, i), warmTo_, plan->slot[i]);
  if (plan->slope[i] != kNone32) storeAt(D.dep[i].empty() ? zero : tangent(i, plan->pivot), warmTo_, plan->slope[i]);
}

void KernelEmitter::callWarm(LLVMValueRef card, LLVMValueRef own, LLVMValueRef potential, LLVMValueRef to) {
  std::array<LLVMValueRef, 6> args{card, own, temperature, potential, P, to};
  LLVMBuildCall2(b, LLVMGlobalGetValueType(warmth), warmth, args.data(), 6, "");
}

// At the start of an evaluation: where the warm cells are.
void KernelEmitter::chooseWarm() {
  if (!warmth) return;
  LLVMValueRef own = at(cache, 0), potential = loadAt(X, plan->pivot), card = plan->card ? cardCache_ : cache;
  LLVMValueRef made = entryAlloca(LLVMArrayType2(x.f64, plan->count), "warm");
  const auto [maskBase, maskCell] = cellOf(plan->zeros);
  LLVMValueRef mask = LLVMBuildBitCast(b, loadAt(maskBase, maskCell), x.i64, "");
  LLVMValueRef cold =
      LLVMBuildICmp(b, LLVMIntEQ, LLVMBuildAnd(b, LLVMBuildBitCast(b, potential, x.i64, ""), mask, ""), x.ci64(0), "");
  LLVMBasicBlockRef compute = block("warm"), go = block("body");
  x.weigh(LLVMBuildCondBr(b, cold, go, compute), true);
  LLVMPositionBuilderAtEnd(b, compute);
  callWarm(card, own, potential, made);
  LLVMBuildBr(b, go);
  LLVMPositionBuilderAtEnd(b, go);
  // Addresses LLVM does not look through (it would choose between two at every cell), and cells that nothing writes any
  // more: a load can go to where it is used, however far, instead of holding a register from the top.
  warmCard_ = x.opaque(b, LLVMBuildSelect(b, cold, card, made, ""));
  warmOwn_ = x.opaque(b, LLVMBuildSelect(b, cold, own, at(made, plan->card ? plan->card - 1 : 0), ""));
  x.fixedArray(warmCard_), x.fixedArray(warmOwn_);
}

LLVMValueRef KernelEmitter::warmCell(uint32_t cell) {
  LLVMValueRef v = !plan->card         ? loadAt(warmOwn_, cell)
                   : cell < plan->card ? loadAt(warmCard_, cell)
                                       : loadAt(warmOwn_, cell - plan->card + 1);
  LLVMSetMetadata(v, LLVMGetMDKindIDInContext(x.c, "invariant.load", 14),
                  LLVMMetadataAsValue(x.c, LLVMMDNodeInContext2(x.c, nullptr, 0)));
  return v;
}

// A value of the set-up, where the body has it.
bool KernelEmitter::readCached(uint32_t i) {
  if (!plan || !plan->cached(i)) return false;
  if (live_[i] && plan->isWarm(i)) {
    val_[i] = warmCell(plan->slot[i]);
    if (!tanNeeded_[i] || D.dep[i].empty() || plan->slope[i] == kNone32) return true;
    LLVMValueRef t = warmCell(plan->slope[i]);
    if (W_)
      vectors(i, [&](uint32_t) { return LLVMBuildInsertElement(b, zeros(), t, x.ci32(place_[plan->pivot] % W_), ""); });
    else
      tan_[i] = {t};
  } else if (live_[i] && !plan->bit[i]) {
    const auto [base, cell] = cellOf(plan->slot[i]);
    val_[i] = loadAt(base, cell);
  }
  return true;
}

std::pair<LLVMValueRef, uint32_t> KernelEmitter::cellOf(uint32_t cell) const {
  if (!plan->card) return {cache, cell};
  return cell < plan->card ? std::pair(cardCache_, cell) : std::pair(cache, cell - plan->card + 1);
}

// Bit k of the cache, tested where it is asked for.
LLVMValueRef KernelEmitter::cachedBit(uint32_t k) {
  if (soa(cache))
    return LLVMBuildICmp(
        b, LLVMIntNE,
        LLVMBuildAnd(b, LLVMBuildBitCast(b, loadAt(cache, k / 64), x.i64, ""), x.ci64(uint64_t(1) << (k % 64)), ""),
        x.ci64(0), "");
  const auto [base, cell] = cellOf(k / 64);
  LLVMValueRef at = x.ci64(8ull * cell + k % 64 / 8),
               byte = LLVMBuildLoad2(b, x.i8, LLVMBuildGEP2(b, x.i8, base, &at, 1, ""), "");
  LLVMSetAlignment(byte, 1);
  return LLVMBuildICmp(b, LLVMIntNE, LLVMBuildAnd(b, byte, LLVMConstInt(x.i8, uint64_t(1) << (k % 8), 0), ""),
                       LLVMConstInt(x.i8, 0, 0), "");
}

const SetupPlan::Entry* KernelEmitter::cardEntryOf(bool react, const NodeEntry& e) const {
  return plan ? plan->entry(react, e.row, e.col) : nullptr;
}

}  // namespace vams::be
