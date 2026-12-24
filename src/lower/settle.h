// Loops that have settled: `for (k = 1; k <= max; k = k + 1) if (!converged) ...` is how a compact model writes a
// Newton iteration (Verilog-A has no `break`), and most of its turns repeat the one before. A turn that leaves every
// variable the turns read from each other as it found it, bit for bit and derivatives included, is what every
// later turn will do again: the counter goes to the value it would end with, and the loop is left (lower_amir.cpp,
// While). Here: whether a loop is of that kind, and which variables are to be compared.
//
// It is, where
//   * the condition compares an integer counter with an integer the counter does not enter, `k <= n`, `k < n`
//     (or `k >= n`, `k > n` counting down); the body counts it by one, once, on every way through; nothing else
//     in the body reads it;
//   * the body computes and assigns, no more: no contribution, task, event, operator with a history, random number;
//   * what the turns read from each other are numbers, no array elements;
//   * a turn has a way through that assigns none of those (`if (!converged)` around the update): a loop that always
//     moves on is not made to look back; and the comparison is little beside the body (kWorth).
#pragma once
#include <functional>

#include "assigned.h"

namespace vams {

class SettlingLoop {
 public:
  // `constant`: the number of an expression that has one whatever the inputs are.
  using Constant = std::function<bool(HExprId, double&)>;
  SettlingLoop(Arena& arena, const HModule& h, Constant constant) : arena_(arena), h_(h), constant_(std::move(constant)), words_((h.vars.size() + 63) / 64), exposed_(arena, h.vars.size()), written_(arena, h.vars.size()) {}

  uint32_t counter = kNone32;
  HExprId bound;          // the counter ends at `bound` + `past`
  double past = 0.0;
  // Whether `while (cond) body` is one; then `compare` tells the variables.
  bool of(HExprId cond, HStmtId body) {
    const HOp op = h_.op(cond);
    if (op != HOp::CmpLt && op != HOp::CmpLe && op != HOp::CmpGt && op != HOp::CmpGe) return false;
    const HExprId left(h_.a(cond));
    bound = HExprId(h_.b(cond));
    if (h_.op(left) != HOp::VarRef || h_.type(left) != Type::Integer || h_.type(bound) != Type::Integer) return false;
    counter = h_.a(left);
    const bool up = op == HOp::CmpLt || op == HOp::CmpLe;
    past = op == HOp::CmpLe ? 1.0 : op == HOp::CmpGe ? -1.0 : 0.0;
    if (h_.stmts.at<HModule::SKind>(body.v) != HStmtKind::Block) return false;
    body_ = body;
    VarSet assigned(arena_, h_.vars.size());
    reads(bound, assigned);
    if (counterReads_ != 0) return false;
    bool counted = false;
    const uint32_t list = h_.stmts.at<HModule::SA>(body.v);
    for (uint32_t i = 0; i < h_.extra[list]; ++i) {
      const HStmtId s(h_.extra[list + 1 + i]);
      if (h_.stmts.at<HModule::SKind>(s.v) == HStmtKind::Assign && h_.stmts.at<HModule::SA>(s.v) == counter) {
        if (counted || !steps(HExprId(h_.stmts.at<HModule::SB>(s.v)), up)) return false;
        counted = true;
      } else {
        statement(s, assigned);
      }
      if (!plain_) return false;
    }
    return counted && counterReads_ == 0 && !written_.has(counter);
  }
  // each(v): a variable that the loop assigns and one turn can read as the turn before left it. False: they
  // cannot be compared, or it is not worth it. `carried`: whether a variable has a value at the start of a turn.
  template <class Carried, class Each>
  bool compare(Carried&& carried, Each&& each) const {
    uint32_t count = 0;
    VarSet kept(arena_, h_.vars.size());
    for (uint32_t v = 0; v < h_.vars.size(); ++v) {
      if (!exposed_.has(v) || !written_.has(v) || !carried(v)) continue;
      if (h_.vars[v].isArray || h_.vars[v].type == Type::String) return false;
      ++count;
      kept.insert(v);
    }
    if (size_ < kWorth * count || !still(body_, kept)) return false;
    for (uint32_t v = 0; v < h_.vars.size(); ++v)
      if (exposed_.has(v) && written_.has(v) && carried(v)) each(v);
    return true;
  }

 private:
  static constexpr uint32_t kWorth = 32, kCall = 8;   // operations of the body per variable compared; of a math function

