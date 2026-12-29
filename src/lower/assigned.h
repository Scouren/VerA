// Which variables an evaluation of the analog blocks can read before it has assigned them:
// those keep their value from point to point (LRM 3.2) and live in memory; every other
// variable is an SSA value (lower_amir.cpp).
//
// Compact models assign and read under the same condition, in different `if`s:
//     if (rgatemod != 0) rg = ...;      ...      if (rgatemod != 0) I(g, gi) <+ V(g, gi) / rg;
// A walk that only knows "assigned on every path" would keep hundreds of such variables, so
// this one also keeps, per variable, conditions under which it was assigned, as conjunctions
// of literals, and compares them with the conditions around a read. A literal is an
// expression's truth, or its equality with a number, and names the variables it reads with
// their versions, so an assignment in between makes it another literal.
#pragma once
#include <algorithm>
#include <bit>
#include <cstdint>
#include <functional>

#include "vams/base/arena.h"
#include "vams/base/hash.h"
#include "vams/sema/hir.h"

namespace vams {

// A set of small numbers (the module's variables), in the lowering's arena: the words of a window, and outside it
// what the set `under` holds (nothing, without one). A process writes to the variables it mentions, and in a
// flattened design those are neighbours: its sets are as large as the instance, not as the design.
class VarSet {
 public:
  explicit VarSet(Arena& arena, const VarSet* under = nullptr) : arena_(&arena), under_(under) {}
  VarSet(VarSet&&) = default;
  VarSet& operator=(VarSet&&) = default;
  VarSet copy() const {
    VarSet s(*arena_, under_);
    if (lo_ != hi_)
      s.words_ = arena_->array<uint64_t>(hi_ - lo_), s.lo_ = lo_, s.hi_ = hi_, std::copy_n(words_, hi_ - lo_, s.words_);
    return s;
  }
  bool has(uint32_t v) const { return (word(v >> 6) >> (v & 63)) & 1; }
  void insert(uint32_t v) { own(v >> 6) |= uint64_t(1) << (v & 63); }
  void erase(uint32_t v) { own(v >> 6) &= ~(uint64_t(1) << (v & 63)); }
  uint64_t word(uint32_t w) const { return w - lo_ < hi_ - lo_ ? words_[w - lo_] : under_ ? under_->word(w) : 0; }
  void take(const VarSet& s) {  // the words of its window
    for (uint32_t w = s.lo_; w < s.hi_; ++w) own(w) = s.word(w);
  }
  void add(const VarSet& s) {
    for (uint32_t w = s.lo_; w < s.hi_; ++w) own(w) |= s.word(w);
  }
  template <class Op>
  void meet(const VarSet& s, Op op) {  // a set over the same one: of the other arm
    if (s.lo_ != s.hi_) own(s.lo_), own(s.hi_ - 1);
    for (uint32_t w = lo_; w < hi_; ++w) words_[w - lo_] = op(words_[w - lo_], s.word(w));
  }
  template <class Each>
  void each(Each&& body) const {  // what the window holds, in order
    for (uint32_t w = lo_; w < hi_; ++w)
      for (uint64_t m = words_[w - lo_]; m; m &= m - 1) body(w * 64 + static_cast<uint32_t>(std::countr_zero(m)));
  }

