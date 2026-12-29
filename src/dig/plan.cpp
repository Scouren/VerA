// The static schedule (dig/plan.h): Kernel::buildPlan decides which processes and
// continuous assignments need no thread, waiter or event of their own, and in which order
// the combinational ones are evaluated.
//
// The conditions are the ones under which nobody can tell the plan from the event queue
// (every one is checked here, on the bound tables, before anything runs):
//
//   assignment in the sweep   no delay, plain net, one strong driver per bit, no real
//   `always` in the sweep     woken by any change of everything it reads; forward jumps only; blocking
//                             writes of variables that nothing else writes, none read before it is
//                             written: running it once more or once less cannot show
//   `always` in a group       woken by edges of whole variables; forward jumps only; non-blocking writes
//                             of variables no other such process writes the same bits of, blocking ones
//                             only of variables nothing else reads
//   both                      a variable whose every change somebody waits for is written at most once per
//                             run (r <= 0; r <= 1 is two changes to `@(r)`)
//   exact                     any other `always @(...)` on whole variables that cannot suspend
//
// Designs with SDF annotation, $dumpports, driver access functions or a VPI application (they look
// at drivers and threads) have no plan.
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "vams/dig/canon.h"
#include "vams/dig/rewrite.h"
#include "vams/dig/kernel.h"
#include "vams/dig/operands.h"

namespace vams::dig {
namespace {

constexpr uint32_t kAny = kNone32;  // any element of an array

constexpr uint32_t kWidest = 4096;  // bits of a value the plan takes

struct Bits {  // bits of one element (or of any: kAny) of an object
  uint32_t obj, elem;
  uint64_t mask;           // of an object of more than 64 bits: a bit for every `grain` of them
  uint32_t lo = 0, w = 0;  // ... which are exactly [lo, lo + w); w 0: not known, those of the mask
};
// A list for each of many rows, most of one or two entries: linked, in one table.
template <class T>
class Lists {
 public:
  explicit Lists(size_t rows) : ends_(rows, {kNone32, kNone32}) {}
  void add(uint32_t row, T v) {
    const uint32_t at = static_cast<uint32_t>(all_.size());
    all_.push_back({std::move(v), kNone32});
    auto& [first, last] = ends_[row];
    (first == kNone32 ? first : all_[last].next) = at, last = at;
  }
  const T* last(uint32_t row) const { return ends_[row].second == kNone32 ? nullptr : &all_[ends_[row].second].v; }
  struct Entry {
    T v;
    uint32_t next;
  };
  struct It {
    using difference_type = std::ptrdiff_t;
    using value_type = T;
    const Entry* all = nullptr;
    uint32_t at = kNone32;
    const T& operator*() const { return all[at].v; }
    It& operator++() { return at = all[at].next, *this; }
    It operator++(int) {
      const It was = *this;
      return ++*this, was;
    }
    bool operator==(const It& o) const { return at == o.at; }
  };
  struct Row {
    It from;
    It begin() const { return from; }
    It end() const { return {from.all, kNone32}; }
  };
  Row operator[](uint32_t row) const { return {{all_.data(), ends_[row].first}}; }

 private:
  std::vector<Entry> all_;
  std::vector<std::pair<uint32_t, uint32_t>> ends_;
};
uint64_t maskOf(uint32_t w) {
  return w >= 64 ? ~uint64_t(0) : (uint64_t(1) << w) - 1;
}
uint64_t grain(uint32_t width) {
  return (uint64_t(width) + 63) / 64;
}
// The mask bits that [lo, lo + w) of a vector touches.
uint64_t touches(uint32_t width, uint64_t lo, uint32_t w) {
  const uint64_t g = grain(width), from = lo / g, to = (lo + w - 1) / g;
  return maskOf(static_cast<uint32_t>(to - from + 1)) << from;
}
uint64_t whole(uint32_t width) {
  return touches(width, 0, width);
}
bool overlap(const Bits& x, const Bits& y) {
  return x.obj == y.obj && (x.elem == y.elem || x.elem == kAny || y.elem == kAny) &&
         (x.w && y.w ? x.lo < y.lo + y.w && y.lo < x.lo + x.w : (x.mask & y.mask) != 0);
}

struct Write {
  Bits to;
  uint32_t pc;
  bool nba;
  bool exactBits;  // a constant place: these bits are written, not some of them
};
struct Body {
  std::vector<Write> writes;
  std::vector<std::pair<uint32_t, Bits>> reads;  // (pc, what)
  bool says = false;                             // it has a system task (`prints`)
  uint64_t delay = 0;                            // of every `<=` that it has (`q <= #1 d`)
};

struct Planner {
  Kernel& k;
  Plan& p;
  std::vector<int8_t> known;  // per expression: fusable (1), not (0), not asked (-1)

  explicit Planner(Kernel& kernel) : k(kernel), p(kernel.plan), known(kernel.exprs.size(), -1) {}

  // ---- expressions: values of static vectors, no calls ----
  bool cell(uint32_t o) const {
    const Object& d = k.objects[o];
    return !d.isAuto && (d.kind == ObjKind::Net || d.kind == ObjKind::Var) && d.width >= 1 && d.width <= kWidest;
  }
  bool fusable(uint32_t id) {
    if (known[id] < 0) {
      known[id] = 0;
      known[id] = decide(id);
    }
    return known[id];
  }
  bool index(uint32_t id) { return fusable(id) && (k.exprs[id].isSigned() || k.exprs[id].width < 64); }
  bool decide(uint32_t id) {
    const Expr e = k.exprs[id];
    if (e.isReal() || e.width < 1 || e.width > kWidest) return false;
    switch (e.op) {
      case EOp::Const: return true;
      case EOp::Read: {
        uint32_t o = k.rep(e.a);
        return cell(o) && k.objects[o].dims.empty() && k.objects[o].width == e.width;
      }
      case EOp::ReadElem: {
        uint32_t o = k.rep(e.a), n = k.extra[e.b];
        if (!cell(o) || k.objects[o].width != e.width || k.objects[o].dims.size() != n) return false;
        for (uint32_t i = 0; i < n; ++i)
          if (!index(k.extra[e.b + 1 + i])) return false;
        return true;
      }
      case EOp::BitSel:
      case EOp::IdxPartSel: return fusable(e.a) && index(e.b);
      case EOp::PartSel:
      case EOp::Neg:
      case EOp::BitNot:
      case EOp::LogNot:
      case EOp::RedAnd:
      case EOp::RedNand:
      case EOp::RedOr:
      case EOp::RedNor:
      case EOp::RedXor:
      case EOp::RedXnor:
      case EOp::Resize: return fusable(e.a);
      case EOp::Repl: return fusable(e.b);
      case EOp::Resolve: return true;  // (looked at when it was made: lowerTristates)
      case EOp::Concat:
        for (uint32_t i = 0; i < k.extra[e.a]; ++i)
          if (!fusable(k.extra[e.a + 1 + i])) return false;
        return true;
      case EOp::Pow: return !k.exprs[e.a].isReal() && k.exprs[e.b].width <= 64 && fusable(e.a) && fusable(e.b);
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::Div:
      case EOp::Mod:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::LogAnd:
      case EOp::LogOr:
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr: return fusable(e.a) && fusable(e.b);
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe: return e.c != 2 && fusable(e.a) && fusable(e.b);
      case EOp::Cond: return fusable(e.a) && fusable(e.b) && fusable(e.c);
      case EOp::SysCall: {
        auto s = static_cast<Sys>(e.a);
        return (s == Sys::Signed || s == Sys::Unsigned || s == Sys::Clog2) && k.extra[e.b] == 1 &&
               k.exprs[k.extra[e.b + 1]].op != EOp::Empty && fusable(k.extra[e.b + 1]);
      }
      default: return false;
    }
  }
  // The value of an index that reads nothing. `constant`: it reads nothing.
  bool constIndex(uint32_t id, elab::I128& v, bool& constant) {
    std::vector<uint32_t> objs;
    k.collectReads(id, objs);
    constant = objs.empty();
    return constant && k.evalIndex(id, v);
  }
  bool constElem(uint32_t o, uint32_t indexList, uint32_t& elem, bool& constant) {  // false: no such element
    constant = true;
    for (uint32_t i = 0; i < k.extra[indexList] && constant; ++i) {
      std::vector<uint32_t> objs;
      k.collectReads(k.extra[indexList + 1 + i], objs);
      constant = objs.empty();
    }
    return constant && k.elemIndex(k.objects[o], indexList, elem);
  }
  // The bits of storage `id` reads, when only `mask` of its value matters (exactly [lo, lo + w), if w is given).
  void reads(uint32_t id, uint64_t mask, std::vector<Bits>& out, uint32_t lo1 = 0, uint32_t w1 = 0) {
    const Expr e = k.exprs[id];
    if (!w1 && mask == whole(e.width)) w1 = e.width;
    auto all = [&](uint32_t c) {
      reads(c, whole(k.exprs[c].width), out);
    };
    auto direct = [&](uint32_t c) {
      return k.exprs[c].op == EOp::Read || k.exprs[c].op == EOp::ReadElem;
    };
    switch (e.op) {
      case EOp::Const:
      case EOp::Scope:
      case EOp::Empty: return;
      case EOp::Read: {
        uint32_t o = k.rep(e.a);
        if (mask) out.push_back(Bits{o, 0, mask, lo1, w1});
        return;
      }
      case EOp::ReadElem: {
        uint32_t o = k.rep(e.a), elem = 0;
        bool constant = false;
        bool good = constElem(o, e.b, elem, constant);
        if (constant && !good) return;  // always x
        if (mask) out.push_back(Bits{o, good ? elem : kAny, mask, lo1, w1});
        if (!constant)
          for (uint32_t i = 0; i < k.extra[e.b]; ++i) all(k.extra[e.b + 1 + i]);
        return;
      }
      case EOp::PartSel: {
        int64_t lo = static_cast<int32_t>(e.b);
        if (!direct(e.a)) return all(e.a);
        if (const uint32_t of = k.exprs[e.a].width; of > 64) {
          const int64_t from = std::max<int64_t>(lo, 0), to = std::min<int64_t>(lo + int64_t(e.width), of);
          return to > from ? reads(e.a, touches(of, static_cast<uint64_t>(from), static_cast<uint32_t>(to - from)), out,
                                   static_cast<uint32_t>(from), static_cast<uint32_t>(to - from))
                           : void();
        }
        uint64_t m = mask & maskOf(e.width);
        m = lo >= 64 || lo <= -64 ? 0 : lo >= 0 ? m << lo : m >> -lo;
        m &= maskOf(k.exprs[e.a].width);
        const uint32_t first = m ? static_cast<uint32_t>(std::countr_zero(m)) : 0,
                       bits = static_cast<uint32_t>(std::popcount(m));  // (one run of bits, or not known)
        return reads(e.a, m, out, first, m == maskOf(bits) << first ? bits : 0);
      }
      case EOp::BitSel: {
        elab::I128 v = 0;
        bool constant = false;
        bool good = constIndex(e.b, v, constant);
        if (!constant || !direct(e.a)) return all(e.a), all(e.b);
        if (!good) return;
        int64_t at = elab::dimAt(k.extra, e.c).offset(v);
        if (at >= 0 && at < int64_t(k.exprs[e.a].width))
          reads(e.a, touches(k.exprs[e.a].width, static_cast<uint64_t>(at), 1), out, static_cast<uint32_t>(at), 1);
        return;
      }
      case EOp::Concat:
      case EOp::Resolve:
        for (uint32_t i = 0; i < k.extra[e.a]; ++i) all(k.extra[e.a + 1 + i]);
        return;
      case EOp::SysCall:
        for (uint32_t i = 0; i < k.extra[e.b]; ++i) all(k.extra[e.b + 1 + i]);
        return;
      case EOp::Repl: return all(e.b);
      case EOp::Cond: all(e.c); [[fallthrough]];
      case EOp::IdxPartSel:
      case EOp::Pow:
      case EOp::Add:
      case EOp::Sub:
      case EOp::Mul:
      case EOp::Div:
      case EOp::Mod:
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor:
      case EOp::LogAnd:
      case EOp::LogOr:
      case EOp::Shl:
      case EOp::Shr:
      case EOp::AShl:
      case EOp::AShr:
      case EOp::Lt:
      case EOp::Le:
      case EOp::Gt:
      case EOp::Ge:
      case EOp::Eq:
      case EOp::Ne:
      case EOp::CaseEq:
      case EOp::CaseNe: all(e.a), all(e.b); return;
      default: return all(e.a);  // the unary operators
    }
  }

  // ---- bodies ----
  bool target(uint32_t lval, uint32_t pc, bool nba, Body& b) {
    const LVal l = k.lvals[lval];
    if (l.op == LOp::Concat) {
      if (l.width > kWidest) return false;
      for (uint32_t i = 0; i < k.extra[l.a]; ++i)
        if (!target(k.extra[l.a + 1 + i], pc, nba, b)) return false;
      return true;
    }
    if (l.isReal || l.obj == kNone32) return false;
    uint32_t o = k.rep(l.obj);
    const Object& d = k.objects[o];
    if (!cell(o) || d.kind != ObjKind::Var) return false;
    Write w{Bits{o, 0, 0}, pc, nba, true};
    auto readIdx = [&](uint32_t e) {
      std::vector<Bits> r;
      reads(e, whole(k.exprs[e].width), r);
      for (const Bits& x : r) b.reads.emplace_back(pc, x);
    };
    if (l.index != kNone32) {
      if (k.extra[l.index] != d.dims.size()) return false;
      for (uint32_t i = 0; i < k.extra[l.index]; ++i)
        if (!index(k.extra[l.index + 1 + i])) return false;
      bool constant = false;
      if (!constElem(o, l.index, w.to.elem, constant)) {
        if (constant) return false;
        w.to.elem = kAny;
        w.exactBits = false;
        for (uint32_t i = 0; i < k.extra[l.index]; ++i) readIdx(k.extra[l.index + 1 + i]);
      }
    } else if (!d.dims.empty()) {
      return false;
    }
    switch (l.op) {
      case LOp::Whole:
      case LOp::Elem:
        if (l.width != d.width) return false;
        w.to.mask = whole(d.width), w.to.w = d.width;
        break;
      case LOp::Part: {
        int64_t lo = static_cast<int32_t>(l.a);
        if (lo < 0 || lo + l.width > d.width) return false;
        w.to.mask = touches(d.width, static_cast<uint64_t>(lo), l.width), w.to.lo = static_cast<uint32_t>(lo),
        w.to.w = l.width;
        break;
      }
      case LOp::Bit:
      case LOp::IdxPart: {
        if (!index(l.a)) return false;
        elab::I128 v = 0;
        bool constant = false;
        bool good = constIndex(l.a, v, constant);
        if (constant) {
          int64_t lo = !good ? -1 : l.op == LOp::Bit ? d.range.offset(v) : d.range.indexedLow(v, l.width, l.b != 0);
          if (lo < 0 || lo + l.width > d.width) return false;
          w.to.mask = touches(d.width, static_cast<uint64_t>(lo), l.width), w.to.lo = static_cast<uint32_t>(lo),
          w.to.w = l.width;
        } else {
          w.to.mask = whole(d.width);
          w.exactBits = false;
          readIdx(l.a);
        }
        break;
      }
      default: return false;
    }
    b.writes.push_back(w);
    return true;
  }
  // The ticks that a `<=` waits, if they are a constant.
  bool delayed(const Instr& in, uint64_t& d) const {
    d = 0;
    if (in.c == kNone32) return true;
    std::vector<uint32_t> objs;
    if (k.extra[in.c + 1] != 1 || (k.collectReads(k.extra[in.c + 2], objs), !objs.empty()) ||
        k.exprs[k.extra[in.c + 2]].op == EOp::SysCall)
      return false;
    d = k.delayOf(k.extra[in.c + 2], in.scope);
    return true;
  }
  // The body of `always @(...) body` (unrolled): instructions 1 .. n - 2, forward jumps, values the plan can hold.
  bool body(const Code& c, Body& b) {
    const uint32_t last = static_cast<uint32_t>(c.ins.size() - 1);
    auto read = [&](uint32_t e, uint32_t pc) {
      if (!fusable(e)) return false;
      std::vector<Bits> r;
      reads(e, whole(k.exprs[e].width), r);
      for (const Bits& x : r) b.reads.emplace_back(pc, x);
      return true;
    };
    for (uint32_t pc = 1; pc < last; ++pc) {
      const Instr& in = c.ins[pc];
      auto forward = [&](uint32_t to) {
        return to > pc && to <= last;
      };
      switch (in.op) {
        case SOp::Assign:
          if (!read(in.b, pc) || !target(in.a, pc, false, b)) return false;
          break;
        case SOp::AssignNB:
          if (!read(in.b, pc)) return false;
          if (uint64_t d = 0; !delayed(in, d) || (d != b.delay && std::any_of(b.writes.begin(), b.writes.end(),
                                                                              [](const Write& w) { return w.nba; })))
            return false;
          else
            b.delay = d;
          if (!target(in.a, pc, true, b)) return false;
          break;
        case SOp::JumpIfNot:
          if (!forward(in.a) || !read(in.b, pc)) return false;
          break;
        case SOp::Jump:
          if ((in.flags & 1) || (!forward(in.a) && !backJump(c, pc))) return false;
          break;
        case SOp::Case: {
          if (!read(in.a, pc) || !forward(in.c)) return false;
          const std::vector<uint32_t>& items = c.caseTables[in.b];
          for (uint32_t i = 0; i < items[0]; i += 2)
            if (!read(items[1 + i], pc) || k.exprs[items[1 + i]].width != k.exprs[in.a].width || !forward(items[2 + i]))
              return false;
          break;
        }
        case SOp::SysTask:
          if (!prints(in) || !readsOf(in, pc, b)) return false;
          b.says = true;
          break;
        case SOp::ScopeEnter:
        case SOp::ScopeLeave: break;
        default: return false;
      }
    }
    return true;
  }
  // The arguments of a system task: anything that changes nothing in the design (Kernel::sayOnly evaluates them).
  bool readsOf(const Instr& in, uint32_t pc, Body& b) {
    auto good = [&](uint32_t id, auto&& self) -> bool {
      const Expr& e = k.exprs[id];
      if (e.op == EOp::Call) return false;
      if (e.op == EOp::SysCall) {
        const Sys s = static_cast<Sys>(e.a);
        const bool pure = s == Sys::Signed || s == Sys::Unsigned || s == Sys::Time || s == Sys::Stime ||
                          s == Sys::Realtime || s == Sys::Rtoi || s == Sys::Itor || s == Sys::Realtobits ||
                          s == Sys::Bitstoreal || s == Sys::Clog2;
        if ((e.a & kUserSys) || (!pure && !(s == Sys::Random && !k.extra[e.b]))) return false;
      }
      bool all = true;
      Rewriter(k).children(e, [&](uint32_t c) { all = all && self(c, self); });
      return all;
    };
    for (uint32_t i = 0; i < k.extra[in.b]; ++i)
      if (!good(k.extra[in.b + 1 + i], good)) return false;
    std::vector<uint32_t> objs;
    for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
    for (uint32_t o : objs) b.reads.emplace_back(pc, Bits{k.rep(o), kAny, ~uint64_t(0)});
    return true;
  }
  template <class Fn>
  void successors(const Code& c, uint32_t pc, Fn&& to) {
    const Instr& in = c.ins[pc];
    switch (in.op) {
      case SOp::Jump: to(in.a); break;
      case SOp::JumpIfNot: to(pc + 1), to(in.a); break;
      case SOp::Case:
        for (uint32_t i = 0; i < c.caseTables[in.b][0]; i += 2) to(c.caseTables[in.b][2 + i]);
        to(in.c);
        break;
      default: to(pc + 1);
    }
  }
  // No path writes an observed variable twice, and every path writes the observed ones in
  // one order (that of their first statement): what `@(r)` sees is then the same whether the
  // writes are applied as they come or at the end.
  bool onceInOrder(const Code& c, const Body& b) {
    std::vector<uint32_t> rank;  // observed objects by first write
    for (const Write& w : b.writes)
      if (p.observed[w.to.obj] && std::find(rank.begin(), rank.end(), w.to.obj) == rank.end()) rank.push_back(w.to.obj);
    if (rank.empty()) return true;
    std::vector<uint32_t> done(c.ins.size(), 0);  // the highest rank (+ 1) written on a path to here
    size_t next = 0;
    for (uint32_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      if (backJump(c, pc))  // a turn of a loop, and another
        for (const Write& w : b.writes)
          if (w.pc >= c.ins[pc].a && w.pc < pc && p.observed[w.to.obj]) return false;
      for (; next < b.writes.size() && b.writes[next].pc <= pc; ++next) {
        const Write& w = b.writes[next];
        if (w.pc != pc || !p.observed[w.to.obj]) continue;
        uint32_t r = static_cast<uint32_t>(std::find(rank.begin(), rank.end(), w.to.obj) - rank.begin()) + 1;
        if (r <= done[pc]) return false;
        done[pc] = r;
      }
      successors(c, pc, [&](uint32_t to) { done[to] = std::max(done[to], done[pc]); });
    }
    return true;
  }
  // Whether some path gives a bit of `obj` a value twice: it may change and change back within the time step.
  bool twice(const Code& c, const Body& b, uint32_t obj) {
    std::vector<uint64_t> done(c.ins.size(), 0);
    size_t next = 0;
    for (uint32_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      if (backJump(c, pc)) return true;
      for (; next < b.writes.size() && b.writes[next].pc <= pc; ++next) {
        const Write& w = b.writes[next];
        if (w.pc != pc || w.to.obj != obj) continue;
        if (done[pc] & w.to.mask) return true;
        done[pc] |= w.to.mask;
      }
      successors(c, pc, [&](uint32_t to) { done[to] |= done[pc]; });
    }
    return false;
  }
  // Nothing the body writes (or only `obj`) is read before every path to the read has written it, bit by bit and
  // element by element. `latch`: a path to the end leaves some of it unwritten. `known`: of the paths that selectors
  // without unknown bits take.
  bool writesFirst(const Code& c, const Body& b, uint32_t obj = kNone32, bool* latch = nullptr, bool known1 = false) {
    constexpr uint32_t kMostWords = 1u << 14;
    struct Own {
      uint32_t at = 0, words = 1, count = 1, width = 1;  // its first word, words of an element
      std::vector<uint8_t> written;                      // per element: the body writes it
    };
    std::map<uint32_t, Own> own;
    uint32_t words = 0;
    for (const Write& w : b.writes) {
      if (obj != kNone32 && w.to.obj != obj) continue;
      auto [it, isNew] = own.try_emplace(w.to.obj);
      Own& o = it->second;
      if (isNew) {
        const Object& d = k.objects[w.to.obj];
        o.at = words, o.words = (d.width + 63) / 64, o.count = d.count, o.width = d.width;
        o.written.assign(o.count, 0);
        if (uint64_t(words) + uint64_t(o.words) * o.count > kMostWords) return false;
        words += o.words * o.count;
      }
      if (w.to.elem == kAny)
        std::fill(o.written.begin(), o.written.end(), 1);
      else
        o.written[w.to.elem] = 1;
    }
    if (own.empty()) return true;
    using Def = std::vector<uint64_t>;  // the bits that every path to a statement has written
    std::map<uint32_t, Def> at;         // of the statements that some jump goes to and that are still to come
    at[1] = Def(words, 0);
    auto bitsOf = [](uint32_t lo, uint32_t w, uint32_t word) {  // [lo, lo + w) within that word
      const uint64_t from = std::max<uint64_t>(lo, uint64_t(word) * 64),
                     to = std::min<uint64_t>(uint64_t(lo) + w, uint64_t(word) * 64 + 64);
      return to > from ? maskOf(static_cast<uint32_t>(to - from)) << from % 64 : 0;
    };
    const uint32_t last = static_cast<uint32_t>(c.ins.size() - 1);
    size_t r = 0, w = 0;  // both lists are in the order of the statements
    for (uint32_t pc = 1; pc < last; ++pc) {
      const size_t r0 = r, w0 = w;
      while (r < b.reads.size() && b.reads[r].first == pc) ++r;
      while (w < b.writes.size() && b.writes[w].pc == pc) ++w;
      auto here = at.find(pc);
      if (here == at.end()) continue;  // never reached
      Def def = std::move(here->second);
      at.erase(here);
      for (size_t i = r0; i < r; ++i) {
        const Bits& x = b.reads[i].second;
        auto it = own.find(x.obj);
        if (it == own.end()) continue;
        const Own& o = it->second;
        const uint64_t g = grain(o.width);
        for (uint32_t e = x.elem == kAny ? 0 : x.elem; e < (x.elem == kAny ? o.count : x.elem + 1); ++e) {
          if (!o.written[e]) {  // it only reads that one
            if (obj != kNone32) return false;
            continue;
          }
          for (uint32_t n = 0; n < o.words; ++n) {
            uint64_t need = x.w ? bitsOf(x.lo, x.w, n) : g == 1 ? x.mask & maskOf(o.width) : 0;
            if (g > 1 && !x.w)
              for (uint64_t m = x.mask; m; m &= m - 1) {
                const uint64_t from = static_cast<uint64_t>(std::countr_zero(m)) * g;
                if (from < o.width)
                  need |= bitsOf(static_cast<uint32_t>(from),
                                 static_cast<uint32_t>(std::min<uint64_t>(g, o.width - from)), n);
              }
            if (need & ~def[o.at + e * o.words + n]) return false;
          }
        }
      }
      for (size_t i = w0; i < w; ++i) {
        const Write& x = b.writes[i];
        if (auto it = own.find(x.to.obj); it != own.end() && x.exactBits)
          for (uint32_t n = 0; n < it->second.words; ++n)
            def[it->second.at + x.to.elem * it->second.words + n] |= bitsOf(x.to.lo, x.to.w, n);
      }
      size_t left = 0;
      std::vector<uint32_t> to;
      auto on = [&](uint32_t t) {
        if (t > pc) to.push_back(t);  // (back to the test of a loop: more is written there than the first time)
      };
      if (known1 && c.ins[pc].op == SOp::Case && namesAll(c, c.ins[pc])) {
        const std::vector<uint32_t>& t = c.caseTables[c.ins[pc].b];
        for (uint32_t i = 0; i < t[0]; i += 2) on(t[2 + i]);
      } else {
        successors(c, pc, on);
      }
      std::sort(to.begin(), to.end());
      to.erase(std::unique(to.begin(), to.end()), to.end());
      for (uint32_t t : to) {
        ++left;
        if (auto [it, isNew] = at.try_emplace(t); !isNew) {
          for (size_t i = 0; i < words; ++i) it->second[i] &= def[i];
        } else {
          it->second = left == to.size() ? std::move(def) : def;
        }
      }
    }
    if (latch)
      if (auto it = at.find(last); it != at.end())
        for (auto& [id, o] : own)
          for (uint32_t e = 0; e < o.count; ++e)
            for (uint32_t n = 0; n < o.words && o.written[e]; ++n)
              *latch = *latch || (bitsOf(0, o.width, n) & ~it->second[o.at + e * o.words + n]);
    return true;
  }
  // The items of a `case` are constants, and every value of the selector is among them.
  bool namesAll(const Code& c, const Instr& in) const {
    const std::vector<uint32_t>& t = c.caseTables[in.b];
    const uint32_t w = k.exprs[selector(k, in.a)].width;
    if (in.flags || w > 12 || t[0] / 2 < (1u << w)) return false;
    std::vector<uint8_t> named(size_t(1) << w, 0);
    size_t n = 0;
    for (uint32_t i = 0; i < t[0]; i += 2) {
      const Expr& e = k.exprs[t[1 + i]];
      if (e.op != EOp::Const || e.width > 64 || k.consts[e.a].b()[0] || k.consts[e.a].a()[0] >> w) continue;
      n += !std::exchange(named[k.consts[e.a].a()[0]], 1);
    }
    return n == named.size();
  }
  // A body that runs to its end whatever happens: no timing control, no task call.
  bool runsThrough(const Code& c) {
    for (size_t pc = 1; pc + 1 < c.ins.size(); ++pc) {
      const Instr& in = c.ins[pc];
      switch (in.op) {
        case SOp::Assign:
        case SOp::Show:
        case SOp::Eval:
        case SOp::AssignTemp:
        case SOp::Jump:
        case SOp::JumpIfNot:
        case SOp::Case:
        case SOp::RepeatBegin:
        case SOp::RepeatTest:
        case SOp::ScopeEnter:
        case SOp::ScopeLeave:
        case SOp::Trigger: break;
        case SOp::AssignNB:
          if (in.c != kNone32 && k.extra[in.c + 1] != 1) return false;
          break;
        case SOp::SysTask:
          if (in.a & kUserSys) return false;
          break;
        default: return false;
      }
    }
    return true;
  }

