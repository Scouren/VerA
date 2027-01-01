// What an evaluation answers: residuals, charges and matrix entries from the first zero to the last store, the equations of the
// branch flows and implicit unknowns (finish), and the contract's further arrays (copyOut).
#include <algorithm>
#include <bit>
#include <format>
#include <utility>
#include <vector>

#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "emitter.h"

namespace vams::be {

// ---- outputs ----------------------------------------------------------------------------------
// Point: residual[U], jacobian[U * U] dense. Nodes: RES and CHG of every node, JR / JQ
// of the entries that have the part.
void KernelEmitter::clearOutputs() {
  if (setup() || (noise_ && D.probes.empty())) return;  // (eval_noise answers with its sums alone)
  clear(RES, 0, U);
  if (limRhs_) clear(limRhs_, 0, U);
  if (limQ_) clear(limQ_, 0, U);
  for (LLVMValueRef d : delta_) store(zero, d);
  if (noiseBuf_) clear(noiseBuf_, 0, 3 * T_->noise.size());
  if (acBuf_) clear(acBuf_, 0, 3 * T_->ac.size());
  if (dynCoef_) clear(dynCoef_, 0, uint64_t(U) * D.numDyn);
  if (dynSite_) clear(dynSite_, 0, 2 * D.numDyn);
  if (dynDx_) clear(dynDx_, 0, T_->dyn.size());
  if (point()) {
    if (clearsCells()) return clearJacobian();
    clear(JR, 0, uint64_t(U) * cols());
    return;
  }
  if (reactive()) clear(CHG, 0, U);
  if (W_) {
    rowsWritten_ = false;
    for (LLVMValueRef r : rowJ_) LLVMBuildStore(b, zeros(), r);
    for (LLVMValueRef r : rowQ_) LLVMBuildStore(b, zeros(), r);
    return;
  }
  for (uint32_t k = 0; k < T_->entries.size(); ++k) {
    if (T_->entries[k].resist) storeAt(zero, JR, k);
    if (reactive() && T_->entries[k].react) storeAt(zero, JQ, T_->reactAt(k));
  }
}

void KernelEmitter::clearJacobian() {
  LLVMBasicBlockRef whole = block("clear.whole");
  clearCells_ = block("clear.cells"), cleared_ = block("cleared");
  LLVMValueRef kept = LLVMBuildAnd(b, mode_, x.ci32(VAMS_POINT_JACOBIAN_KEPT), "");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntNE, kept, x.ci32(0), ""), clearCells_, whole);
  LLVMPositionBuilderAtEnd(b, whole);
  clear(JR, 0, uint64_t(U) * U);
  LLVMBuildBr(b, cleared_);
  LLVMPositionBuilderAtEnd(b, cleared_);
}

// Of a point kernel, after emit(): the elements of the Jacobian that it has named, for clearJacobian and a caller.
void KernelEmitter::finishPointCells(const std::string& name) {
  if (!clearCells_) return;
  std::ranges::sort(pointCells_);
  pointCells_.erase(std::ranges::unique(pointCells_).begin(), pointCells_.end());
  std::vector<LLVMValueRef> list{x.ci32(static_cast<uint32_t>(pointCells_.size()))};
  for (uint32_t cell : pointCells_) list.push_back(x.ci32(cell));
  LLVMValueRef table = LLVMAddGlobal(x.mod, LLVMArrayType2(x.i32, list.size()), (name + "_point_cells").c_str());
  LLVMSetInitializer(table, LLVMConstArray2(x.i32, list.data(), list.size()));
  LLVMSetGlobalConstant(table, 1);
  LLVMSetVisibility(table, LLVMHiddenVisibility);
  LLVMPositionBuilderAtEnd(b, clearCells_);
  elements(pointCells_.size(), [&](LLVMValueRef k) {
    LLVMValueRef from = LLVMBuildAdd(b, k, x.ci64(1), "");
    LLVMValueRef cell = LLVMBuildLoad2(b, x.i32, LLVMBuildGEP2(b, x.i32, table, &from, 1, ""), "");
    LLVMValueRef wide = LLVMBuildZExt(b, cell, x.i64, "");
    store(zero, LLVMBuildGEP2(b, x.f64, JR, &wide, 1, ""));
  });
  LLVMBuildBr(b, cleared_);
}

