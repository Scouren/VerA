// A kernel of lanes (digital_lanes.h): statements as selects, one-bit registers packed into words, the cycle, the loop
// over the tiles, the views, and what it costs.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_lanes.h"

namespace vams::be::lanes {

V Emitter::merge(const LVal& l, uint32_t o, V old, V v, LLVMValueRef mask, V* field, LLVMValueRef& valid, Writes* nba) {
  const Object& x1 = k.objects[o];
  const uint32_t full1 = x1.width;
  valid = all();
  if (l.op == LOp::Whole || l.op == LOp::Elem) {
    if (field) *field = lit(~uint64_t(0), 0, full1);
    return select(mask, v, old);
  }
  int64_t at = static_cast<int32_t>(l.a);
  bool fixed = l.op == LOp::Part;
  if (!fixed && Design::constant(k, l.a, at) && !variesIn(l.a)) {
    at = at == INT64_MIN ? -1 : l.op == LOp::Bit ? x1.range.offset(at) : x1.range.indexedLow(at, l.width, l.b != 0);
    fixed = true;
  }
  if (fixed) {
    if (at < 0 || at + int64_t(l.width) > int64_t(full1)) throw Refuse{"a write outside its variable"};
    const uint32_t lo = static_cast<uint32_t>(at);
    if (lo == 0 && l.width == full1) {
      if (field) *field = lit(~uint64_t(0), 0, full1);
      return select(mask, v, old);
    }
    const uint64_t bits = ones(l.width) << lo;
    if (field) *field = lit(bits, 0, full1);
    auto put = [&](LLVMValueRef p, LLVMValueRef was) -> LLVMValueRef {
      if (!p && !was) return nullptr;
      LLVMValueRef keep = was ? LLVMBuildAnd(B(), was, lane(ones(full1) & ~bits), "") : lane(0);
      return p ? Or(keep, shifted(sized(p, l.width, full1), lo)) : keep;
    };
    return select(mask, V{put(v.a, old.a), put(v.b, old.b), full1}, old);
  }
  Dim base = x1.range;
  const uint32_t w = l.width;
  if (l.op == LOp::IdxPart) {
    if (w > full1) throw Refuse{"a part select wider than its vector"};
    if (l.b) base.left += int64_t(w) - 1, base.right += int64_t(w) - 1;
  }
  LLVMValueRef off = offset(l.a, base, w, x1.range.left >= x1.range.right, valid, false);
  if (w > 1 && !full(valid)) {  // x, outside, or partly outside: the four-state code decides
    LLVMValueRef& where = nba ? nba->partial : forced;
    where = Or(where, And(mask, Not(valid)));
  }
  if (!full(valid)) off = selPlane(valid, off, lane(0), T);
  if (full1 == 1) return select(And(mask, valid), v, old);
  note(full1);
  LLVMValueRef bits = LLVMBuildShl(B(), lane(ones(w)), off, "");
  if (field) *field = V{bits, nullptr, full1};
  auto put = [&](LLVMValueRef p, LLVMValueRef was) -> LLVMValueRef {
    if (!p && !was) return nullptr;
    LLVMValueRef keep = was ? LLVMBuildAnd(B(), was, LLVMBuildNot(B(), bits, ""), "") : lane(0);
    return p ? Or(keep, LLVMBuildShl(B(), sized(p, w, full1), off, "")) : keep;
  };
  return select(And(mask, valid), V{put(v.a, old.a), put(v.b, old.b), full1}, old);
}

void Emitter::write(uint32_t lval, V v, LLVMValueRef mask, Env& env, Writes* nba) {
  const LVal& l = k.lvals[lval];
  if (l.op == LOp::Concat) {
    uint32_t pos = 0;
    v = resized(v, l.width);
    for (uint32_t i = k.extra[l.a]; i-- > 0;) {
      const uint32_t p = k.extra[l.a + 1 + i], w = k.lvals[p].width;
      write(p, part(v, pos, w), mask, env, nba);
      pos += w;
    }
    return;
  }
  v = resized(v, l.width);
  const uint32_t o = k.rep(l.obj);
  LLVMValueRef valid;
  if (d.memory[o]) {
    if (!nba) throw Refuse{"a large array written with ="};
    const uint32_t r = refOf(o, kNone32), count = k.objects[o].count, w = k.objects[o].width;
    LLVMValueRef good, at = word(o, l.index, good);
    mask = And(mask, good);
    if (small(o)) {
      for (uint32_t i = 0; i < count; ++i) {
        auto it = nba->regs.try_emplace({r, i}, rows.at({r, i})).first;
        it->second = merge(l, o, it->second, v, And(mask, cmp(LLVMIntEQ, at, lane(i))), nullptr, valid, nba);
      }
      return;
    }
    V field;
    V value = merge(l, o, lit(0, 0, w), v, all(), &field, valid, nba);
    nba->words.push_back({r, at, And(mask, valid), value, field, l.op == LOp::Whole || l.op == LOp::Elem});
    return;
  }
  uint32_t elem = 0;
  if (l.index != kNone32 && !d.element(o, l.index, elem)) throw Refuse{"an array written with = at a variable index"};
  const Ref ref{o, elem};
  if (nba) {
    const uint32_t r = refOf(o, elem);
    auto it = nba->regs.try_emplace({r, kNoRow}, cur[r]).first;
    it->second = merge(l, o, it->second, v, mask, nullptr, valid, nba);
    return;
  }
  auto it = env.find(ref);
  if (it == env.end()) {
    if (d.cls[o] == Class::State)
      it = env.emplace(ref, Def{cur[refOf(o, elem)], all()}).first;
    else if (l.op != LOp::Whole)
      it = env.emplace(ref, Def{unknown(k.objects[o].width), none()}).first;
  }
  if (it == env.end() ||
      (l.op == LOp::Whole && it->second.lanes == mask)) {  // nobody reads it in the lanes that do not write it
    env[ref] = Def{v, mask};
    return;
  }
  it->second.v = merge(l, o, it->second.v, v, mask, nullptr, valid, nullptr);
  it->second.lanes = Or(it->second.lanes, mask);
}

void Emitter::body(const Code& code, LLVMValueRef entry, Env& env, Writes* nba) {
  std::vector<std::vector<LLVMValueRef>> m(code.ins.size());  // who arrives, by the way it comes
  m[1].push_back(entry);
  for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
    LLVMValueRef mk = nullptr;
    for (size_t i = m[pc].size(); i-- > 0;)
      mk = Or(mk, m[pc][i]);  // the last first: the arms of a `case` fold into what came before them
    if (!mk || zero(mk)) continue;
    const Instr& in = code.ins[pc];
    auto go = [&](uint32_t to, LLVMValueRef who) {
      if (!zero(who)) m[to].push_back(who);
    };
    switch (in.op) {
      case SOp::Assign:
        write(in.a, ex(in.b, std::min(k.exprs[in.b].width, k.lvals[in.a].width)), mk, env, nullptr), go(pc + 1, mk);
        break;
      case SOp::AssignNB:
        write(in.a, ex(in.b, std::min(k.exprs[in.b].width, k.lvals[in.a].width)), mk, env, nba), go(pc + 1, mk);
        break;
      case SOp::SysTask: forced = Or(forced, mk), go(pc + 1, mk); break;  // the event queue does such a cycle
      case SOp::Jump:
        if (in.a <= pc) throw Refuse{"a loop whose length the text does not give"};
        go(in.a, mk);
        break;
      case SOp::JumpIfNot: {
        if (nba) countCondition(in.b);
        LLVMValueRef one, z;
        truth(ex(in.b, k.exprs[in.b].width), one, z);
        go(pc + 1, And(mk, one)), go(in.a, And(mk, Not(one)));
        break;
      }
      case SOp::Case: {
        V s = ex(in.a, k.exprs[in.a].width);
        LLVMValueRef left = mk;
        const std::vector<uint32_t>& t = code.caseTables[in.b];
        for (uint32_t i = 0; i < t[0]; i += 2) {
          V v = ex(t[1 + i], k.exprs[t[1 + i]].width);
          LLVMValueRef hit;
          if (in.flags == 0 || (!s.b && !v.b)) {
            hit = Not(differ(s, v));
          } else {  // lv::caseMatch: casez ignores z bits of either side, casex x and z
            const uint32_t w = s.w;
            LLVMValueRef m1 = plane(~uint64_t(0), w), sb = s.b ? s.b : plane(0, w), vb = v.b ? v.b : plane(0, w);
            auto z = [&](LLVMValueRef a, LLVMValueRef b) {
              return LLVMBuildAnd(B(), LLVMBuildXor(B(), a, m1, ""), b, "");
            };
            LLVMValueRef dont =
                in.flags == 2 ? LLVMBuildOr(B(), sb, vb, "") : LLVMBuildOr(B(), z(s.a, sb), z(v.a, vb), "");
            LLVMValueRef dx = LLVMBuildOr(B(), LLVMBuildXor(B(), s.a, v.a, ""), LLVMBuildXor(B(), sb, vb, ""), "");
            hit = Not(nonzero(LLVMBuildAnd(B(), dx, LLVMBuildXor(B(), dont, m1, ""), ""), w));
          }
          go(t[2 + i], And(left, hit));
          left = And(left, Not(hit));
        }
        go(in.c, left);
        break;
      }
      default: go(pc + 1, mk); break;
    }
  }
}