  bool possible() {
    const char *e = std::getenv("VAMSC_DIG_PLAN"), *tell = std::getenv("VAMSC_DIG_STATS");
    if (e && e[0] == '0') return false;
    const bool is = mayPlan();
    if (!is && tell && tell[0] == '3')
      std::fprintf(
          stderr,
          "vamsc digital: no static schedule: a VPI application, driver access, SDF annotation or $dumpports\n");
    return is;
  }
  bool mayPlan() {
    if (k.vpiOn || !k.driverUpdates.empty() || !k.segregated.empty() || !k.accessNet.empty()) return false;
    for (uint8_t c : k.connectScope)
      if (c) return false;
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        if (in.op == SOp::SysTask && !(in.a & kUserSys) &&
            (static_cast<Sys>(in.a) == Sys::SdfAnnotate || static_cast<Sys>(in.a) == Sys::Dumpports))
          return false;
      }
    for (const Expr& x : k.exprs)
      if (x.op == EOp::SysCall && ((x.a & kUserSys) || (x.a >= static_cast<uint32_t>(Sys::DriverCount) &&
                                                        x.a < static_cast<uint32_t>(Sys::Count))))
        return false;
    return true;
  }

  // A logic gate without delay and with the default strengths is a continuous assignment of
  // its function (7.2, 7.3: a z input reads as x, which the bitwise operators do too).
  void lowerGates() {
    std::vector<uint32_t> now(k.gates.size(), kNone32);
    uint32_t kept = 0;
    auto add = [&](EOp op, uint32_t a, uint32_t b, uint32_t node) {
      Expr e;
      e.op = op, e.width = 1, e.a = a, e.b = b, e.node = node;
      k.exprs.push_back(e);
      return static_cast<uint32_t>(k.exprs.size() - 1);
    };
    std::vector<Gate> rest;
    for (uint32_t i = 0; i < k.gates.size(); ++i) {
      Gate& g = k.gates[i];
      bool logic = g.kind <= GateKind::Not && g.delays == 0 && g.str0 == 6 && g.str1 == 6 &&
                   g.outputs.size() == g.outDrivers.size() && !g.inputs.empty();
      for (uint32_t e : g.inputs) logic = logic && k.exprs[e].width == 1;
      if (!logic) {
        now[i] = kept++;
        rest.push_back(std::move(g));
        continue;
      }
      bool one = g.kind == GateKind::Buf || g.kind == GateKind::Not;
      EOp op = g.kind == GateKind::And || g.kind == GateKind::Nand ? EOp::BitAnd
               : g.kind == GateKind::Or || g.kind == GateKind::Nor ? EOp::BitOr
                                                                   : EOp::BitXor;
      bool inverted =
          g.kind == GateKind::Nand || g.kind == GateKind::Nor || g.kind == GateKind::Xnor || g.kind == GateKind::Not;
      uint32_t e = g.inputs[0];
      for (size_t n = 1; n < g.inputs.size() && !one; ++n) e = add(op, e, g.inputs[n], g.node);
      if (inverted)
        e = add(EOp::BitNot, e, 0, g.node);
      else if (one || g.inputs.size() == 1)
        e = add(EOp::BitNot, add(EOp::BitNot, e, 0, g.node), 0, g.node);
      for (size_t o = 0; o < g.outputs.size(); ++o) {
        ContAssign a;
        a.lval = g.outputs[o], a.expr = e, a.scope = g.scope, a.node = g.node;
        a.drivers.push_back(g.outDrivers[o]);
        const uint32_t id = static_cast<uint32_t>(k.assigns.size());
        k.assigns.push_back(std::move(a));
        std::vector<uint32_t> objs;
        k.collectReads(e, objs);
        std::sort(objs.begin(), objs.end());
        objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
        for (uint32_t r : objs) k.watch(r, Watch{Watch::Assign, id});
      }
    }
    const bool all = rest.size() == k.gates.size();
    k.gates = std::move(rest);
    if (all) return;
    for (std::vector<Watch>& ws : k.watchers) {
      std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Gate && now[w.id] == kNone32; });
      for (Watch& w : ws)
        if (w.kind == Watch::Gate) w.id = now[w.id];
    }
  }

  // A net that several drivers share, or a bufif gate drives: each `assign` gets a net of its own, and one more
  // assignment puts them together (EOp::Resolve). All must be strong and without delay, and drive the same bits; and
  // nobody may see strengths: a bufif with an unknown enable drives 0 or nothing (7.10.2), which the value x does not
  // say. Weaker constant drivers under them (`pullup`, `tri1`, `assign (weak0, weak1) w = 1`), and the wired nets
  // of 4.6.2, are a kind of that expression.
  std::vector<uint8_t> ranged;  // per object: such a net
  std::vector<uint8_t>
      resolved;  // ... of another type than `wire`, or with a weak driver: it has one strong driver now
  // Whether some net may have two drivers of the same bits, a bufif gate, a pull or a wired type. (Most designs have
  // none: a few comparisons a driver.)
  static bool plainNet(NetType t) {
    return t == NetType::Wire || t == NetType::Tri || t == NetType::Uwire || t == NetType::None;
  }
  bool sharesNets() const {
    if (std::ranges::any_of(k.gates,
                            [](const Gate& g) {
                              return (g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Notif1) ||
                                     g.kind == GateKind::Pullup || g.kind == GateKind::Pulldown;
                            }) ||
        std::ranges::any_of(k.drivers, [](const Driver& d) { return d.str0 != 6 || d.str1 != 6; }) ||
        std::ranges::any_of(k.objects, [](const Object& o) { return o.kind == ObjKind::Net && !plainNet(o.net); }))
      return true;
    for (const std::vector<uint32_t>& ds : k.objDrivers)
      for (size_t i = 1; i < ds.size(); ++i) {
        const Driver &p = k.drivers[ds[i - 1]], &q = k.drivers[ds[i]];
        if (p.elem > q.elem || (p.elem == q.elem && p.lo >= q.lo))
          return true;  // (in rising order no two are of the same bits)
      }
    return false;
  }
  void lowerTristates() {
    ranged.assign(k.objects.size(), 0), resolved.assign(k.objects.size(), 0);
    if (!sharesNets()) return;
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins)
        if (in.op == SOp::SysTask && !(in.a & kUserSys)) {
          for (uint32_t i = 0; i < k.extra[in.b]; ++i)
            if (const Expr& e = k.exprs[k.extra[in.b + 1 + i]]; e.op == EOp::Const && (e.flags & elab::EF_String)) {
              std::string t = lv::toChars(k.consts[e.a]);
              for (size_t at = t.find('%'); at != std::string::npos; at = t.find('%', at + 1)) {
                size_t j = at + 1;
                while (j < t.size() && (t[j] == '-' || (t[j] >= '0' && t[j] <= '9'))) ++j;
                if (j < t.size() && (t[j] == 'v' || t[j] == 'V')) return;
                at = std::max(at, j - 1) + (j < t.size() && t[j] == '%');
              }
            }
        }
    findWeak();
    std::vector<uint32_t> ownerOf(k.drivers.size(), kNone32), gateOf(k.drivers.size(), kNone32);
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
    for (uint32_t i = 0; i < k.gates.size(); ++i)
      for (uint32_t d : k.gates[i].outDrivers) gateOf[d] = i;
    std::vector<uint8_t> gone(k.gates.size(), 0);
    known.assign(k.exprs.size(), -1);
    // One gate has one output: a gate is replaced with its net or not at all.
    auto good = [&](uint32_t d, uint32_t o) {
      const Driver& dr = k.drivers[d];
      if (dr.str0 != 6 || dr.str1 != 6 || !dr.strength.empty() || dr.lo < 0 ||
          uint64_t(dr.lo) + dr.width > k.objects[o].width || dr.width > kWidest)
        return false;
      if (gateOf[d] != kNone32) {
        const Gate& g = k.gates[gateOf[d]];
        return g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Notif1 && g.delays == 0 && g.str0 == 6 &&
               g.str1 == 6 && g.outDrivers.size() == 1 && g.inputs.size() == 2 && k.exprs[g.inputs[0]].width == 1 &&
               k.exprs[g.inputs[1]].width == 1 && fusable(g.inputs[0]) && fusable(g.inputs[1]);
      }
      if (ownerOf[d] == kNone32) return false;
      const ContAssign& a = k.assigns[ownerOf[d]];
      return !a.collapsed && !a.delays && !a.sdfDelay && !a.isReal && a.str0 == 6 && a.str1 == 6 &&
             !(a.isPort && readsWeak(a.expr)) && (a.pathOut == kNone32 || a.pathInside || k.portPaths.empty()) &&
             fusable(a.expr);
    };
    const uint32_t nObj = static_cast<uint32_t>(std::min(k.objects.size(), k.objDrivers.size()));
    Rewriter w(k);
    // A port that passes the net on to one with other drivers: these would tell 0 or nothing from x.
    std::vector<uint8_t> passed(k.objects.size(), 0);
    for (const Gate& g : k.gates) {  // ... and so does a switch, strengths and all (7.10)
      if (g.kind < GateKind::Nmos || g.kind > GateKind::Rcmos || g.inputs.empty()) continue;
      std::vector<uint32_t> objs;
      k.collectReads(g.inputs[0], objs);
      for (uint32_t o : objs) passed[k.rep(o)] = 1;
    }
    for (bool more = true; more;) {
      more = false;
      for (const ContAssign& a : k.assigns) {
        if (!a.isPort || a.collapsed) continue;
        bool shared = false;
        for (uint32_t d : a.drivers)
          if (const uint32_t t = k.drivers[d].obj; t != kNone32)
            shared = shared || passed[k.rep(t)] ||
                     (k.rep(t) < k.objDrivers.size() && k.objDrivers[k.rep(t)].size() > a.drivers.size());
        if (!shared) continue;
        std::vector<uint32_t> objs;
        k.collectReads(a.expr, objs);
        for (uint32_t o : objs)
          if (!std::exchange(passed[k.rep(o)], 1)) more = true;
      }
    }
    for (uint32_t o = 0; o < nObj; ++o) {
      if (const std::vector<uint32_t>& one = k.objDrivers[o];
          plainNet(k.objects[o].net) && (one.empty() || (one.size() == 1 && gateOf[one[0]] == kNone32 &&
                                                         k.drivers[one[0]].str0 == 6 && k.drivers[one[0]].str1 == 6)))
        continue;  // nothing shared
      const Object t = k.objects[o];
      std::vector<uint32_t> ds = k.objDrivers[o];
      const bool plain = plainNet(t.net);
      const uint32_t wired = t.net == NetType::Wand || t.net == NetType::Triand ? 3
                             : t.net == NetType::Wor || t.net == NetType::Trior ? 4
                                                                                : 0;
      if (ds.empty() || k.rep(o) != o || t.kind != ObjKind::Net ||
          (!plain && !wired && t.net != NetType::Tri0 && t.net != NetType::Tri1) || !cell(o) || k.netDelays.count(o) ||
          (o < k.objSwitches.size() && !k.objSwitches[o].empty()))
        continue;
      std::map<std::tuple<uint32_t, int32_t, uint32_t>, std::vector<uint32_t>> places;  // (element, bits) -> drivers
      bool all = true, some = !plain;
      // What pulls it, bit by bit: 1 to 1, 2 to 0.
      std::vector<uint8_t> pull(t.width, t.net == NetType::Tri1 ? 1 : t.net == NetType::Tri0 ? 2 : 0);
      std::vector<uint32_t> weaker;
      std::erase_if(ds, [&](uint32_t d) {
        const int8_t to = pulls(d, gateOf, ownerOf);
        if (!to) return false;
        const Driver& dr = k.drivers[d];
        weaker.push_back(d), some = true;
        all = all && t.count == 1 && dr.lo >= 0 && uint64_t(dr.lo) + dr.width <= t.width && !wired;
        for (uint32_t i = 0; i < dr.width && all; ++i) {
          const uint8_t mine = to > 0 ? to : pullOf(d, ownerOf, i);  // (a constant of many bits)
          uint8_t& was = pull[static_cast<uint32_t>(dr.lo) + i];
          all = mine && (!was || was == mine), was = mine;
        }
        return true;
      });
      const bool pulled = std::ranges::any_of(pull, [](uint8_t v) { return v != 0; });
      if (ds.empty() || (t.count > 1 && !plain)) continue;
      for (uint32_t d : ds) {
        const Driver& dr = k.drivers[d];
        std::vector<uint32_t>& same = places[{dr.elem, dr.lo, dr.width}];
        same.push_back(d);
        some = some || same.size() > 1 || gateOf[d] != kNone32;
        all = all && dr.elem < t.count;
      }
      if (!some || !all) continue;
      std::tuple<uint32_t, int64_t> end{0, 0};
      for (auto& [at, same] : places) {  // no two that overlap in part
        const auto [elem, lo, width] = at;
        all = all && !(std::get<0>(end) == elem && lo < std::get<1>(end));
        end = {elem, int64_t(lo) + width};
        if (same.size() > 1 || gateOf[same[0]] != kNone32 || pulled || wired)
          for (uint32_t d : same) all = all && good(d, o);
        for (uint32_t i = 1; i < width && all; ++i)
          all = pull[static_cast<uint32_t>(lo) + i] == pull[static_cast<uint32_t>(lo)];
      }
      const bool gated = std::any_of(ds.begin(), ds.end(), [&](uint32_t d) { return gateOf[d] != kNone32; });
      if (!all || ((gated || pulled || wired) && passed[o])) continue;
      if (pulled) {  // the bits that nothing else drives
        std::vector<uint8_t> driven(t.width, 0);
        for (auto& [at, same] : places) std::fill_n(driven.begin() + std::get<1>(at), std::get<2>(at), 1);
        for (uint32_t b = 0; b < t.width; ++b)
          if (!driven[b] && pull[b]) places[{0, static_cast<int32_t>(b), 1}];
      }
      ranged[o] = gated || pulled || wired, resolved[o] = pulled || wired;
      for (uint32_t d : weaker) {
        std::erase(k.objDrivers[o], d);
        if (gateOf[d] != kNone32)
          gone[gateOf[d]] = 1;
        else
          k.assigns[ownerOf[d]].collapsed = true, k.assigns[ownerOf[d]].drivers.clear();
        k.drivers[d].obj = kNone32;
      }
      for (auto& [at, same] : places) {
        const auto [elem, lo, width] = at;
        if (same.size() == 1 && gateOf[same[0]] == kNone32 && !pulled && !wired) continue;
        std::vector<uint32_t> list, reads;
        uint32_t scope = t.scope, node = 0;
        for (uint32_t d : same) {
          if (const uint32_t g = gateOf[d]; g != kNone32) {
            const Gate& gate = k.gates[g];
            auto inverted = [&](uint32_t e) {
              Expr n;
              n.op = EOp::BitNot, n.width = 1, n.a = e, n.node = gate.node;
              return w.add(n);
            };
            const bool inv = gate.kind == GateKind::Notif0 || gate.kind == GateKind::Notif1,
                       low = gate.kind == GateKind::Bufif0 || gate.kind == GateKind::Notif0;
            const uint32_t v = gate.inputs[0], en = gate.inputs[1];
            list.push_back(inv ? inverted(v) : v), list.push_back(low ? inverted(en) : en);
            scope = gate.scope, node = gate.node;
            gone[g] = 1;
            continue;
          }
          const ContAssign& a = k.assigns[ownerOf[d]];
          scope = a.scope, node = a.node;
          const uint32_t own = w.object(o, width);
          k.objects[own].kind = ObjKind::Net, k.objects[own].net = NetType::Wire;
          k.drivers[d].obj = own, k.drivers[d].elem = 0, k.drivers[d].lo = 0;
          k.objDrivers.resize(k.objects.size());
          k.objDrivers[own].push_back(d);
          std::erase(k.objDrivers[o], d);
          Expr none;
          none.op = EOp::Empty;
          list.push_back(w.read(own, 0, node)), list.push_back(w.add(none));
        }
        for (uint32_t d : same)
          if (gateOf[d] != kNone32) std::erase(k.objDrivers[o], d);
        Expr r;
        r.op = EOp::Resolve, r.width = width, r.a = static_cast<uint32_t>(k.extra.size()), r.node = node,
        r.c = wired ? wired : pull[static_cast<uint32_t>(lo)];
        k.extra.push_back(static_cast<uint32_t>(list.size()));
        k.extra.append(list.begin(), list.end());
        ContAssign a;
        a.expr = w.add(r), a.scope = scope, a.node = node;
        LVal l;
        l.op = LOp::Part, l.obj = o, l.width = width, l.a = static_cast<uint32_t>(lo), l.node = node;
        k.lvals.push_back(l);
        a.lval = static_cast<uint32_t>(k.lvals.size() - 1);
        Driver dr;
        dr.obj = o, dr.elem = elem, dr.lo = lo, dr.width = width, dr.value = LogicVec::filled(width, Bit::Z),
        dr.scope = scope;
        a.drivers.push_back(static_cast<uint32_t>(k.drivers.size()));
        k.objDrivers[o].push_back(a.drivers[0]);
        k.drivers.push_back(std::move(dr));
        ownerOf.push_back(static_cast<uint32_t>(k.assigns.size())), gateOf.push_back(kNone32);
        const uint32_t id = static_cast<uint32_t>(k.assigns.size()), expr = a.expr;
        k.assigns.push_back(std::move(a));
        k.collectReads(expr, reads);
        for (uint32_t& x : reads) x = k.rep(x);
        std::sort(reads.begin(), reads.end());
        reads.erase(std::unique(reads.begin(), reads.end()), reads.end());
        k.watchers.resize(k.objects.size());
        for (uint32_t x : reads) k.watch(x, Watch{Watch::Assign, id});
        known.resize(k.exprs.size(), -1);
      }
    }
    dropGates(gone);
    ranged.resize(k.objects.size(), 0), resolved.resize(k.objects.size(), 0);
    weak.clear();  // (found again)
  }
  // A constant driver weaker than strong: 1 it pulls to 1, 2 to 0, -1 a vector (pullOf); 0: it is none.
  int8_t pulls(uint32_t d, const std::vector<uint32_t>& gateOf, const std::vector<uint32_t>& ownerOf) {
    const Driver& dr = k.drivers[d];
    if (dr.str0 >= 6 || dr.str1 >= 6 || !dr.strength.empty()) return 0;
    if (gateOf[d] != kNone32) {
      const Gate& g = k.gates[gateOf[d]];
      return g.outDrivers.size() != 1                  ? 0
             : g.kind == GateKind::Pullup && dr.str1   ? 1
             : g.kind == GateKind::Pulldown && dr.str0 ? 2
                                                       : 0;
    }
    if (ownerOf[d] == kNone32 || !dr.str0 || !dr.str1) return 0;
    const ContAssign& a = k.assigns[ownerOf[d]];
    std::vector<uint32_t> objs;
    k.collectReads(a.expr, objs);
    if (!objs.empty() || a.collapsed || a.delays || a.sdfDelay || a.isReal || a.isPort || a.drivers.size() != 1 ||
        !fusable(a.expr) || k.evalVec(a.expr).hasUnknown())
      return 0;
    return -1;
  }
  uint8_t pullOf(uint32_t d, const std::vector<uint32_t>& ownerOf, uint32_t bit) {
    const LogicVec v = k.evalVec(k.assigns[ownerOf[d]].expr);
    return bit < v.width() && v.bit(bit) == Bit::One ? 1 : 2;
  }
  void dropGates(const std::vector<uint8_t>& gone) {
    if (std::find(gone.begin(), gone.end(), 1) == gone.end()) return;
    std::vector<uint32_t> now(k.gates.size(), kNone32);
    std::vector<Gate> rest;
    for (uint32_t i = 0; i < k.gates.size(); ++i)
      if (!gone[i]) now[i] = static_cast<uint32_t>(rest.size()), rest.push_back(std::move(k.gates[i]));
    k.gates = std::move(rest);
    for (std::vector<Watch>& ws : k.watchers) {
      std::erase_if(ws, [&](const Watch& w) { return w.kind == Watch::Gate && now[w.id] == kNone32; });
      for (Watch& w : ws)
        if (w.kind == Watch::Gate) w.id = now[w.id];
    }
  }

  // ---- the plan ----
  std::vector<Body> bodies;       // per process that has one
  std::vector<Code> flat;         // ... its code with the loops written out
  std::vector<const char*> why;   // per process: it runs by events (VAMSC_DIG_STATS=3)
  std::vector<Plan::Keep> keeps;  // per process of the sweep: what its text says that it may keep (Plan::keepOf: what
                                  // of that the kernels can hold)
  std::vector<uint8_t> late;      // ... that writes with `<=`
  std::vector<uint8_t>
      earlyClock;  // per object: its edges come before anything else happens in their time step (staysLate)
  std::vector<std::vector<Bits>> assignReads, assignWrites;
  std::vector<uint32_t> ownerOf;  // driver -> its assignment

  // Nets that can have a value of another strength than strong: their type, a driver, a switch, or a
  // port connection to such a net makes them so.
  std::vector<uint8_t> weak;
  uint8_t readsWeak(uint32_t expr) {  // 1: such a net; 2: but only one of lowerTristates
    if (weak.empty()) findWeak();
    std::vector<uint32_t> objs;
    k.collectReads(expr, objs);
    uint8_t is = 0;
    for (uint32_t o : objs)
      if (const uint8_t v = weak[k.rep(o)]; v && is != 1) is = v;
    return is;
  }
  void findWeak() {
    weak.assign(k.objects.size(), 0);
    for (uint32_t o = 0; o < weak.size(); ++o) {
      const Object& t = k.objects[o];
      const bool plain = plainNet(t.net);
      weak[o] = t.kind == ObjKind::Net && ((!plain && !(o < resolved.size() && resolved[o])) ||
                                           (o < k.objSwitches.size() && !k.objSwitches[o].empty()));
    }
    auto mark = [&](const Driver& d) {
      if (d.obj != kNone32) weak[k.rep(d.obj)] = 1;
    };
    for (const Driver& d : k.drivers)
      if (d.str0 != 6 || d.str1 != 6 || !d.strength.empty()) mark(d);
    for (uint32_t o = 0; o < ranged.size();
         ++o)  // (its value is x where a bufif may drive or not: nobody but another resolution can tell)
      if (ranged[o] && !weak[o]) weak[o] = 2;
    for (const Gate& g : k.gates)
      if ((g.kind >= GateKind::Bufif0 && g.kind <= GateKind::Rcmos) || g.kind == GateKind::Pullup ||
          g.kind == GateKind::Pulldown)
        for (uint32_t d : g.outDrivers) mark(k.drivers[d]);
    for (bool more = std::any_of(weak.begin(), weak.end(), [](uint8_t v) { return v != 0; }); more;) {
      more = false;
      for (const ContAssign& a : k.assigns) {
        if (!a.isPort || a.collapsed || a.isReal) continue;
        const uint8_t from = readsWeak(a.expr);
        for (uint32_t d : a.drivers) {
          if (!from || k.drivers[d].obj == kNone32) continue;
          uint8_t& to = weak[k.rep(k.drivers[d].obj)];
          if (to == 0 || (to == 2 && from == 1)) to = from, more = true;
        }
      }
    }
  }

  bool assignOk(uint32_t id) {
    const ContAssign& a = k.assigns[id];
    if (a.collapsed || a.delays || a.sdfDelay || a.isReal ||
        (a.pathOut != kNone32 && !a.pathInside && !k.portPaths.empty()))
      return false;
    if (k.lvals[a.lval].width > kWidest || !fusable(a.expr)) return false;
    if (a.isPort && readsWeak(a.expr) == 1) return false;  // it has strengths to pass on
    for (uint32_t d : a.drivers) {
      const Driver& dr = k.drivers[d];
      if (dr.obj == kNone32 || dr.str0 != 6 || dr.str1 != 6 || !dr.strength.empty() || dr.lo < 0) return false;
      uint32_t o = k.rep(dr.obj);
      const Object& t = k.objects[o];
      bool plain = plainNet(t.net);
      if (t.kind != ObjKind::Net || (!plain && !(o < resolved.size() && resolved[o])) || !cell(o) ||
          dr.elem >= t.count || uint64_t(dr.lo) + dr.width > t.width || k.netDelays.count(o))
        return false;
      if (o < k.objSwitches.size() && !k.objSwitches[o].empty()) return false;
    }
    return true;
  }

  // Every variable the statements of `c` read.
  void markReads(const Code& c, std::vector<uint8_t>& read, bool skip) {
    if (skip) return;
    std::vector<uint32_t> objs;
    for (const Instr& in : c.ins) {
      switch (in.op) {
        case SOp::Case:
          k.collectReads(in.a, objs);
          for (uint32_t i = 0; i < k.extra[in.b]; i += 2) k.collectReads(k.extra[in.b + 1 + i], objs);
          break;
        case SOp::Assign:
        case SOp::AssignNB:
        case SOp::Eval:
        case SOp::JumpIfNot:
        case SOp::RepeatBegin:
        case SOp::Delay:
        case SOp::WaitCond:
        case SOp::Force:
        case SOp::ProcAssign: k.collectReads(in.b, objs); break;
        case SOp::SysTask:
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
          break;
        case SOp::CallTask:
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 2 + 2 * i], objs);
          break;
        default: break;
      }
    }
    for (uint32_t o : objs) read[k.rep(o)] = 1;
  }

  // Whether something dumps the variables, those of functions and tasks too (18.1.2): 1 from before the first call on,
  // that is with a $dumpvars that an `initial` comes to before it waits; 2 perhaps later: what the last call left has
  // to be there.
  uint8_t dumped() const {
    if (std::ranges::none_of(k.codes, [](const Code& c) { return std::ranges::any_of(c.ins, dumps); })) return 0;
    std::vector<uint8_t> starts(k.codes.size(), 0);
    for (uint32_t i = 0; i < k.processes.size(); ++i)
      starts[k.processes[i].first] = !(i < k.processIsAlways.size() && k.processIsAlways[i]);
    uint8_t is = 0;
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      bool waits = !starts[c];
      for (uint32_t pc = 0; pc < k.codes[c].ins.size(); ++pc) {
        const Instr& in = k.codes[c].ins[pc];
        waits = waits || in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond ||
                in.op == SOp::Fork || in.op == SOp::CallTask;
        if (!dumps(in) || static_cast<Sys>(in.a) != Sys::Dumpvars) continue;
        const bool again = std::any_of(k.codes[c].ins.begin() + pc, k.codes[c].ins.end(),
                                       [&](const Instr& j) { return j.op == SOp::Jump && j.a <= pc; });
        is = std::max(is, waits || again ? uint8_t(2) : uint8_t(1));
      }
    }
    return is;
  }

  // What a dump may show: everything that some $dumpvars selects.
  void findDumped() {
    std::vector<std::pair<uint32_t, int64_t>> from;
    std::vector<uint32_t> objs;
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        if (!dumps(in) || static_cast<Sys>(in.a) != Sys::Dumpvars) continue;
        const uint32_t n = k.extra[in.b], *args = &k.extra[in.b + 1];
        int64_t levels = 0;
        if (n && k.exprs[args[0]].op == EOp::Const && !lv::toInt64(k.consts[k.exprs[args[0]].a], false, levels))
          levels = 0;
        if (n <= 1)
          for (uint32_t t : k.topScopes) from.emplace_back(t, levels);
        for (uint32_t i = 1; i < n; ++i)
          if (const Expr& e = k.exprs[args[i]]; e.op == EOp::Scope)
            from.emplace_back(e.a, levels);
          else if (e.op == EOp::Read)
            objs.push_back(e.a);
      }
    if (from.empty() && objs.empty()) return;
    p.dumped.assign(k.objects.size(), 0);
    const std::vector<uint8_t> selected = k.dumpSelects(from, objs);
    for (uint32_t o = 0; o < selected.size() && o < p.madeObjects; ++o)
      if (selected[o] && k.objects[o].dims.empty()) p.dumped[k.rep(o)] = 1;
    p.shows = std::ranges::any_of(k.codes, [&](const Code& c) {
      return std::ranges::any_of(
          c.ins, [&](const Instr& in) { return in.op == SOp::Show && p.dumped[k.rep(k.lvals[in.a].obj)]; });
    });
  }

  void spell(const Rewriter& w, uint32_t id,
             std::vector<uint32_t>& to) const {  // an expression as numbers: equal ones have equal values
    const Expr& e = k.exprs[id];
    to.insert(to.end(), {static_cast<uint32_t>(e.op), e.width, e.flags});
    if (e.op == EOp::Const) {
      const LogicVec& v = k.consts[e.a];
      for (uint32_t i = 0; i < v.words(); ++i)
        to.insert(to.end(), {static_cast<uint32_t>(v.a()[i]), static_cast<uint32_t>(v.a()[i] >> 32),
                             static_cast<uint32_t>(v.b()[i]), static_cast<uint32_t>(v.b()[i] >> 32)});
      return;
    }
    if (e.op == EOp::Read || e.op == EOp::ReadElem) to.push_back(k.rep(e.a));
    if (e.op == EOp::PartSel) to.push_back(e.b);
    if (e.op == EOp::Pow || (e.op >= EOp::Lt && e.op <= EOp::CaseNe)) to.push_back(e.c);
    if (e.op == EOp::IdxPartSel) to.push_back(k.extra[e.c + 4]);  // (the range is that of the variable)
    w.children(e, [&](uint32_t c) { spell(w, c, to); });
  }
  // Registers, bits of them, and gates that nobody can see: no statement that depends on them writes anything else.
  // They are not computed: an x in one would keep the kernels in their slower version for nothing.
  struct Seen {
    std::vector<uint64_t> live;  // per object: the bits that matter (of more than 64: all or none)
    struct Given {
      uint32_t expr, at, width, next;  // how far up its value goes, bits; next: the one before of the same object
    };
    std::vector<uint32_t> last;  // per object: the last expression that is written to it, in `given`
    std::vector<Given> given;
    std::vector<uint32_t> todo;
    void give(uint32_t o, uint32_t expr, uint32_t at, uint32_t width) {
      given.push_back({expr, at, width, last[o]}), last[o] = static_cast<uint32_t>(given.size() - 1);
    }
  };
  static bool pure(Sys s) { return s == Sys::Signed || s == Sys::Unsigned || s == Sys::Clog2; }
  bool draws(const Rewriter& w, uint32_t id) const {  // it does more than compute a value
    const Expr& e = k.exprs[id];
    if (e.op == EOp::Call || (e.op == EOp::SysCall && !pure(static_cast<Sys>(e.a)))) return true;
    bool some = false;
    w.children(e, [&](uint32_t c) { some = some || draws(w, c); });
    return some;
  }
  void see(const Rewriter& w, uint32_t id, uint64_t bits,
           Seen& s) {  // `bits` of the value matter (of more than 64: any)
    if (!bits) return;
    const Expr e = k.exprs[id];
    const auto width = [&](uint32_t c) {
      return k.exprs[c].width;
    };
    const auto all = [&](uint32_t c) {
      see(w, c, ~uint64_t(0), s);
    };
    const auto look = [&](uint32_t o1, uint64_t m) {
      const uint32_t o = k.rep(o1);
      if (const uint32_t of = k.objects[o].width; of <= 64) m &= maskOf(of);
      if (m & ~s.live[o]) {
        s.live[o] |= m;
        s.todo.push_back(o);
      }
    };
    const bool some = e.width <= 64 && !e.isReal();
    if (some)
      bits &= maskOf(e.width);
    else
      bits = ~uint64_t(0);
    switch (e.op) {
      case EOp::Read: return look(e.a, some ? bits : ~uint64_t(0));
      case EOp::ReadElem:
        look(e.a, some ? bits : ~uint64_t(0));
        for (uint32_t i = 0; i < k.extra[e.b]; ++i) all(k.extra[e.b + 1 + i]);
        return;
      case EOp::PartSel: {
        const int64_t lo = static_cast<int32_t>(e.b);
        return width(e.a) > 64 || lo >= 64 || lo <= -64 ? all(e.a) : see(w, e.a, lo >= 0 ? bits << lo : bits >> -lo, s);
      }
      case EOp::BitSel: {
        elab::I128 v = 0;
        bool constant = false;
        const bool good = constIndex(e.b, v, constant);
        if (!constant || width(e.a) > 64) return all(e.a), all(e.b);
        const int64_t at = good ? elab::dimAt(k.extra, e.c).offset(v) : -1;
        return at >= 0 && at < 64 ? see(w, e.a, uint64_t(1) << at, s) : void();
      }
      case EOp::Concat: {
        uint64_t at = e.width;
        for (uint32_t i = 0; i < k.extra[e.a]; ++i) {
          const uint32_t c = k.extra[e.a + 1 + i];
          at -= width(c);
          if (some)
            see(w, c, bits >> at & maskOf(width(c)), s);
          else
            all(c);
        }
        return;
      }
      case EOp::BitAnd:
      case EOp::BitOr:
      case EOp::BitXor:
      case EOp::BitXnor: return see(w, e.a, bits, s), see(w, e.b, bits, s);
      case EOp::BitNot: return see(w, e.a, bits, s);
      case EOp::Cond: return all(e.a), see(w, e.b, bits, s), see(w, e.c, bits, s);
      case EOp::Resize:
        if (!some || width(e.a) > 64 || k.exprs[e.a].isReal()) return all(e.a);
        return see(w, e.a,
                   (bits & maskOf(width(e.a))) | (bits & ~maskOf(width(e.a)) ? uint64_t(1) << (width(e.a) - 1) : 0), s);
      default: break;  // (one unknown bit of an operand makes all of a sum unknown)
    }
    w.children(e, all);
  }
  void dropDead(Rewriter& w) {
    if (!k.closed || k.vpiWatching || !k.timingChecks.empty() || !k.paths.empty() ||
        std::ranges::any_of(k.codes, [](const Code& c) { return std::ranges::any_of(c.ins, dumps); }))
      return;  // (vpiWatching: a trial run, whose prints are gone: digital_trial.cpp)
    Seen s;
    s.live.assign(k.objects.size(), 0), s.last.assign(k.objects.size(), kNone32),
        s.given.reserve(k.assigns.size() + k.processes.size());
    const auto all = [&](uint32_t e) {
      see(w, e, ~uint64_t(0), s);
    };
    std::vector<uint8_t> plain(k.codes.size(),
                               0);  // (an `always` block: what it computes matters as much as what it writes)
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      const Code& c = k.codes[k.processes[i].first];
      plain[k.processes[i].first] = i < k.processIsAlways.size() && k.processIsAlways[i] && !c.ins.empty() &&
                                    c.ins[0].op == SOp::WaitEvent && runsThrough(c);
    }
    auto give = [&](auto&& self, uint32_t lval, uint32_t e, uint32_t at) -> void {
      const LVal& l = k.lvals[lval];
      if (l.op == LOp::Concat) {
        uint32_t from = at + l.width;
        for (uint32_t i = 0; i < k.extra[l.a]; ++i)
          from -= k.lvals[k.extra[l.a + 1 + i]].width, self(self, k.extra[l.a + 1 + i], e, from);
        return;
      }
      if (l.obj != kNone32) s.give(k.rep(l.obj), e, l.op == LOp::Whole || l.op == LOp::Elem ? at : kNone32, l.width);
    };
    const bool some =
        std::ranges::any_of(k.exprs, [&](const Expr& e) { return e.op == EOp::Call || e.op == EOp::SysCall; });
    const auto writes = [&](uint32_t c, const Instr& in) {
      return plain[c] && (in.op == SOp::Assign || in.op == SOp::AssignNB) && !k.exprs[in.b].isReal() &&
             !(some && draws(w, in.b));
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      for (const Instr& in : k.codes[c].ins) {
        const Args kinds = argsOf(in.op);
        const uint32_t ids[] = {in.a, in.b, in.c};
        const bool own = writes(c, in);
        for (int j = 0; j < 3; ++j) {
          if (kinds[j] == Arg::Expr && !(own && j == 1)) all(ids[j]);
          if (kinds[j] == Arg::Exprs || kinds[j] == Arg::Items)
            for (uint32_t n = 0; n < k.extra[ids[j]]; n += kinds[j] == Arg::Items ? 2 : 1) all(k.extra[ids[j] + 1 + n]);
          if (kinds[j] == Arg::Call)
            for (uint32_t n = 0; n < k.extra[ids[j]]; ++n) all(k.extra[ids[j] + 2 + 2 * n]);
          if (kinds[j] == Arg::Timing && ids[j] != kNone32) {
            if (k.extra[ids[j] + 1] == 1) all(k.extra[ids[j] + 2]);  // (else an event control: below)
            if (k.extra[ids[j] + 3] != kNone32) all(k.extra[ids[j] + 3]);
          }
          if (kinds[j] != Arg::LVal) continue;
          if (own) give(give, ids[j], in.b, 0);
          if (k.lvals[ids[j]].op == LOp::Whole) continue;
          w.eachTarget(ids[j], [&](uint32_t t) {
            const LVal& l = k.lvals[t];
            for (uint32_t i = 0; l.index != kNone32 && i < k.extra[l.index]; ++i) all(k.extra[l.index + 1 + i]);
            if (l.op == LOp::Bit || l.op == LOp::IdxPart) all(l.a);
          });
        }
      }
    for (const EventControl& ec : k.eventControls)
      for (const EventItem& it : ec.items) all(it.expr);
    for (uint32_t o = 0; o < k.watchers.size(); ++o)
      if (std::ranges::any_of(k.watchers[o],
                              [](const Watch& x) { return x.kind != Watch::Assign && x.kind != Watch::Gate; }))
        s.live[k.rep(o)] = ~uint64_t(0), s.todo.push_back(k.rep(o));
    for (uint32_t o = 0; o < k.objSwitches.size(); ++o)  // joined with another net
      if (!k.objSwitches[o].empty()) s.live[k.rep(o)] = ~uint64_t(0), s.todo.push_back(k.rep(o));
    for (const Gate& g : k.gates) {
      for (uint32_t d : g.outDrivers)
        if (k.drivers[d].obj != kNone32)
          for (uint32_t e : g.inputs) s.give(k.rep(k.drivers[d].obj), e, kNone32, 1);
      for (uint32_t e : g.delay)
        if (e != kNone32) all(e);
    }
    for (const ContAssign& a : k.assigns) {
      give(give, a.lval, a.expr, 0);
      for (uint32_t e : a.delay)
        if (e != kNone32) all(e);
    }
    while (!s.todo.empty()) {
      const uint32_t o = s.todo.back();
      s.todo.pop_back();
      for (uint32_t i = s.last[o]; i != kNone32; i = s.given[i].next) {
        const auto [e, at, width, before] = s.given[i];
        see(w, e,
            at == kNone32 || k.exprs[e].width > 64 || k.objects[o].width > 64 ? ~uint64_t(0)
                                                                              : (s.live[o] & maskOf(width)) << at,
            s);
      }
    }
    std::map<uint32_t, uint32_t> zeros;  // by width
    const auto zero = [&](uint32_t width) {
      const auto [it, isNew] = zeros.try_emplace(width, 0);
      if (isNew) it->second = w.constant(LogicVec(width, 0));
      return it->second;
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      for (uint32_t pc = 0; pc < k.codes[c].ins.size(); ++pc) {
        Instr& in = k.codes[c].ins[pc];
        if (!plain[c] || (in.op != SOp::Assign && in.op != SOp::AssignNB)) continue;
        if (const LVal& l = k.lvals[in.a]; l.obj != kNone32 && s.live[k.rep(l.obj)] == ~uint64_t(0)) continue;
        if (!writes(c, in)) continue;
        bool some = false;
        w.eachTarget(in.a,
                     [&](uint32_t t) { some = some || k.lvals[t].obj == kNone32 || s.live[k.rep(k.lvals[t].obj)]; });
        if (!some) {
          in.op = SOp::Jump, in.a = pc + 1, in.b = in.c = 0, in.flags = 0;
          continue;
        }
        const LVal l = k.lvals[in.a];
        if ((l.op != LOp::Whole && l.op != LOp::Elem) || l.width > 64 || k.exprs[in.b].width != l.width) continue;
        const uint64_t live = s.live[k.rep(l.obj)] & maskOf(l.width);
        if (live == maskOf(l.width)) continue;
        if (const Expr& value = k.exprs[in.b]; value.op == EOp::Const) {
          LogicVec v = k.consts[value.a];
          v.a()[0] &= live, v.b()[0] &= live;
          in.b = w.constant(std::move(v));
          continue;
        }
        // The live runs of its bits, zeros between them (`& mask` would make an x of a z).
        std::vector<uint32_t> parts;
        for (uint32_t end = l.width; end;) {  // from the top
          const bool on = live >> (end - 1) & 1;
          uint32_t lo = end - 1;
          while (lo && (live >> (lo - 1) & 1) == on) --lo;
          Expr e;
          e.op = EOp::PartSel, e.a = in.b, e.b = lo, e.width = end - lo, e.node = in.node;
          parts.push_back(on ? w.add(e) : zero(end - lo));
          end = lo;
        }
        if (parts.size() > 16) continue;
        Expr e;
        e.op = EOp::Concat, e.a = static_cast<uint32_t>(k.extra.size()), e.width = l.width, e.node = in.node;
        k.extra.push_back(static_cast<uint32_t>(parts.size()));
        k.extra.append(parts.begin(), parts.end());
        in.b = w.add(e);
      }
    std::vector<uint8_t> gone(k.gates.size(), 0);
    for (uint32_t i = 0; i < gone.size(); ++i)
      gone[i] = std::ranges::none_of(k.gates[i].outDrivers, [&](uint32_t d) {
        return k.drivers[d].obj == kNone32 || s.live[k.rep(k.drivers[d].obj)];
      });
    dropGates(gone);
    for (uint32_t o = 0; o < k.objects.size(); ++o) {
      const Object& d = k.objects[o];
      const uint64_t all1 = d.width > 64 ? ~uint64_t(0) : maskOf(d.width);
      if (d.kind == ObjKind::Var && !d.isAuto && k.rep(o) == o &&
          (d.width > 64 ? !s.live[o] : (s.live[o] & all1) != all1))
        p.unseen.emplace_back(o, ~s.live[o] & all1);
    }
    known.resize(k.exprs.size(), -1);
  }
  // A vector whose bits processes of different clocks write (a ripple counter) becomes a variable for each run of bits
  // that is written as one: then each has one clock, and a bit that wakes a process does not hang on the others.
  void splitVectors(Rewriter& w) {
    if (!k.closed || dumped()) return;
    for (uint32_t r = 0; r < k.routines.size(); ++r)
      if (!k.rrt(r).compiled) return;  // (it may name one, later)
    struct Vector {
      bool good = true;
      std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>
          by;                            // `always` process -> the bits [first, end) that it writes
      std::vector<uint32_t> ends, vars;  // the pieces: where each ends, and what it is now
    };
    std::map<uint32_t, Vector> all;
    auto bitsOf = [&](const LVal& l, uint32_t& lo) {  // of a place that a constant gives
      const Object& d = k.objects[l.obj];
      elab::I128 v = 0;
      bool constant = false;
      if (l.index != kNone32) return false;
      if (l.op == LOp::Whole) return lo = 0, true;
      if (l.op == LOp::Part) return lo = l.a, static_cast<int32_t>(l.a) >= 0 && uint64_t(lo) + l.width <= d.width;
      if (l.op != LOp::Bit || !constIndex(l.a, v, constant)) return false;
      const int64_t at = d.range.offset(v);
      return lo = static_cast<uint32_t>(at), at >= 0 && at < int64_t(d.width);
    };
    for (uint32_t i = 0; i < p.made; ++i)
      if (i < k.processIsAlways.size() && k.processIsAlways[i])
        for (const Instr& in : k.codes[k.processes[i].first].ins)
          if ((in.op == SOp::AssignNB || in.op == SOp::Assign) && k.lvals[in.a].op != LOp::Whole)
            w.eachTarget(in.a, [&](uint32_t id) {
              const LVal l = k.lvals[id];
              if (l.op == LOp::Whole || l.obj == kNone32 || !w.plainObject(l.obj) || k.objects[l.obj].isAuto ||
                  k.objects[l.obj].width > 64)
                return;
              uint32_t lo = 0;
              Vector& v = all[l.obj];
              v.good = v.good && bitsOf(l, lo), v.by[i].emplace_back(lo, lo + l.width);
            });
    auto events = [&](uint32_t i) {  // what a clocked process waits for
      std::vector<uint32_t> text;
      const Instr& in = k.codes[k.processes[i].first].ins[0];
      if (in.op == SOp::WaitEvent)
        for (const EventItem& it : k.eventControls[in.a].items) {
          if (it.edge != 1 && it.edge != 2) return std::vector<uint32_t>();
          text.push_back(it.edge), spell(w, it.expr, text);
        }
      return text;
    };
    std::erase_if(all, [&](const auto& x) {
      const Vector& v = x.second;
      if (!v.good || v.by.size() < 2 || k.rep(x.first) != x.first || k.accessVarWatch.contains(x.first)) return true;
      bool differ = false;
      uint64_t taken = 0;
      for (auto& [i, bits] : v.by) {
        uint64_t mine = 0;
        for (auto& [lo, end] : bits) mine |= maskOf(end - lo) << lo;
        if (events(i).empty() || (taken & mine)) return true;
        taken |= mine, differ = differ || events(i) != events(v.by.begin()->first);
      }
      return !differ;
    });
    if (all.empty()) return;
    // Who else names it: only whole or at constant places, and nobody who wants the variable itself.
    auto refuse = [&](uint32_t e) {
      if (k.exprs[e].op == EOp::Read || k.exprs[e].op == EOp::ReadElem) all.erase(k.exprs[e].a);
    };
    for (uint32_t o = 0; o < k.objects.size(); ++o)
      if (k.rep(o) != o) all.erase(k.rep(o));
    for (uint32_t o = 0; o < k.watchers.size(); ++o)
      if (all.contains(o) && std::ranges::any_of(k.watchers[o], [](const Watch& x) { return x.kind != Watch::Assign; }))
        all.erase(o);
    for (const Expr& e : k.exprs)
      if (e.op == EOp::SysCall && static_cast<Sys>(e.a) != Sys::Signed && static_cast<Sys>(e.a) != Sys::Unsigned)
        for (uint32_t i = 0; i < k.extra[e.b]; ++i) refuse(k.extra[e.b + 1 + i]);
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        if (in.op == SOp::SysTask) {
          const Sys s = static_cast<Sys>(in.a);
          const bool prints = !(in.a & kUserSys) && ((s >= Sys::Display && s <= Sys::Monitorh) ||
                                                     (s >= Sys::Fdisplay && s <= Sys::Fmonitorh));
          for (uint32_t i = 0; i < k.extra[in.b] && !prints; ++i) refuse(k.extra[in.b + 1 + i]);
        } else if (writesTo(in.op) && in.op != SOp::Assign && in.op != SOp::AssignNB && in.op != SOp::AssignTemp) {
          w.eachTarget(in.a, [&](uint32_t id) { all.erase(k.lvals[id].obj); });
        }
      }
    for (const LVal& l : k.lvals)
      if (uint32_t lo; l.op != LOp::Concat && all.contains(l.obj) && !bitsOf(l, lo)) all.erase(l.obj);
    if (all.empty()) return;
    for (auto& [o, v] : all) {
      std::set<uint32_t> ends{k.objects[o].width};
      for (auto& [i, bits] : v.by)
        for (auto& [lo, end] : bits) ends.insert(lo), ends.insert(end);
      ends.erase(0);
      for (uint32_t end : ends)
        v.vars.push_back(w.object(o, end - (v.ends.empty() ? 0 : v.ends.back()))), v.ends.push_back(end);
    }
    // The pieces of bits [lo, lo + width), from the highest down: (variable, first bit in it, bits).
    auto pieces = [&](const Vector& v, uint32_t lo, uint32_t width) {
      std::vector<std::array<uint32_t, 3>> out;
      for (size_t i = v.ends.size(); i-- > 0;) {
        const uint32_t from = std::max(lo, i ? v.ends[i - 1] : 0), to = std::min(lo + width, v.ends[i]);
        if (from < to) out.push_back({v.vars[i], from - (i ? v.ends[i - 1] : 0), to - from});
      }
      return out;
    };
    auto list = [&](const std::vector<uint32_t>& ids) {
      const uint32_t at = static_cast<uint32_t>(k.extra.size());
      k.extra.push_back(static_cast<uint32_t>(ids.size()));
      for (uint32_t id : ids) k.extra.push_back(id);
      return at;
    };
    auto value = [&](const Vector& v, uint32_t lo, Expr like) {  // in place of `like`, which reads these bits
      std::vector<uint32_t> ids;
      for (auto& [var, from, bits] : pieces(v, lo, like.width)) {
        ids.push_back(w.read(var, 0, like.node));
        if (bits == k.objects[var].width) continue;
        Expr e;
        e.op = EOp::PartSel, e.a = ids.back(), e.b = from, e.width = bits, e.node = like.node;
        ids.back() = w.add(e);
      }
      Expr e;
      if (ids.size() == 1)
        e = k.exprs[ids[0]];
      else
        e.op = EOp::Concat, e.a = list(ids), e.width = like.width;
      e.flags = like.flags, e.node = like.node;
      return e;
    };
    auto of = [&](uint32_t id) {
      return k.exprs[id].op == EOp::Read ? all.find(k.exprs[id].a) : all.end();
    };
    std::set<uint32_t> waits;
    for (uint32_t c = 0; c < k.eventControls.size(); ++c) {
      EventControl ec = k.eventControls[c], now;
      bool some = false;
      for (size_t n = 0; n < ec.items.size(); ++n) {
        some = some || std::ranges::any_of(ec.deps[n], [&](uint32_t o) { return all.contains(k.rep(o)); });
        auto it = of(ec.items[n].expr);
        if (it == all.end()) {
          now.items.push_back(ec.items[n]), now.deps.push_back(ec.deps[n]);
          continue;
        }
        for (uint32_t var : it->second.vars) {  // (an edge is one of the lowest bit)
          now.items.push_back({w.read(var, 0, k.exprs[ec.items[n].expr].node), ec.items[n].edge}),
              now.deps.push_back({var});
          if (ec.items[n].edge == 1 || ec.items[n].edge == 2) break;
        }
      }
      if (some) waits.insert(c), k.eventControls[c] = std::move(now);
    }
    const uint32_t exprs = static_cast<uint32_t>(k.exprs.size()), lvals = static_cast<uint32_t>(k.lvals.size());
    for (uint32_t id = 0; id < exprs; ++id) {
      const Expr e = k.exprs[id];
      if (e.op != EOp::BitSel && e.op != EOp::PartSel) continue;
      auto it = of(e.a);
      if (it == all.end()) continue;
      int64_t lo = static_cast<int32_t>(e.b);
      elab::I128 v = 0;
      if (bool constant = false; e.op == EOp::BitSel)
        lo = constIndex(e.b, v, constant) ? elab::dimAt(k.extra, e.c).offset(v) : -1;
      if (lo >= 0 && lo + int64_t(e.width) <= int64_t(k.objects[it->first].width)) {
        const Expr made = value(it->second, static_cast<uint32_t>(lo), e);
        k.exprs[id] = made;
      }
    }
    for (uint32_t id = 0; id < exprs; ++id)
      if (auto it = of(id); it != all.end()) {
        const Expr made = value(it->second, 0, k.exprs[id]);
        k.exprs[id] = made;
      }
    for (uint32_t id = 0; id < lvals; ++id) {
      const LVal l = k.lvals[id];
      auto it = l.op == LOp::Concat ? all.end() : all.find(l.obj);
      uint32_t lo = 0;
      if (it == all.end() || !bitsOf(l, lo)) continue;
      std::vector<uint32_t> ids;
      LVal made;
      for (auto& [var, from, bits] : pieces(it->second, lo, l.width)) {
        made = LVal();
        made.obj = var, made.width = bits, made.node = l.node;
        if (bits != k.objects[var].width) made.op = LOp::Part, made.a = from;
        ids.push_back(static_cast<uint32_t>(k.lvals.size()));
        k.lvals.push_back(made);
      }
      if (ids.size() > 1)
        made = LVal(), made.op = LOp::Concat, made.obj = kNone32, made.width = l.width, made.node = l.node,
        made.a = list(ids);
      k.lvals[id] = made;
    }
    k.watchers.resize(k.objects.size());
    std::set<uint32_t> assigns;
    for (auto& [o, v] : all) {
      for (const Watch& x : k.watchers[o]) assigns.insert(x.id);
      k.watchers[o].clear();
    }
    auto now = [&](uint32_t expr) {
      std::vector<uint32_t> objs;
      k.collectReads(expr, objs);
      std::ranges::sort(objs);
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      return objs;
    };
    for (uint32_t a : assigns)
      for (uint32_t o : now(k.assigns[a].expr))
        if (o >= p.madeObjects) k.watch(o, Watch{Watch::Assign, a});
    for (uint32_t c : waits)
      for (size_t n = 0; n < k.eventControls[c].items.size(); ++n)
        if (std::ranges::any_of(k.eventControls[c].deps[n], [&](uint32_t o) { return all.contains(k.rep(o)); }))
          k.eventControls[c].deps[n] = now(k.eventControls[c].items[n].expr);
    known.assign(k.exprs.size(), -1);
  }

  // `always @(posedge (clk & en))`, `always @(negedge count[2])`: a net of its own has the value of the expression, and
  // its edges are those of the least significant bit (9.7.2). It is a clock that the design makes, then, like any
  // other. Not if one of its values may come and go within a time step, for an edge is one all the same: two statements
  // write what it reads without a wait between them, or two processes that run at once do.
  bool pulses(const Rewriter& w, std::vector<uint32_t> objs) const {
    for (uint32_t& o : objs) o = k.rep(o);
    const auto writes = [&](const Instr& in, bool nba) {
      if (nba ? in.op != SOp::AssignNB : !writesTo(in.op) || in.op == SOp::AssignNB) return false;
      bool is = false;
      w.eachTarget(in.a, [&](uint32_t t) {
        is = is || (k.lvals[t].obj != kNone32 && std::ranges::contains(objs, k.rep(k.lvals[t].obj)));
      });
      return is;
    };
    std::vector<uint8_t> always(k.codes.size(), 0), process(k.codes.size(), 0);
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      const uint32_t c = k.processes[i].first;
      process[c] = 1, always[c] = !k.codes[c].ins.empty() && k.codes[c].ins[0].op == SOp::WaitEvent;
    }
    for (const bool nba : {false, true}) {
      uint32_t many = 0;
      for (uint32_t c = 0; c < k.codes.size(); ++c) {
        const std::vector<Instr>& ins = k.codes[c].ins;
        std::vector<uint32_t> todo;
        for (uint32_t pc = 0; pc < ins.size(); ++pc)
          if (writes(ins[pc], nba)) todo.push_back(pc + 1);
        if (todo.empty()) continue;
        if (!process[c] || ((always[c] || nba) && ++many > 1)) return true;
        std::vector<uint8_t> seen(ins.size(), 0);
        while (!todo.empty()) {
          const uint32_t pc = todo.back();
          todo.pop_back();
          if (pc >= ins.size() || std::exchange(seen[pc], 1)) continue;
          const Instr& in = ins[pc];
          if (writes(in, nba)) return true;
          if (in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond) continue;
          if (in.op == SOp::Jump || in.op == SOp::JumpIfNot || in.op == SOp::RepeatTest) todo.push_back(in.a);
          if (in.op == SOp::ScopeEnter) todo.push_back(in.b);
          if (in.op == SOp::Case) {
            for (uint32_t i = 0; i < k.extra[in.b]; i += 2) todo.push_back(k.extra[in.b + 2 + i]);
            todo.push_back(in.c);
          } else if (in.op != SOp::Jump) {
            todo.push_back(pc + 1);
          }
        }
      }
    }
    return false;
  }
  void edgeNets(Rewriter& w) {
    std::map<std::vector<uint32_t>, uint32_t> have;  // expression -> its net
    for (uint32_t i = 0; i < p.made; ++i) {
      if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
      const Code& c = k.codes[k.processes[i].first];
      if (c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0 ||
          !runsThrough(c))
        continue;
      if (std::ranges::all_of(k.eventControls[c.ins[0].a].items,
                              [&](const EventItem& it) { return k.exprs[it.expr].op == EOp::Read; }))
        continue;
      EventControl ec = k.eventControls[c.ins[0].a];
      bool some = false, good = true;
      for (const EventItem& it : ec.items) {
        const bool own = k.exprs[it.expr].op != EOp::Read;
        some = some || own;
        good = good && (!own || ((it.edge == 1 || it.edge == 2) && fusable(it.expr)));
      }
      if (!some || !good) continue;
      for (size_t n = 0; n < ec.items.size(); ++n) {
        const uint32_t expr = ec.items[n].expr;
        if (k.exprs[expr].op == EOp::Read) continue;
        std::vector<uint32_t> text;
        spell(w, expr, text);
        auto [it, isNew] = have.try_emplace(std::move(text), kNone32);
        if (isNew) {
          std::vector<uint32_t> objs;
          k.collectReads(expr, objs);
          if (objs.empty() || pulses(w, objs)) {  // (without one: it never changes)
            have.erase(it), good = false;
            break;
          }
          const uint32_t net = it->second = w.object(k.rep(objs[0]), 1);
          k.objects[net].kind = ObjKind::Net, k.objects[net].net = NetType::Wire;
          LVal l;
          l.obj = net, l.width = 1, l.node = k.exprs[expr].node;
          k.lvals.push_back(l);
          Driver dr;
          dr.obj = net, dr.width = 1, dr.value = LogicVec::filled(1, Bit::Z), dr.scope = k.processes[i].second;
          ContAssign a;
          a.lval = static_cast<uint32_t>(k.lvals.size() - 1), a.expr = expr, a.scope = k.processes[i].second,
          a.node = l.node;
          a.drivers.push_back(static_cast<uint32_t>(k.drivers.size()));
          k.objDrivers.resize(k.objects.size());
          k.objDrivers[net].push_back(a.drivers[0]);
          k.drivers.push_back(std::move(dr));
          k.watchers.resize(k.objects.size());
          std::sort(objs.begin(), objs.end());
          objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
          for (uint32_t o : objs) k.watch(o, Watch{Watch::Assign, static_cast<uint32_t>(k.assigns.size())});
          k.assigns.push_back(std::move(a));
        }
        ec.items[n].expr = w.read(it->second, 0, k.exprs[expr].node), ec.deps[n] = {it->second};
      }
      if (good) k.eventControls[c.ins[0].a] = std::move(ec);
    }
    known.resize(k.exprs.size(), -1);
  }
  // What a dump shows of a routine that one block alone calls is then a variable of that block (SOp::Show becomes an
  // assignment), and the kernels go on under the dump. Not of several blocks, whose calls have an order, nor in logic
  // that does not always come to it.
  void keepShown(Rewriter& w) {
    std::map<uint32_t, uint32_t> by;  // variable -> the code that shows it, kNone32: somebody else writes it
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      for (const Instr& in : k.codes[c].ins)
        if (in.op == SOp::Show)
          if (auto [it, isNew] = by.try_emplace(k.lvals[in.a].obj, c); !isNew && it->second != c) it->second = kNone32;
    if (by.empty()) return;
    for (const Code& c : k.codes)
      for (const Instr& in : c.ins) {
        if (writesTo(in.op) && in.op != SOp::Show)
          w.eachTarget(in.a, [&](uint32_t t) {
            if (auto it = by.find(k.lvals[t].obj); it != by.end()) it->second = kNone32;
          });
        if (in.op == SOp::CallTask || in.op == SOp::SysTask) {  // (as an argument that it writes)
          std::vector<uint32_t> objs;
          w.eachExpr(
              Code{{in}, {}, {}}, [&](uint32_t e) { k.collectReads(e, objs); },
              [&](uint32_t l) { w.lvalObjs(l, objs); });
          for (uint32_t o : objs)
            if (auto it = by.find(o); it != by.end()) it->second = kNone32;
        }
      }
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      const uint32_t at = k.processes[i].first;
      if (!(i < k.processIsAlways.size() && k.processIsAlways[i]) || k.codes[at].ins[0].op != SOp::WaitEvent) continue;
      Code c = k.codes[at];
      std::set<uint32_t> mine;
      for (Instr& in : c.ins)
        if (in.op == SOp::Show && by.at(k.lvals[in.a].obj) == at) in.op = SOp::Assign, mine.insert(k.lvals[in.a].obj);
      if (mine.empty()) continue;
      if (!std::ranges::all_of(k.eventControls[c.ins[0].a].items,
                               [](const EventItem& it) { return it.edge == 1 || it.edge == 2; })) {
        Code f;
        Body b;
        known.resize(k.exprs.size(), -1);
        bool good = unrollLoops(k, c, f) && body(f, b);
        for (uint32_t o : mine) {
          bool latch = false;
          good = good && writesFirst(f, b, o, &latch) && !latch;
        }
        if (!good) continue;
      }
      k.codes[at] = std::move(c);
    }
  }
  // Calls and loops written out (rewrite.h).
  void rewrite() {
    p.made = static_cast<uint32_t>(k.processes.size()), p.madeObjects = static_cast<uint32_t>(k.objects.size());
    Rewriter w(k);
    if (const uint8_t d = dumped(); d == 2)
      return;
    else
      w.shows = d == 1;
    w.closed = [&](const Code& c, uint32_t result) {
      Code f;
      Body b;
      bool latch = false;
      known.resize(k.exprs.size(), -1);
      if (!unrollLoops(k, c, f) || !body(f, b)) return false;
      std::erase_if(b.writes, [&](const Write& x) {
        return !w.localOf.contains(x.to.obj);
      });  // (of the module: judged where the caller's body is)
      if (result == kNone32) return writesFirst(f, b);
      return std::any_of(b.writes.begin(), b.writes.end(), [&](const Write& x) { return x.to.obj == result; }) &&
             writesFirst(f, b, result, &latch) && !latch;
    };
    const bool routines = w.look();
    if (k.closed) w.dropBlocks();
    for (uint32_t i = 0; i < p.made; ++i) {
      if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
      const uint32_t at = k.processes[i].first;
      if (const Code& c = k.codes[at];
          c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0 ||
          (!routines && !Rewriter::loops(c) &&
           std::ranges::none_of(c.ins, [](const Instr& in) { return in.op == SOp::Disable; })))
        continue;
      Code c = k.codes[at];
      bool some = std::ranges::any_of(c.ins, [](const Instr& in) { return in.op == SOp::Disable; });
      const bool leaves = some;
      if (leaves && !Rewriter::leaveBlocks(c)) continue;
      if (routines && !w.inlineCalls(c, some)) {
        if (leaves) continue;
        c = k.codes[at], some = false;
      }
      bool jumps = false;
      for (uint32_t pc = 1; pc < c.ins.size(); ++pc)
        jumps = jumps || c.ins[pc].op == SOp::WaitEvent || c.ins[pc].op == SOp::Delay || c.ins[pc].op == SOp::WaitCond;
      if (jumps || !runsThrough(c))
        continue;  // a thread, whatever is written out (and a `disable` or `fork` keeps its targets)
      if (Rewriter::loops(c))
        if (Code e = c; w.expand(e)) c = std::move(e), some = true;
      if (leaves && Rewriter::counts(c)) continue;
      if (some) k.codes[at] = std::move(c);
    }
    for (uint32_t i = 0; i < p.made && routines && k.closed; ++i) {
      Code& c = k.codes[k.processes[i].first];
      if (std::ranges::any_of(c.ins, [](const Instr& in) { return in.op == SOp::CallTask; })) w.inlineTasks(c);
      const bool runs = i < k.processIsAlways.size() && k.processIsAlways[i] && !c.ins.empty() &&
                        c.ins[0].op == SOp::WaitEvent && runsThrough(c);
      if (!runs) w.inlineFunctions(c);  // (else above: all of its calls, or none)
    }
    known.resize(k.exprs.size(), -1);
    splitVectors(w);
    edgeNets(w);
    dropGates(lowerUdps(k, w));
    known.resize(k.exprs.size(), -1);
    const size_t assigns = routines ? k.assigns.size() : 0;
    for (uint32_t i = 0; i < assigns; ++i) {
      const uint32_t old = k.assigns[i].expr, scope = k.assigns[i].scope, node = k.assigns[i].node,
                     width = k.exprs[old].width;
      if (k.assigns[i].collapsed || k.exprs[old].isReal() || width > kWidest || !w.hasCall(old) || !w.callsGood(old))
        continue;
      std::vector<uint32_t> objs;
      k.collectReads(old, objs);
      for (uint32_t& o : objs) o = k.rep(o);
      std::sort(objs.begin(), objs.end());
      objs.erase(std::unique(objs.begin(), objs.end()), objs.end());
      if (objs.empty()) continue;
      const uint32_t made =
          w.object(k.rep(k.drivers[k.assigns[i].drivers.empty() ? 0 : k.assigns[i].drivers[0]].obj), width);
      k.assigns[i].expr = w.read(made, k.exprs[old].flags, node);
      known.resize(k.exprs.size(), -1);
      if (!assignOk(i)) {
        k.assigns[i].expr = old;
        continue;
      }
      Code c;
      EventControl ec;
      for (uint32_t o : objs) ec.items.push_back(EventItem{w.read(o, 0, node), 4}), ec.deps.push_back({o});
      Instr wait, back;
      wait.op = SOp::WaitEvent, wait.a = static_cast<uint32_t>(k.eventControls.size()), wait.scope = scope,
      wait.node = node;
      back.op = SOp::Jump, back.scope = scope, back.node = node;
      c.ins.push_back(wait);
      const uint32_t value = w.written(old, c, scope);
      c.ins.push_back(w.assign(made, value, scope, node));
      c.ins.push_back(back);
      bool some = false;
      Body b;
      Code f;
      const bool good = w.inlineCalls(c, some) && (!Rewriter::loops(c) || w.expand(c));
      known.resize(k.exprs.size(), -1);
      // What its functions read of the module does not wake it (Plan::Keep::Listed).
      auto outside = [&](const Bits& x) {
        return !std::binary_search(objs.begin(), objs.end(), x.obj) &&
               std::ranges::none_of(b.writes, [&](const Write& v) { return v.to.obj == x.obj; });
      };
      if (!good || !unrollLoops(k, c, f) || !body(f, b) || !writesFirst(f, b) ||
          (std::ranges::any_of(b.reads, [&](const auto& x) { return outside(x.second); }) &&
           (std::ranges::any_of(
                b.reads, [&](const auto& x) { return outside(x.second) && k.objects[x.second.obj].count > 1; }) ||
            std::ranges::any_of(objs, [&](uint32_t o) { return k.objects[o].count > 1; })))) {
        k.assigns[i].expr = old;
        continue;
      }
      k.eventControls.push_back(std::move(ec));
      k.codes.push_back(std::move(c));
      k.processes.emplace_back(static_cast<uint32_t>(k.codes.size() - 1), scope);
      k.processIsAlways.resize(k.processes.size(), 0);
      k.processIsAlways.back() = 1;
      k.watchers.resize(k.objects.size());
      k.watch(made, Watch{Watch::Assign, i});
    }
    if (routines) w.dropUnused();
    if (w.shows) keepShown(w);
    dropDead(w);
    if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3')  // what became of the processes
      for (uint32_t i = 0; i < k.processes.size(); ++i) {
        std::fprintf(stderr, "vamsc digital: process %u%s:", i, i >= p.made ? " (made)" : "");
        for (const Instr& in : k.codes[k.processes[i].first].ins)
          std::fprintf(stderr, " %d(%u,%u)", static_cast<int>(in.op), in.a, in.b);
        std::fputc('\n', stderr);
      }
  }

  // Expressions that have a simpler form: `{{0{a}}, b}` (5.1.14), and powers of 2 or of a small constant exponent
  // (5.1.5).
  void simplify() {
    const uint32_t n = static_cast<uint32_t>(k.exprs.size());
    Rewriter w(k);
    auto wide = [&](uint32_t e) {
      return k.exprs[e].width < 64 ? uint64_t(1) << k.exprs[e].width : ~uint64_t(0);
    };
    for (uint32_t id = 0; id < n; ++id) {
      if (k.exprs[id].op != EOp::Concat && k.exprs[id].op != EOp::Pow) continue;
      const Expr e = k.exprs[id];
      if (e.op == EOp::Concat) {
        if (std::ranges::none_of(std::views::iota(0u, k.extra[e.a]),
                                 [&](uint32_t i) { return !k.exprs[k.extra[e.a + 1 + i]].width; }))
          continue;
        std::vector<uint32_t> parts(k.extra.begin() + e.a + 1, k.extra.begin() + e.a + 1 + k.extra[e.a]);
        if (!std::erase_if(parts, [&](uint32_t x) { return !k.exprs[x].width && !w.hasCall(x); })) continue;
        k.exprs[id].a = static_cast<uint32_t>(k.extra.size());
        k.extra.push_back(static_cast<uint32_t>(parts.size()));
        k.extra.append(parts.begin(), parts.end());
      } else if (e.op == EOp::Pow && !e.isReal() && !k.exprs[e.a].isReal() && !k.exprs[e.b].isReal()) {
        const Expr x = k.exprs[e.a], y = k.exprs[e.b];  // (copies: the table grows)
        if (uint64_t v = 0; x.op == EOp::Const && known1(e.a, v) && v == 2 && e.width > 2 &&
                            (!e.c || wide(e.b) / 2 >= e.width)) {  // (a negative exponent shifts everything out: 0)
          const uint32_t one = w.constant(LogicVec(e.width, 1));
          k.exprs[one].flags = x.flags, k.exprs[one].node = x.node;
          k.exprs[id].op = EOp::Shl, k.exprs[id].a = one, k.exprs[id].c = 0;
        } else if (uint64_t by = 0; y.op == EOp::Const && known1(e.b, by) && by >= 2 && by <= 16 && x.op == EOp::Read &&
                                    (!e.c || by < wide(e.b) / 2)) {
          auto times = [&](uint32_t a, uint32_t b) {
            Expr m = e;
            m.op = EOp::Mul, m.a = a, m.b = b, m.c = 0;
            return m;
          };
          uint32_t base = e.a, all = kNone32;
          for (uint64_t left = by; left; left >>= 1) {
            if (left & 1) all = all == kNone32 ? base : w.add(times(all, base));
            if (left > 1) base = w.add(times(base, base));
          }
          k.exprs[id] = k.exprs[all];
        }
      }
    }
    known.assign(k.exprs.size(), -1);
  }
  bool known1(uint32_t id, uint64_t& v) const {  // the value of a constant without x or z that fits
    const LogicVec& c = k.consts[k.exprs[id].a];
    v = c.a()[0];
    for (uint32_t i = 1; i < c.words(); ++i)
      if (c.a()[i]) return false;
    return !c.hasUnknown();
  }

  // Two clocked processes write one variable or memory with `<=`: at the same edges, with the same delay: they are then
  // run in the order of the text (groups), and the last one stands.
  using Senses = std::vector<std::vector<std::pair<uint32_t, uint8_t>>>;
  bool atOnce(uint32_t i, uint32_t j, const Senses& sense, bool mayPrint = false) const {  // mayPrint: j
    return p.mode[i] == Plan::Mode::Group && p.mode[j] == Plan::Mode::Group && sense[i] == sense[j] &&
           bodies[i].delay == bodies[j].delay && !bodies[i].says && (mayPrint || !bodies[j].says);
  }
  bool inTurn(uint32_t i, uint32_t j, uint32_t obj, const Senses& sense) const {
    auto wakes = [&](uint32_t q) {
      return std::ranges::any_of(bodies[q].writes, [&](const Write& w) { return p.observed[w.to.obj] == 1; });
    };
    return atOnce(i, j, sense) && wakes(i) == wakes(j) &&
           std::ranges::none_of(bodies[j].writes, [&](const Write& w) { return w.to.obj == obj && !w.nba; });
  }
  // Two clocks, one memory: when both come in one time step, their writes are done as the clocks came
  // (vd_component::ordered). Not from one clock's edge: that would wake both at once.
  bool twoClocks(uint32_t i, uint32_t j, uint32_t obj, const Senses& sense) const {
    auto may = [&](uint32_t q) {
      return p.mode[q] == Plan::Mode::Group && !bodies[q].says &&
             std::ranges::none_of(bodies[q].writes, [&](const Write& w) {
               return p.observed[w.to.obj] == 1 || (w.to.obj == obj && !w.nba);
             });
    };
    return k.objects[obj].count > 1 && may(i) && may(j) && bodies[i].delay == bodies[j].delay &&
           std::ranges::none_of(sense[i], [&](const auto& s) {
             return std::ranges::any_of(sense[j], [&](const auto& t) { return s.first == t.first; });
           });
  }
  // A clocked process writes a variable with `=`: its value is there before those that `<=` gives. Nobody can tell if
  // only processes of the same edges read it, or a net that hangs on it: they run before the logic settles, and those
  // that come after it in the text stand in one process with it (join). Nor if processes of other edges do, as long as
  // these come at another time (Plan::apart): a clock too may be written so. The groups that it wakes run at once,
  // before what `<=` writes at that edge is there: only if they do not read that.
  using Pairs = std::set<std::pair<uint32_t, uint32_t>>;  // of processes
  Pairs apart;
  bool sameEdge(uint32_t i, uint32_t j, const Senses& sense) const {
    return std::ranges::any_of(sense[i], [&](const auto& s) {
      return std::ranges::any_of(sense[j], [&](const auto& t) {
        return s.first == t.first && (s.second == t.second || !s.second || !t.second);
      });
    });
  }
  // The clocked processes behind what process r reads, or behind its clocks too, over the nets.
  std::set<uint32_t> behind(uint32_t r, const Lists<std::pair<uint32_t, Bits>>& writers,
                            const Senses* sense = nullptr) const {
    std::set<uint32_t> found, seen;
    std::vector<uint32_t> todo;
    for (const auto& [pc, b] : bodies[r].reads) todo.push_back(b.obj);
    if (sense)
      for (const auto& [o, e] : (*sense)[r]) todo.push_back(o);
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (!seen.insert(o).second) continue;
      for (const auto& [who, bits] : writers[o])
        if (p.mode[who] != Plan::Mode::Sweep)
          found.insert(who);
        else
          for (const auto& [pc, b] : bodies[who].reads) todo.push_back(b.obj);
      for (uint32_t d : o < k.objDrivers.size() ? k.objDrivers[o] : std::vector<uint32_t>())
        if (ownerOf[d] != kNone32)
          for (const Bits& b : assignReads[ownerOf[d]]) todo.push_back(b.obj);
    }
    return found;
  }
  static constexpr uint32_t kLogic = 1u << 31;  // readers from here on: assignments of the sweep ...
  static constexpr uint32_t kOther = kNone32;   // ... and anybody else
  bool unseen(uint32_t obj, uint32_t by, const Senses& sense, const Lists<uint32_t>& readers,
              const Lists<std::pair<uint32_t, Bits>>& writers) {
    std::vector<uint32_t> todo{obj};
    std::set<uint32_t> seen{obj};
    Pairs with;
    const auto other = [&](uint32_t r) {  // of other edges, at another time
      if (p.mode[r] != Plan::Mode::Group || bodies[r].delay || bodies[by].delay || bodies[r].says || bodies[by].says ||
          sameEdge(by, r, sense))
        return false;
      with.emplace(by, r);
      return true;
    };
    auto reach = [&](uint32_t o) {
      if (seen.insert(o).second) todo.push_back(o);
    };
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (p.observed[o] == 1 || p.midReads[o] || seen.size() > 2000) return false;
      for (uint32_t r : readers[o]) {
        if (r == kOther) return false;
        if (r >= kLogic) {
          for (const Bits& w : assignWrites[r - kLogic]) reach(w.obj);
        } else if (p.mode[r] == Plan::Mode::Sweep) {
          for (const Write& w : bodies[r].writes) reach(w.to.obj);
        } else if (r != by && (!atOnce(by, r, sense, true) || o == obj) && !other(r)) {
          return false;
        }
      }
    }
    const auto wakes = [&](uint32_t r) {
      return std::ranges::any_of(sense[r], [&](const auto& s) { return seen.contains(s.first); });
    };
    if (std::ranges::none_of(seen, [&](uint32_t o) { return p.observed[o]; })) return apart.merge(with), true;
    for (uint32_t r = 0; r < p.mode.size(); ++r) {
      if (p.mode[r] != Plan::Mode::Group || !wakes(r)) continue;
      if (r == by || !other(r)) return false;
      for (uint32_t w : behind(r, writers)) {
        const bool own = sense[w] == sense[r];
        if (own || std::ranges::none_of(bodies[w].writes, [](const Write& x) { return x.nba; })) continue;
        if (p.mode[w] != Plan::Mode::Group || w == by || sameEdge(by, w, sense)) return false;
        with.emplace(by, w);
      }
      // What a `<=` of that edge wakes comes after r; the kernels run them together.
      for (uint32_t e = 0; e < p.mode.size(); ++e)
        if (p.mode[e] == Plan::Mode::Group && e != r && sense[e] != sense[r] && own1(e, sense, writers) &&
            behind(e, writers, &sense).contains(r))
          return false;
    }
    for (auto& [i, j] : with)  // two that the design itself wakes may come together at any time
      if (own1(i, sense, writers) && own1(j, sense, writers)) return false;
    apart.merge(with);
    return true;
  }
  bool own1(uint32_t i, const Senses& sense, const Lists<std::pair<uint32_t, Bits>>& writers)
      const {  // some clock of it is made by the plan's processes or logic
    return std::ranges::any_of(sense[i], [&](const auto& s) {
      return writers.last(s.first) ||
             (s.first < k.objDrivers.size() && std::ranges::any_of(k.objDrivers[s.first], [&](uint32_t d) {
                return ownerOf[d] != kNone32 && p.swept[ownerOf[d]];
              }));
    });
  }
  // Logic that writes with `<=`: its values come after everything else that is active then, and that is how groups see
  // them that are woken in the same time step: they go before the sweep (Plan::late). So the clocks of all who read
  // them have to be such as move before anything has settled, and nobody else may look in the middle of a time step.
  bool staysLate(uint32_t i, const Senses& sense, const Lists<uint32_t>& readers) const {
    std::vector<uint32_t> todo;
    std::set<uint32_t> seen;
    auto reach = [&](uint32_t o) {
      if (seen.insert(o).second) todo.push_back(o);
    };
    for (const Write& w : bodies[i].writes) reach(w.to.obj);
    while (!todo.empty()) {
      const uint32_t o = todo.back();
      todo.pop_back();
      if (p.observed[o] || p.midReads[o] || seen.size() > 20000) return false;
      for (uint32_t r : readers[o]) {
        if (r == kOther) return false;
        if (r >= kLogic) {
          for (const Bits& w : assignWrites[r - kLogic]) reach(w.obj);
        } else if (p.mode[r] == Plan::Mode::Sweep) {
          if (keeps[r] != Plan::Keep::Nothing)
            return false;  // what it keeps hangs on whether this value came before the others or after them
          for (const Write& w : bodies[r].writes) reach(w.to.obj);
        } else if (p.mode[r] != Plan::Mode::Group || !std::ranges::all_of(sense[r], [&](const auto& s) {
                     return k.objects[s.first].kind == ObjKind::Var && earlyClock[s.first];
                   })) {
          return false;
        }
      }
    }
    return true;
  }
  // Clocked processes of the same edges of which one writes with `=` what another reads or writes become one, their
  // statements in the order of the text: what stands behind the assignment reads the new value (11.4.2 leaves the order
  // open; it is that of the processes that are run one by one).
  void join(Senses& sense, const std::vector<uint8_t>& isProcCode, const std::vector<uint8_t>& threadReads) {
    std::map<uint32_t, std::vector<uint32_t>>
        users;  // variables written with `=` by a clocked process -> all that name them
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Plan::Mode::Group)
        for (const Write& w : bodies[i].writes)
          if (!w.nba) users[w.to.obj];
    if (users.empty()) return;
    observe(sense, isProcCode);
    std::set<uint32_t> others;  // ... of which somebody else names them
    auto use = [&](uint32_t o, uint32_t i) {
      auto it = users.find(o);
      if (it == users.end()) return;
      if (p.mode[i] != Plan::Mode::Group)
        others.insert(o);
      else if (it->second.empty() || it->second.back() != i)
        it->second.push_back(i);
    };
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      for (auto& [pc, r] : bodies[i].reads) use(r.obj, i);
      for (const Write& w : bodies[i].writes) use(w.to.obj, i);
    }
    std::vector<uint32_t> root(p.mode.size());
    for (uint32_t i = 0; i < root.size(); ++i) root[i] = i;
    auto find = [&](uint32_t i) {
      while (root[i] != i) i = root[i] = root[root[i]];
      return i;
    };
    bool some = false;
    for (auto& [o, who] : users) {
      if (who.size() < 2 || p.observed[o] || p.midReads[o] || others.count(o) ||
          !std::ranges::all_of(who, [&](uint32_t i) { return atOnce(who[0], i, sense); }))
        continue;
      // The loop variable that each of them sets before it reads it is none of that, unless a dump shows what the last
      // one left.
      if (!threadReads[o] && !(o < p.dumped.size() && p.dumped[o]) && std::ranges::all_of(who, [&](uint32_t i) {
            return writesFirst(flat[i], bodies[i], o) &&
                   std::ranges::any_of(bodies[i].writes, [&](const Write& w) { return w.to.obj == o && !w.nba; });
          }))
        continue;
      for (uint32_t i : who) root[std::max(find(who[0]), find(i))] = std::min(find(who[0]), find(i)), some = true;
    }
    if (!some) return;
    std::map<uint32_t, std::vector<uint32_t>> sets;
    for (uint32_t i = 0; i < root.size(); ++i)
      if (p.mode[i] == Plan::Mode::Group) sets[find(i)].push_back(i);
    for (auto& [first, all] : sets) {
      if (all.size() < 2) continue;
      Code c;
      c.ins.push_back(k.codes[k.processes[first].first].ins[0]);
      size_t size = 0;
      for (uint32_t i : all) size += k.codes[k.processes[i].first].ins.size();
      if (size > 20000) continue;
      for (uint32_t i : all) {  // its statements 1 .. last - 1; the end is the next one's beginning
        const Code from = k.codes[k.processes[i].first];
        const uint32_t base = static_cast<uint32_t>(c.ins.size()) - 1;
        for (uint32_t pc = 1; pc + 1 < from.ins.size(); ++pc) {
          Instr in = from.ins[pc];
          if (in.op == SOp::Jump || in.op == SOp::JumpIfNot || in.op == SOp::RepeatTest) in.a += base;
          if (in.op == SOp::ScopeEnter) in.b += base;
          if (in.op == SOp::Case) {
            in.c += base;
            std::vector<uint32_t> t(k.extra.begin() + in.b, k.extra.begin() + in.b + 1 + k.extra[in.b]);
            for (uint32_t n = 0; n < t[0]; n += 2) t[2 + n] += base;
            in.b = static_cast<uint32_t>(k.extra.size());
            k.extra.append(t.begin(), t.end());
          }
          c.ins.push_back(in);
        }
      }
      c.ins.push_back(k.codes[k.processes[first].first].ins.back());
      Code f;
      Body b;
      if (!unrollLoops(k, c, f) || !body(f, b)) continue;
      for (uint32_t i : all) {
        Code& old = k.codes[k.processes[i].first];
        if (i != first)
          old.ins = {old.ins.front(), old.ins.back()}, p.mode[i] = Plan::Mode::Joined, bodies[i] = Body(),
          flat[i] = Code();
      }
      k.codes[k.processes[first].first] = std::move(c), flat[first] = std::move(f), bodies[first] = std::move(b);
    }
  }

  void build() {
    p = Plan();
    if (!possible()) return;
    k.watchers.resize(k.objects.size());
    simplify();
    rewrite();
    const uint32_t nProc = static_cast<uint32_t>(k.processes.size());
    k.watchers.resize(k.objects.size());
    lowerGates();
    lowerTristates();
    const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
    k.watchers.resize(nObj);
    known.assign(k.exprs.size(), -1);
    // Assignments: every driver of a net they drive is one of them (the kernels take an array as a whole), no bit
    // twice.
    p.swept.assign(k.assigns.size(), 0);
    assignReads.resize(k.assigns.size()), assignWrites.resize(k.assigns.size());
    ownerOf.assign(k.drivers.size(), kNone32);
    for (uint32_t i = 0; i < k.assigns.size(); ++i) {
      for (uint32_t d : k.assigns[i].drivers) ownerOf[d] = i;
      p.swept[i] = assignOk(i);
    }
    for (bool again = true; again;) {
      again = false;
      for (uint32_t o = 0; o < nObj && o < k.objDrivers.size(); ++o) {
        const std::vector<uint32_t>& ds = k.objDrivers[o];
        if (ds.empty()) continue;
        std::map<uint32_t, std::pair<std::vector<uint64_t>, bool>> elems;  // element -> bits driven, all well
        for (uint32_t d : ds) {
          const Driver& dr = k.drivers[d];
          auto [it, isNew] = elems.try_emplace(dr.elem, std::vector<uint64_t>(), true);
          auto& [driven, good] = it->second;
          good = good && ownerOf[d] != kNone32 && p.swept[ownerOf[d]];
          if (!good) continue;
          driven.resize((k.objects[o].width + 63) / 64, 0);
          for (uint32_t b = static_cast<uint32_t>(dr.lo), left = dr.width; left;) {
            const uint32_t n = std::min(left, 64 - b % 64);
            const uint64_t m = maskOf(n) << b % 64;
            good = good && !(driven[b / 64] & m);
            driven[b / 64] |= m;
            b += n, left -= n;
          }
        }
        if (std::ranges::all_of(elems, [](const auto& e) { return e.second.second; })) continue;
        for (uint32_t d : ds)
          if (ownerOf[d] != kNone32 && p.swept[ownerOf[d]]) p.swept[ownerOf[d]] = 0, again = true;
      }
    }
    if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3') {
      for (uint32_t i = 0; i < k.assigns.size(); ++i)
        if (!p.swept[i] && !k.assigns[i].collapsed && !k.assigns[i].drivers.empty())
          std::fprintf(stderr, "vamsc digital: an assignment to `%s` is one of the event queue%s%s\n",
                       std::string(k.symText(k.objects[k.drivers[k.assigns[i].drivers[0]].obj].name)).c_str(),
                       k.assigns[i].isPort ? " (a port)" : "", fusable(k.assigns[i].expr) ? "" : ": an operator");
      for (const Gate& g : k.gates)
        if (!g.outDrivers.empty())
          std::fprintf(stderr, "vamsc digital: a gate that drives `%s` is one of the event queue\n",
                       std::string(k.symText(k.objects[k.drivers[g.outDrivers[0]].obj].name)).c_str());
    }
    for (uint32_t i = 0; i < k.assigns.size(); ++i) {
      if (!p.swept[i]) continue;
      const ContAssign& a = k.assigns[i];
      reads(a.expr, whole(k.exprs[a.expr].width), assignReads[i]);
      for (uint32_t d : a.drivers) {
        const Driver& dr = k.drivers[d];
        assignWrites[i].push_back(Bits{k.rep(dr.obj), dr.elem,
                                       touches(k.objects[k.rep(dr.obj)].width, static_cast<uint64_t>(dr.lo), dr.width),
                                       static_cast<uint32_t>(dr.lo), dr.width});
      }
    }

    // Processes: what their form allows; then what the rest of the design leaves of it.
    p.mode.assign(nProc, Plan::Mode::Thread);
    bodies.resize(nProc), flat.resize(nProc), keeps.assign(nProc, Plan::Keep::Nothing), why.assign(nProc, ""),
        late.assign(nProc, 0);
    std::vector<std::vector<std::pair<uint32_t, uint8_t>>> sense(nProc);  // (object, edge)
    for (uint32_t i = 0; i < nProc; ++i) {
      if (!(i < k.processIsAlways.size() && k.processIsAlways[i])) continue;
      const Code& c = k.codes[k.processes[i].first];
      why[i] = "no event control at its head";
      if (c.ins.size() < 2 || c.ins[0].op != SOp::WaitEvent || c.ins.back().op != SOp::Jump || c.ins.back().a != 0)
        continue;
      const EventControl& ec = k.eventControls[c.ins[0].a];
      bool whole = !ec.items.empty(), edges = true, levels = true;
      for (const EventItem& it : ec.items) {
        const Expr& x = k.exprs[it.expr];
        if (x.op != EOp::Read) {
          whole = false;
          break;
        }
        uint32_t o = k.rep(x.a);
        const Object& d = k.objects[o];
        if (d.isAuto || (it.edge != 4 && (!d.dims.empty() || d.kind == ObjKind::Real))) whole = false;
        bool edge = it.edge == 1 || it.edge == 2;
        edges = edges && edge, levels = levels && !edge;
        std::pair<uint32_t, uint8_t> s{o, edge ? it.edge : uint8_t(0)};
        if (std::find(sense[i].begin(), sense[i].end(), s) == sense[i].end()) sense[i].push_back(s);
      }
      why[i] = !whole ? "it waits for an expression, or for part of a variable"
                      : "it waits in its body, or has a statement of the event queue";
      if (!whole || !runsThrough(c)) continue;
      p.mode[i] = Plan::Mode::Exact;
      why[i] = "neither clocked nor logic";
      if (!unrollLoops(k, c, flat[i]) || !body(flat[i], bodies[i])) {
        why[i] = "a statement or a loop";
        bodies[i] = Body();
        continue;
      }
      if (edges) {
        p.mode[i] = bodies[i].writes.empty() && !bodies[i].says && k.closed
                        ? Plan::Mode::Never
                        : Plan::Mode::Group;  // (Never: what it writes, nobody sees)
      } else if (levels) {
        bool latch = false, fits = writesFirst(flat[i], bodies[i], kNone32, &latch);
        if (latch) {
          bool really = false;
          writesFirst(flat[i], bodies[i], kNone32, &really, true);
          keeps[i] = really ? Plan::Keep::Latch : Plan::Keep::Selector;
        }
        if (!fits) why[i] = "it reads what it writes later";
        if (std::ranges::any_of(bodies[i].writes, [](const Write& w) { return w.nba; })) {
          late[i] = !latch && !bodies[i].delay && std::ranges::all_of(bodies[i].writes, [&](const Write& w) {
            return w.nba &&
                   std::ranges::none_of(bodies[i].reads, [&](const auto& x) { return x.second.obj == w.to.obj; });
          });
          if (!late[i]) fits = false, why[i] = "logic that writes with <=";
        }
        if (bodies[i].says) fits = false, why[i] = "logic that prints";  // as often as it is evaluated
        for (auto& [pc, r] : bodies[i].reads) {                          // the list names everything it reads
          bool named = false;
          for (auto& [o, e] : sense[i]) named = named || o == r.obj;
          for (const Write& w : bodies[i].writes) named = named || w.to.obj == r.obj;
          if (named) continue;
          auto plain = [&](uint32_t o) {
            return k.objects[o].count == 1;
          };
          if (late[i] || !plain(r.obj) ||
              !std::ranges::all_of(sense[i], [&](const auto& s) { return plain(s.first); }) ||
              !std::ranges::all_of(bodies[i].writes, [&](const Write& w) { return plain(w.to.obj); }))
            fits = false, why[i] = "it reads what it does not wait for";
          else
            keeps[i] = Plan::Keep::Listed;
        }
        if (fits) p.mode[i] = Plan::Mode::Sweep;
      }
    }
    if (k.closed) never(sense);
    // What the remaining threads, tasks and functions wait for, write and read.
    std::vector<uint8_t> threadWrites(nObj, 0);
    std::vector<uint32_t> written;
    std::vector<uint8_t> isProcCode(k.codes.size(), 0);
    for (auto& pr : k.processes) isProcCode[pr.first] = 1;
    auto writesOf = [&](uint32_t lval, auto&& self) -> void {
      const LVal& l = k.lvals[lval];
      if (l.op == LOp::Concat) {
        for (uint32_t i = 0; i < k.extra[l.a]; ++i) self(k.extra[l.a + 1 + i], self);
      } else if (l.obj != kNone32) {
        written.push_back(k.rep(l.obj));
      }
    };
    auto scanWrites = [&](const Code& c) {
      for (const Instr& in : c.ins) {
        if (writesTo(in.op)) writesOf(in.a, writesOf);
        if (in.op == SOp::CallTask) {
          uint32_t nIn = k.extra[in.b], at = in.b + 1 + 2 * nIn;
          for (uint32_t i = 0; i < k.extra[at]; ++i) writesOf(k.extra[at + 2 + 2 * i], writesOf);
        }
        if (in.op == SOp::SysTask) {  // an output argument
          std::vector<uint32_t> objs;
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
          for (uint32_t o : objs) written.push_back(k.rep(o));
        }
      }
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!isProcCode[c]) scanWrites(k.codes[c]);
    for (uint32_t i = 0; i < nProc; ++i)
      if (p.mode[i] == Plan::Mode::Thread) scanWrites(k.codes[k.processes[i].first]);
    std::vector<uint8_t>& threadReads = p.threadReads;
    threadReads.assign(nObj, 0), p.midReads.assign(nObj, 0);
    // Whether a thread can go on in a time step after clocked processes have run in it: not if it only ever waits for a
    // time to come.
    auto comesBack = [&](const Code& c) {
      return std::ranges::any_of(c.ins, [&](const Instr& in) {
        if (in.op == SOp::Delay)
          return k.exprs[in.b].op != EOp::Const || k.exprs[in.b].isReal() || k.delayOf(in.b, in.scope) == 0;
        return in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::Fork || in.op == SOp::Disable;
      });
    };
    bool someBack = false;
    for (uint32_t c = 0; c < k.codes.size(); ++c) someBack = someBack || (!isProcCode[c] && comesBack(k.codes[c]));
    for (uint32_t i = 0; i < nProc; ++i)
      someBack = someBack || (p.mode[i] == Plan::Mode::Thread && comesBack(k.codes[k.processes[i].first]));
    for (uint32_t c = 0; c < k.codes.size(); ++c) markReads(k.codes[c], p.midReads, isProcCode[c] || !someBack);
    for (uint32_t i = 0; i < nProc; ++i)
      if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] == Plan::Mode::Thread)
        markReads(c, p.midReads, !comesBack(c));
    for (const TimingCheckRt& t : k.timingChecks)  // a violation toggles its notifier (15.5)
      if (t.notifier != kNone32)
        writesOf(t.notifier, writesOf), threadReads[written.back()] = p.midReads[written.back()] = 1;
    for (uint32_t o : written) threadWrites[o] = 1;
    // ... or write: what a clocked process has given a variable with `=` is not in vals yet. (Not what it does before
    // it first waits.)
    auto midWrites = [&](const Code& c, bool routine) {
      size_t from = 0;
      auto waits = [&](const Instr& in) {
        return in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond || in.op == SOp::CallTask ||
               in.op == SOp::Fork;
      };
      if (!routine) {
        from = static_cast<size_t>(std::ranges::find_if(c.ins, waits) - c.ins.begin());
        for (size_t pc = c.ins.size(); pc-- > from;)
          if (const Instr& in = c.ins[pc]; (in.op == SOp::Jump || in.op == SOp::JumpIfNot) && in.a < from) from = in.a;
      }
      Code after;
      after.ins.assign(c.ins.begin() + static_cast<std::ptrdiff_t>(from), c.ins.end());
      written.clear(), scanWrites(after);
      for (uint32_t o : written) p.midReads[o] = 1;
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!isProcCode[c] && someBack) midWrites(k.codes[c], true);
    for (uint32_t i = 0; i < nProc; ++i)
      if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] == Plan::Mode::Thread && comesBack(c))
        midWrites(c, false);
    for (uint32_t c = 0; c < k.codes.size(); ++c) markReads(k.codes[c], threadReads, isProcCode[c]);
    for (uint32_t i = 0; i < nProc; ++i)
      if (p.mode[i] == Plan::Mode::Thread)
        markReads(k.codes[k.processes[i].first], threadReads, false);
      else if (bodies[i].says)  // $strobe reads them at the end of the time step
        for (const Instr& in : k.codes[k.processes[i].first].ins)
          if (in.op == SOp::SysTask &&
              ((in.a >= static_cast<uint32_t>(Sys::Strobe) && in.a <= static_cast<uint32_t>(Sys::Strobeh)) ||
               (in.a >= static_cast<uint32_t>(Sys::Fstrobe) && in.a <= static_cast<uint32_t>(Sys::Fstrobeh)))) {
            std::vector<uint32_t> objs;
            for (uint32_t j = 0; j < k.extra[in.b]; ++j) k.collectReads(k.extra[in.b + 1 + j], objs);
            for (uint32_t o : objs) threadReads[k.rep(o)] = 1;
          }
    findDumped();

    // A variable that only such threads write as go on when time does: they do before anything that is scheduled in the
    // time step itself.
    earlyClock.assign(nObj, 1);
    auto notEarly = [&](const Code& c) {
      written.clear();
      scanWrites(c);
      for (uint32_t o : written) earlyClock[o] = 0;
    };
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!isProcCode[c]) notEarly(k.codes[c]);
    for (uint32_t i = 0; i < nProc; ++i)
      if (const Code& c = k.codes[k.processes[i].first]; p.mode[i] != Plan::Mode::Thread || comesBack(c))
        notEarly(c);
      else
        for (const Instr& in : c.ins)
          if (in.op == SOp::AssignNB) {
            written.clear(), writesOf(in.a, writesOf);
            for (uint32_t o : written) earlyClock[o] = 0;
          }
    join(sense, isProcCode, threadReads);
    for (bool again = true; again;) {
      again = false;
      apart.clear();
      observe(sense, isProcCode);
      // Who writes and who reads each variable, among the processes the plan would run.
      Lists<std::pair<uint32_t, Bits>> writers(nObj);
      Lists<uint32_t> readers(nObj);  // processes, or kOther
      auto reads1 = [&](uint32_t o, uint32_t who) {
        if (const uint32_t* was = readers.last(o); !was || *was != who) readers.add(o, who);
      };
      std::vector<uint32_t> objs;
      auto readsExpr = [&](uint32_t e) {
        objs.clear();
        k.collectReads(e, objs);
        for (uint32_t o : objs) reads1(k.rep(o), kOther);
      };
      auto readsCode = [&](const Code& c) {
        for (const Instr& in : c.ins) {
          switch (in.op) {
            case SOp::Case:
              readsExpr(in.a);
              for (uint32_t i = 0; i < k.extra[in.b]; i += 2) readsExpr(k.extra[in.b + 1 + i]);
              break;
            case SOp::Assign:
            case SOp::AssignNB:
            case SOp::Eval:
            case SOp::JumpIfNot:
            case SOp::RepeatBegin: readsExpr(in.b); break;
            case SOp::SysTask:
              for (uint32_t i = 0; i < k.extra[in.b]; ++i) readsExpr(k.extra[in.b + 1 + i]);
              break;
            default: break;
          }
        }
      };
      for (uint32_t c = 0; c < k.codes.size(); ++c)
        if (!isProcCode[c]) readsCode(k.codes[c]);  // tasks and functions
      for (uint32_t i = 0; i < k.assigns.size(); ++i)
        if (!k.assigns[i].collapsed && !p.swept[i])
          readsExpr(k.assigns[i].expr);
        else if (p.swept[i])
          for (const Bits& r : assignReads[i]) reads1(r.obj, kLogic | i);
      for (const Gate& g : k.gates)
        for (uint32_t e : g.inputs) readsExpr(e);
      for (uint32_t i = 0; i < nProc; ++i) {
        if (p.mode[i] == Plan::Mode::Exact) {
          const Code& c = k.codes[k.processes[i].first];
          readsCode(c);
          written.clear();
          scanWrites(c);
          for (uint32_t o : written) writers.add(o, {i, Bits{o, kAny, ~uint64_t(0)}});
        }
        if (p.mode[i] != Plan::Mode::Group && p.mode[i] != Plan::Mode::Sweep) continue;
        for (auto& [pc, r] : bodies[i].reads) reads1(r.obj, i);
        for (const Write& w : bodies[i].writes) writers.add(w.to.obj, {i, w.to});
      }
      // Logic that keeps its value until what it names changes (it calls a function that reads more) sees a register
      // change and change back.
      for (uint32_t i = 0; i < nProc; ++i)
        if (keeps[i] == Plan::Keep::Listed && p.mode[i] == Plan::Mode::Sweep &&
            std::ranges::any_of(sense[i], [&](const auto& s) {
              return std::ranges::any_of(writers[s.first], [&](const auto& w) {
                return (p.mode[w.first] == Plan::Mode::Group || p.mode[w.first] == Plan::Mode::Sweep) &&
                       twice(flat[w.first], bodies[w.first], s.first);
              });
            }))
          p.mode[i] = Plan::Mode::Exact, again = true,
          why[i] = "it does not wait for all it reads, and what it waits for may change twice";
      for (uint32_t i = 0; i < nProc; ++i) {
        if (p.mode[i] != Plan::Mode::Group && p.mode[i] != Plan::Mode::Sweep) continue;
        const Code& c = flat[i];
        const Body& b = bodies[i];
        bool sweep = p.mode[i] == Plan::Mode::Sweep, ok = onceInOrder(c, b);
        // A variable written before it is read by everyone who reads it (the loop variable two
        // blocks share) carries nothing from one to the other.
        auto scratch = [&](uint32_t o) {
          if (threadReads[o] || p.observed[o]) return false;
          for (uint32_t r : readers[o]) {
            if (r >= kLogic || (p.mode[r] != Plan::Mode::Group && p.mode[r] != Plan::Mode::Sweep)) return false;
            if (!writesFirst(flat[r], bodies[r], o)) return false;
            bool own = false;
            for (const Write& w : bodies[r].writes) own = own || (w.to.obj == o && !w.nba);
            if (!own) return false;
          }
          for (auto& [who, bits] : writers[o])
            if (p.mode[who] == Plan::Mode::Exact) return false;
          return true;
        };
        for (const Write& w : b.writes)
          if (p.observed[w.to.obj] == 1 && b.says) ok = false;  // it would come before the others that print
        for (const Write& w : b.writes) {
          bool shared = false, alone = true;
          for (auto& [who, bits] : writers[w.to.obj])
            shared = shared || (who != i && overlap(bits, w.to) &&
                                !(w.nba && (inTurn(i, who, w.to.obj, sense) || twoClocks(i, who, w.to.obj, sense))));
          for (uint32_t r : readers[w.to.obj]) alone = alone && r == i;
          if (!sweep && !w.nba && !shared && !alone) alone = unseen(w.to.obj, i, sense, readers, writers);
          if (!w.nba && (shared || (!sweep && !alone)) && scratch(w.to.obj)) continue;
          ok = ok && !shared;
          if (sweep) {
            // woken by its own output: only its own writes may change it (they do not wake it)
            for (auto& [o, e] : sense[i]) ok = ok && !(o == w.to.obj && threadWrites[o]);
          } else if (!w.nba) {
            ok = ok && p.observed[w.to.obj] != 1 &&
                 (!p.observed[w.to.obj] || unseen(w.to.obj, i, sense, readers, writers)) && alone;
            for (const Write& v : b.writes) ok = ok && !(v.nba && v.to.obj == w.to.obj);  // = and <= of one variable
          }
        }
        if (!ok)
          p.mode[i] = Plan::Mode::Exact, again = true, why[i] = "others write or read what it writes with =";
        else if (late[i] && !staysLate(i, sense, readers))
          p.mode[i] = Plan::Mode::Exact, again = true,
          why[i] = "logic that writes with <=, and somebody could tell that from =";
      }
    }
    if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3')
      for (uint32_t i = 0; i < nProc; ++i)
        if (p.mode[i] == Plan::Mode::Exact || (p.mode[i] == Plan::Mode::Thread && *why[i])) {
          const uint32_t at = k.codes[k.processes[i].first].ins[0].node;
          std::fprintf(stderr, "vamsc digital: process %u%s in `%s` runs by events: %s (syntax node %u)\n", i,
                       i >= p.made ? " (made)" : "", k.scopes[k.processes[i].second].path.c_str(), why[i], at);
        }
    for (uint32_t i = 0; i < nProc; ++i) {
      if (p.mode[i] != Plan::Mode::Sweep || !late[i]) continue;
      p.late = true;
      for (Code* c : {&k.codes[k.processes[i].first], &flat[i]})
        for (Instr& in : c->ins)
          if (in.op == SOp::AssignNB) in.op = SOp::Assign, in.c = 0;
      for (Write& w : bodies[i].writes) w.nba = false;
    }
    for (uint32_t i = p.made; i < nProc; ++i)
      p.shorts = p.shorts || (keeps[i] == Plan::Keep::Listed && p.mode[i] == Plan::Mode::Sweep);
    p.on = true;
    order(sense);
    groups(sense);
    std::vector<uint32_t> groupOf(p.members.size());
    for (uint32_t g = 0; g < p.groups.size(); ++g)
      for (const Plan::Batch& b : p.groups[g].batches)
        for (uint32_t m = b.first; m < b.first + b.count; ++m) groupOf[m] = g;
    for (auto& [i, j] : apart) p.apart |= 1u << p.bitOf(groupOf[p.placeOf[i]]) | 1u << p.bitOf(groupOf[p.placeOf[j]]);
    for (uint32_t i = 0; i < nProc; ++i)
      if (p.mode[i] == Plan::Mode::Thread) clocks(k.processes[i].first);
  }

  // An `always` whose event control names only what nothing writes after time 0 has settled: the inputs of a module
  // that nobody connects, or that are tied to constants. Processes start after that, so it never runs.
  void never(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense) {
    std::vector<uint8_t> moves(k.objects.size(), 0);
    auto move = [&](uint32_t o) {
      return o != kNone32 && !std::exchange(moves[k.rep(o)], 1);
    };
    auto target = [&](uint32_t lval, auto&& self) -> bool {
      const LVal& l = k.lvals[lval];
      if (l.op != LOp::Concat) return move(l.obj);
      bool some = false;
      for (uint32_t i = 0; i < k.extra[l.a]; ++i) some = self(k.extra[l.a + 1 + i], self) || some;
      return some;
    };
    std::vector<uint32_t> objs;
    auto given = [&](uint32_t list) {  // to a system task or function: it may write them
      objs.clear();
      for (uint32_t i = 0; i < k.extra[list]; ++i) k.collectReads(k.extra[list + 1 + i], objs);
      bool some = false;
      for (uint32_t o : objs) some = move(o) || some;
      return some;
    };
    auto writes = [&](const Code& c) {
      bool some = false;
      for (const Instr& in : c.ins) {
        if (writesTo(in.op)) some = target(in.a, target) || some;
        if (in.op == SOp::CallTask)
          for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], i = 0; i < k.extra[at]; ++i)
            some = target(k.extra[at + 2 + 2 * i], target) || some;
        if (in.op == SOp::SysTask) some = given(in.b) || some;
      }
      return some;
    };
    for (const Expr& e : k.exprs)
      if (e.op == EOp::SysCall && static_cast<Sys>(e.a) != Sys::Signed && static_cast<Sys>(e.a) != Sys::Unsigned)
        given(e.b);
    std::set<uint32_t> routines;
    for (const elab::Routine& r : k.routines) routines.insert(r.scope);
    for (uint32_t o = 0; o < moves.size() && !routines.empty();
         ++o)  // what a routine declares: its calls write the arguments
      for (uint32_t s = k.objects[o].scope; s != kNone32 && !moves[k.rep(o)]; s = k.scopes[s].parent)
        if (routines.contains(s)) move(o);
    for (const TimingCheckRt& t : k.timingChecks)
      if (t.notifier != kNone32) target(t.notifier, target);
    std::vector<uint8_t> quiet(p.mode.size(), 0), isProcCode(k.codes.size(), 0);
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      isProcCode[k.processes[i].first] = 1;
      quiet[i] = p.mode[i] != Plan::Mode::Thread && !sense[i].empty() &&
                 (i < p.made ||
                  p.mode[i] == Plan::Mode::Sweep);  // (a clocked one of the plan's own runs at time 0: udp_plan.cpp)
      if (!quiet[i]) writes(k.codes[k.processes[i].first]);
    }
    for (uint32_t c = 0; c < k.codes.size(); ++c)
      if (!isProcCode[c]) writes(k.codes[c]);
    std::vector<uint8_t> mine(k.drivers.size(), 0), settled(k.assigns.size(), 0);
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (settled[i] = p.swept[i]; settled[i])
        for (uint32_t d : k.assigns[i].drivers) mine[d] = 1;
    for (uint32_t d = 0; d < k.drivers.size(); ++d)
      if (!mine[d]) move(k.drivers[d].obj);
    for (uint32_t o = 0; o < moves.size() && o < k.objSwitches.size(); ++o)
      if (!k.objSwitches[o].empty()) move(o);
    for (bool again = true; again;) {
      again = false;
      for (uint32_t i = 0; i < k.assigns.size(); ++i) {
        if (!settled[i]) continue;
        objs.clear();
        k.collectReads(k.assigns[i].expr, objs);
        if (std::none_of(objs.begin(), objs.end(), [&](uint32_t o) { return moves[k.rep(o)] != 0; })) continue;
        settled[i] = 0, again = true;
        for (uint32_t d : k.assigns[i].drivers) move(k.drivers[d].obj);
      }
      for (uint32_t i = 0; i < p.mode.size(); ++i) {
        if (!quiet[i] ||
            std::none_of(sense[i].begin(), sense[i].end(), [&](const auto& s) { return moves[s.first] != 0; }))
          continue;
        quiet[i] = 0, again = true;
        writes(k.codes[k.processes[i].first]);
      }
    }
    for (uint32_t i = 0; i < p.mode.size() && i < p.made; ++i)
      if (quiet[i]) p.mode[i] = Plan::Mode::Never, bodies[i] = Body();
  }

  // The loops of a thread that only drive a clock (Plan::Clock).
  void clocks(uint32_t code) {
    const Code& c = k.codes[code];
    for (uint32_t end = 0; end < c.ins.size(); ++end) {
      if (c.ins[end].op != SOp::Jump || c.ins[end].a >= end || (c.ins[end].flags & 1)) continue;
      Plan::Clock x;
      x.code = code, x.head = c.ins[end].a, x.obj = kNone32;
      uint32_t pc = x.head;
      if (c.ins[pc].op == SOp::RepeatTest) x.counted = true, ++pc;
      bool fits = (end - pc) % 2 == 0 && end > pc;
      for (; fits && pc < end; pc += 2) {
        const Instr &d = c.ins[pc], &a = c.ins[pc + 1];
        std::vector<uint32_t> objs;
        fits = d.op == SOp::Delay && a.op == SOp::Assign;
        if (!fits) break;
        k.collectReads(d.b, objs);
        const LVal& l = k.lvals[a.a];
        fits =
            objs.empty() && l.op == LOp::Whole && l.obj != kNone32 && l.width == 1 && !l.isReal && l.index == kNone32;
        if (!fits) break;
        uint32_t o = k.rep(l.obj);
        fits = (x.obj == kNone32 || x.obj == o) && k.objects[o].kind == ObjKind::Var && !k.objects[o].isAuto &&
               k.objects[o].dims.empty();
        x.obj = o, x.scope = d.scope;
        Plan::Clock::Step s;
        s.delay = d.b;
        k.collectReads(a.b, objs);
        if (objs.empty()) {
          Bit v = k.exprs[a.b].isReal() ? Bit::X : k.evalVec(a.b).bit(0);
          fits = fits && (v == Bit::Zero || v == Bit::One);
          s.value = v == Bit::One;
        } else {
          uint32_t e = a.b;
          while (k.exprs[e].op == EOp::Resize && k.exprs[k.exprs[e].a].width == 1) e = k.exprs[e].a;
          const Expr& inv = k.exprs[e];
          fits = fits && (inv.op == EOp::BitNot || inv.op == EOp::LogNot) && k.exprs[inv.a].op == EOp::Read &&
                 k.rep(k.exprs[inv.a].a) == o;
          s.value = 2;
        }
        x.steps.push_back(s);
      }
      if (!fits) continue;
      for (const Plan::Sense* s = p.senses.begin(x.obj); s != p.senses.end(x.obj); ++s)
        fits = fits && s->target < p.groups.size() && s->target < (p.wide() ? 31u : 32u) && s->edge != 0 &&
               !p.groups[s->target].batches[0].alone;
      if (fits && (p.senses.begin(x.obj) != p.senses.end(x.obj) || p.objFan.begin(x.obj) != p.objFan.end(x.obj)))
        p.clocks.push_back(std::move(x));
    }
  }

  void observe(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense,
               const std::vector<uint8_t>& isProcCode) {
    const uint32_t nObj = static_cast<uint32_t>(k.objects.size());
    p.observed.assign(nObj, 0);
    for (uint32_t o = 0; o < nObj && o < k.watchers.size(); ++o)
      for (const Watch& w : k.watchers[o])
        if (w.kind != Watch::Assign || !p.swept[w.id]) {
          p.observed[k.rep(o)] = 1;
        }
    std::vector<uint32_t> objs;
    auto scan = [&](const Code& c) {
      for (const Instr& in : c.ins) {
        auto control = [&](uint32_t ec) {
          for (const std::vector<uint32_t>& ds : k.eventControls[ec].deps)
            for (uint32_t o : ds) p.observed[k.rep(o)] = 1;
        };
        objs.clear();
        if (in.op == SOp::WaitEvent)
          control(in.a);
        else if (in.op == SOp::AssignNB && in.c != kNone32 && k.extra[in.c + 1] != 1)
          control(k.extra[in.c + 2]);
        else if (in.op == SOp::WaitCond)
          k.collectReads(in.b, objs);
        else if (in.op == SOp::SysTask)  // a monitor, a logic array: they watch their arguments
          for (uint32_t i = 0; i < k.extra[in.b]; ++i) k.collectReads(k.extra[in.b + 1 + i], objs);
        for (uint32_t o : objs) p.observed[k.rep(o)] = 1;
      }
    };
    // $display and its kin read their arguments once; what stays registered is watched.
    auto quiet = [&](const Instr& in) {
      auto s = static_cast<Sys>(in.a);
      bool monitor = (s >= Sys::Monitor && s <= Sys::Monitoroff) || (s >= Sys::Fmonitor && s <= Sys::Fmonitorh);
      bool pla = s >= Sys::PlaSyncAndArray && s <= Sys::PlaAsyncNorPlane;
      return !(in.a & kUserSys) && !monitor && !pla;
    };
    Code one;
    for (uint32_t c = 0; c < k.codes.size(); ++c) {
      if (isProcCode[c]) continue;
      one.ins.clear();
      for (const Instr& in : k.codes[c].ins)
        if (in.op != SOp::SysTask || !quiet(in)) one.ins.push_back(in);
      scan(one);
    }
    for (uint32_t i = 0; i < k.processes.size(); ++i) {
      if (p.mode[i] == Plan::Mode::Sweep || !Plan::runs(p.mode[i])) continue;
      for (auto& [o, e] : sense[i])
        if (p.mode[i] == Plan::Mode::Exact || (p.mode[i] == Plan::Mode::Group && !p.observed[o]))
          p.observed[o] = p.mode[i] == Plan::Mode::Exact ? 1 : 2;
      if (p.mode[i] == Plan::Mode::Group) continue;
      one.ins.clear();
      for (const Instr& in : k.codes[k.processes[i].first].ins)
        if (in.op != SOp::SysTask || !quiet(in)) one.ins.push_back(in);
      scan(one);
    }
  }

  // The logic that node i reads comes from variables of clocked processes, which nobody else writes: then it is
  // evaluated for every value they take, one after the other, and a kernel can keep its value as it keeps theirs.
  void findClocked() {
    if (clocked.empty()) {
      clocked.assign(k.objects.size(), 0);
      for (uint32_t pi = 0; pi < p.mode.size(); ++pi)
        if (p.mode[pi] == Plan::Mode::Group)
          for (const Write& w : bodies[pi].writes) clocked[w.to.obj] |= 1;
      for (uint32_t c = 0; c < k.codes.size(); ++c) {
        bool own = false;
        for (uint32_t pi = 0; pi < p.mode.size(); ++pi)
          own =
              own || ((p.mode[pi] == Plan::Mode::Group || !Plan::runs(p.mode[pi]) || p.mode[pi] == Plan::Mode::Sweep) &&
                      k.processes[pi].first == c);
        if (own) continue;
        bool waits = false, thread = false;
        for (const Instr& in : k.codes[c].ins)
          waits = waits || in.op == SOp::Delay || in.op == SOp::WaitEvent || in.op == SOp::WaitCond ||
                  in.op == SOp::CallTask || in.op == SOp::Fork || (in.op == SOp::AssignNB && in.c != kNone32);
        for (uint32_t pi = 0; pi < p.mode.size(); ++pi) thread = thread || k.processes[pi].first == c;
        if (thread && !waits) continue;  // an `initial` that has written before the first clock
        for (const Instr& in : k.codes[c].ins) {
          std::vector<uint32_t> ls;
          if (in.op == SOp::Assign || in.op == SOp::AssignNB || in.op == SOp::AssignTemp) ls.push_back(in.a);
          if (in.op == SOp::CallTask)
            for (uint32_t at = in.b + 1 + 2 * k.extra[in.b], j = 0; j < k.extra[at]; ++j)
              ls.push_back(k.extra[at + 2 + 2 * j]);
          auto mark1 = [&](uint32_t l, auto&& self) -> void {
            const LVal& v = k.lvals[l];
            if (v.op == LOp::Concat)
              for (uint32_t j = 0; j < k.extra[v.a]; ++j) self(k.extra[v.a + 1 + j], self);
            else if (v.obj != kNone32)
              clocked[k.rep(v.obj)] |= 2;
          };
          for (uint32_t l : ls) mark1(l, mark1);
          if (in.op == SOp::SysTask && ((in.a & kUserSys) || in.a > static_cast<uint32_t>(Sys::Strobeh))) {
            std::vector<uint32_t> objs;
            for (uint32_t j = 0; j < k.extra[in.b]; ++j) k.collectReads(k.extra[in.b + 1 + j], objs);
            for (uint32_t o : objs) clocked[k.rep(o)] |= 2;
          }
        }
      }
    }
  }
  // A latch that the kernels can hold: variables, of its own, that no thread writes once it has waited.
  template <class Nodes, class Writers>
  bool ownLatch(uint32_t i, const Nodes& nodes, const Writers& writers) {
    findClocked();
    for (const Bits& w : nodes[i].out) {
      if (k.objects[w.obj].count != 1 || (clocked[w.obj] & 2)) return false;
      for (auto& [bits, j] : writers[w.obj])
        if (j != i) return false;
    }
    return !nodes[i].out.empty();
  }
  template <class Nodes, class Writers>
  bool registersAlone(uint32_t i, const Nodes& nodes, const Writers& writers) {
    findClocked();
    for (const Bits& w : nodes[i].out) {
      if (k.objects[w.obj].count != 1 || k.objects[w.obj].width > 64) return false;
      for (auto& [bits, j] : writers[w.obj])
        if (j != i) return false;
    }
    std::set<uint32_t> seen{i};
    std::vector<uint32_t> todo{i};
    while (!todo.empty()) {
      const uint32_t at = todo.back();
      todo.pop_back();
      for (const Bits& r : nodes[at].in) {
        if (writers[r.obj].empty() && clocked[r.obj] != 1) return false;
        for (auto& [bits, j] : writers[r.obj])
          if (seen.insert(j).second) todo.push_back(j);
      }
    }
    return true;
  }
  std::vector<uint8_t> clocked;  // per variable: 1 a clocked process writes it, 2 somebody else
  // The nodes of a graph from which some way leads back (Tarjan's components, without recursion).
  static std::vector<uint8_t> inLoops(const std::vector<std::vector<uint32_t>>& next) {
    const uint32_t n = static_cast<uint32_t>(next.size());
    std::vector<uint8_t> in(n, 0), on(n, 0);
    std::vector<uint32_t> seen(n, 0), low(n, 0), stack;
    std::vector<std::pair<uint32_t, size_t>> path;
    uint32_t count = 0;
    for (uint32_t root = 0; root < n; ++root) {
      if (seen[root]) continue;
      auto enter = [&](uint32_t v) {
        seen[v] = low[v] = ++count, on[v] = 1, stack.push_back(v), path.emplace_back(v, 0);
      };
      enter(root);
      while (!path.empty()) {
        const uint32_t v = path.back().first;
        if (path.back().second < next[v].size()) {
          const uint32_t w = next[v][path.back().second++];
          if (!seen[w])
            enter(w);
          else if (on[w])
            low[v] = std::min(low[v], seen[w]);
          continue;
        }
        path.pop_back();
        if (!path.empty()) low[path.back().first] = std::min(low[path.back().first], low[v]);
        if (low[v] != seen[v]) continue;
        const bool more = stack.back() != v;
        for (uint32_t w = n; w != v;) w = stack.back(), stack.pop_back(), on[w] = 0, in[w] = more;
      }
    }
    return in;
  }

  // The units: those with an event each in the order they were bound, then the others in dependency
  // order (longest path from the inputs; a loop is entered at its first member), equal shapes
  // of one level next to each other.
  void order(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense) {
    struct Node {
      Plan::Unit unit;
      std::vector<Bits> in, out, also;  // also: read, without waking it
    };
    std::vector<Node> nodes;
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      if (p.swept[i]) nodes.push_back(Node{{i, false}, assignReads[i], assignWrites[i], {}});
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (p.mode[i] != Plan::Mode::Sweep) continue;
      Node n{{i, true}, {}, {}, {}};
      for (const Write& w : bodies[i].writes) n.out.push_back(w.to);
      for (auto& [o, e] : sense[i]) {
        bool own = false;
        for (const Bits& w : n.out) own = own || w.obj == o;
        if (own) continue;
        if (i < p.made) {  // (its first run comes with any change of the array)
          n.in.push_back(Bits{o, kAny, ~uint64_t(0)});
          continue;
        }
        // Of an array the elements it reads, if the text tells: what is made of one may make another.
        std::set<uint32_t> elems;
        for (auto& [pc, r] : bodies[i].reads)
          if (r.obj == o) elems.insert(k.objects[o].count == 1 ? kAny : r.elem);
        for (const Instr& in : k.codes[k.processes[i].first].ins) {  // (not by the turns of a loop)
          auto known1 = [&](uint32_t obj, uint32_t at) {
            if (obj == o && at == kNone32) elems.insert(kAny);
          };
          if (in.op == SOp::Assign || in.op == SOp::JumpIfNot) eachRead(k, in.b, known1, [](const Expr&) {});
          if (in.op == SOp::Case) eachRead(k, in.a, known1, [](const Expr&) {});
        }
        if (elems.empty() || elems.contains(kAny)) elems = {kAny};
        for (uint32_t at : elems) n.in.push_back(Bits{o, at, ~uint64_t(0)});
      }
      for (auto& [pc, r] : bodies[i].reads) {  // elements that others write, of an array that it writes, too
        if (r.elem == kAny || k.objects[r.obj].count == 1) continue;
        bool array = false, own = false;
        for (const Bits& w : n.out)
          array = array || w.obj == r.obj, own = own || (w.obj == r.obj && (w.elem == r.elem || w.elem == kAny));
        if (array && !own) n.in.push_back(Bits{r.obj, r.elem, ~uint64_t(0)});
      }
      for (auto& [pc, r] : bodies[i].reads)
        if (keeps[i] == Plan::Keep::Listed &&
            std::ranges::none_of(sense[i], [&](const auto& s) { return s.first == r.obj; }) &&
            std::ranges::none_of(n.out, [&](const Bits& w) { return w.obj == r.obj; }))
          n.also.push_back(r), p.unnamed.resize(k.objects.size(), 0), p.unnamed[r.obj] = 1;
      nodes.push_back(std::move(n));
    }
    const uint32_t n = static_cast<uint32_t>(nodes.size()), nObj = static_cast<uint32_t>(k.objects.size());
    // object -> its writers, by element; readers of any element go through one node per object
    std::vector<std::vector<std::pair<Bits, uint32_t>>> writers(nObj);
    for (uint32_t i = 0; i < n; ++i)
      for (const Bits& w : nodes[i].out) writers[w.obj].emplace_back(w, i);
    for (auto& w : writers)
      std::sort(w.begin(), w.end(), [](const auto& x, const auto& y) {
        return x.first.elem != y.first.elem ? x.first.elem < y.first.elem : x.second < y.second;
      });
    std::vector<std::vector<uint32_t>> next(n);
    std::vector<uint32_t> indeg(n, 0), via(nObj, kNone32);
    auto edge = [&](uint32_t from, uint32_t to) {
      next[from].push_back(to), ++indeg[to];
    };
    for (uint32_t i = 0; i < n; ++i)
      for (size_t a = 0; a < nodes[i].in.size() + nodes[i].also.size(); ++a) {
        const Bits& r = a < nodes[i].in.size() ? nodes[i].in[a] : nodes[i].also[a - nodes[i].in.size()];
        const auto& w = writers[r.obj];
        if (w.empty()) continue;
        if (r.elem == kAny && k.objects[r.obj].count > 1) {
          if (via[r.obj] == kNone32) {
            via[r.obj] = static_cast<uint32_t>(next.size());
            next.emplace_back(), indeg.push_back(0);
            for (auto& [bits, who] : w) edge(who, via[r.obj]);
          }
          edge(via[r.obj], i);
          continue;
        }
        auto it = std::lower_bound(w.begin(), w.end(), r.elem == kAny ? 0 : r.elem,
                                   [](const auto& x, uint32_t e) { return x.first.elem < e; });
        for (; it != w.end() && (r.elem == kAny || it->first.elem == r.elem); ++it)
          if (overlap(it->first, r) && it->second != i) edge(it->second, i);
        if (r.elem != kAny)  // ... and who writes at a variable index: they come last
          for (size_t j = w.size(); j-- > 0 && w[j].first.elem == kAny;)
            if (w[j].second != i) edge(w[j].second, i);
      }
    const uint32_t total = static_cast<uint32_t>(next.size());
    std::vector<uint32_t> level(total, 0), ready;
    std::vector<uint8_t> done(total, 0);
    for (uint32_t i = 0; i < total; ++i)
      if (!indeg[i]) ready.push_back(i);
    uint32_t left = total, scan = 0;
    while (left) {
      if (ready.empty()) {  // a loop: its first member goes next
        while (done[scan]) ++scan;
        ready.push_back(scan);
        indeg[scan] = 0;
      }
      std::vector<uint32_t> now;
      now.swap(ready);
      for (uint32_t i : now) {
        if (done[i]) continue;
        done[i] = 1, --left;
        for (uint32_t j : next[i]) {
          if (done[j]) continue;
          level[j] = std::max(level[j], level[i] + 1);
          if (indeg[j] && --indeg[j] == 0) ready.push_back(j);
        }
      }
    }
    // What leads to an observed variable is evaluated one event at a time.
    std::vector<uint8_t> queued(total, 0);
    std::vector<uint32_t> todo;
    auto leads = [&](uint32_t i) {
      if (!queued[i]) queued[i] = 1, todo.push_back(i);
    };
    for (uint32_t i = 0; i < n; ++i)
      for (const Bits& w : nodes[i].out)
        if (p.observed[w.obj] == 1) leads(i);  // (clocks alone: they take their edges from settled logic)
    // An array of which some element is no function of the logic, but keeps its value: evaluated by events, all of it.
    std::set<uint32_t> gaps;  // processes that write one
    for (uint32_t o = 0; o < nObj; ++o) {
      if (k.objects[o].count == 1 || writers[o].empty()) continue;
      uint32_t covered = 0, was = kNone32;
      bool any = false, proc = false;
      for (auto& [bits, i] : writers[o]) {
        any = any || bits.elem == kAny, proc = proc || nodes[i].unit.proc;
        if (bits.elem != kAny && bits.elem != was) ++covered, was = bits.elem;
      }
      if (!proc || any || covered == k.objects[o].count) continue;
      for (auto& [bits, i] : writers[o])
        if (nodes[i].unit.proc) gaps.insert(nodes[i].unit.id);
    }
    // What the kernels cannot hold is evaluated by events, with all that leads to it: it is no function of their state.
    using Keep = Plan::Keep;
    std::vector<uint8_t> byEvents(p.mode.size(), 0);
    p.keepOf.assign(p.mode.size(), Keep::Nothing);
    for (uint32_t i = 0; i < n; ++i) {
      if (!nodes[i].unit.proc) continue;
      const uint32_t id = nodes[i].unit.id;
      const Keep is = keeps[id];
      if (is == Keep::Nothing && !gaps.contains(id)) continue;
      const bool registers = !gaps.contains(id) && is == Keep::Selector && registersAlone(i, nodes, writers);
      byEvents[id] = !registers && (gaps.contains(id) || !ownLatch(i, nodes, writers));
      p.keepOf[id] = registers            ? Keep::Selector
                     : is == Keep::Listed ? Keep::Listed
                     : byEvents[id]       ? Keep::Nothing
                                          : Keep::Latch;
      if (byEvents[id]) leads(i);
    }
    if (const char* tell = std::getenv("VAMSC_DIG_STATS"); tell && tell[0] == '3')
      for (uint32_t i : todo)
        std::fprintf(stderr, "vamsc digital: `%s` is evaluated by events: %s\n",
                     nodes[i].out.empty() ? "" : std::string(k.symText(k.objects[nodes[i].out[0].obj].name)).c_str(),
                     nodes[i].unit.proc && byEvents[nodes[i].unit.id] ? "it holds a value" : "somebody waits for it");
    std::vector<std::vector<uint32_t>> before(todo.empty() ? 0 : total);
    for (uint32_t i = 0; i < before.size(); ++i)
      for (uint32_t j : next[i]) before[j].push_back(i);
    while (!todo.empty()) {
      uint32_t i = todo.back();
      todo.pop_back();
      for (uint32_t j : before[i]) leads(j);
      if (i >= n) continue;
      for (const Bits& w :
           nodes[i].out)  // ... and with it the rest of the variable: a component takes it from there whole
        for (auto& [bits, j] : writers[w.obj]) leads(j);
    }
    for (uint32_t i = 0; i < n; ++i) {
      if (!nodes[i].unit.proc) continue;
      Keep& is = p.keepOf[nodes[i].unit.id];
      if (queued[i] && is != Keep::Listed) is = Keep::Nothing;
      if (is != Keep::Listed) continue;
      p.naming.resize(nObj, 0);
      for (const auto& [o, edge1] : sense[nodes[i].unit.id]) p.naming[o] = 1;
    }
    const std::vector<uint8_t> looped = inLoops(next);
    // shapes
    Canon c(k, false);
    std::unordered_map<std::string, uint32_t> shapes;
    std::vector<uint32_t> shape(n), at(n);
    for (uint32_t i = 0; i < n; ++i) {
      at[i] = i;
      if (nodes[i].in.empty() && !nodes[i].unit.proc) {
        shape[i] = kNone32, level[i] = 0, queued[i] = 1;
        continue;
      }
      c.clear();
      if (nodes[i].unit.proc) {
        c.key.push_back('P');
        c.code(k.processes[nodes[i].unit.id].first);
      } else {
        const ContAssign& a = k.assigns[nodes[i].unit.id];
        c.key.push_back('A');
        c.expr(a.expr);
        c.u32(k.lvals[a.lval].width);
        for (uint32_t d : a.drivers)
          c.obj(k.drivers[d].obj), c.u32(static_cast<uint32_t>(k.drivers[d].lo)), c.u32(k.drivers[d].width);
      }
      shape[i] = shapes.try_emplace(c.key, i).first->second;
    }
    std::sort(at.begin(), at.end(), [&](uint32_t x, uint32_t y) {
      if ((shape[x] == kNone32) != (shape[y] == kNone32)) return shape[x] == kNone32;  // constants first
      if (queued[x] != queued[y]) return queued[x] > queued[y];
      if (queued[x]) return x < y;  // in the order they were bound
      if (level[x] != level[y]) return level[x] < level[y];
      return shape[x] != shape[y] ? shape[x] < shape[y] : x < y;
    });
    std::vector<uint32_t> number(n);
    p.placeOf.assign(k.processes.size(), kNone32);
    bool head = true;
    for (uint32_t i = 0; i < n;) {
      uint32_t j = i;
      while (j < n && shape[at[j]] == shape[at[i]] && (queued[at[i]] || level[at[j]] == level[at[i]]) &&
             queued[at[j]] == queued[at[i]])
        ++j;
      if (head && !queued[at[i]]) {
        while (p.units.size() % 64) p.units.push_back({});
        p.queuedUnits = static_cast<uint32_t>(p.units.size());
        head = false;
      }
      if (j - i >= 8)
        while (p.units.size() % 64) p.units.push_back({});
      p.batches.push_back(Plan::Batch{static_cast<uint32_t>(p.units.size()), j - i, shape[at[i]] == kNone32});
      for (; i < j; ++i) {
        number[at[i]] = static_cast<uint32_t>(p.units.size());
        if (nodes[at[i]].unit.proc) p.placeOf[nodes[at[i]].unit.id] = number[at[i]];
        p.units.push_back(nodes[at[i]].unit);
      }
    }
    if (head) {
      while (p.units.size() % 64) p.units.push_back({});
      p.queuedUnits = static_cast<uint32_t>(p.units.size());
    }
    p.loops.assign(p.units.size(), 0);
    for (uint32_t i = 0; i < n; ++i) {
      bool own = false;  // an assignment that reads what it drives
      if (!nodes[i].unit.proc)
        for (const Bits& w : nodes[i].out)
          for (const Bits& r : nodes[i].in)
            own = own || (w.obj == r.obj && (r.elem == kAny || w.elem == r.elem) && overlap(w, r));
      p.loops[number[i]] = looped[i] || own;
    }
    // fans: who reads
    std::vector<uint32_t> cells(nObj, 0);
    uint32_t rows = 0;
    p.cellBase.assign(nObj, kNone32);
    auto perCell = [&](const Bits& r) {
      return r.elem != kAny && k.objects[r.obj].count > 1;
    };
    for (const Node& x : nodes)
      for (const Bits& r : x.in)
        if (perCell(r) && p.cellBase[r.obj] == kNone32) p.cellBase[r.obj] = rows, rows += k.objects[r.obj].count;
    p.objFan.start.assign(nObj + 1, 0), p.cellFan.start.assign(size_t(rows) + 1, 0);
    std::vector<std::pair<uint32_t, Plan::Fan>> byObj, byCell;
    for (uint32_t i = 0; i < n; ++i) {
      std::vector<Bits> in = nodes[i].in;  // one entry per (object, element)
      std::sort(in.begin(), in.end(),
                [](const Bits& x, const Bits& y) { return x.obj != y.obj ? x.obj < y.obj : x.elem < y.elem; });
      for (size_t a = 0; a < in.size();) {
        Bits r = in[a];
        for (++a; a < in.size() && in[a].obj == r.obj && in[a].elem == r.elem; ++a) r.mask |= in[a].mask;
        if (perCell(r))
          byCell.push_back({p.cellBase[r.obj] + r.elem, {number[i], r.mask}});
        else
          byObj.push_back({r.obj, {number[i], r.mask}});
      }
    }
    auto pack = [](std::vector<std::pair<uint32_t, Plan::Fan>>& in, Rows<Plan::Fan>& out) {
      std::stable_sort(in.begin(), in.end(), [](const auto& x, const auto& y) {
        return x.first != y.first ? x.first < y.first : x.second.unit < y.second.unit;
      });
      for (auto& [row, f] : in) ++out.start[row + 1], out.list.push_back(f);
      for (size_t i = 1; i < out.start.size(); ++i) out.start[i] += out.start[i - 1];
    };
    pack(byObj, p.objFan);
    pack(byCell, p.cellFan);
  }

  void groups(const std::vector<std::vector<std::pair<uint32_t, uint8_t>>>& sense) {
    using List =
        std::pair<std::vector<std::pair<uint32_t, uint8_t>>, uint64_t>;  // the edges, and the delay of what they write
    std::map<List, uint32_t> byList;
    std::vector<std::vector<std::vector<uint32_t>>> members;  // group -> shape -> processes
    std::vector<std::unordered_map<std::string, uint32_t>> shapes;
    std::vector<const List*> lists;
    std::map<List, std::vector<uint32_t>> alone;
    std::vector<std::vector<uint32_t>> turn1;  // ... that write a variable of another one: as they stand in the text
    std::vector<uint8_t> turns(p.mode.size(), 0);
    {
      std::vector<uint32_t> writer(k.objects.size(), kNone32);
      std::map<uint32_t, std::vector<std::pair<uint32_t, Bits>>> writers;  // of what more than one writes
      auto each = [&](auto&& fn) {
        for (uint32_t i = 0; i < p.mode.size(); ++i)
          for (const Write& w : bodies[i].writes)
            if (p.mode[i] == Plan::Mode::Group && w.nba) fn(i, w);
      };
      each([&](uint32_t i, const Write& w) {
        if (uint32_t& by = writer[w.to.obj]; by == kNone32)
          by = i;
        else if (by != i)
          writers[w.to.obj];
      });
      if (!writers.empty())
        each([&](uint32_t i, const Write& w) {
          if (auto it = writers.find(w.to.obj); it != writers.end()) it->second.emplace_back(i, w.to);
        });
      for (auto& [o, ws] : writers)
        for (size_t a = 0; a < ws.size(); ++a)
          for (size_t b = a + 1; b < ws.size() && ws[a].first != ws.back().first; ++b)
            if (ws[a].first != ws[b].first && overlap(ws[a].second, ws[b].second))
              turns[ws[a].first] = turns[ws[b].first] = 1;
    }
    std::vector<std::vector<uint32_t>>
        say;  // group -> the processes that print: after the others, as they stand in the text
    Canon c(k, false);
    auto it = byList.end();
    for (uint32_t i = 0; i < p.mode.size(); ++i) {
      if (p.mode[i] == Plan::Mode::Exact) p.placeOf[i] = static_cast<uint32_t>(p.exact.size()), p.exact.push_back(i);
      if (p.mode[i] != Plan::Mode::Group) continue;
      bool isNew = false;
      if (it == byList.end() || it->first.first != sense[i] ||
          it->first.second != bodies[i].delay)  // (most have the list of the one before)
        std::tie(it, isNew) = byList.try_emplace({sense[i], bodies[i].delay}, static_cast<uint32_t>(members.size()));
      if (isNew) members.emplace_back(), shapes.emplace_back(), lists.push_back(&it->first);
      bool observed = false;  // its writes wake somebody: in the order of the processes, so not in a batch
      for (const Write& w : bodies[i].writes) observed = observed || p.observed[w.to.obj] == 1;
      if (observed) {
        alone[it->first].push_back(i);
        continue;
      }
      if (turns[i]) {
        turn1.resize(members.size());
        turn1[it->second].push_back(i);
        continue;
      }
      if (bodies[i].says) {
        say.resize(members.size());
        say[it->second].push_back(i);
        continue;
      }
      c.clear();
      c.code(k.processes[i].first);
      auto [s, newShape] = shapes[it->second].try_emplace(c.key, static_cast<uint32_t>(members[it->second].size()));
      if (newShape) members[it->second].emplace_back();
      members[it->second][s->second].push_back(i);
    }
    std::vector<uint8_t> byPlan(k.objects.size(), 0);  // written by a process or an assignment of the plan
    for (uint32_t i = 0; i < p.mode.size(); ++i)
      if (p.mode[i] == Plan::Mode::Group || p.mode[i] == Plan::Mode::Sweep)
        for (const Write& w : bodies[i].writes) byPlan[w.to.obj] = 1;
    for (uint32_t i = 0; i < k.assigns.size(); ++i)
      for (const Bits& w : assignWrites[i]) byPlan[w.obj] = 1;
    std::vector<std::pair<uint32_t, Plan::Sense>> all;
    std::vector<uint32_t> turn(members.size());
    for (uint32_t g = 0; g < turn.size(); ++g) turn[g] = g;
    if (turn.size() > 32)  // those that only clocks of the design's own wake come last (Plan::bitOf)
      std::stable_partition(turn.begin(), turn.end(), [&](uint32_t g) {
        return std::ranges::any_of(lists[g]->first, [&](const auto& s) { return !byPlan[s.first]; });
      });
    for (uint32_t at = 0; at < turn.size(); ++at) {
      const uint32_t g = turn[at];
      Plan::Group gr;
      gr.delay = lists[g]->second;
      std::vector<std::vector<uint32_t>> batches;
      for (uint32_t m : alone[*lists[g]]) batches.push_back({m});
      batches.insert(batches.end(), members[g].begin(), members[g].end());
      if (g < turn1.size())
        for (uint32_t m : turn1[g]) batches.push_back({m});
      if (g < say.size())
        for (uint32_t m : say[g]) batches.push_back({m});
      size_t lone = alone[*lists[g]].size();
      for (const std::vector<uint32_t>& ms : batches) {
        gr.batches.push_back(
            Plan::Batch{static_cast<uint32_t>(p.members.size()), static_cast<uint32_t>(ms.size()), false, lone != 0});
        if (lone) --lone;
        for (uint32_t m : ms) p.placeOf[m] = static_cast<uint32_t>(p.members.size()), p.members.push_back(m);
      }
      p.groups.push_back(std::move(gr));
      for (auto& [o, e] : lists[g]->first) {
        all.push_back({o, {at, e}});
        p.groups.back().derived = p.groups.back().derived || byPlan[o];
      }
    }
    for (uint32_t x = 0; x < p.exact.size(); ++x)
      for (auto& [o, e] : sense[p.exact[x]]) all.push_back({o, {static_cast<uint32_t>(p.groups.size()) + x, e}});
    std::stable_sort(all.begin(), all.end(), [](const auto& x, const auto& y) { return x.first < y.first; });
    p.senses.start.assign(k.objects.size() + 1, 0);
    for (auto& [o, s] : all) ++p.senses.start[o + 1], p.senses.list.push_back(s);
    for (size_t i = 1; i < p.senses.start.size(); ++i) p.senses.start[i] += p.senses.start[i - 1];
  }
};

}  // namespace

bool prints(const Instr& in) {
  if (in.op != SOp::SysTask || (in.a & kUserSys)) return false;
  const Sys s = static_cast<Sys>(in.a);
  return (s >= Sys::Display && s <= Sys::Strobeh) || (s >= Sys::Fclose && s <= Sys::Fstrobeh) || s == Sys::Finish ||
         s == Sys::Stop || s == Sys::Printtimescale || s == Sys::Timeformat;
}

bool dumps(const Instr& in) {
  return in.op == SOp::SysTask && !(in.a & kUserSys) && in.a >= static_cast<uint32_t>(Sys::Dumpfile) &&
         in.a <= static_cast<uint32_t>(Sys::Dumpportslimit);
}

void Kernel::buildPlan() {
  Planner(*this).build();
  for (uint32_t i = plan.made; i < plan.mode.size(); ++i)
    if (plan.mode[i] == Plan::Mode::Thread) {
      std::fprintf(stderr,
                   "vamsc: internal error: digital plan: an assignment's function is not evaluated with the logic\n");
      std::abort();
    }
  if (verifier) verifier(*this);
}

}  // namespace vams::dig