void KernelEmitter::localOutputs() {
  if (!lanes_ || (bodySize(m) > kManySums && !classKernel)) return;
  for (LLVMValueRef base : {RES, CHG})
    for (uint32_t k = 0; base && k < U; ++k) local_[base].push_back(slot());
  for (LLVMValueRef base : {JR, JQ})
    if (base) local_[base].assign(T_->entries.size(), nullptr);
  for (uint32_t k = 0; k < T_->entries.size(); ++k) {
    if (T_->entries[k].resist) local_[JR][k] = slot();
    if (JQ && T_->entries[k].react) local_[JQ][T_->reactAt(k)] = slot();
  }
}

void KernelEmitter::writeOutputs() {
  for (LLVMValueRef base : {RES, CHG, JR, JQ}) {
    auto o = local_.find(base);
    if (!base || o == local_.end() || (!matrix && (base == JR || base == JQ))) continue;
    for (uint64_t k = 0; k < o->second.size(); ++k)
      if (o->second[k] && !(classKernel && ((base == RES && !T_->resist[k]) || (base == CHG && !T_->react[k]))))
        store(load(o->second[k]), address(base, k));
  }
  if (point() || W_ || !plan || !matrix) return;
  for (uint32_t e = 0; e < T_->entries.size() && !plan->entries.empty(); ++e)  // what the set-up knows of the matrix
    for (bool react : {false, true})
      if (const SetupPlan::Entry* known = cardEntryOf(react, T_->entries[e]); known && (!react || JQ)) {
        const bool turned = known->turned != kNone32;
        const auto [base, element] = cellOf(turned ? plan->entries[known->turned].cell : known->cell);
        LLVMValueRef v = loadAt(base, element);
        store(turned ? fsub(zero, v) : v, address(react ? JQ : JR, react ? T_->reactAt(e) : e));
      }
}

LLVMValueRef KernelEmitter::jacobian(uint32_t row, uint32_t col) {
  if (point()) {
    if (clearsCells()) pointCells_.push_back(row * U + col);
    return at(JR, uint64_t(row) * cols() + col);
  }
  uint32_t k = entryOf(row, col);
  if (k == kNone32 || !T_->entries[k].resist) {
    fail(std::format("no resistive Jacobian entry ({}, {}) in the pattern", row, col));
    return nullptr;
  }
  return at(JR, k);
}

uint32_t KernelEmitter::entryOf(uint32_t row, uint32_t col) const {
  const auto begin = T_->entries.begin(), middle = T_->split() ? begin + T_->dense : T_->entries.end();
  for (const auto& [from, to] : {std::pair(begin, middle), std::pair(middle, T_->entries.end())})  // each sorted
    if (auto it = std::lower_bound(
            from, to, std::pair{row, col},
            [](const NodeEntry& e, const std::pair<uint32_t, uint32_t>& at) { return std::pair{e.row, e.col} < at; });
        it != to && it->row == row && it->col == col)
      return static_cast<uint32_t>(it - begin);
  return kNone32;
}

void KernelEmitter::addJacobian(uint32_t row, uint32_t col, LLVMValueRef v, bool negative) {
  if (!point() && D.isAux(col)) return auxRow(row, kNone32, col, v, negative);
  if (W_ && !rowsWritten_)
    return addRow(rowJ_, row, place_[col] / W_, LLVMBuildInsertElement(b, zeros(), v, x.ci32(place_[col] % W_), ""),
                  negative);
  if (LLVMValueRef p = jacobian(row, col)) add(p, v, negative);
}