 private:
  uint64_t& own(uint32_t w) {
    if (w - lo_ >= hi_ - lo_) reach(w);
    return words_[w - lo_];
  }
  void reach(uint32_t w) {
    const uint32_t size = hi_ - lo_;
    const uint32_t lo = size == 0 ? w
                        : w < lo_ ? std::min(w, lo_ - std::min(lo_, size))
                                  : lo_,
                   hi = size == 0  ? w + 1
                        : w >= hi_ ? std::max(w + 1, hi_ + size)
                                   : hi_;
    uint64_t* words = arena_->array<uint64_t>(hi - lo);
    for (uint32_t k = lo; k < hi; ++k) words[k - lo] = word(k);
    words_ = words, lo_ = lo, hi_ = hi;
  }
  Arena* arena_;
  const VarSet* under_;
  uint64_t* words_ = nullptr;
  uint32_t lo_ = 0, hi_ = 0;
};

class ReadBeforeAssigned {
 public:
  // The variables go into `found`.
  ReadBeforeAssigned(Arena& arena, const HModule& h, const InternPool& pool, VarSet& found)
      : arena_(arena),
        h_(h),
        pool_(pool),
        found_(found),
        before_(arena),
        path_(arena),
        entries_(arena),
        literals_(arena),
        version_(arena),
        newest_(arena) {
    version_.assign(h.vars.size(), 0);
    newest_.assign(h.vars.size(), kNone32);
  }

  // Scans the statements of one analog block; what it assigns is assigned for the next.
  void scan(HStmtId s) {
    VarSet assigned(arena_, &before_);
    statement(s, assigned);
    before_.take(assigned);
  }

 private:
  struct Literal {
    uint64_t expr = 0;  // what is tested: a hash of its tree and of its variables' versions
    double number = 0.0;
    bool equal = false;  // `expr == number`, else the truth of `expr`
    bool holds = true;   // the literal, or its negation
  };
  static constexpr uint32_t kMost = 6;      // literals of a conjunction; longer ones are dropped
  static constexpr uint32_t kPerRead = 16;  // entries looked at per read
  struct Entry {                            // `var` was assigned where these held
    uint32_t var, first, count, older;      // literals_[first, first + count); older: the variable's entry before
  };

