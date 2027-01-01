// CardPattern (card_pattern.h): which entries of the matrix a card makes 0.
#include <algorithm>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../../runtime/vams_device.h"
#include "../../../runtime/vams_model.h"
#include "card_pattern.h"

namespace vams::be {

void CardPattern::followRows() {
  whole_.assign(D.unknowns, 0), rows_.assign(D.unknowns, none_);
  walk();
  for (uint32_t k = 0; k < D.flows; ++k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    if (f.port) {
      whole_[D.nets + k] = 1;
      if (f.pos < D.nets) whole_[f.pos] = 1;
    } else if (D.isDirect(k)) {
      for (uint32_t node : {f.pos, f.neg})
        if (node < D.nets) rows_[node] = either(rows_[node], branch_[k]);
    } else {
      const uint32_t row = D.nets + k;
      uint64_t own = uint64_t(1) << row;
      for (uint32_t node : {f.pos, f.neg})
        if (node < D.nets) own |= uint64_t(1) << node, rows_[node] = either(rows_[node], is(uint64_t(1) << row));
      rows_[row] = either(rows_[row], either(branch_[k], is(own)));
    }
  }
  for (uint32_t s = 0; s < D.implicit; ++s) whole_[D.nets + D.flows + s] = 1;
}

std::vector<CardPattern::Id> CardPattern::atRest() {
  charges_ = false;
  followRows();
  std::vector<Id> rows = rows_;
  for (uint32_t row = 0; row < rows.size(); ++row)
    if (whole_[row]) rows[row] = kNone32;
  return rows;
}

bool CardPattern::split(NodeTable& t, uint32_t worth) {
  const uint32_t U = t.size();
  if (U > 64) return false;
  followRows();
  const std::vector<uint64_t> usual = evaluate();
  auto first = [&](const NodeEntry& e) {
    return whole_[e.row] || (usual[rows_[e.row]] >> e.col & 1) != 0;
  };
  const uint32_t dense = static_cast<uint32_t>(std::ranges::count_if(t.entries, first)),
                 rest = static_cast<uint32_t>(t.entries.size()) - dense;
  if (rest < worth) return false;
  std::vector<uint64_t> behind(U, 0);
  for (const NodeEntry& e : t.entries)
    if (!first(e)) behind[e.row] |= uint64_t(1) << e.col;
  std::ranges::stable_partition(t.entries, first);
  t.dense = dense;
  Id any = none_;
  for (uint32_t row = 0; row < U; ++row) any = either(any, both(rows_[row], is(behind[row])));
  keepOnly(any);
  return true;
}

bool CardPattern::isParameter(uint32_t k) const {
  const ir::Inst& in = m.body.insts[k];
  return static_cast<AOp>(in.op) == AOp::Param && in.type != Type::String;
}

CardPattern::Id CardPattern::unlessZero(Id a, uint32_t k) {
  if (a == none_ || k >= p.slot.size() || p.isWarm(k)) return a;
  if (const ir::Inst& in = m.body.insts[k];
      static_cast<AOp>(in.op) == AOp::Const && in.type != Type::String && in.type != Type::Long)
    return m.consts[in.a] == 0.0 ? none_ : a;
  if (!charges_ && isParameter(k)) return op(VAMS_SET_UNLESS_ZERO, a, m.body.insts[k].a | kParameter);
  return p.cached(k) && !p.bit[k] ? op(VAMS_SET_UNLESS_ZERO, a, p.slot[k]) : a;
}

CardPattern::Id CardPattern::when(Id a, uint32_t condition, bool holds) {
  if (a == none_ || condition >= p.slot.size() || p.isWarm(condition)) return a;
  if (const ir::Inst& in = m.body.insts[condition];
      static_cast<AOp>(in.op) == AOp::Const && in.type != Type::String && in.type != Type::Long)
    return (m.consts[in.a] != 0.0) == holds ? a : none_;
  if (!charges_ && !holds && isParameter(condition))
    return op(VAMS_SET_UNLESS, a, m.body.insts[condition].a | kParameter);
  if (p.isBit(condition)) return op(holds ? VAMS_SET_IF : VAMS_SET_UNLESS, a, p.slot[condition]);
  return holds && m.body.insts[condition].type != Type::Long ? unlessZero(a, condition) : a;
}

CardPattern::Id CardPattern::edge(uint32_t from, uint32_t to) {
  if (from == kNone32) return none_;
  const ir::Block& blk = m.body.blocks[from];
  if (blk.count == 0) return runs_[from];
  const ir::Inst& last = m.body.insts[blk.first + blk.count - 1];
  if (static_cast<AOp>(last.op) != AOp::CondBr || last.b == last.c) return runs_[from];
  return when(runs_[from], last.a, last.b == to);
}

void CardPattern::walk() {
  const uint32_t n = static_cast<uint32_t>(m.body.insts.size());
  of_.assign(n, none_), charge_.assign(n, none_), branch_.assign(D.flows, none_),
      runs_.assign(m.body.blocks.size(), none_);
  for (uint32_t k = 0; k < m.body.blocks.size(); ++k) {
    const ir::Block& blk = m.body.blocks[k];
    const bool loop = (blk.pred[0] != kNone32 && blk.pred[0] >= k) || (blk.pred[1] != kNone32 && blk.pred[1] >= k);
    Id in0 = none_, in1 = none_;
    if (!loop && k != 0) in0 = edge(blk.pred[0], k), in1 = edge(blk.pred[1], k);
    runs_[k] = k == 0 ? all_ : loop ? edge(std::min(blk.pred[0], blk.pred[1]), k) : either(in0, in1);
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& in = m.body.insts[i];
      const AOp what = static_cast<AOp>(in.op);
      if (isContribution(what)) {
        contribution(in, both(runs_[k], either(of(i, in.c), charges_ ? charge(i, in.c) : none_)));
        continue;
      }
      if (p.is[i]) continue;  // what the card determines has no derivative
      const Id whole = D.dep[i].empty() ? none_ : is(bits(D.dep[i])),
               wholeCharge = D.lin[i] ? is(bits(D.qdep[i])) : none_;
      if (whole == none_ && wholeCharge == none_) continue;
      Id v = whole, q = wholeCharge;
      switch (what) {
        case AOp::Phi:
          if (loop) break;
          v = either(both(in0, of(i, in.a)), both(in1, of(i, in.b)));
          break;
        case AOp::Neg:
        case AOp::IntToReal:
        case AOp::Arg: v = of(i, in.a), q = charge(i, in.a); break;
        case AOp::Add:
        case AOp::Sub: v = either(of(i, in.a), of(i, in.b)), q = either(charge(i, in.a), charge(i, in.b)); break;
        case AOp::Mul:
          v = either(unlessZero(of(i, in.a), in.b), unlessZero(of(i, in.b), in.a));
          q = either(unlessZero(charge(i, in.a), in.b), unlessZero(charge(i, in.b), in.a));
          break;
        case AOp::Div: v = either(of(i, in.a), unlessZero(of(i, in.b), in.a)), q = charge(i, in.a); break;
        case AOp::Pow: v = either(of(i, in.a), of(i, in.b)); break;
        case AOp::Call: v = either(of(i, in.b), of(i, in.c)); break;
        case AOp::Select:
          v = either(when(of(i, in.b), in.a, true), when(of(i, in.c), in.a, false));
          q = either(when(charge(i, in.b), in.a, true), when(charge(i, in.c), in.a, false));
          break;
        case AOp::Ddt:
          if (in.b < D.folded.size() && D.folded[in.b]) q = of(i, in.a);
          break;
        default: break;  // all it can depend on
      }
      of_[i] = v;
      if (D.lin[i]) charge_[i] = q;
    }
  }
}