// A row's (or a branch's, rows pos and neg) tangent along auxiliary column `col`: a
// $limit's adds t * (lim - access) to the limiting right-hand side of the rows; a noise
// or AC call's is the coefficient of its source on these rows.
void KernelEmitter::auxRow(uint32_t pos, uint32_t neg, uint32_t col, LLVMValueRef t, bool negative) {
  const CfgDeps::AuxCol& a = D.auxCol(col);
  if (a.kind == CfgDeps::Aux::Limit) {
    if (!limRhs_) return;
    LLVMValueRef v = fmul(t, load(delta_[a.index]));
    if (pos != kNone32 && pos < U) add(at(limRhs_, pos), v, negative);
    if (neg != kNone32 && neg < U) add(at(limRhs_, neg), v, !negative);
    return;
  }
  if (a.kind == CfgDeps::Aux::Dyn) {  // dRES[row] / d(delayed value)
    if (!dynCoef_) return;
    if (pos != kNone32 && pos < U) add(at(dynCoef_, uint64_t(pos) * D.numDyn + a.index), t, negative);
    if (neg != kNone32 && neg < U) add(at(dynCoef_, uint64_t(neg) * D.numDyn + a.index), t, !negative);
    return;
  }
  const SourceIndex& index = a.kind == CfgDeps::Aux::Noise ? noiseAt_ : acAt_;
  LLVMValueRef buf = a.kind == CfgDeps::Aux::Noise ? noiseBuf_ : acBuf_;
  bool reversed = false;
  uint32_t k = index.find(a.index, pos, neg, &reversed);
  if (k == kNone32 || !buf) {
    fail(std::format("no source for call {} on rows ({}, {})", a.inst, pos, neg));
    return;
  }
  add(at(buf, 3 * k), t, negative != reversed);
}

// The rows of dI/dV and dQ/dV: sums in vectors, written to the entries at the end.
void KernelEmitter::allocateRows() {
  if (!W_) return;
  auto rows = [&](std::vector<LLVMValueRef>& to) {
    to.assign(size_t(T_->size()) * groups_, nullptr);
    for (LLVMValueRef& r : to) r = LLVMBuildAlloca(b, x.vec(W_), "row");
  };
  rows(rowJ_);
  if (reactive()) rows(rowQ_);
}

void KernelEmitter::addRow(std::vector<LLVMValueRef>& rows, uint32_t row, uint32_t g, LLVMValueRef v, bool negative) {
  if (!v) return;
  LLVMValueRef to = rows[size_t(row) * groups_ + g], old = loadVector(to);
  LLVMBuildStore(b, negative ? fsub(old, v) : fadd(old, v), to);
}