  // ---- conditions -----------------------------------------------------------------------------
  // The hash of an expression whose value two evaluations of it share as long as no variable
  // in it is assigned; false for one with an effect or a history.
  bool hash(HExprId e, uint64_t& out) const {
    if (!e.valid()) return false;
    const HOp op = h_.op(e);
    uint64_t w[4] = {static_cast<uint64_t>(op) + 1, h_.a(e), 0, 0};
    switch (info(op).shape) {
      case HShape::Leaf:
        if (op == HOp::Error || op == HOp::Flow || op == HOp::PortFlow)
          return false;  // a flow is a sum the block is still making
        if (op == HOp::VarRef) w[2] = version_[h_.a(e)] + 1, w[3] = loop_;
        if (op == HOp::Potential) w[2] = h_.b(e);
        break;
      case HShape::Unary:
        if (!hash(HExprId(h_.a(e)), w[1])) return false;
        break;
      case HShape::Binary:
        if (!hash(HExprId(h_.a(e)), w[1]) || !hash(HExprId(h_.b(e)), w[2])) return false;
        break;
      case HShape::Special: {
        if (op != HOp::Call) return false;
        const Builtin b = static_cast<Builtin>(h_.a(e));
        const BuiltinClass cls = info(b).cls;
        if (cls != BuiltinClass::Math && cls != BuiltinClass::MathN && b != Builtin::ParamGiven &&
            b != Builtin::PortConnected && b != Builtin::Temperature)
          return false;
        const uint32_t x = h_.b(e);
        for (uint32_t i = 0; i < h_.extra[x]; ++i) {
          uint64_t arg = 0;
          if (!hash(HExprId(h_.extra[x + 1 + i]), arg)) return false;
          w[2] = w[2] * 1099511628211u + arg;
        }
        break;
      }
    }
    out = hashBytes(w, sizeof w, 0x9e3779b97f4a7c15u);
    return true;
  }
  bool number(HExprId e, double& out) const {
    if (!e.valid()) return false;
    if (h_.op(e) == HOp::IntImm) return out = static_cast<int32_t>(h_.a(e)), true;
    if (h_.op(e) == HOp::IntToReal) return number(HExprId(h_.a(e)), out);
    double v = 0.0;
    if (h_.op(e) == HOp::Neg) return number(HExprId(h_.a(e)), v) ? (out = -v, true) : false;
    if (h_.op(e) != HOp::Const) return false;
    const ConstValue c = pool_.value(InternId(h_.a(e)));
    return c.isNumeric() ? (out = c.asReal(), true) : false;
  }
  HExprId unconverted(HExprId e) const {  // `p == 1` and `p == 1.0` test the same
    while (e.valid() && h_.op(e) == HOp::IntToReal) e = HExprId(h_.a(e));
    return e;
  }
  // The literals whose conjunction is "e is `truth`"; false when it cannot be said.
  bool literals(HExprId e, bool truth, ArenaVec<Literal>& out) const {
    if (!e.valid()) return false;
    const HOp op = h_.op(e);
    if (op == HOp::LogNot) return literals(HExprId(h_.a(e)), !truth, out);
    if ((op == HOp::LogAnd && truth) || (op == HOp::LogOr && !truth))
      return literals(HExprId(h_.a(e)), truth, out) && literals(HExprId(h_.b(e)), truth, out);
    Literal l;
    l.holds = truth;
    if (op == HOp::CmpEq || op == HOp::CmpNe) {
      HExprId x(h_.a(e)), y(h_.b(e));
      if (number(x, l.number)) std::swap(x, y);
      if (number(y, l.number)) {
        l.equal = true;
        l.holds = (op == HOp::CmpEq) == truth;
        if (!hash(unconverted(x), l.expr)) return false;
        out.push_back(l);
        return true;
      }
    }
    if (op == HOp::LogAnd || op == HOp::LogOr || (op >= HOp::CmpLt && op <= HOp::CmpNe)) {
      if (!hash(e, l.expr)) return false;
    } else {  // a number as a condition: it is not 0
      if (!hash(unconverted(e), l.expr)) return false;
      l.equal = true;
      l.holds = !truth;
    }
    out.push_back(l);
    return true;
  }
  static bool same(const Literal& a, const Literal& b) {
    return a.expr == b.expr && a.equal == b.equal && (!a.equal || a.number == b.number);
  }
  bool implied(const Literal& l) const {  // by the conditions around this place
    for (const Literal& p : path_) {
      if (same(l, p) && l.holds == p.holds) return true;
      if (l.equal && p.equal && l.expr == p.expr && !l.holds && p.holds && l.number != p.number)
        return true;  // x == 1: x is not 0
    }
    return false;
  }

  // ---- assignments ----------------------------------------------------------------------------
  void assign(uint32_t var, VarSet& assigned) {
    touch(var);
    assigned.insert(var);
  }
  void touch(uint32_t var) {  // a literal on it is another one from here on
    ++version_[var];
  }
  void remember(uint32_t var, const Literal* first, uint32_t count) {
    if (count > kMost) return;
    const uint32_t at = literals_.size();
    for (uint32_t i = 0; i < count; ++i) literals_.push_back(first[i]);
    entries_.push_back(Entry{var, at, count, newest_[var]});
    newest_[var] = entries_.size() - 1;
  }
  void forget(uint32_t mark) {  // the entries from `mark` on
    while (entries_.size() > mark) newest_[entries_.back().var] = entries_.back().older, entries_.pop_back();
  }
  bool assignedHere(uint32_t var, const VarSet& assigned) const {
    if (assigned.has(var)) return true;
    Literal open[kPerRead];  // what a conjunction still asks for, where that is one literal
    uint32_t numOpen = 0, looked = 0;
    for (uint32_t k = newest_[var]; k != kNone32 && looked < kPerRead; k = entries_[k].older, ++looked) {
      const Entry& e = entries_[k];
      uint32_t missing = 0;
      Literal last;
      for (uint32_t i = 0; i < e.count && missing < 2; ++i)
        if (!implied(literals_[e.first + i])) last = literals_[e.first + i], ++missing;
      if (missing == 0) return true;
      if (missing > 1) continue;
      for (uint32_t o = 0; o < numOpen; ++o)  // assigned where it holds, and where it does not
        if (same(open[o], last) && open[o].holds != last.holds) return true;
      open[numOpen++] = last;
    }
    return false;
  }