void CardPattern::contribution(const ir::Inst& in, Id v) {
  const AOp what = static_cast<AOp>(in.op);
  uint32_t pos = in.a, neg = in.b;
  if (const uint32_t k = D.branchOf(in); k != kNone32) {
    branch_[k] = either(branch_[k], v);
    return;
  }
  if (what == AOp::ContribKeyed) pos = m.keyed[in.a].pos, neg = m.keyed[in.a].neg;
  for (uint32_t node : {pos, neg})
    if (node < D.nets) rows_[node] = either(rows_[node], v);
}

std::vector<uint64_t> CardPattern::evaluate() const {
  std::unordered_map<uint32_t, double> at;  // by cell, and by number of a bit
  std::unordered_map<uint32_t, bool> set;
  for (uint32_t i = 0; i < p.usualKnown.size(); ++i)
    if (p.usualKnown[i] && p.cached(i) && !p.isWarm(i)) {
      if (p.bit[i])
        set[p.slot[i]] = p.usualValue[i] != 0.0;
      else
        at[p.slot[i]] = p.usualValue[i];
    }
  std::vector<uint64_t> v(ops.size());
  for (uint32_t k = 0; k < ops.size(); ++k) {
    const vams_dev_set_op& o = ops[k];
    switch (o.what) {
      case VAMS_SET_IS: v[k] = sets[o.a]; break;
      case VAMS_SET_OR: v[k] = v[o.a] | v[o.b]; break;
      case VAMS_SET_AND: v[k] = v[o.a] & v[o.b]; break;
      case VAMS_SET_UNLESS_ZERO: {
        auto it = at.find(o.b);
        v[k] = it != at.end() && it->second == 0.0 ? 0 : v[o.a];
        break;
      }
      default: {
        auto it = set.find(o.b);
        v[k] = it != set.end() && it->second != (o.what == VAMS_SET_IF) ? 0 : v[o.a];
      }
    }
  }
  return v;
}