// Consecutive entries of a row whose unknowns are lanes of one vector go out together.
void KernelEmitter::writeRows() {
  if (!W_) return;
  rowsWritten_ = true;
  const uint32_t together = lanes_ ? 1 : W_;  // in a lane kernel every output has a place of its own
  auto write = [&](uint32_t from, uint32_t end, std::vector<LLVMValueRef>& rows, LLVMValueRef to, auto&& wanted,
                   auto&& place) {
    for (uint32_t e = from; e < end;) {
      const NodeEntry& first = T_->entries[e];
      if (!wanted(first)) {
        ++e;
        continue;
      }
      if (const SetupPlan::Entry* known = cardEntryOf(to == JQ, first)) {  // numbers of the set-up: neighbours together
        uint32_t n = 1;
        for (; n < together && e + n < end && wanted(T_->entries[e + n]); ++n)
          if (const SetupPlan::Entry* next = cardEntryOf(to == JQ, T_->entries[e + n]);
              !next || next->cell != known->cell + n)
            break;
        n = std::bit_floor(n);
        const auto [base, element] = cellOf(known->cell);
        LLVMSetAlignment(
            LLVMBuildStore(b, aligned(LLVMBuildLoad2(b, x.vec(n), at(base, element), "")), at(to, place(e))), 8);
        e += n;
        continue;
      }
      const bool known = first.col < place_.size() && usesPlace(first.col);
      if (!known) {  // no value's tangent has this unknown
        storeAt(zero, to, place(e++));
        continue;
      }
      const uint32_t g = place_[first.col] / W_;
      uint32_t n = 1;
      while (n < together && e + n < end) {
        const NodeEntry& next = T_->entries[e + n];
        if (next.row != first.row || !wanted(next) || !usesPlace(next.col) || place_[next.col] / W_ != g) break;
        ++n;
      }
      while (n & (n - 1)) n &= n - 1;  // 1, 2, 4 or 8 at a time
      LLVMValueRef v = loadVector(rows[size_t(first.row) * groups_ + g]);
      if (n == 1) {
        storeAt(LLVMBuildExtractElement(b, v, x.ci32(place_[first.col] % W_), ""), to, place(e));
      } else {
        std::vector<LLVMValueRef> lanes;
        for (uint32_t k = 0; k < n; ++k) lanes.push_back(x.ci32(place_[T_->entries[e + k].col] % W_));
        LLVMSetAlignment(
            LLVMBuildStore(b,
                           LLVMBuildShuffleVector(b, v, LLVMGetPoison(x.vec(W_)), LLVMConstVector(lanes.data(), n), ""),
                           at(to, place(e))),
            8);
      }
      e += n;
    }
  };
  auto group = [&](uint32_t from, uint32_t end) {
    write(from, end, rowJ_, JR, [](const NodeEntry& e) { return e.resist; }, [](uint32_t e) { return e; });
    if (reactive())
      write(
          from, end, rowQ_, JQ, [](const NodeEntry& e) { return e.react; }, [&](uint32_t e) { return T_->reactAt(e); });
  };
  const uint32_t all = static_cast<uint32_t>(T_->entries.size());
  if (!T_->split()) return group(0, all);
  group(0, T_->dense);
  LLVMBasicBlockRef rest = block("rest"),
                    written =
                        block("written");  // the entries most cards make 0: they were 0 when the instance was set up
  x.weigh(LLVMBuildCondBr(b, cachedBit(T_->narrowBit), written, rest), true);
  LLVMPositionBuilderAtEnd(b, rest);
  group(T_->dense, all);
  LLVMBuildBr(b, written);
  LLVMPositionBuilderAtEnd(b, written);
}

// Branches whose flow is an unknown: the flow enters the node equations, and the branch
// gets its own equation in row nets + k:
//   potential source   V(pos) - V(neg) - (what was contributed) = 0
//   flow source        I - (what was contributed) = 0
//   probe              V(pos) - V(neg) = 0
// Then the implicit rows, the memory the evaluation leaves, and another pass if a
// probed flow has not settled.
void KernelEmitter::finish(LLVMBasicBlockRef pass) {
  if (setup()) {  // set-up code: its outputs are written where it sets them
    LLVMBuildRet(b, LLVMBuildLoad2(b, x.i32, status, ""));
    return;
  }
  for (uint32_t k = 0; k < D.flows; ++k) branchEquation(k);
  writeRows();
  for (uint32_t k = 0; k < D.flows; ++k) portEquation(k);
  if (!point())
    for (uint32_t s = 0; s < D.implicit; ++s) {  // d/dt(x_s) - y_s = 0
      const uint32_t row = D.nets + D.flows + s;
      storeAt(fneg(loadAt(X, row)), RES, row);
      addJacobian(row, row, c(-1.0), false);
    }
  if (!repeats() && leavesState) {
    if (const uint32_t cells = part == Part::Lean ? carriedCells() : noise_ && carried != kNone32 ? 0 : M; cells != 0)
      copy(next, 0, memory, 0, cells);
    if (lenCells_ != 0) copy(next, lenBase_, memLen_, 0, lenCells_);
  }
  if (x.core &&
      m.core.fault != kNone32) {  // where `accept` met a $fatal: nobody asks it, so the next evaluation says so
    const uint32_t cell = m.memory[m.core.fault].first;
    if (!repeats() && leavesState) {
      LLVMValueRef fails =
          LLVMBuildAnd(b, LLVMBuildLoad2(b, x.i32, effects_, ""),
                       x.ci32(VAMS_STATUS_FATAL | VAMS_STATUS_INDEX | VAMS_STATUS_RUNAWAY | VAMS_STATUS_UNSETTLED), "");
      storeAt(select(LLVMBuildICmp(b, LLVMIntNE, fails, x.ci32(0), ""), one, loadAt(next, cell)), next, cell);
    } else if (!leavesState) {
      effect(select(LLVMBuildFCmp(b, LLVMRealUNE, loadAt(prev, cell), zero, ""), x.ci32(VAMS_STATUS_FATAL), x.ci32(0)));
    }
  }
  if (usesCtx_ && (!observes() || std::ranges::any_of(body.insts, [](const ir::Inst& in) {
        return static_cast<AOp>(in.op) == AOp::SysTask;
      })))
    whenCtxUsed([&] { runtime("vams_ctx_end", x.voidTy, {ctx}); });
  if (D.settles()) runAgainUnlessSettled(pass);
  writeOutputs();
  if (!point()) copyOut();
  LLVMBuildRet(b, finalStatus());
}