void Emitter::countCondition(uint32_t id) {
  const Expr* e = &k.exprs[id];
  while (e->op == EOp::LogNot || e->op == EOp::BitNot || (e->op == EOp::Resize && k.exprs[e->a].width == 1))
    e = &k.exprs[e->a];
  if (e->op != EOp::Read || e->width != 1) return;
  const uint32_t o = k.rep(e->a);
  if (d.cls[o] == Class::Ext && uniform(refOf(o, 0))) ++conditions[refOf(o, 0)];
}

void Emitter::findPacks() {
  packs.clear();
  packOf.assign(c.refs.size(), {kNone32, 0});
  packedProc.assign(c.procs.size(), 0);
  if (!mayPack) return;
  std::map<std::pair<uint32_t, uint32_t>, std::vector<std::pair<uint32_t, uint32_t>>>
      alike;  // (group, batch) -> (process, register)
  for (uint32_t i = 0; i < c.procs.size(); ++i) {
    auto [pi, g] = c.procs[i];
    const Code& code = d.codeOf(pi);
    uint32_t target = kNone32;
    bool fits = true;
    for (size_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
      const Instr& in = code.ins[pc];
      if (in.op == SOp::Assign || in.op == SOp::Case) fits = false;
      if (in.op != SOp::AssignNB) continue;
      const LVal& l = k.lvals[in.a];
      fits = fits && l.op == LOp::Whole && l.width == 1 && l.index == kNone32;
      if (!fits) break;
      const uint32_t o = k.rep(l.obj);
      fits = (target == kNone32 || target == o) && !d.leads[o] && k.objects[o].dims.empty();
      target = o;
    }
    if (!fits || target == kNone32) continue;
    const auto& batches = k.plan.groups[g].batches;
    uint32_t b = 0;
    while (d.place[pi] >= batches[b].first + batches[b].count) ++b;
    alike[{g, b}].emplace_back(i, refOf(target, 0));
  }
  for (auto& [at, list] : alike)
    for (size_t from = 0; from + 2 < list.size(); from += 64) {
      const size_t to = std::min(list.size(), from + 64);
      if (to - from < 3 || noPack.count(list[from].second)) continue;
      Pack p;
      p.group = at.first;
      for (size_t i = from; i < to; ++i) {
        packOf[list[i].second] = {static_cast<uint32_t>(packs.size()), static_cast<uint32_t>(i - from)};
        packedProc[list[i].first] = 1;
        p.procs.push_back(list[i].first), p.refs.push_back(list[i].second);
      }
      packs.push_back(std::move(p));
    }
}

LLVMValueRef Emitter::wAnd(LLVMValueRef p, LLVMValueRef q, uint32_t w) {
  if (p == q || q == onesOf(w) || p == lane(0)) return p;
  if (p == onesOf(w) || q == lane(0)) return q;
  ++pk.ops;
  LLVMValueRef r = LLVMBuildAnd(B(), p, q, "");
  factors[r] = {p, q};
  return r;
}

LLVMValueRef Emitter::wOr(LLVMValueRef p, LLVMValueRef q, uint32_t w) {
  if (!p) return q;
  if (p == q || q == lane(0) || p == onesOf(w)) return p;
  if (p == lane(0) || q == onesOf(w)) return q;
  if (opposite(p, q)) return onesOf(w);
  if (auto f = factors.find(p), g = factors.find(q); f != factors.end() && g != factors.end() &&
                                                     f->second.first == g->second.first &&
                                                     opposite(f->second.second, g->second.second))
    return f->second.first;
  ++pk.ops;
  return LLVMBuildOr(B(), p, q, "");
}

LLVMValueRef Emitter::wNot(LLVMValueRef p, uint32_t w) {
  if (p == lane(0)) return onesOf(w);
  if (p == onesOf(w)) return lane(0);
  if (auto it = inverse.find(p); it != inverse.end()) return it->second;
  ++pk.ops;
  LLVMValueRef r = LLVMBuildXor(B(), p, onesOf(w), "");
  inverse[p] = r, inverse[r] = p;
  return r;
}