  VarSet copy(VarSet from) {
    VarSet s(arena_, h_.vars.size());
    std::copy_n(from.words, words_, s.words);
    return s;
  }
  // Whether some way through `s` assigns nothing of `kept`.
  bool still(HStmtId s, VarSet kept) const {
    const uint32_t a = h_.stmts.at<HModule::SA>(s.v), b = h_.stmts.at<HModule::SB>(s.v), c = h_.stmts.at<HModule::SC>(s.v);
    switch (h_.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h_.extra[a]; ++i)
          if (!still(HStmtId(h_.extra[a + 1 + i]), kept)) return false;
        return true;
      case HStmtKind::Assign:
      case HStmtKind::AssignIndex: return a == counter || !kept.has(a);
      case HStmtKind::If: return c == kNone32 || still(HStmtId(b), kept) || still(HStmtId(c), kept);
      default: return true;   // a loop may have no turn
    }
  }
  // `counter + 1` (up) or `counter - 1`
  bool steps(HExprId e, bool up) const {
    const HOp op = h_.op(e);
    if ((op != HOp::Add && op != HOp::Sub) || h_.type(e) != Type::Integer) return false;
    HExprId x(h_.a(e)), y(h_.b(e));
    if (op == HOp::Add && h_.op(x) != HOp::VarRef) std::swap(x, y);
    if (h_.op(x) != HOp::VarRef || h_.a(x) != counter) return false;
    double by = 0.0;
    return constant_(y, by) && (op == HOp::Sub ? -by : by) == (up ? 1.0 : -1.0);
  }

  void read(uint32_t v, VarSet assigned) {
    counterReads_ += v == counter;
    if (!assigned.has(v)) exposed_.insert(v);
  }
  void reads(HExprId e, VarSet assigned) {
    if (!e.valid()) return;
    ++size_;
    const HOp op = h_.op(e);
    switch (info(op).shape) {
      case HShape::Leaf:
        if (op == HOp::VarRef) read(h_.a(e), assigned);
        if (op == HOp::Error) plain_ = false;
        return;
      case HShape::Unary: return reads(HExprId(h_.a(e)), assigned);
      case HShape::Binary:
        reads(HExprId(h_.a(e)), assigned);
        return reads(HExprId(h_.b(e)), assigned);
      case HShape::Special: break;
    }
    const uint32_t x = h_.b(e);
    if (op == HOp::Select) {
      reads(HExprId(h_.a(e)), assigned);
      reads(HExprId(h_.extra[x]), assigned);
      reads(HExprId(h_.extra[x + 1]), assigned);
    } else if (op == HOp::VarIndex) {
      read(h_.a(e), assigned);
      reads(HExprId(x), assigned);
    } else if (op == HOp::Call && (info(static_cast<Builtin>(h_.a(e))).cls == BuiltinClass::Math || isPureMath(static_cast<Builtin>(h_.a(e))))) {
      size_ += kCall;
      for (uint32_t i = 0; i < h_.extra[x]; ++i) reads(HExprId(h_.extra[x + 1 + i]), assigned);
    } else {
      plain_ = false;   // a function of the source could be looked into: none of the models has one in such a loop
    }
  }
  void statement(HStmtId s, VarSet assigned) {
    const uint32_t a = h_.stmts.at<HModule::SA>(s.v), b = h_.stmts.at<HModule::SB>(s.v), c = h_.stmts.at<HModule::SC>(s.v);
    switch (h_.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h_.extra[a] && plain_; ++i) statement(HStmtId(h_.extra[a + 1 + i]), assigned);
        break;
      case HStmtKind::Assign:
        reads(HExprId(b), assigned);
        written_.insert(a);
        assigned.insert(a);
        break;
      case HStmtKind::AssignIndex:
        reads(HExprId(b), assigned);
        reads(HExprId(c), assigned);
        written_.insert(a);
        break;
      case HStmtKind::If: {
        reads(HExprId(a), assigned);
        const VarSet yes = copy(assigned), no = copy(assigned);
        statement(HStmtId(b), yes);
        if (c != kNone32) statement(HStmtId(c), no);
        for (size_t w = 0; w < words_; ++w) assigned.words[w] = yes.words[w] & no.words[w];
        break;
      }
      case HStmtKind::While:   // its body may not run; what its later turns read of the first one is assigned by then
        reads(HExprId(a), assigned);
        statement(HStmtId(b), copy(assigned));
        break;
      default: plain_ = false; break;
    }
  }

  Arena& arena_;
  const HModule& h_;
  Constant constant_;
  size_t words_;
  HStmtId body_;
  VarSet exposed_, written_;   // read before the turn assigned it; assigned by a turn
  uint32_t size_ = 0, counterReads_ = 0;
  bool plain_ = true;
};

}  // namespace vams