// The program that makes set `last`, and of every set in it only the unknowns that `last` hangs on: with the others gone most
// operations change nothing. Again until it gets no shorter.
void CardPattern::keepOnly(Id last) {
  for (size_t before = SIZE_MAX; ops.size() < before;) {
    before = ops.size();
    std::vector<uint64_t> wanted(ops.size(), 0);
    wanted[last] = ~uint64_t(0);
    for (Id k = last + 1; k-- > 0;) {
      const vams_dev_set_op& o = ops[k];
      if (wanted[k] == 0 || o.what == VAMS_SET_IS) continue;
      const bool two = o.what == VAMS_SET_OR || o.what == VAMS_SET_AND, common = o.what == VAMS_SET_AND;
      wanted[o.a] |= common ? wanted[k] & can_[o.b] : wanted[k];
      if (two) wanted[o.b] |= common ? wanted[k] & can_[o.a] : wanted[k];
    }
    const std::vector<vams_dev_set_op> old = std::exchange(ops, {});
    const std::vector<uint64_t> named = std::exchange(sets, {});
    can_.clear(), known_.clear(), isKnown_.clear();
    none_ = is(0), all_ = is(~uint64_t(0));
    std::vector<Id> to(last + 1, none_);
    // whether a constant has all of the wanted that can be in the other
    auto covers = [&](Id c, Id other, uint64_t bits) {
      return constant(c) && (can_[other] & bits & ~*constant(c)) == 0;
    };
    for (Id k = 0; k <= last; ++k) {
      if (wanted[k] == 0) continue;
      const vams_dev_set_op& o = old[k];
      const uint64_t bits = wanted[k];
      Id made = none_;
      if (o.what == VAMS_SET_IS) {
        made = is(named[o.a] & bits);
      } else if (const Id a = to[o.a]; o.what == VAMS_SET_OR) {
        const Id b = to[o.b];
        made = covers(a, b, bits) ? a : covers(b, a, bits) ? b : either(a, b);
      } else if (o.what == VAMS_SET_AND) {
        const Id b = to[o.b];
        made = covers(a, b, bits) ? b : covers(b, a, bits) ? a : both(a, b);
      } else if (a != none_) {
        made = op(o.what, a, o.b);
      }
      to[k] = (can_[made] & bits) == 0 ? none_ : made;
    }
    last = to[last];
    ops.resize(last + 1);  // the answer is the last one's
  }
}

}  // namespace vams::be