LLVMValueRef Emitter::spread(V bit, uint32_t w) {
  if (bit.b) fail();
  if (zero(bit.a)) return lane(0);
  if (full(bit.a)) return onesOf(w);
  ++pk.ops;
  return LLVMBuildAnd(B(), LLVMBuildSExt(B(), toBool(bit.a), laneTy, ""), onesOf(w), "");
}

V Emitter::exAs(uint32_t id, uint32_t w) {
  Scope saved = scope;
  scope = Scope{pk.where, nullptr};
  V v = ex(id, w);
  scope = saved;
  return v;
}

bool Emitter::follow(Item& it, Leaf& leaf, Context& where) {
  for (int steps = 0;; ++steps) {
    if (steps > 1000) fail("a loop");
    const Expr& e = k.exprs[it.id];
    if (it.bit >= e.width) fail("past the end");
    if (const uint32_t* i = constantOf(it.id)) {
      bool same = true;
      const uint64_t first = c.consts[*i] >> it.bit & 1;
      for (const Shape* s : lanes) same = same && (s->consts[*i] >> it.bit & 1) == first;
      leaf = same ? Leaf{first ? Leaf::One : Leaf::Zero, 0, 0} : Leaf{Leaf::Constant, *i, it.bit};
      return false;
    }
    uint32_t o = 0, elem = 0, bit = it.bit;
    switch (e.op) {
      case EOp::Read:
      case EOp::ReadElem: {
        if (!c.direct(it.id, o, elem)) return true;
        if (d.cls[o] == Class::Local || elem >= k.objects[o].count) fail("a local");
        const uint32_t r = refOf(o, elem);
        if (d.cls[o] == Class::State) {
          leaf = packOf[r].first != kNone32 ? Leaf{Leaf::Packed, packOf[r].first, packOf[r].second}
                                            : Leaf{Leaf::Register, r, bit};
          return false;
        }
        if (d.cls[o] == Class::Ext) {
          leaf = Leaf{Leaf::Input, r, bit};
          return false;
        }
        where = InNet;
        uint32_t from = kNone32;
        for (uint32_t u : d.driversOf(o, bit, 1))
          if (c.drives(u, o, elem, bit, 1)) from = u;
        if (from == kNone32) fail("undriven");
        const Plan::Unit& un = k.plan.units[from];
        if (un.proc) {
          leaf = Leaf{Leaf::Net, r, bit};
          return false;
        }
        const ContAssign& a = k.assigns[un.id];
        uint32_t pos = k.lvals[a.lval].width;
        for (uint32_t x1 : a.drivers) {
          const Driver& dr = k.drivers[x1];
          pos -= dr.width;
          if (k.rep(dr.obj) != o || dr.elem != elem || bit < static_cast<uint32_t>(dr.lo) ||
              bit >= static_cast<uint32_t>(dr.lo) + dr.width)
            continue;
          it = Item{a.expr, bit - static_cast<uint32_t>(dr.lo) + pos};
          break;
        }
        if (it.bit >= k.exprs[it.id].width) {
          leaf = Leaf{};
          return false;
        }
        continue;
      }
      case EOp::PartSel: {
        const int64_t at = int64_t(static_cast<int32_t>(e.b)) + bit;
        if (at < 0 || at >= int64_t(k.exprs[e.a].width)) fail();
        it = Item{e.a, static_cast<uint32_t>(at)};
        continue;
      }
      case EOp::BitSel: {
        int64_t at;
        if (!Design::constant(k, e.b, at) || variesIn(e.b)) return true;
        at = at == INT64_MIN ? -1 : elab::dimAt(k.extra, e.c).offset(at);
        if (at < 0 || at >= int64_t(k.exprs[e.a].width)) fail();
        it = Item{e.a, static_cast<uint32_t>(at)};
        continue;
      }
      case EOp::Concat: {
        for (uint32_t i = k.extra[e.a]; i-- > 0;) {
          const uint32_t p = k.extra[e.a + 1 + i], wp = k.exprs[p].width;
          if (bit < wp) {
            it = Item{p, bit};
            break;
          }
          bit -= wp;
        }
        continue;
      }
      case EOp::Repl: it = Item{e.b, bit % k.exprs[e.b].width}; continue;
      case EOp::Resize: {
        const uint32_t from = k.exprs[e.a].width;
        if (bit >= from && !e.isSigned()) {
          leaf = Leaf{};
          return false;
        }
        it = Item{e.a, std::min(bit, from - 1)};
        continue;
      }
      default: return true;
    }
  }
}

LLVMValueRef Emitter::source(const Leaf& l) {
  V v;
  switch (l.what) {
    case Leaf::Packed: return packs[l.which].word;
    case Leaf::Register: v = cur[l.which]; break;
    case Leaf::Input: {
      v = ext[pk.where][l.which];
      if (pk.where == InProcess)
        if (auto a = assumed.find(l.which); a != assumed.end()) v = lit(a->second, 0, 1);
      break;
    }
    case Leaf::Net: {
      const Ref& r = c.refs[l.which];
      v = netBits(r.obj, r.elem, 0, k.objects[r.obj].width);
      break;
    }
    default: fail();
  }
  if (v.b) fail();
  return sized(v.a, v.w, std::max(v.w, 2u));
}

LLVMValueRef Emitter::moved(LLVMValueRef v, int64_t by) {
  if (!by) return v;
  ++pk.ops;
  return by > 0 ? LLVMBuildShl(B(), v, lane(static_cast<uint64_t>(by)), "")
                : LLVMBuildLShr(B(), v, lane(static_cast<uint64_t>(-by)), "");
}