  void reads(HExprId e, VarSet& assigned, bool always) {
    if (!e.valid()) return;
    const HOp op = h_.op(e);
    if (op == HOp::Const || op == HOp::ParamRef || op == HOp::Potential || op == HOp::IntImm) return;
    switch (info(op).shape) {
      case HShape::Leaf:
        if (op == HOp::VarRef && !assignedHere(h_.a(e), assigned)) found_.insert(h_.a(e));
        return;
      case HShape::Unary: reads(HExprId(h_.a(e)), assigned, always); return;
      case HShape::Binary:
        reads(HExprId(h_.a(e)), assigned, always);
        if (op == HOp::LogAnd || op == HOp::LogOr)
          return under(HExprId(h_.a(e)), op == HOp::LogAnd, [&] { reads(HExprId(h_.b(e)), assigned, false); });
        reads(HExprId(h_.b(e)), assigned, always);
        return;
      case HShape::Special: {
        const uint32_t x = h_.b(e);
        if (op == HOp::Select) {
          reads(HExprId(h_.a(e)), assigned, always);
          under(HExprId(h_.a(e)), true, [&] { reads(HExprId(h_.extra[x]), assigned, false); });
          under(HExprId(h_.a(e)), false, [&] { reads(HExprId(h_.extra[x + 1]), assigned, false); });
        } else if (op == HOp::UserCall) {
          const HFunction& f = h_.functions[h_.a(e)];
          auto each = [&](auto&& body) {  // one actual per cell of each formal
            uint32_t cell = 0;
            for (const auto& arg : f.args)
              for (uint32_t k = 0; k < h_.vars[arg.var].count; ++k) body(arg.dir, HExprId(h_.extra[x + 1 + cell++]));
          };
          each([&](PortDir dir, HExprId a) {
            if (dir == PortDir::Output && a.valid() && h_.op(a) == HOp::VarRef) return;  // only written
            reads(a, assigned, always);
          });
          each([&](PortDir dir, HExprId a) {
            if (dir == PortDir::Input || !a.valid() || h_.op(a) != HOp::VarRef) return;
            if (always)
              assign(h_.a(a), assigned);
            else
              touch(h_.a(a));
          });
        } else if (op == HOp::Call) {
          for (uint32_t i = 0; i < h_.extra[x]; ++i) {
            const HExprId a(h_.extra[x + 1 + i]);
            reads(a, assigned, always);
            if (a.valid() && h_.op(a) == HOp::VarRef && info(static_cast<Builtin>(h_.a(e))).cls == BuiltinClass::Impure)
              touch(h_.a(a));  // it may write into it
          }
        } else if (op == HOp::VarIndex) {
          reads(HExprId(x), assigned, always);
        } else if (op == HOp::LongNorm) {
          reads(HExprId(h_.a(e)), assigned, always);
        }
        return;
      }
    }
  }
  template <class Body>
  void under(HExprId condition, bool truth, Body&& body) {
    const uint32_t mark = path_.size();
    if (!literals(condition, truth, path_)) path_.resize(mark);
    body();
    path_.resize(mark);
  }

