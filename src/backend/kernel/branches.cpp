// Contributions: into the node equations (stamp), into the equation of a branch whose flow is an unknown, and the charges behind
// ddt() terms (charge).
#include <algorithm>
#include <format>
#include <vector>

#include "../../../runtime/vams_model.h"
#include "emitter.h"

namespace vams::be {

// A flow `v` through (pos, neg) leaves pos and enters neg: rows pos and neg.
void KernelEmitter::stamp(uint32_t pos, uint32_t neg, LLVMValueRef v, uint32_t source) {
  for (int side = 0; side < 2; ++side) {
    uint32_t node = side == 0 ? pos : neg;
    if (node == kNone32 || node >= D.nets) continue;
    add(at(RES, node), v, side == 1);
    if (W_) {
      for (uint32_t g = 0; g < groups_; ++g) addRow(rowJ_, node, g, vectorOf(source, g), side == 1);
      continue;
    }
    for (uint32_t u : deps(source))
      if (point() || !D.isAux(u)) addJacobian(node, u, tangent(source, u), side == 1);
  }
  if (!point())
    for (uint32_t u : deps(source))
      if (D.isAux(u)) auxRow(pos, neg, u, tangent(source, u), false);
  if (reactive() && D.lin[source]) {  // folded ddt: the charge behind the contribution
    Charge q = charge(source);
    const Set& qd = D.qdep[source];
    for (int side = 0; side < 2; ++side) {
      uint32_t node = side == 0 ? pos : neg;
      if (node == kNone32 || node >= D.nets) continue;
      add(at(CHG, node), q.v, side == 1);
      for (uint32_t g = 0; g < q.g.size(); ++g) addRow(rowQ_, node, g, q.g[g], side == 1);
      for (size_t k = 0; k < qd.size() && W_ && limQ_; ++k)
        if (D.isAux(qd[k]) && D.auxCol(qd[k]).kind == CfgDeps::Aux::Limit)
          add(at(limQ_, node), fmul(lane(q.g[place_[qd[k]] / W_], qd[k]), load(delta_[D.auxCol(qd[k]).index])),
              side == 1);
      for (size_t k = 0; k < qd.size() && !W_; ++k) {
        if (D.isAux(qd[k])) {
          if (limQ_ && D.auxCol(qd[k]).kind == CfgDeps::Aux::Limit)
            add(at(limQ_, node), fmul(q.t[k], load(delta_[D.auxCol(qd[k]).index])), side == 1);
          continue;
        }
        uint32_t e = entryOf(node, qd[k]);
        if (e == kNone32 || !T_->entries[e].react)
          fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", node, qd[k]));
        else
          add(at(JQ, T_->reactAt(e)), q.t[k], side == 1);
      }
    }
  }
}

KernelEmitter::Charge KernelEmitter::charge(uint32_t i) {
  Charge q;
  if (i == kNone32 || i >= body.insts.size() || !D.lin[i]) {
    q.v = zero;
    return q;
  }
  const ir::Inst& in = body.insts[i];
  const Set& qd = D.qdep[i];
  if (W_) return vectorCharge(i, in);
  auto none = [&] {
    Charge z;
    z.v = zero;
    z.t.assign(qd.size(), zero);
    return z;
  };
  auto part = [&](const Charge& c, uint32_t of, uint32_t u) {  // the tangent of c (the charge of `of`) along u
    const Set& d = D.qdep[of];
    auto it = std::ranges::lower_bound(d, u);
    return it != d.end() && *it == u ? c.t[static_cast<size_t>(it - d.begin())] : zero;
  };
  switch (static_cast<AOp>(in.op)) {
    case AOp::Ddt:
      q.v = value(i, in.a);
      for (uint32_t u : qd) q.t.push_back(tangent(in.a, u));
      return q;
    case AOp::Add:
    case AOp::Sub: {
      Charge a = charge(in.a), c = charge(in.b);
      bool sub = static_cast<AOp>(in.op) == AOp::Sub;
      q.v = sub ? fsub(a.v, c.v) : fadd(a.v, c.v);
      for (uint32_t u : qd) q.t.push_back(plus(part(a, in.a, u), part(c, in.b, u), sub));
      return q;
    }
    case AOp::Neg: {
      Charge a = charge(in.a);
      q.v = fneg(a.v);
      for (uint32_t u : qd) q.t.push_back(fneg(part(a, in.a, u)));
      return q;
    }
    case AOp::Mul:
    case AOp::Div: {
      bool left = D.lin[in.a];
      uint32_t lv = left ? in.a : in.b, kv = left ? in.b : in.a;
      Charge a = charge(lv);
      LLVMValueRef k = value(i, kv);
      bool div = static_cast<AOp>(in.op) == AOp::Div;
      q.v = div ? fdiv(a.v, k) : fmul(a.v, k);
      for (uint32_t u : qd) q.t.push_back(div ? fdiv(part(a, lv, u), k) : fmul(part(a, lv, u), k));
      return q;
    }
    case AOp::Select: {
      LLVMValueRef cond = truth(i, in.a);
      Charge a = charge(in.b), c = charge(in.c);
      q.v = select(cond, a.v, c.v);
      for (uint32_t u : qd) q.t.push_back(select(cond, part(a, in.b, u), part(c, in.c, u)));
      return q;
    }
    default: return none();
  }
}

KernelEmitter::Charge KernelEmitter::vectorCharge(uint32_t i, const ir::Inst& in) {
  Charge q;
  q.v = zero;
  q.g.assign(groups_, nullptr);
  auto part = [&](const Charge& c, uint32_t g) {
    return g < c.g.size() ? c.g[g] : nullptr;
  };
  switch (static_cast<AOp>(in.op)) {
    case AOp::Ddt:
      q.v = value(i, in.a);
      for (uint32_t g = 0; g < groups_; ++g) q.g[g] = vectorOf(in.a, g);
      break;
    case AOp::Add:
    case AOp::Sub: {
      const Charge a = charge(in.a), c = charge(in.b);
      const bool minus = static_cast<AOp>(in.op) == AOp::Sub;
      q.v = minus ? fsub(a.v, c.v) : fadd(a.v, c.v);
      for (uint32_t g = 0; g < groups_; ++g) q.g[g] = addVector(part(a, g), part(c, g), minus);
      break;
    }
    case AOp::Neg: {
      const Charge a = charge(in.a);
      q.v = fneg(a.v);
      for (uint32_t g = 0; g < groups_; ++g) q.g[g] = addVector(nullptr, part(a, g), true);
      break;
    }
    case AOp::Mul:
    case AOp::Div: {
      const bool left = D.lin[in.a], div = static_cast<AOp>(in.op) == AOp::Div;
      const uint32_t lv = left ? in.a : in.b, kv = left ? in.b : in.a;
      const Charge a = charge(lv);
      LLVMValueRef k = value(i, kv);
      q.v = div ? fdiv(a.v, k) : fmul(a.v, k);
      for (uint32_t g = 0; g < groups_; ++g) {
        LLVMValueRef t = part(a, g);
        if (!t) continue;
        t = div ? fdiv(t, x.splat(k, W_)) : fmul(t, x.splat(k, W_));
        // a lane the charge does not depend on stays 0, whatever k is
        std::vector<LLVMValueRef> own(W_, LLVMConstInt(x.i1, 0, 0));
        uint32_t count = 0;
        for (uint32_t u : D.qdep[i])
          if (place_[u] / W_ == g) own[place_[u] % W_] = LLVMConstInt(x.i1, 1, 0), ++count;
        q.g[g] = count == W_ ? t : LLVMBuildSelect(b, LLVMConstVector(own.data(), W_), t, zeros(), "");
      }
      break;
    }
    case AOp::Select: {
      LLVMValueRef cond = truth(i, in.a);
      const Charge a = charge(in.b), c = charge(in.c);
      q.v = select(cond, a.v, c.v);
      for (uint32_t g = 0; g < groups_; ++g)
        if (part(a, g) || part(c, g)) q.g[g] = select(cond, orZeros(part(a, g)), orZeros(part(c, g)));
      break;
    }
    default: break;
  }
  return q;
}

void KernelEmitter::contribute(const ir::Inst& in, bool flow) {
  bool reversed = false;
  uint32_t k = D.flowOf(in.a, in.b, &reversed),
           probe = k != kNone32 || !flow ? kNone32 : D.probeOf(in.a, in.b, &reversed);
  contributeTo(in.a, in.b, in.c, flow, k, probe, reversed);
}

// An indirect branch assignment (LRM 5.6.7): `value` (f - g) is the equation of the
// branch's flow unknown (mode 3), whatever the direction the branch is named in; the
// flow enters the node equations like any other (AmirMachine::contributeIndirect).
void KernelEmitter::contributeIndirect(const ir::Inst& in) {
  bool reversed = false;
  uint32_t k = D.flowOf(in.a, in.b, &reversed);
  if (k == kNone32) return;  // lowering gives every indirectly assigned branch a flow unknown
  LLVMValueRef v = value(kNone32, in.c);
  Sum& s = branch_[k];
  LLVMValueRef mode = c(3.0);
  LLVMValueRef same = LLVMBuildFCmp(b, LLVMRealOEQ, load(s.mode), mode, "");
  store(mode, s.mode);
  addToBranch(k, same, v, in.c, false);
}

// Value `vi` into the equation of flow unknown k; `same`: what is there already is of the same kind, else it goes.
void KernelEmitter::addToBranch(uint32_t k, LLVMValueRef same, LLVMValueRef v, uint32_t vi, bool reversed) {
  Sum& s = branch_[k];
  store(select(same, load(s.value), zero), s.value);
  s.cells([&](LLVMValueRef t, bool vector) {
    if (t) LLVMBuildStore(b, vector ? select(same, loadVector(t), zeros()) : select(same, load(t), zero), t);
  });
  auto addGroup = [&](LLVMValueRef to, LLVMValueRef t) {
    if (t) LLVMBuildStore(b, reversed ? fsub(loadVector(to), t) : fadd(loadVector(to), t), to);
  };
  add(s.value, v, reversed);
  const Set& own = D.branchDep[k];
  if (W_)
    for (uint32_t g = 0; g < groups_; ++g) addGroup(s.groups[g], vectorOf(vi, g));
  else
    for (uint32_t u : deps(vi))
      add(s.tangent[std::ranges::lower_bound(own, u) - own.begin()], tangent(vi, u), reversed);
  if (!s.charge || !D.lin[vi]) return;
  const Charge q = charge(vi);
  add(s.charge, q.v, reversed);
  for (uint32_t g = 0; g < q.g.size(); ++g) addGroup(s.qGroups[g], q.g[g]);
  const Set &qd = D.qdep[vi], &all = D.branchQ[k];
  for (size_t u = 0; u < qd.size() && !W_; ++u)
    add(s.qTangent[std::ranges::lower_bound(all, qd[u]) - all.begin()], q.t[u], reversed);
}

// A contribution to a keyed branch (LRM 3.12): its branch equation if its flow is an
// unknown, else the node equations of its nets and its own probe.
void KernelEmitter::contributeKeyed(const ir::Inst& in) {
  const AmirModule::KeyedBranch& kb = m.keyed[in.a];
  uint32_t k = D.keyedFlow[in.a];
  contributeTo(kb.pos, kb.neg, in.c, in.b != 0, k, k == kNone32 && in.b != 0 ? D.probeOfKey(in.a) : kNone32, false);
}

// Value `vi` contributed to branch (pos, neg): into the equation of its flow unknown k,
// or (a flow) into the node equations and probe `probe`, `reversed` as the branch reads it.
void KernelEmitter::contributeTo(uint32_t pos, uint32_t neg, uint32_t vi, bool flow, uint32_t k, uint32_t probe,
                                 bool reversed) {
  LLVMValueRef v = value(kNone32, vi);
  if (k != kNone32) {
    // The branch has its flow as an unknown: the contribution goes into its branch
    // equation. Contributions of one kind add up; one of the other kind discards them.
    Sum& s = branch_[k];
    LLVMValueRef mode = c(flow ? 1.0 : 2.0);
    LLVMValueRef same = LLVMBuildFCmp(b, LLVMRealOEQ, load(s.mode), mode, "");
    store(mode, s.mode);
    if (s.live) store(isZeroConstant(m, vi) ? select(same, load(s.live), zero) : c(1.0), s.live);
    addToBranch(k, same, v, vi, reversed);
    return;
  }
  if (!flow) return;  // lowering gives every potential-contributed branch a flow unknown
  stamp(pos, neg, v, vi);
  if (probe != kNone32) {
    Sum& s = sum_[probe];
    add(s.value, v, reversed);
    if (W_ && D.late[probe]) {
      for (uint32_t g = 0; g < groups_; ++g)
        if (LLVMValueRef t = vectorOf(vi, g))
          LLVMBuildStore(b, reversed ? fsub(loadVector(s.groups[g]), t) : fadd(loadVector(s.groups[g]), t),
                         s.groups[g]);
      return;
    }
    const Set& own = D.probeDep[probe];
    for (uint32_t u : deps(vi))
      add(s.tangent[std::ranges::lower_bound(own, u) - own.begin()], tangent(vi, u), reversed);
  }
}

void KernelEmitter::flowMode(uint32_t k) {
  if (!flowBuf_) return;
  const Sum& s = branch_[k];  // 4: a short, whatever the bias (vams_env.flow_mode)
  LLVMValueRef mode = load(s.mode);
  LLVMValueRef isShort = LLVMBuildAnd(b, LLVMBuildFCmp(b, LLVMRealOEQ, mode, c(2.0), ""),
                                      LLVMBuildFCmp(b, LLVMRealOEQ, load(s.live), zero, ""), "");
  storeAt(select(isShort, c(4.0), mode), flowBuf_, k);
}

// A branch without an unknown for its flow (directBranches): what was contributed flows from pos to neg; a short: nothing.
void KernelEmitter::stampBranch(uint32_t k, uint32_t pos, uint32_t neg) {
  flowMode(k);
  const Sum& s = branch_[k];
  const Set &own = D.branchDep[k], &all = D.branchQ[k];
  auto alongOf = [&](const std::vector<LLVMValueRef>& groups, const std::vector<LLVMValueRef>& each, const Set& set,
                     size_t u) {
    return W_ ? lane(loadVector(groups[place_[set[u]] / W_]), set[u]) : load(each[u]);
  };
  for (int side = 0; side < 2; ++side) {
    const uint32_t node = side == 0 ? pos : neg;
    if (node == kNone32 || node >= D.nets) continue;
    add(at(RES, node), load(s.value), side == 1);
    for (uint32_t g = 0; g < s.groups.size(); ++g)
      if (s.groups[g]) addRow(rowJ_, node, g, loadVector(s.groups[g]), side == 1);
    for (size_t u = 0; u < own.size() && !W_; ++u)
      if (!D.isAux(own[u])) addJacobian(node, own[u], load(s.tangent[u]), side == 1);
    if (!s.charge) continue;
    add(at(CHG, node), load(s.charge), side == 1);
    for (uint32_t g = 0; g < s.qGroups.size(); ++g)
      if (s.qGroups[g]) addRow(rowQ_, node, g, loadVector(s.qGroups[g]), side == 1);
    for (size_t u = 0; u < all.size(); ++u) {
      if (D.isAux(all[u])) {
        if (limQ_ && D.auxCol(all[u]).kind == CfgDeps::Aux::Limit)
          add(at(limQ_, node), fmul(alongOf(s.qGroups, s.qTangent, all, u), load(delta_[D.auxCol(all[u]).index])),
              side == 1);
        continue;
      }
      if (W_) continue;
      const uint32_t e = entryOf(node, all[u]);
      if (e == kNone32 || !T_->entries[e].react)
        fail(std::format("no reactive Jacobian entry ({}, {}) in the pattern", node, all[u]));
      else
        add(at(JQ, T_->reactAt(e)), load(s.qTangent[u]), side == 1);
    }
  }
  for (size_t u = 0; u < own.size(); ++u)
    if (D.isAux(own[u])) auxRow(pos, neg, own[u], alongOf(s.groups, s.tangent, own, u), false);
}

}  // namespace vams::be