LLVMValueRef Emitter::gatherBits(const std::vector<Leaf>& leaves) {
  const uint32_t w = static_cast<uint32_t>(leaves.size());
  uint64_t left = ones(w), setBits = 0;
  LLVMValueRef r = lane(0);
  for (uint32_t j = 0; j < w; ++j)
    if (leaves[j].what <= Leaf::One) left &= ~(uint64_t(1) << j), setBits |= uint64_t(leaves[j].what == Leaf::One) << j;
  if (setBits) r = lane(setBits);
  for (uint32_t turns = 0; left; ++turns) {
    if (turns > std::max(3u, w / 6)) fail("scattered bits");
    std::map<std::tuple<uint8_t, uint32_t, int64_t, bool>, uint64_t> runs;  // (source, distance or bit, spread) -> bits
    for (uint64_t m = left; m; m &= m - 1) {
      const uint32_t j = static_cast<uint32_t>(std::countr_zero(m));
      const Leaf& l = leaves[j];
      runs[{l.what, l.which, int64_t(l.bit) - j, false}] |= uint64_t(1) << j;
      runs[{l.what, l.which, l.bit, true}] |= uint64_t(1) << j;
    }
    auto best = runs.begin();
    for (auto i = runs.begin(); i != runs.end(); ++i)
      if (std::popcount(i->second & left) > std::popcount(best->second & left)) best = i;
    const auto [what, which, at, all1] = best->first;
    const uint64_t bits = best->second;
    left &= ~bits;
    LLVMValueRef v;
    if (what == Leaf::Constant) {
      if (all1) {
        v = wAnd(spread(constPart(which, static_cast<uint32_t>(at), 1), w), lane(bits), w);
      } else {  // the bits as they lie in the constant: cut once, for all lanes
        const uint32_t lo = static_cast<uint32_t>(std::countr_zero(bits)),
                       hi = 63 - static_cast<uint32_t>(std::countl_zero(bits));
        V p = constPart(which, static_cast<uint32_t>(lo + at), hi - lo + 1);
        v = wAnd(moved(sized(p.a, p.w, std::max(p.w, 2u)), lo), lane(bits), w);
      }
    } else {
      LLVMValueRef src = source(Leaf{static_cast<Leaf::What>(what), which, 0});
      if (all1) {
        ++pk.ops;
        LLVMValueRef one = LLVMBuildTrunc(B(), moved(src, -at), boolTy, "");
        v = wAnd(LLVMBuildSExt(B(), one, laneTy, ""), lane(bits), w);
      } else {
        v = wAnd(moved(src, -at), lane(bits), 64);
      }
    }
    r = wOr(r, v, w);
  }
  return r;
}

LLVMValueRef Emitter::packed(std::vector<Item> items) {
  const uint32_t w = static_cast<uint32_t>(items.size());
  if (pk.ops > 6 * pk.w + 40) fail("too many operations");
  note(std::max(w, 2u));
  if (std::adjacent_find(items.begin(), items.end(), std::not_equal_to<>()) == items.end())
    return spread(part(exAs(items[0].id, items[0].bit + 1), items[0].bit, 1), w);
  auto key = std::make_pair(int(pk.where), items);
  if (auto it = pk.made.find(key); it != pk.made.end()) return it->second;
  // Each bit to its operator or its place; equal kinds side by side together.
  const Context outer = pk.where;
  std::vector<Leaf> leaves(w);
  std::vector<int> kind(w);  // the operator, or -1: stored; + 1000 when behind a net
  for (uint32_t j = 0; j < w; ++j) {
    Context at = outer;
    kind[j] = follow(items[j], leaves[j], at) ? static_cast<int>(k.exprs[items[j].id].op) : -1;
    if (kind[j] >= 0 || leaves[j].what == Leaf::Input) kind[j] += at != outer ? 1000 : 0;
  }
  std::vector<std::pair<uint32_t, uint32_t>> runs;
  for (uint32_t j = 0; j < w;) {
    uint32_t e = j;
    while (e < w && (kind[e] == kind[j] || (kind[j] == -1 && leaves[e].what <= Leaf::One && kind[e] == -1))) ++e;
    runs.emplace_back(j, e), j = e;
  }
  if (runs.size() > std::max<size_t>(3, w / 6)) fail("unlike bits");
  LLVMValueRef r = lane(0);
  for (auto [from, to] : runs) {
    const uint32_t n1 = to - from;
    std::vector<Item> sub(items.begin() + from, items.begin() + to);
    if (kind[from] >= 1000 - 1) pk.where = InNet;
    LLVMValueRef v;
    if (kind[from] % 1000 == 999 || kind[from] == -1) {
      v = gatherBits(std::vector<Leaf>(leaves.begin() + from, leaves.begin() + to));
    } else if (std::adjacent_find(sub.begin(), sub.end(), std::not_equal_to<>()) == sub.end() && n1 > 1) {
      v = spread(part(exAs(sub[0].id, sub[0].bit + 1), sub[0].bit, 1), n1);
    } else if (n1 == 1) {
      V one = part(exAs(sub[0].id, sub[0].bit + 1), sub[0].bit, 1);
      if (one.b) fail();
      v = sized(one.a, 1, 2);
    } else {
      v = operation(static_cast<EOp>(kind[from] % 1000), sub);
    }
    pk.where = outer;
    r = wOr(r, moved(v, from), w);
  }
  return pk.made[key] = r;
}

LLVMValueRef Emitter::operation(EOp op, const std::vector<Item>& items) {
  const uint32_t w = static_cast<uint32_t>(items.size());
  auto side = [&](int which, bool bitZero) {
    std::vector<Item> r;
    for (const Item& i : items) {
      const Expr& e = k.exprs[i.id];
      const uint32_t child = which == 0 ? e.a : which == 1 ? e.b : e.c;
      if (bitZero && (i.bit != 0 || k.exprs[child].width != 1)) fail("a wide operand");
      r.push_back(Item{child, bitZero ? 0 : i.bit});
    }
    return packed(std::move(r));
  };
  switch (op) {
    case EOp::BitAnd: return wAnd(side(0, false), side(1, false), w);
    case EOp::BitOr: return wOr(side(0, false), side(1, false), w);
    case EOp::BitXor:
    case EOp::BitXnor: {
      LLVMValueRef p = side(0, false), q = side(1, false);
      ++pk.ops;
      LLVMValueRef r = p == lane(0)     ? q
                       : q == lane(0)   ? p
                       : p == onesOf(w) ? wNot(q, w)
                       : q == onesOf(w) ? wNot(p, w)
                                        : LLVMBuildXor(B(), p, q, "");
      return op == EOp::BitXnor ? wNot(r, w) : r;
    }
    case EOp::BitNot: return wNot(side(0, false), w);
    case EOp::LogNot: return wNot(side(0, true), w);
    case EOp::LogAnd: return wAnd(side(0, true), side(1, true), w);
    case EOp::LogOr: return wOr(side(0, true), side(1, true), w);
    case EOp::Cond: {
      for (const Item& i : items)
        if (k.exprs[k.exprs[i.id].a].width != 1) fail();
      std::vector<Item> cs;
      for (const Item& i : items) cs.push_back(Item{k.exprs[i.id].a, 0});
      LLVMValueRef m = packed(std::move(cs));
      if (m == onesOf(w)) return side(1, false);
      if (m == lane(0)) return side(2, false);
      LLVMValueRef t = side(1, false), f = side(2, false);
      return wOr(wAnd(t, m, w), wAnd(f, wNot(m, w), w), w);
    }
    default: fail("an operator");
  }
}