// Flow unknown k: the flow enters the node equations, and the branch gets its own (see finish).
void KernelEmitter::branchEquation(uint32_t k) {
  const AmirModule::FlowBranch& f = m.flows[k];
  if (f.port) return;  // after every other flow is in the node equations
  const uint32_t row = D.nets + k;
  if (D.isDirect(k)) {
    stampBranch(k, f.pos, f.neg);
    return;
  }
  LLVMValueRef flow = loadAt(X, row);
  for (int side = 0; side < 2; ++side) {
    uint32_t node = side == 0 ? f.pos : f.neg;
    if (node == kNone32 || node >= D.nets) continue;
    add(at(RES, node), flow, side == 1);
    addJacobian(node, row, one, side == 1);
  }
  const Sum& s = branch_[k];
  LLVMValueRef mode = load(s.mode), contributed = load(s.value);
  flowMode(k);
  LLVMValueRef potential = LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), "");
  if (f.probeOnly) potential = LLVMBuildOr(b, potential, LLVMBuildFCmp(b, LLVMRealOEQ, mode, zero, ""), "");
  LLVMValueRef across = fsub(f.pos == kNone32 ? zero : loadAt(X, f.pos), f.neg == kNone32 ? zero : loadAt(X, f.neg));
  // An indirect branch assignment (mode 3): f - g = 0, what was contributed is the equation.
  LLVMValueRef indirect = LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(3.0), "");
  storeAt(select(indirect, contributed, select(potential, fsub(across, contributed), fsub(flow, contributed))), RES,
          row);
  // The derivative of the equation: +1 / -1 at the two potentials, or +1 at the flow.
  if (f.pos != kNone32) addJacobian(row, f.pos, select(potential, one, zero), false);
  if (f.neg != kNone32) addJacobian(row, f.neg, select(potential, one, zero), true);
  addJacobian(row, row, select(LLVMBuildOr(b, potential, indirect, ""), zero, one), false);
  // An OSDI simulator does not merge two terminals: a short between them (`V(tnode) <+ 0;` of a
  // model without self-heating) stays an equation, which is empty when the circuit ties both to
  // the same node. With 1 pOhm the matrix is regular then, too.
  if (s.live && x.opt.emit == EmitKind::Osdi && !x.opt.testbenchDevice) {
    LLVMValueRef isShort = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), ""),
                                        LLVMBuildFCmp(b, LLVMRealOEQ, load(s.live), zero, ""), "");
    LLVMValueRef ohms = select(isShort, c(1e-12), zero);
    add(at(RES, row), fmul(ohms, flow), true);
    addJacobian(row, row, ohms, true);
  }
  const Set& own = D.branchDep[k];
  for (size_t u = 0; u < own.size(); ++u) {
    if (W_ && !D.isAux(own[u])) continue;
    LLVMValueRef t = W_ ? lane(loadVector(s.groups[place_[own[u]] / W_]), own[u]) : load(s.tangent[u]);
    addJacobian(row, own[u], select(indirect, fneg(t), t), true);
  }
  auto signedGroup = [&](LLVMValueRef from) {
    LLVMValueRef t = loadVector(from);
    return select(indirect, fneg(t), t);
  };
  for (uint32_t g = 0; g < s.groups.size(); ++g)
    if (s.groups[g]) addRow(rowJ_, row, g, signedGroup(s.groups[g]), true);
  if (!s.charge) return;
  LLVMValueRef q = load(s.charge);  // what d/dt is taken of: - Q in place of - ddt(q)
  storeAt(select(indirect, q, fneg(q)), CHG, row);
  for (uint32_t g = 0; g < s.qGroups.size(); ++g)
    if (s.qGroups[g]) addRow(rowQ_, row, g, signedGroup(s.qGroups[g]), true);
  const Set& all = D.branchQ[k];
  for (size_t u = 0; u < all.size(); ++u) {
    const bool aux = D.isAux(all[u]);
    if (aux ? !limQ_ || D.auxCol(all[u]).kind != CfgDeps::Aux::Limit : W_ != 0) continue;
    LLVMValueRef t = W_ ? lane(loadVector(s.qGroups[place_[all[u]] / W_]), all[u]) : load(s.qTangent[u]);
    t = select(indirect, fneg(t), t);
    if (aux) {
      add(at(limQ_, row), fmul(t, load(delta_[D.auxCol(all[u]).index])), true);
      continue;
    }
    const uint32_t e = entryOf(row, all[u]);
    if (e == kNone32 || !T_->entries[e].react)
      fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", row, all[u]));
    else
      add(at(JQ, T_->reactAt(e)), t, true);
  }
}

