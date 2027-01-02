// The planner (planner.h): what the text of a process or an assignment reads and writes, bit by bit and element by
// element, and what may be said of it: whether the plan can hold it at all (`fusable`, `body`), whether a value is
// written before it is read
// (`writesFirst`), once and in one order (`onceInOrder`, `twice`).
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <cstring>
#include <map>
#include <ranges>

#include "planner.h"

namespace vams::dig::planning {

bool Planner::cell(uint32_t o) const {
  const Object& d = k.objects[o];
  return !d.isAuto && (d.kind == ObjKind::Net || d.kind == ObjKind::Var) && d.width >= 1 && d.width <= kWidest;
}

bool Planner::fusable(uint32_t id) {
  if (known[id] < 0) {
    known[id] = 0;
    known[id] = decide(id);
  }
  return known[id];
}

bool Planner::decide(uint32_t id) {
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

bool Planner::constIndex(uint32_t id, elab::I128& v, bool& constant) {
  std::vector<uint32_t> objs;
  k.collectReads(id, objs);
  constant = objs.empty();
  return constant && k.evalIndex(id, v);
}

bool Planner::constElem(uint32_t o, uint32_t indexList, uint32_t& elem, bool& constant) {
  constant = true;
  for (uint32_t i = 0; i < k.extra[indexList] && constant; ++i) {
    std::vector<uint32_t> objs;
    k.collectReads(k.extra[indexList + 1 + i], objs);
    constant = objs.empty();
  }
  return constant && k.elemIndex(k.objects[o], indexList, elem);
}

void Planner::reads(uint32_t id, uint64_t mask, std::vector<Bits>& out, uint32_t lo1, uint32_t w1) {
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

bool Planner::target(uint32_t lval, uint32_t pc, bool nba, Body& b) {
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

bool Planner::delayed(const Instr& in, uint64_t& d) const {
  d = 0;
  if (in.c == kNone32) return true;
  std::vector<uint32_t> objs;
  if (k.extra[in.c + 1] != 1 || (k.collectReads(k.extra[in.c + 2], objs), !objs.empty()) ||
      k.exprs[k.extra[in.c + 2]].op == EOp::SysCall)
    return false;
  d = k.delayOf(k.extra[in.c + 2], in.scope);
  return true;
}

bool Planner::body(const Code& c, Body& b) {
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

bool Planner::readsOf(const Instr& in, uint32_t pc, Body& b) {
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

bool Planner::onceInOrder(const Code& c, const Body& b) {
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

bool Planner::twice(const Code& c, const Body& b, uint32_t obj) {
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

bool Planner::writesFirst(const Code& c, const Body& b, uint32_t obj, bool* latch, bool known1) {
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

bool Planner::namesAll(const Code& c, const Instr& in) const {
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

bool Planner::runsThrough(const Code& c) {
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
        // (A run is saved in the middle of a thread. A process of the plan has no place of its own to go on at.)
        if (static_cast<Sys>(in.a) == Sys::Save || static_cast<Sys>(in.a) == Sys::Incsave) return false;
        break;
      default: return false;
    }
  }
  return true;
}

}  // namespace vams::dig::planning