LLVMValueRef Emitter::packedCycle(uint32_t number, LLVMValueRef entry) {
  Pack& p = packs[number];
  pk = Packing{};
  pk.number = number;
  const uint32_t w = pk.w = static_cast<uint32_t>(p.refs.size());
  note(w);
  std::vector<const Code*> codes;
  for (uint32_t i : p.procs) codes.push_back(&d.codeOf(c.procs[i].first));
  const Code& code = *codes[0];
  auto items = [&](size_t pc) {
    std::vector<Item> r;
    for (const Code* x1 : codes) r.push_back(Item{x1->ins[pc].b, 0});
    return r;
  };
  LLVMValueRef next = p.word;
  std::vector<std::vector<LLVMValueRef>> m(code.ins.size());
  m[1].push_back(entry);
  for (uint32_t pc = 1; pc + 1 < code.ins.size(); ++pc) {
    LLVMValueRef mk = nullptr;
    for (size_t i = m[pc].size(); i-- > 0;) mk = wOr(mk, m[pc][i], w);
    if (!mk || mk == lane(0)) continue;
    const Instr& in = code.ins[pc];
    auto go = [&](uint32_t to, LLVMValueRef who) {
      if (who != lane(0)) m[to].push_back(who);
    };
    switch (in.op) {
      case SOp::AssignNB: {
        LLVMValueRef v = packed(items(pc));
        next = mk == onesOf(w) ? v : wOr(wAnd(v, mk, w), wAnd(next, wNot(mk, w), w), w);
        go(pc + 1, mk);
        break;
      }
      case SOp::Jump: go(in.a, mk); break;
      case SOp::JumpIfNot: {
        for (const Item& i : items(pc)) countCondition(i.id);
        const std::vector<Item> cond = items(pc);
        LLVMValueRef yes;
        bool same = true, single = true;
        for (const Item& i : cond) same = same && i == cond[0], single = single && k.exprs[i.id].width == 1;
        if (same && !single) {
          LLVMValueRef one, z;
          V v = exAs(cond[0].id, k.exprs[cond[0].id].width);
          truth(v, one, z);
          yes = spread(V{one, v.b, 1}, w);
        } else if (single) {
          yes = packed(cond);
        } else {
          fail();
        }
        go(pc + 1, wAnd(mk, yes, w)), go(in.a, wAnd(mk, wNot(yes, w), w));
        break;
      }
      case SOp::ScopeEnter:
      case SOp::ScopeLeave: go(pc + 1, mk); break;
      default: fail();
    }
  }
  return next;
}

LLVMValueRef Emitter::cycle(LLVMValueRef fired, Writes& w) {
  nets.clear(), evaluated.clear(), evaluating.clear(), inverse.clear(), factors.clear();
  forced = nullptr;
  packNext.assign(packs.size(), nullptr);
  for (uint32_t i = 0; i < packs.size(); ++i) {
    LLVMValueRef entry = onesOf(static_cast<uint32_t>(packs[i].refs.size()));
    if (std::popcount(c.groups) > 1) {
      LLVMValueRef bit = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(packs[i].group), ""), x.i1, "");
      entry = LLVMBuildSelect(B(), bit, entry, lane(0), "");
    }
    packNext[i] = packedCycle(i, entry);
  }
  for (uint32_t i = 0; i < c.procs.size(); ++i) {
    if (packedProc[i]) continue;
    auto& [pi, g] = c.procs[i];
    LLVMValueRef entry = all();
    if (std::popcount(c.groups) > 1) {
      LLVMValueRef bit = LLVMBuildTrunc(B(), LLVMBuildLShr(B(), fired, x.ci32(g), ""), x.i1, "");
      entry = W == 1 ? bit : LLVMBuildSelect(B(), bit, all(), none(), "");
    }
    Env env;
    scope = Scope{InProcess, &env};
    body(d.codeOf(pi), entry, env, &w);
    for (auto& [r, def] : env)
      if (d.cls[r.obj] == Class::State) w.regs[{refOf(r.obj, r.elem), kNoRow}] = def.v;
    scope = Scope{};
  }
  LLVMValueRef stop = Or(w.partial, forced);
  for (auto& [r, v] : w.regs)
    if (v.b) stop = Or(stop, nonzero(v.b, v.w));
  for (const Writes::Word& s : w.words)
    if (s.value.b) stop = Or(stop, And(s.mask, nonzero(s.value.b, s.value.w)));
  return stop && zero(stop) ? nullptr : stop;
}

void Emitter::layout() {
  fields.clear();
  const uint32_t bytes = T / 8;
  uint32_t at = 0;
  auto add = [&](uint32_t kind, uint32_t w, uint32_t depth, uint32_t ref, uint32_t row, uint32_t of = 0) {
    const uint32_t b = w == 1 && kind != vd_field::Memory && kind != vd_field::Unknown ? 0 : of ? of : bytes;
    const uint32_t size = b ? W * b * depth : std::max(1u, W / 8);
    const uint32_t align = std::min(64u, std::bit_ceil(size));
    at = (at + align - 1) / align * align;
    fields.push_back(Field{kind, at, b, w, depth, ref, row, {}});
    at += size;
    return static_cast<uint32_t>(fields.size() - 1);
  };
  const size_t nr = c.refs.size();
  memField.assign(nr, kNone32), extField[0].assign(nr, kNone32), extField[1].assign(nr, kNone32);
  laneRegs = 0;
  for (uint32_t r = 0; r < nr; ++r) {
    const Ref& ref = c.refs[r];
    if (d.cls[ref.obj] != Class::State) continue;
    const Object& o = k.objects[ref.obj];
    if ((ref.elem == kNone32 && !small(ref.obj)) || packOf[r].first != kNone32) continue;
    const uint32_t rowsN = ref.elem == kNone32 ? o.count : 1;
    add(vd_field::Reg, o.width, 1, r, 0);
    for (uint32_t i = 1; i < rowsN; ++i) add(vd_field::Reg, o.width, 1, r, i);
    laneRegs += o.width > 1 ? rowsN : 0;
  }
  for (uint32_t i = 0; i < packs.size(); ++i) {
    add(vd_field::Bits, static_cast<uint32_t>(packs[i].refs.size()), 1, i, 0);
    ++laneRegs;
  }
  for (auto& [part, v] : constants) {
    add(vd_field::Const, part[2], 1, kNone32, 0);
    fields.back().constant = part;
  }
  for (uint32_t r = 0; r < nr; ++r) {
    const Ref& ref = c.refs[r];
    if (d.cls[ref.obj] != Class::Ext || uniform(r)) continue;
    for (int net = 0; net < 2; ++net)
      extField[net][r] = add(net ? vd_field::ExtNet : vd_field::ExtRun, k.objects[ref.obj].width, 1, r, 0);
  }
  for (uint32_t r = 0; r < nr; ++r) {
    const Ref& ref = c.refs[r];
    if (d.cls[ref.obj] != Class::State || ref.elem != kNone32 || small(ref.obj)) continue;
    const Object& o = k.objects[ref.obj];
    memField[r] = add(vd_field::Memory, o.width, o.count, r, 0);
    add(vd_field::Unknown, o.width, o.count, r, 0);
  }
  for (auto& [part, v] : viewConstants) {
    add(vd_field::Const, part[2], 1, kNone32, 0, wide / 8);
    fields.back().constant = part;
    fields.back().ofViews = true;
  }
  for (Out& o : outs) {
    const uint32_t w = k.objects[c.refs[o.ref].obj].width;
    o.field = add(vd_field::Out, w, 1, o.ref, o.part, wide / 8);
    o.plane = o.mayX ? add(vd_field::OutX, w, 1, o.ref, o.part, wide / 8) : kNone32;
  }
  tileBytes = (at + 63) / 64 * 64;
}