// Port branches (LRM 5.4.3): the flow into the module through port p is what the module sends out of p, the node equation
// of p: flow - RES[p] = 0, its derivative the flow's column minus p's row. After every other flow is in that row.
void KernelEmitter::portEquation(uint32_t k) {
  const AmirModule::FlowBranch& f = m.flows[k];
  const uint32_t row = D.nets + k;
  if (!f.port || f.pos >= D.nets) return;
  storeAt(fsub(loadAt(X, row), loadAt(RES, f.pos)), RES, row);
  if (point()) {
    std::vector<uint32_t> named;  // the elements of p's row
    for (uint32_t cell : pointCells_)
      if (cell / U == f.pos) named.push_back(cell % U);
    std::ranges::sort(named);
    named.erase(std::ranges::unique(named).begin(), named.end());
    for (uint32_t u : named) store(fneg(load(jacobian(f.pos, u))), jacobian(row, u));
    for (uint32_t u = 0; u < cols() && !clearsCells(); ++u)
      store(fneg(load(at(JR, uint64_t(f.pos) * cols() + u))), at(JR, uint64_t(row) * cols() + u));
    add(jacobian(row, row), one, false);
    return;
  }
  // The node form: the entries of p's row, negated (cfgNodeTable gave the port row the same columns).
  for (uint32_t e = 0; e < T_->entries.size(); ++e) {
    const NodeEntry& en = T_->entries[e];
    if (en.row != f.pos) continue;
    uint32_t own = entryOf(row, en.col);
    if (own == kNone32) {
      fail(std::format("no entry ({}, {}) for a port branch", row, en.col));
      continue;
    }
    if (en.resist) storeAt(fneg(loadAt(JR, e)), JR, own);
    if (reactive() && en.react) storeAt(fneg(loadAt(JQ, T_->reactAt(e))), JQ, T_->reactAt(own));
  }
  add(jacobian(row, row), one, false);
  if (reactive()) storeAt(fneg(loadAt(CHG, f.pos)), CHG, row);
  if (limRhs_) storeAt(fneg(loadAt(limRhs_, f.pos)), limRhs_, row);
  if (limQ_) storeAt(fneg(loadAt(limQ_, f.pos)), limQ_, row);
}