  void statement(HStmtId s, VarSet& assigned) {
    const uint32_t a = h_.stmts.at<HModule::SA>(s.v), b = h_.stmts.at<HModule::SB>(s.v),
                   c = h_.stmts.at<HModule::SC>(s.v);
    switch (h_.stmts.at<HModule::SKind>(s.v)) {
      case HStmtKind::Error:
      case HStmtKind::SignalAssign:
      case HStmtKind::SignalAssignNB: break;
      case HStmtKind::Block:
        for (uint32_t i = 0; i < h_.extra[a]; ++i) statement(HStmtId(h_.extra[a + 1 + i]), assigned);
        break;
      case HStmtKind::Assign:
        reads(HExprId(b), assigned, true);
        assign(a, assigned);
        break;
      case HStmtKind::AssignIndex:
        reads(HExprId(b), assigned, true);
        reads(HExprId(c), assigned, true);
        break;
      case HStmtKind::Contribute: reads(HExprId(b), assigned, true); break;
      case HStmtKind::SysTask:
        for (uint32_t i = 0; i < h_.extra[b]; ++i) reads(HExprId(h_.extra[b + 1 + i]), assigned, true);
        break;
      case HStmtKind::
          While:  // the body may not run at all; what a later turn reads of an earlier one is in memory anyway
        ++loop_;  // its body meets its own assignments: no literal on a variable holds from outside
        reads(HExprId(a), assigned, false);
        skippable(HStmtId(b), assigned);
        ++loop_;
        break;
      case HStmtKind::Event:  // the statement may not run: nothing it assigns is assigned afterwards
        reads(HExprId(a), assigned, true);
        skippable(HStmtId(b), assigned);
        break;
      case HStmtKind::If: {
        reads(HExprId(a), assigned, true);
        VarSet arms[2] = {VarSet(arena_, &assigned),
                          VarSet(arena_, &assigned)};  // what each changes: a copy can be as large as the design
        // The literals of both arms before either changes a variable they name.
        ArenaVec<Literal> held[2] = {ArenaVec<Literal>(arena_), ArenaVec<Literal>(arena_)};
        bool said[2];
        for (int k = 0; k < 2; ++k)
          if (!(said[k] = literals(HExprId(a), k == 0, held[k]))) held[k].clear();
        struct Kept {
          uint32_t var, first, count;
        };
        ArenaVec<Kept> kept(arena_);
        ArenaVec<Literal> keptLiterals(arena_);
        for (int k = 0; k < 2; ++k) {
          const uint32_t arm = k == 0 ? b : c;
          if (arm == kNone32) continue;
          const uint32_t mark = path_.size(), entries = entries_.size();
          for (const Literal& l : held[k]) path_.push_back(l);
          statement(HStmtId(arm), arms[k]);
          path_.resize(mark);
          if (said[k] && held[k].size() <= kMost) {
            auto keep = [&](uint32_t var, const Entry* e) {
              kept.push_back(Kept{var, keptLiterals.size(), held[k].size() + (e ? e->count : 0)});
              for (const Literal& l : held[k]) keptLiterals.push_back(l);
              for (uint32_t i = 0; e && i < e->count; ++i) keptLiterals.push_back(literals_[e->first + i]);
            };
            arms[k].each([&](uint32_t v) {
              if (!assigned.has(v)) keep(v, nullptr);
            });
            for (uint32_t i = entries; i < entries_.size(); ++i)
              if (!arms[k].has(entries_[i].var)) keep(entries_[i].var, &entries_[i]);
          }
          forget(entries);
        }
        arms[0].meet(arms[1], std::bit_and<uint64_t>());
        assigned.take(arms[0]);
        for (const Kept& e : kept)
          if (!assigned.has(e.var)) remember(e.var, keptLiterals.data() + e.first, e.count);
        break;
      }
    }
  }
  void skippable(HStmtId body, VarSet& assigned) {
    const uint32_t entries = entries_.size();
    VarSet inside(arena_, &assigned);
    statement(body, inside);
    forget(entries);
  }

  Arena& arena_;
  const HModule& h_;
  const InternPool& pool_;
  VarSet& found_;
  VarSet before_;           // assigned by the analog blocks before
  uint32_t loop_ = 0;       // loops begun or ended so far
  ArenaVec<Literal> path_;  // the conditions around the statement being scanned
  ArenaVec<Entry> entries_;
  ArenaVec<Literal> literals_;           // of the entries
  ArenaVec<uint32_t> version_, newest_;  // per variable: how often it was assigned so far; its newest entry
};

}  // namespace vams