V Emitter::loadField(const Field& f, LLVMValueRef base) {
  note(f.width);
  LLVMValueRef p = bytePtr(base, f.offset);
  if (f.bytes) {
    LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8);
    LLVMValueRef v = LLVMBuildLoad2(B(), W > 1 ? LLVMVectorType(have, W) : have, p, "");
    LLVMSetAlignment(v, f.bytes);
    return V{f.bytes * 8 == T ? v : LLVMBuildZExt(B(), v, laneTy, ""), nullptr, f.width};
  }
  if (W < 8) {
    LLVMValueRef v = LLVMBuildLoad2(B(), x.i8, p, "");
    return V{LLVMBuildTrunc(B(), v, bitTy, ""), nullptr, 1};
  }
  LLVMValueRef v = LLVMBuildLoad2(B(), bitTy, p, "");
  LLVMSetAlignment(v, 1);
  return V{v, nullptr, 1};
}

void Emitter::storeField(const Field& f, LLVMValueRef base, LLVMValueRef v) {
  LLVMValueRef p = bytePtr(base, f.offset);
  if (!f.bytes && W < 8) v = LLVMBuildZExt(B(), v, x.i8, "");
  if (f.bytes && f.bytes * 8 != T) {
    LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8);
    v = LLVMBuildTrunc(B(), v, W > 1 ? LLVMVectorType(have, W) : have, "");
  }
  LLVMSetAlignment(LLVMBuildStore(B(), v, p), f.bytes ? f.bytes : 1);
}

LLVMValueRef Emitter::function(const std::string& name, Mode mode, bool unknownPlanes, uint32_t split) {
  LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i64, params, 5, 0));
  making = fn;
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  x.attr(fn, kCycleFunction, "");
  unknownWords = unknownPlanes;
  LLVMValueRef tiles = LLVMGetParam(fn, 0), uni = LLVMGetParam(fn, 1);
  LLVMPositionBuilderAtEnd(B(), LLVMAppendBasicBlockInContext(x.c, fn, "entry"));
  LLVMValueRef which = loadUniforms(uni, 0, split);
  assumed.clear();
  if (which) {
    LLVMBasicBlockRef on = LLVMAppendBasicBlockInContext(x.c, fn, "set"),
                      off = LLVMAppendBasicBlockInContext(x.c, fn, "clear");
    LLVMBuildCondBr(B(), which, on, off);
    LLVMPositionBuilderAtEnd(B(), on);
    assumed[split] = true;
    loops(fn, tiles, mode);
    LLVMPositionBuilderAtEnd(B(), off);
    assumed[split] = false;
    loops(fn, tiles, mode);
    assumed.clear();
  } else {
    loops(fn, tiles, mode);
  }
  return fn;
}

LLVMValueRef Emitter::loadUniforms(LLVMValueRef uni, int from, uint32_t split) {
  const size_t nr = c.refs.size();
  LLVMValueRef which = nullptr;
  ext[0].assign(nr, V{}), ext[1].assign(nr, V{});
  for (uint32_t r = 0; r < nr; ++r) {
    const Ref& ref = c.refs[r];
    if (d.cls[ref.obj] != Class::Ext || !uniform(r) || (from == 0 && r >= c.ownRefs)) continue;
    const uint32_t w = k.objects[ref.obj].width;
    note(w);
    for (int net = from; net < 2; ++net) {
      const uint32_t u = uniforms.of(k.objRt[ref.obj].slot + ref.elem, ref.obj, w, net);
      reads.insert(u);
      if (from == 0) uniforms.hard.insert(u);
      LLVMValueRef i = x.ci64(u), v = LLVMBuildLoad2(B(), x.i64, LLVMBuildGEP2(B(), x.i64, uni, &i, 1, ""), "");
      if (w == 1) {
        LLVMValueRef bit = LLVMBuildTrunc(B(), v, x.i1, "");
        if (r == split && net == 0) which = bit;
        ext[net][r] = V{W == 1 ? bit : LLVMBuildSelect(B(), bit, all(), none(), ""), nullptr, 1};
      } else {
        LLVMValueRef e = T == 64 ? v : LLVMBuildTrunc(B(), v, elemTy, "");
        ext[net][r] = V{W == 1 ? e : splat(e, laneTy, W), nullptr, w};
      }
    }
  }
  return which;
}