// Settled when every probe read what this pass contributed: the value to 1e-15 relative, the derivatives exactly, as the
// interpreter decides it. Else another pass, from the sums of this one.
void KernelEmitter::runAgainUnlessSettled(LLVMBasicBlockRef pass) {
  LLVMValueRef same = LLVMConstInt(x.i1, 1, 0);
  for (uint32_t k = 0; k < D.probes.size(); ++k) {
    if (D.late[k]) continue;
    LLVMValueRef a = load(probe_[k].value), s = load(sum_[k].value);
    LLVMValueRef diff = intrinsic("llvm.fabs", fsub(a, s));
    LLVMValueRef scale = fmul(c(1e-15), maxOf(intrinsic("llvm.fabs", a), intrinsic("llvm.fabs", s)));
    LLVMValueRef close =
        LLVMBuildOr(b, LLVMBuildFCmp(b, LLVMRealOEQ, a, s, ""), LLVMBuildFCmp(b, LLVMRealOLE, diff, scale, ""), "");
    close = LLVMBuildOr(
        b, close, LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealUNO, a, a, ""), LLVMBuildFCmp(b, LLVMRealUNO, s, s, ""), ""),
        "");
    same = LLVMBuildAnd(b, same, close, "");
    same = LLVMBuildAnd(b, same, LLVMBuildFCmp(b, LLVMRealUNE, load(probe_[k].ok), zero, ""), "");
    for (size_t u = 0; u < probe_[k].tangent.size(); ++u)
      same = LLVMBuildAnd(b, same,
                          LLVMBuildFCmp(b, LLVMRealOEQ, load(probe_[k].tangent[u]), load(sum_[k].tangent[u]), ""), "");
    store(s, probe_[k].value);
    store(one, probe_[k].ok);
    for (size_t u = 0; u < probe_[k].tangent.size(); ++u) store(load(sum_[k].tangent[u]), probe_[k].tangent[u]);
  }
  LLVMValueRef count = LLVMBuildAdd(b, LLVMBuildLoad2(b, x.i32, passes, ""), x.ci32(1), "");
  store(count, passes);
  LLVMValueRef index = LLVMBuildLoad2(b, x.i32, status, "");
  LLVMValueRef again = LLVMBuildAnd(b, LLVMBuildNot(b, same, ""), LLVMBuildICmp(b, LLVMIntEQ, index, x.ci32(0), ""),
                                    "");  // an index error ends it
  LLVMValueRef exhausted = LLVMBuildICmp(b, LLVMIntUGE, count, x.ci32(8), "");
  store(select(LLVMBuildAnd(b, again, exhausted, ""), LLVMBuildOr(b, index, x.ci32(VAMS_STATUS_UNSETTLED), ""), index),
        status);
  LLVMBasicBlockRef done = block("done");
  LLVMBuildCondBr(b, LLVMBuildAnd(b, again, LLVMBuildNot(b, exhausted, ""), ""), pass, done);
  LLVMPositionBuilderAtEnd(b, done);
}