LLVMValueRef Emitter::view(const std::string& name, uint32_t part, bool unknownPlanes) {
  LLVMTypeRef params[] = {x.ptr, x.ptr, x.i64, x.i64, x.i32};
  LLVMValueRef fn = LLVMAddFunction(x.mod, name.c_str(), LLVMFunctionType(x.i64, params, 5, 0));
  making = fn;
  LLVMSetLinkage(fn, LLVMInternalLinkage);
  x.attr(fn, LLVMAttributeFunctionIndex, "nounwind");
  x.attr(fn, kCycleFunction, "");
  unknownWords = unknownPlanes;
  std::swap(constants, viewConstants);
  struct Back {
    Emitter& e;
    ~Back() { std::swap(e.constants, e.viewConstants); }
  } back{*this};
  auto block = [&](const char* n1) {
    return LLVMAppendBasicBlockInContext(x.c, fn, n1);
  };
  LLVMValueRef tiles = LLVMGetParam(fn, 0), count = LLVMGetParam(fn, 2), zero64 = x.ci64(0);
  LLVMBasicBlockRef entry = block("entry"), head = block("tile"), out = block("out");
  LLVMPositionBuilderAtEnd(B(), entry);
  assumed.clear();
  loadUniforms(LLVMGetParam(fn, 1), 1, kNone32);
  LLVMBuildBr(B(), head);
  LLVMPositionBuilderAtEnd(B(), head);
  LLVMValueRef t = LLVMBuildPhi(B(), x.i64, "t"), off = LLVMBuildMul(B(), t, x.ci64(tileBytes), "");
  tile = LLVMBuildGEP2(B(), x.i8, tiles, &off, 1, "tile");
  std::vector<V> now(fields.size());
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    if (f.kind == vd_field::Reg || f.kind == vd_field::Bits) now[i] = loadField(f, tile);
    if (f.kind == vd_field::Const && f.ofViews) constants[f.constant] = loadField(f, tile);
    if (f.kind == vd_field::ExtNet) ext[1][f.ref] = loadField(f, tile);
  }
  setState(now);
  nets.clear(), evaluated.clear(), evaluating.clear(), inverse.clear(), factors.clear();
  scope = Scope{InNet, nullptr};
  for (Out& o : outs) {
    if (part != kNone32 && o.part != part) continue;
    const Ref& r = c.refs[o.ref];
    if (measuring) nets.clear(), evaluated.clear(), inverse.clear(), factors.clear();  // each for itself
    forced = nullptr;
    const V v = netBits(r.obj, r.elem, 0, k.objects[r.obj].width);
    if (measuring) {
      o.mayX = o.mayX || v.b;
      o.partly = forced;
      continue;
    }
    if (v.b && !o.mayX) throw Refuse{"an unknown bit the trial run did not meet"};
    storeField(fields[o.field], tile, v.a);
    if (o.mayX) storeField(fields[o.plane], tile, v.b ? v.b : plane(0, v.w));
  }
  scope = Scope{};
  LLVMBasicBlockRef last = LLVMGetInsertBlock(B());
  LLVMValueRef t1 = LLVMBuildAdd(B(), t, x.ci64(1), "");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, t1, count, ""), head, out);
  LLVMAddIncoming(t, &zero64, &entry, 1);
  LLVMAddIncoming(t, &t1, &last, 1);
  LLVMPositionBuilderAtEnd(B(), out);
  LLVMBuildRet(B(), count);
  return fn;
}

void Emitter::setState(const std::vector<V>& now) {
  cur.assign(c.refs.size(), V{});
  rows.clear();
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    if (f.kind == vd_field::Bits) packs[f.ref].word = now[i].a;
    if (f.kind != vd_field::Reg) continue;
    if (c.refs[f.ref].elem == kNone32)
      rows[{f.ref, f.row}] = now[i];
    else
      cur[f.ref] = now[i];
  }
  for (uint32_t r = 0; r < c.refs.size(); ++r)
    if (packOf[r].first != kNone32) {
      const Pack& p = packs[packOf[r].first];
      cur[r] = this->part(V{p.word, nullptr, static_cast<uint32_t>(p.refs.size())}, packOf[r].second, 1);
    }
}

void Emitter::loops(LLVMValueRef fn, LLVMValueRef tiles, Mode mode) {
  auto block = [&](const char* name) {
    return LLVMAppendBasicBlockInContext(x.c, fn, name);
  };
  LLVMValueRef count = LLVMGetParam(fn, 2), cycles = LLVMGetParam(fn, 3), fired = LLVMGetParam(fn, 4);
  LLVMBasicBlockRef from = LLVMGetInsertBlock(B()), head = block("tile"), loop = block("cycle"), done = block("done"),
                    out = block("out");
  LLVMBuildBr(B(), head);
  LLVMPositionBuilderAtEnd(B(), head);
  LLVMValueRef t = LLVMBuildPhi(B(), x.i64, "t"), zero64 = x.ci64(0);
  LLVMValueRef off = LLVMBuildMul(B(), t, x.ci64(tileBytes), "");
  tile = LLVMBuildGEP2(B(), x.i8, tiles, &off, 1, "tile");
  std::vector<V> start(fields.size());
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    if (f.kind == vd_field::Reg || f.kind == vd_field::Bits) start[i] = loadField(f, tile);
    if (f.kind == vd_field::Const && !f.ofViews) constants[f.constant] = loadField(f, tile);
    if (f.kind == vd_field::ExtRun) ext[0][f.ref] = loadField(f, tile);
    if (f.kind == vd_field::ExtNet) ext[1][f.ref] = loadField(f, tile);
  }
  LLVMBuildBr(B(), loop);
  LLVMPositionBuilderAtEnd(B(), loop);
  LLVMValueRef n0 = LLVMBuildPhi(B(), x.i64, "k");
  std::vector<LLVMValueRef> phis(fields.size(), nullptr);
  std::vector<V> now(fields.size());
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    if (f.kind != vd_field::Bits && f.kind != vd_field::Reg) continue;
    phis[i] = LLVMBuildPhi(B(), f.kind == vd_field::Bits ? laneTy : typeOf(f.width), "");
    now[i] = V{phis[i], nullptr, f.width};
  }
  setState(now);
  Writes w;
  LLVMValueRef stop = cycle(fired, w);
  mayStop = mayStop || stop;
  LLVMBasicBlockRef early = nullptr, stopAt = nullptr;
  if (stop) {
    early = block("stop");
    LLVMBasicBlockRef go = block("go");
    stopAt = LLVMGetInsertBlock(B());
    LLVMBuildCondBr(B(), any(stop), early, go);
    LLVMPositionBuilderAtEnd(B(), go);
  }
  if (mode == Run)
    for (const Writes::Word& s : w.words) {
      const Field& f = fields[memField[s.ref]];
      const uint32_t we = std::max(s.value.w, 2u);
      LLVMValueRef v = sized(s.value.a, s.value.w, we), bits = sized(s.field.a, s.field.w, we);
      if (!s.whole) v = Or(LLVMBuildAnd(B(), gather(f, s.at), LLVMBuildNot(B(), bits, ""), ""), v);
      scatter(f, s.at, v, s.mask);
      if (unknownWords) {
        const Field& u = fields[memField[s.ref] + 1];
        scatter(u, s.at, s.whole ? lane(0) : LLVMBuildAnd(B(), gather(u, s.at), LLVMBuildNot(B(), bits, ""), ""),
                s.mask);
      }
    }
  LLVMValueRef n1 = LLVMBuildAdd(B(), n0, x.ci64(1), "");
  LLVMBasicBlockRef latch = LLVMGetInsertBlock(B());
  if (mode == Check)
    LLVMBuildBr(B(), done);
  else
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, n1, cycles, ""), loop, done);
  LLVMAddIncoming(n0, &zero64, &head, 1);
  if (mode == Run) LLVMAddIncoming(n0, &n1, &latch, 1);
  std::vector<LLVMValueRef> next(fields.size(), nullptr);
  for (size_t i = 0; i < fields.size(); ++i) {
    const Field& f = fields[i];
    if (f.kind == vd_field::Bits) {
      next[i] = packNext[f.ref];
    } else if (f.kind == vd_field::Reg) {
      auto it = w.regs.find({f.ref, c.refs[f.ref].elem == kNone32 ? f.row : kNoRow});
      next[i] = it != w.regs.end() ? it->second.a : phis[i];
    } else {
      continue;
    }
    LLVMAddIncoming(phis[i], &start[i].a, &head, 1);
    if (mode == Run) LLVMAddIncoming(phis[i], &next[i], &latch, 1);
  }
  LLVMPositionBuilderAtEnd(B(), done);
  if (mode == Run)
    for (size_t i = 0; i < fields.size(); ++i)
      if (next[i] && next[i] != phis[i]) storeField(fields[i], tile, next[i]);
  LLVMValueRef t1 = LLVMBuildAdd(B(), t, x.ci64(1), "");
  LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntULT, t1, count, ""), head, out);
  LLVMAddIncoming(t, &zero64, &from, 1);
  LLVMAddIncoming(t, &t1, &done, 1);
  LLVMPositionBuilderAtEnd(B(), out);
  LLVMBuildRet(B(), mode == Check ? x.ci64(1) : cycles);
  if (early) {
    LLVMPositionBuilderAtEnd(B(), early);
    LLVMValueRef k0 = LLVMBuildPhi(B(), x.i64, "");
    LLVMAddIncoming(k0, &n0, &stopAt, 1);
    LLVMBuildRet(B(), mode == Check ? x.ci64(0) : k0);
  }
}