// The contract's outputs, from the local buffers to the arrays vams_env names (each may
// be null, and so may env for a module that does not need the run-time library).
void KernelEmitter::copyOut() {
  struct Out {
    LLVMValueRef buf;
    size_t field;
    uint64_t count;
    bool bytes;
  };
  std::vector<Out> outs;
  if (limRhs_) outs.push_back({limRhs_, offsetof(vams_env, lim_rhs), U, false});
  if (limQ_) outs.push_back({limQ_, offsetof(vams_env, lim_rhs_q), U, false});
  if (noiseBuf_) outs.push_back({noiseBuf_, offsetof(vams_env, noise), 3 * T_->noise.size(), false});
  if (acBuf_) outs.push_back({acBuf_, offsetof(vams_env, ac), 3 * T_->ac.size(), false});
  if (flowBuf_) outs.push_back({flowBuf_, offsetof(vams_env, flow_mode), D.flows, true});
  if (dynSite_) {  // per table entry: dRES[row]/d(delayed) * d(operand)/dx[col]
    if (!T_->dyn.empty()) {
      dynOut_ = LLVMBuildAlloca(b, LLVMArrayType2(x.f64, T_->dyn.size()), "dyn_out");
      for (uint32_t e = 0; e < T_->dyn.size(); ++e)
        storeAt(fmul(loadAt(dynCoef_, uint64_t(T_->dyn[e].row) * D.numDyn + T_->dyn[e].site), loadAt(dynDx_, e)),
                dynOut_, e);
      outs.push_back({dynOut_, offsetof(vams_env, ac_dyn), T_->dyn.size(), false});
    }
    outs.push_back({dynSite_, offsetof(vams_env, ac_dyn_site), 2ull * D.numDyn, false});
  }
  if (device_) {
    static constexpr std::pair<size_t, size_t> kLaneFields[] = {
        {offsetof(vams_env, lim_rhs), offsetof(vams_lane_env, lim_rhs)},
        {offsetof(vams_env, lim_rhs_q), offsetof(vams_lane_env, lim_rhs_q)},
        {offsetof(vams_env, noise), offsetof(vams_lane_env, noise)},
        {offsetof(vams_env, ac), offsetof(vams_lane_env, ac)},
        {offsetof(vams_env, flow_mode), offsetof(vams_lane_env, flow_mode)}};
    for (Out& o : outs)
      for (auto [host, lane] : kLaneFields)
        if (o.field == host) {
          o.field = lane;
          break;
        }
    if (usesBound_ || dense_) outs.push_back({bound_, offsetof(vams_lane_env, bound_step), 1, false});
    if (dense_ && x.core) return;  // nobody asks for them
    if (dense_) {
      for (const Out& o : outs)
        for (uint64_t k = 0; k < o.count; ++k)
          store(loadAt(o.buf, k), laneAt(x.f64, groupField_.at(o.field), x.ci64(k)));
      return;
    }
  }
  if (observes()) {  // the rest is the evaluation's
    const size_t own = part == Part::Stimuli ? offsetof(vams_env, ac)
                       : device_             ? offsetof(vams_lane_env, noise)
                                             : offsetof(vams_env, noise);
    std::erase_if(outs, [&](const Out& o) { return o.field != own; });
  }
  if (outs.empty()) return;
  LLVMBasicBlockRef has = block("env"), done = block("out");
  LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, env, LLVMConstNull(x.ptr), ""), done, has);
  LLVMPositionBuilderAtEnd(b, has);
  for (const Out& o : outs) {
    LLVMValueRef dst = loadField(env, o.field, x.ptr);
    LLVMBasicBlockRef copy = block("copy"), next = block("copied");
    LLVMBuildCondBr(b, LLVMBuildICmp(b, LLVMIntEQ, dst, LLVMConstNull(x.ptr), ""), next, copy);
    LLVMPositionBuilderAtEnd(b, copy);
    if (device_) {
      for (uint64_t k = 0; k < o.count; ++k) {
        LLVMValueRef v = loadAt(o.buf, k);
        if (o.bytes)
          LLVMSetAlignment(LLVMBuildStore(b, LLVMBuildFPToUI(b, v, x.i8, ""), laneAt(x.i8, dst, x.ci64(k))), 1);
        else
          store(v, laneAt(x.f64, dst, x.ci64(k)));
      }
    } else if (o.bytes) {  // flow modes: one byte each
      for (uint64_t k = 0; k < o.count; ++k) {
        LLVMValueRef v = LLVMBuildFPToUI(b, loadAt(o.buf, k), x.i8, "");
        LLVMSetAlignment(LLVMBuildStore(b, v, bytes(dst, k)), 1);
      }
    } else {
      LLVMBuildMemCpy(b, dst, 8, o.buf, 8, x.ci64(8 * o.count));
    }
    LLVMBuildBr(b, next);
    LLVMPositionBuilderAtEnd(b, next);
  }
  LLVMBuildBr(b, done);
  LLVMPositionBuilderAtEnd(b, done);
}

}  // namespace vams::be