uint64_t Emitter::memoryBytes(uint32_t bytes) const {
  uint64_t sum = 0;
  for (const Ref& r : c.refs)
    if (d.cls[r.obj] == Class::State && r.elem == kNone32 && !small(r.obj))
      sum += 2 * uint64_t(k.objects[r.obj].count) * bytes;
  return sum;
}

void Emitter::measure() {
  if (memoryBytes(8) > uint64_t(1) << 30) throw Refuse{"memories of more than 1 GB"};
  if (c.ordered()) throw Refuse{"a memory that two clocks write"};
  setLanes(1, 64);
  for (;;) {
    findPacks();
    constants.clear();
    outs.clear();
    layout();
    measuring = true;
    widest = 1;
    conditions.clear();
    try {
      function("vd_measure", Run, true, kNone32);
    } catch (const PackFail& f) {
      noPack.insert(packs[f.pack].refs[0]);
      if (std::getenv("VAMSC_DIG_STATS"))
        std::fprintf(stderr, "vamsc digital: %zu one-bit registers not packed: %s\n", packs[f.pack].refs.size(), f.why);
      LLVMDeleteFunction(making);
      continue;
    }
    break;
  }
  LLVMDeleteFunction(making);
  mayStop = measuring = false;
  auto sizeOf = [](uint32_t w) {
    return w <= 8 ? 8u : w <= 16 ? 16u : w <= 32 ? 32u : 64u;
  };
  const unsigned t = sizeOf(widest);
  bool memories = false;
  for (const Ref& r : c.refs)
    memories = memories || (d.cls[r.obj] == Class::State && r.elem == kNone32 && !small(r.obj));
  const unsigned elem = memories && n > 1 ? std::max(t, 32u) : t;  // there is no gather of bytes
  const unsigned bits = std::max(1u, x.target.vectorWidth) * 64;
  unsigned w = widest == 1 ? bits : bits / elem;
  if (widest > 1 && bits > 64)
    w *= laneRegs <= 4 ? 4 : laneRegs <= 8 ? 2 : 1;  // several vectors a step hide the latency of a chain
  w = lanesThatFit(memoryBytes(elem / 8), std::min(w, static_cast<unsigned>(std::bit_ceil(n))));
  // The views: the same, apart. What they cannot do nobody misses: src/dig evaluates it.
  wide = elem;
  if (!c.outs.empty()) {
    const uint32_t before = std::exchange(widest, 1);
    parts = std::min<uint32_t>(static_cast<uint32_t>(c.outs.size()), 16);
    for (size_t i = 0; i < c.outs.size(); ++i)
      outs.push_back(Out{c.outs[i], static_cast<uint32_t>(i * parts / c.outs.size())});
    measuring = true;
    try {
      view("vd_measure", kNone32, true);
      wide = std::max(elem, sizeOf(widest));
      std::erase_if(outs, [](const Out& o) { return o.partly; });
    } catch (const Refuse& r) {
      if (std::getenv("VAMSC_DIG_STATS")) std::fprintf(stderr, "vamsc digital: no views: %s\n", r.why.c_str());
      outs.clear(), viewConstants.clear();
      parts = 0;
    }
    LLVMDeleteFunction(making);
    measuring = false;
    widest = before;
  }
  narrow = elem;
  setLanes(n == 1 ? 1 : w, elem);
  layout();
}

double Emitter::price() {
  const double bits = std::max(1u, x.target.vectorWidth) * 64;
  double sum = 0;
  auto one = [&](LLVMValueRef i) {
    const LLVMOpcode op = LLVMGetInstructionOpcode(i);
    LLVMTypeRef t = op == LLVMStore ? LLVMTypeOf(LLVMGetOperand(i, 0)) : LLVMTypeOf(i);
    if (op == LLVMCall && LLVMGetNumArgOperands(i) > 1 && LLVMGetTypeKind(t) == LLVMVoidTypeKind)
      t = LLVMTypeOf(LLVMGetOperand(i, 0));  // a scatter
    if (LLVMGetTypeKind(t) != LLVMVectorTypeKind) return void(sum += 1);
    const unsigned many = LLVMGetVectorSize(t);
    LLVMTypeRef e = LLVMGetElementType(t);
    const unsigned size = LLVMGetTypeKind(e) == LLVMIntegerTypeKind ? LLVMGetIntTypeWidth(e) : 64;
    size_t len = 0;
    const char* callee = op == LLVMCall ? LLVMGetValueName2(LLVMGetCalledValue(i), &len) : nullptr;
    const bool apart = callee && std::string_view(callee, len).find("ter.") !=
                                     std::string_view::npos;  // llvm.masked.gather, .scatter: each element by itself
    sum += apart ? 6.0 * many : std::max(1.0, many * size / bits);
  };
  for (LLVMBasicBlockRef b = LLVMGetFirstBasicBlock(function("vd_measure", Run, false, kNone32)); b;
       b = LLVMGetNextBasicBlock(b))
    for (LLVMValueRef i = LLVMGetFirstInstruction(b); i; i = LLVMGetNextInstruction(i)) one(i);
  LLVMDeleteFunction(making);
  sum *= (n + W - 1) / W * (mayStop ? 1.5 : 1);  // (looked at first whether it may run)
  mayStop = false;
  return sum;
}

}  // namespace vams::be::lanes
