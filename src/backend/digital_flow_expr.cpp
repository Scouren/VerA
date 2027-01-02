// The values of a component's program (digital_flow_body.h): reads of the state and of logic, and every operator in
// both versions: fast, with one flag for "some bit is unknown", and slow, with both planes.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_flow_body.h"

namespace vams::be::cyc {

LLVMValueRef FlowBody::onesIn(uint32_t n, uint32_t w) const {
  const uint32_t t = bitsFor(w);
  std::vector<uint64_t> words((t + 63) / 64, 0);
  for (uint32_t i = 0; i < words.size(); ++i)
    words[i] = n >= 64 * (i + 1) ? ~uint64_t(0) : n > 64 * i ? ones(n - 64 * i) : 0;
  if (t < 64) words[0] &= ones(t);
  return LLVMConstIntOfArbitraryPrecision(intTy(t), static_cast<unsigned>(words.size()), words.data());
}

LLVMValueRef FlowBody::literal(const uint64_t* p, uint32_t w) const {
  std::vector<uint64_t> words(p, p + wordsOf(w));
  if (w % 64) words.back() &= ones(w % 64);
  return LLVMConstIntOfArbitraryPrecision(ty(w), static_cast<unsigned>(words.size()), words.data());
}

LLVMValueRef FlowBody::fit(LLVMValueRef p, uint32_t w, uint32_t to) {
  if (!p || w == to) return p;
  LLVMTypeRef t = ty(to);
  if (to > w) return bitsFor(w) == bitsFor(to) ? p : LLVMBuildZExt(B(), p, t, "");
  if (bitsFor(w) != bitsFor(to)) p = LLVMBuildTrunc(B(), p, t, "");
  return cut(p, to);
}

LLVMValueRef FlowBody::sext(LLVMValueRef p, uint32_t w) {
  const uint32_t t = bitsFor(w);
  if (t == w) return p;
  LLVMValueRef s = LLVMConstInt(intTy(t), t - w, 0);
  return LLVMBuildAShr(B(), LLVMBuildShl(B(), p, s, ""), s, "");
}

LLVMValueRef FlowBody::nonzero(LLVMValueRef p) {
  return !p ? num(1, 0) : LLVMTypeOf(p) == x.i1 ? p : cmp(LLVMIntNE, p, LLVMConstNull(LLVMTypeOf(p)));
}

LLVMValueRef FlowBody::sel(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f) {
  return t == f || full(m) ? t : zero(m) ? f : LLVMBuildSelect(B(), m, t, f, "");
}

LLVMValueRef FlowBody::selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w) {
  if (!t && !f) return nullptr;
  return sel(m, t ? t : num(w, 0), f ? f : num(w, 0));
}

V FlowBody::resized(V v, uint32_t to) {
  V r{fit(v.a, v.w, to), fit(v.b, v.w, to), to, v.u};
  if (v.z) r.z = fit(v.z, v.w, to);
  return r;
}

V FlowBody::plain(V v) {
  if (v.z) v.u = Or(v.u, nonzero(v.z)), v.z = nullptr;
  return v;
}

V FlowBody::extended(V v, uint32_t to, bool sgn) {
  if (!sgn || to <= v.w) return resized(v, to);
  auto ext = [&](LLVMValueRef p) -> LLVMValueRef {
    if (!p) return nullptr;
    p = v.w == 1 ? LLVMBuildSExt(B(), p, ty(to), "") : sext(p, v.w);
    if (v.w > 1 && bitsFor(v.w) != bitsFor(to)) p = LLVMBuildSExt(B(), p, ty(to), "");
    return cut(p, to);
  };
  return V{ext(v.a), ext(v.b), to, v.u};
}

LLVMValueRef FlowBody::up(LLVMValueRef p, uint32_t by) {
  return by ? LLVMBuildShl(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p;
}

LLVMValueRef FlowBody::down(LLVMValueRef p, uint32_t by) {
  return by ? LLVMBuildLShr(B(), p, LLVMConstInt(LLVMTypeOf(p), by, 0), "") : p;
}

V FlowBody::concat(V hi, V lo) {
  const uint32_t w = hi.w + lo.w;
  auto join = [&](LLVMValueRef h, LLVMValueRef l) -> LLVMValueRef {
    if (!h && !l) return nullptr;
    LLVMValueRef r = l ? fit(l, lo.w, w) : nullptr;
    return h ? Or(r, up(fit(h, hi.w, w), lo.w)) : r;
  };
  return V{join(hi.a, lo.a), join(hi.b, lo.b), w, Or(hi.u, lo.u)};
}

V FlowBody::part(V v, uint32_t lo, uint32_t w) {
  if (lo == 0) return resized(v, w);
  auto piece = [&](LLVMValueRef p) -> LLVMValueRef {
    if (!p) return nullptr;
    p = down(p, lo);
    if (bitsFor(v.w) != bitsFor(w)) p = LLVMBuildTrunc(B(), p, ty(w), "");
    return lo + w == v.w ? p : cut(p, w);
  };
  V r{piece(v.a), piece(v.b), w, v.u};
  if (v.z) r.z = piece(v.z);
  return r;
}

V FlowBody::select(LLVMValueRef m, V t, V f) {
  return V{sel(m, t.a, f.a), selPlane(m, t.b, f.b, t.w), t.w, selPlane(m, t.u, f.u, 1)};
}

void FlowBody::truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit) {
  if (!v.b) {
    one = nonzero(v.a), zeroBit = Not(one, 1);
    return;
  }
  one = nonzero(And(v.a, Not(v.b, v.w)));
  zeroBit = Not(nonzero(Or(v.a, v.b)), 1);
}

V FlowBody::bit3(LLVMValueRef one, LLVMValueRef zeroBit) {
  LLVMValueRef nz = Not(zeroBit, 1);
  return V{nz, And(nz, Not(one, 1)), 1};
}

V FlowBody::orX(LLVMValueRef r, LLVMValueRef unk, uint32_t w) {
  if (!unk || zero(unk)) return V{r, nullptr, w};
  if (!slow) return V{r, nullptr, w, unk};
  return V{sel(unk, onesOf(w), r), sel(unk, onesOf(w), num(w, 0)), w};
}

V FlowBody::decided(V v) {
  if (v.u) giveUp(std::exchange(v.u, nullptr));
  return v;
}

LLVMValueRef FlowBody::cell(LLVMTypeRef t, LLVMValueRef init) {
  LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
  to(allocas);
  LLVMValueRef p = LLVMBuildAlloca(B(), t, "");
  if (init) LLVMBuildStore(B(), init, p);
  to(was);
  return p;
}

LLVMValueRef FlowBody::bytePtr(LLVMValueRef p, uint64_t off) {
  if (moved && p == st) return moved(off);
  LLVMValueRef i = x.ci64(off);
  return LLVMBuildInBoundsGEP2(B(), x.i8, p, &i, 1, "");
}

LLVMValueRef FlowBody::home(LLVMValueRef& address, uint32_t at) {
  if (address) return address;
  LLVMBasicBlockRef was = LLVMGetInsertBlock(B());
  to(allocas);  // (everything sees it there)
  address = bytePtr(st, at);
  to(was);
  return address;
}

LLVMValueRef FlowBody::loadCell(LLVMValueRef p, uint32_t w) {
  LLVMTypeRef t = intTy(8 * cellBytes(w));
  LLVMValueRef v = load(t, p);
  LLVMSetAlignment(v, std::min(8u, cellBytes(w)));
  if (w < 8 * cellBytes(w) && w < 64) {  // storeCell leaves the bits above w clear: LLVM cannot know
    LLVMMetadataRef bounds[] = {LLVMValueAsMetadata(LLVMConstInt(t, 0, 0)),
                                LLVMValueAsMetadata(LLVMConstInt(t, uint64_t(1) << w, 0))};
    LLVMSetMetadata(v, LLVMGetMDKindIDInContext(x.c, "range", 5),
                    LLVMMetadataAsValue(x.c, LLVMMDNodeInContext2(x.c, bounds, 2)));
  }
  if (w == 1) return LLVMBuildTrunc(B(), v, x.i1, "");
  return t == ty(w) ? v : LLVMBuildZExt(B(), v, ty(w), "");
}

void FlowBody::storeCell(LLVMValueRef v, LLVMValueRef p, uint32_t w) {
  LLVMTypeRef t = intTy(8 * cellBytes(w));
  if (w == 1)
    v = LLVMBuildZExt(B(), v, t, "");
  else if (t != ty(w))
    v = LLVMBuildTrunc(B(), v, t, "");
  LLVMSetAlignment(LLVMBuildStore(B(), v, p), std::min(8u, cellBytes(w)));
}

void FlowBody::storeWords(LLVMValueRef v, LLVMValueRef p, uint32_t w) {
  if (w < 64 && ty(w) != x.i64) v = LLVMBuildZExt(B(), v, x.i64, "");
  storeCell(v, p, std::max(w, 64u));
}

void FlowBody::giveUp(LLVMValueRef when) {
  if (zero(when)) return;
  stops = true;
  store(Or(load(x.i1, bail), when), bail);
}

int FlowBody::varOf(Ref r) const {
  if (!body) return -1;
  auto it = body->at.find(r);
  return it == body->at.end() ? -1 : static_cast<int>(it->second);
}

V FlowBody::readVar(uint32_t i) {
  const Var& v = body->vars[i];
  LLVMValueRef b = body->now[i] == All ? nullptr : load(slow ? ty(v.w) : x.i1, v.b);
  return slow ? V{load(ty(v.w), v.a), b, v.w} : V{load(ty(v.w), v.a), nullptr, v.w, b};
}

V FlowBody::readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
  if (int i = varOf(Ref{o, elem}); i >= 0) return bitsOf(readVar(static_cast<uint32_t>(i)), lo, w);
  switch (d.cls[o]) {
    case Class::Net: return netBits(o, elem, lo, w);
    case Class::Local: return unknown(w);
    case Class::State: {
      const uint32_t r = regOf[refOf(o, elem)];
      if (wrote[r]) late[r] = 1;
      return bitsOf(old[r].a ? old[r] : loadReg(r), lo, w);
    }
    default: return bitsOf(external(o, elem), lo, w);
  }
}

V FlowBody::loadReg(uint32_t r) {
  reads.regs.insert(r);
  if (checked) return V{loadCell(cur(r), regs[r].w), nullptr, regs[r].w, nonzero(loadCell(curB(r), regs[r].w))};
  V v{loadCell(cur(r), regs[r].w), slow ? loadCell(curB(r), regs[r].w) : nullptr, regs[r].w};
  if (!slow && v.w > kWideV && !mineRegs.contains(r)) v.mem = cur(r);
  return v;
}

V FlowBody::external(uint32_t o, uint32_t elem) {
  const uint32_t w = k.objects[o].width;
  const uint32_t u = uniforms.of(k.objRt[o].slot + elem, o, w, body ? body->where : InNet);
  if (sameInput) sameInput(o, elem, u);
  for (uint32_t n = 0; n < wordsOf(w); ++n) {
    out.reads.insert(u + n), reads.inputs.insert(u + n);
    if (!inView) uniforms.hard.insert(u + n);
  }
  LLVMValueRef v = load(w > 64 ? ty(w) : x.i64, inputPtr(u, false)), b = nullptr;
  if (w > 64) LLVMSetAlignment(v, 8);
  for (uint32_t n = 0; n < wordsOf(w) && (slow || checked); ++n) {
    LLVMValueRef one = load(x.i64, inputPtr(u + n, true));
    if (w <= 64)
      b = one;
    else
      one = fit(one, 64, w), b = n ? Or(b, up(one, 64 * n)) : one;
  }
  if (w <= 32) v = LLVMBuildTrunc(B(), v, ty(w), ""), b = b ? LLVMBuildTrunc(B(), b, ty(w), "") : b;
  return checked ? V{v, nullptr, w, nonzero(b)} : V{v, b, w};
}

V FlowBody::netBitsZ(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
  if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width))
    return bitsOf(netBits(o, elem, 0, k.objects[o].width), lo, w);
  if (!borrowed.contains(Ref{o, elem}))
    for (uint32_t u : d.driversOf(o, elem, lo, w))
      if (c.drives(u, o, elem, lo, w)) unit(u);
  std::vector<Seg> parts = piecesWithin(nets[Ref{o, elem}], lo, w);
  if (parts.size() == 1 && parts[0].lo <= lo && parts[0].lo + parts[0].v.w >= lo + w)
    return part(parts[0].v, static_cast<uint32_t>(lo) - parts[0].lo, w);
  for (Seg& s : parts) s.v = plain(s.v);
  if (!slow && w > kWideV && w == k.objects[o].width &&
      parts.size() > 1) {  // whole bytes side by side: put together in memory
    uint32_t next1 = 0;
    for (const Seg& s : parts) next1 = s.lo == next1 && s.v.w % 8 == 0 ? next1 + s.v.w : UINT32_MAX;
    if (next1 == w) {
      LLVMValueRef p = cell(LLVMArrayType2(x.i64, wordsOf(w) + 1), nullptr);
      V r;
      r.w = w, r.mem = p;
      for (const Seg& s : parts) {
        LLVMValueRef v = LLVMTypeOf(s.v.a) == intTy(s.v.w) ? s.v.a : LLVMBuildTrunc(B(), s.v.a, intTy(s.v.w), "");
        LLVMSetAlignment(LLVMBuildStore(B(), v, bytePtr(p, s.lo / 8)), 1);
        r.u = Or(r.u, s.v.u);
      }
      r.a = loadCell(p, w);
      return r;
    }
  }
  return joined(*this, parts, lo, w);
}

LLVMValueRef FlowBody::offset(uint32_t e, const Dim& m, uint32_t width, LLVMValueRef& good, bool words, Use use,
                              LLVMValueRef* known) {
  const Expr& i = k.exprs[e];
  V v = use == Use::Write && !slow ? decided(ex(e)) : ex(e);
  if (LLVMValueRef unk = unknownIn(v)) good = And(good, Not(unk, 1));
  if (known) *known = good;
  if (i.width > 64) throw Refuse{"an index of more than 64 bits"};
  LLVMValueRef p = i.isSigned() ? v.w == 1 ? LLVMBuildSExt(B(), v.a, x.i64, "") : sext(v.a, v.w) : v.a;
  if (LLVMTypeOf(p) != x.i64) p = i.isSigned() ? LLVMBuildSExt(B(), p, x.i64, "") : LLVMBuildZExt(B(), p, x.i64, "");
  const bool down1 = m.left >= m.right;
  const int64_t zeroAt = words ? m.left : down1 ? m.right : m.right + 1 - int64_t(width);
  const bool minus = words ? down1 : !down1;
  LLVMValueRef at = minus    ? LLVMBuildSub(B(), x.ci64(static_cast<uint64_t>(zeroAt)), p, "")
                    : zeroAt ? LLVMBuildSub(B(), p, x.ci64(static_cast<uint64_t>(zeroAt)), "")
                             : p;
  const int64_t last = int64_t(m.size()) - int64_t(width);
  if (last < 0) throw Refuse{"a part select wider than its vector"};
  const bool inside = !i.isSigned() && !minus && zeroAt == 0 && i.width < 63 && ones(i.width) <= uint64_t(last);
  if (!inside) good = And(good, cmp(LLVMIntULE, at, x.ci64(static_cast<uint64_t>(last))));
  return at;
}

LLVMValueRef FlowBody::partlyAt(uint32_t e, Dim m, uint32_t w, uint32_t all, LLVMValueRef& good) {
  LLVMValueRef in = num(1, 1), known = num(1, 1);
  LLVMValueRef at = LLVMBuildAdd(B(), offset(e, m, w, in, false, Use::Write, &known), x.ci64(w), "");
  good = And(good, And(known, cmp(LLVMIntULT, LLVMBuildSub(B(), at, x.ci64(1), ""), x.ci64(uint64_t(all) + w - 1))));
  return sel(good, at, x.ci64(0));
}

LLVMValueRef FlowBody::word(uint32_t o, uint32_t list, LLVMValueRef& good, Use use) {
  const Object& x1 = k.objects[o];
  good = num(1, 1);
  LLVMValueRef at = nullptr;
  for (uint32_t i = 0; i < k.extra[list]; ++i) {
    const Dim& m = x1.dims[i];
    LLVMValueRef off = offset(k.extra[list + 1 + i], m, 1, good, true, use);
    at = at ? LLVMBuildAdd(B(), LLVMBuildMul(B(), at, x.ci64(m.size()), ""), off, "") : off;
  }
  return full(good) ? at : sel(good, at, x.ci64(0));
}

LLVMValueRef FlowBody::wordPtr(const Mem& m, LLVMValueRef at, bool plane) {
  // (Not an integer of 192 bits: LLVM has those at every 32 bytes.)
  LLVMTypeRef step = m.stride <= 8 ? intTy(8 * m.stride) : LLVMArrayType2(x.i64, m.stride / 8);
  return LLVMBuildInBoundsGEP2(B(), step, bytePtr(st, plane ? m.plane : m.at), &at, 1, "");
}

V FlowBody::readWord(uint32_t o, uint32_t list) {
  const uint32_t mi = memOf[refOf(o, kNone32)];
  const Mem& m = mems[mi];
  reads.mems.insert(mi);
  LLVMValueRef good, at = word(o, list, good, Use::Read);
  V v{loadCell(wordPtr(m, at, false), m.w), nullptr, m.w};
  LLVMValueRef unk = loadCell(wordPtr(m, at, true), m.w);
  if (slow)
    v.b = unk;
  else
    v.u = nonzero(unk);
  if (direct.count(mi))  // what this process has written there with `=`, the last one last (it is stored at the end
                         // of the cycle)
    for (const Site& s : sites) {
      if (s.mem != mi) continue;
      const V w{loadCell(s.a, m.w), slow ? loadCell(s.b, m.w) : nullptr, m.w};
      const V all = s.bits ? merged(v, w.a, w.b, loadCell(s.bits, m.w), m.w, nullptr) : w;
      v = select(And(loadCell(s.on, 1), cmp(LLVMIntEQ, load(x.i64, s.at), at)), all, v);
    }
  return full(good) ? v : select(good, v, unknown(m.w));
}

V FlowBody::oneOf(uint32_t o, uint32_t list) {
  const uint32_t n = k.objects[o].count, w = k.objects[o].width;
  LLVMValueRef good, at = word(o, list, good, Use::Read);
  std::vector<V> all;
  for (uint32_t i = 0; i < n; ++i) all.push_back(readRef(o, i, 0, w));
  V r = all[0];
  if (n <= 8) {
    for (uint32_t i = 1; i < n; ++i) r = select(cmp(LLVMIntEQ, at, x.ci64(i)), all[i], r);
  } else {  // through memory
    auto pick = [&](auto&& plane, LLVMTypeRef t, LLVMValueRef none) -> LLVMValueRef {
      if (std::none_of(all.begin(), all.end(), [&](const V& v) { return plane(v) != nullptr; })) return nullptr;
      LLVMValueRef p = cell(LLVMArrayType2(t, n), nullptr);
      auto place = [&](LLVMValueRef i) {
        return LLVMBuildInBoundsGEP2(B(), t, p, &i, 1, "");
      };
      for (uint32_t i = 0; i < n; ++i) store(plane(all[i]) ? plane(all[i]) : none, place(x.ci64(i)));
      return load(t, place(at));
    };
    r.a = pick([](const V& v) { return v.a; }, ty(w), nullptr);
    r.b = pick([](const V& v) { return v.b; }, ty(w), num(w, 0));
    r.u = pick([](const V& v) { return v.u; }, x.i1, num(1, 0));
  }
  return full(good) ? r : select(good, r, unknown(w));
}

LLVMValueRef FlowBody::shift(LLVMValueRef v, LLVMValueRef by, uint32_t wBy, uint32_t t, bool left, bool arithmetic) {
  LLVMTypeRef vt = LLVMTypeOf(v);
  if (LLVMTypeOf(by) == x.i1) by = LLVMBuildZExt(B(), by, x.i32, "");
  const uint32_t bt = LLVMGetIntTypeWidth(LLVMTypeOf(by));
  const bool fits = wBy < 32 && ones(wBy) < t;
  LLVMValueRef big = fits ? nullptr : cmp(LLVMIntUGE, by, LLVMConstInt(LLVMTypeOf(by), t, 0));
  LLVMValueRef n = bt == t ? by : bt > t ? LLVMBuildTrunc(B(), by, vt, "") : LLVMBuildZExt(B(), by, vt, "");
  if (arithmetic) return LLVMBuildAShr(B(), v, big ? sel(big, LLVMConstInt(vt, t - 1, 0), n) : n, "");
  if (big) n = sel(big, LLVMConstNull(vt), n);
  LLVMValueRef r = left ? LLVMBuildShl(B(), v, n, "") : LLVMBuildLShr(B(), v, n, "");
  return big ? sel(big, LLVMConstNull(vt), r) : r;
}

V FlowBody::selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good) {
  if (!full(good)) off = sel(good, off, x.ci64(0));
  if (v.mem && w <= 64) {  // from its bytes: eight of them, and one more when the part begins inside a byte
    auto bytes = [&](LLVMTypeRef t1, uint64_t more1) {
      LLVMValueRef i = LLVMBuildAdd(B(), down(off, 3), x.ci64(more1), ""),
                   p = LLVMBuildInBoundsGEP2(B(), x.i8, v.mem, &i, 1, ""), r = load(t1, p);
      LLVMSetAlignment(r, 1);
      return r;
    };
    LLVMValueRef s = And(off, x.ci64(7)), r = LLVMBuildLShr(B(), bytes(x.i64, 0), s, "");
    if (w > 57)
      r = Or(r, LLVMBuildShl(B(),
                             LLVMBuildShl(B(), LLVMBuildZExt(B(), bytes(x.i8, 8), x.i64, ""),
                                          LLVMBuildSub(B(), x.ci64(63), s, ""), ""),
                             x.ci64(1), ""));
    V one{fit(r, 64, w), nullptr, w, v.u};
    return full(good) ? one : select(good, one, unknown(w));
  }
  const uint32_t t = std::max(2u, v.w);
  LLVMValueRef n = bitsFor(t) == 64  ? off
                   : bitsFor(t) < 64 ? LLVMBuildTrunc(B(), off, ty(t), "")
                                     : LLVMBuildZExt(B(), off, ty(t), "");
  auto piece = [&](LLVMValueRef p) -> LLVMValueRef {
    return p ? fit(LLVMBuildLShr(B(), fit(p, v.w, t), n, ""), t, w) : nullptr;
  };
  V r{piece(v.a), piece(v.b), w, v.u};
  return full(good) ? r : select(good, r, unknown(w));
}

bool FlowBody::mayLetGo(uint32_t id) {
  const Expr& e = k.exprs[id];
  switch (e.op) {
    case EOp::Cond: return mayLetGo(e.b) || mayLetGo(e.c);
    case EOp::Read: {
      const uint32_t o = k.rep(e.a);
      if (d.cls[o] != Class::Net) return false;
      return std::ranges::any_of(d.drivers[o], [&](uint32_t v) { return letsGo(v); });
    }
    case EOp::Resize:
      if (mayLetGo(e.a)) return true;
      break;
    case EOp::ReadElem: return false;
    default: break;
  }
  return constantZ(id).width() != 0;
}

LogicVec FlowBody::constantZ(uint32_t id) {
  std::vector<uint32_t> objs;
  k.collectReads(id, objs);
  if (!objs.empty() || k.exprs[id].width > 4096 || k.exprs[id].isReal()) return {};
  LogicVec v = const_cast<Kernel&>(k).evalVec(id);
  for (uint32_t i = 0; i < v.words(); ++i)
    if (v.b()[i] & ~v.a()[i]) return v;
  return {};
}

bool FlowBody::letsGo(uint32_t u) {
  auto [it, isNew] = letting.try_emplace(u, 0);
  if (!isNew) return it->second;
  const Plan::Unit& un = k.plan.units[u];
  const bool is = !un.proc && mayLetGo(k.assigns[un.id].expr);
  letting[u] = is;
  return is;
}

V FlowBody::exZ(uint32_t id) {
  const Expr& e = k.exprs[id];
  if (slow) return ex(id);
  if (e.op == EOp::Read && d.cls[k.rep(e.a)] == Class::Net && varOf(Ref{k.rep(e.a), 0}) < 0)
    return netBitsZ(k.rep(e.a), 0, 0, e.width);
  if (e.op == EOp::Cond && mayLetGo(id)) {
    const V cv = ex(e.a);
    const V t = exZ(e.b), f = exZ(e.c);
    LLVMValueRef c1 = nonzero(cv.a);
    V r = select(c1, t, f);
    r.u = Or(r.u, cv.u), r.z = selPlane(c1, t.z, f.z, e.width);
    return r;
  }
  if (e.op == EOp::Resolve) return resolve(id);
  if (e.op != EOp::Read && e.op != EOp::ReadElem)
    if (const LogicVec v = constantZ(id); v.width()) {
      std::vector<uint64_t> a(v.words()), z(v.words());
      bool x1 = false;
      for (uint32_t i = 0; i < v.words(); ++i)
        a[i] = v.a()[i] & ~v.b()[i], z[i] = v.b()[i] & ~v.a()[i], x1 = x1 || (v.a()[i] & v.b()[i]);
      V r{literal(a.data(), e.width), nullptr, e.width, x1 ? num(1, 1) : nullptr};
      r.z = literal(z.data(), e.width);
      return r;
    }
  return ex(id);
}

V FlowBody::resolve(uint32_t id) {
  const Expr& e = k.exprs[id];
  const uint32_t w = e.width, n = k.extra[e.a];
  LLVMValueRef s0 = num(w, 0), s1 = s0, p0 = s0, p1 = s0, u = nullptr;
  auto spread = [&](LLVMValueRef bit) {
    return w == 1 ? bit : sel(bit, onesOf(w), num(w, 0));
  };
  for (uint32_t i = 0; i < n; i += 2) {
    const uint32_t en = k.extra[e.a + 2 + i];
    const bool bufif = k.exprs[en].op != EOp::Empty;
    if (!slow) {
      V v = bufif ? ex(k.extra[e.a + 1 + i]) : exZ(k.extra[e.a + 1 + i]);
      if (bufif) {
        const V g = ex(en);
        LLVMValueRef on = spread(nonzero(g.a));
        u = Or(u, g.u), u = v.u ? Or(u, And(v.u, nonzero(g.a))) : u;
        s1 = Or(s1, And(on, v.a)), s0 = Or(s0, And(on, Not(v.a, w)));
      } else {
        u = Or(u, v.u);
        s1 = Or(s1, v.a), s0 = Or(s0, Not(v.z ? Or(v.a, v.z) : v.a, w));
      }
      continue;
    }
    const V v = ex(k.extra[e.a + 1 + i]);
    LLVMValueRef b = v.b ? v.b : num(w, 0), one = And(v.a, Not(b, w)), zero1 = Not(Or(v.a, b), w), x1 = And(v.a, b);
    if (!bufif) {
      s1 = Or(s1, one), s0 = Or(s0, zero1), p0 = Or(p0, x1), p1 = Or(p1, x1);
      continue;
    }
    const V g = ex(en);
    LLVMValueRef gb = g.b ? g.b : num(1, 0), on = spread(And(g.a, Not(gb, 1))), dim1 = spread(gb);
    s1 = Or(s1, And(on, one)), s0 = Or(s0, And(on, zero1));
    p1 = Or(p1, Or(And(on, b), And(dim1, Not(zero1, w)))), p0 = Or(p0, Or(And(on, b), And(dim1, Not(one, w))));
  }
  if (!slow) {
    if (e.c == 3) return V{And(s1, Not(s0, w)), nullptr, w, u, nullptr, Not(Or(s1, s0), w)};
    V r{e.c == 1 ? Not(s0, w) : s1, nullptr, w, e.c == 4 ? u : Or(u, nonzero(And(s1, s0)))};
    if (e.c != 1 && e.c != 2) r.z = Not(Or(s1, s0), w);
    return r;
  }
  LLVMValueRef one = And(s1, Not(Or(s0, p0), w)), zero1 = And(s0, Not(Or(s1, p1), w)),
               none = Not(Or(Or(s0, s1), Or(p0, p1)), w);
  if (e.c == 1) one = Not(Or(s0, p0), w), none = num(w, 0);
  if (e.c == 2) zero1 = Not(Or(s1, p1), w), none = num(w, 0);
  if (e.c == 3) zero1 = s0;
  if (e.c == 4) one = s1;
  LLVMValueRef x1 = Not(Or(Or(one, zero1), none), w);
  return V{Or(one, x1), Or(none, x1), w};
}

V FlowBody::ex(uint32_t id) {
  const Expr& e = k.exprs[id];
  const uint32_t w = e.width;
  uint32_t o, elem;
  uint64_t known;
  if (d.value(id, known)) return lit(known, w);
  if (d.loose.contains(id)) return V{cut(fit(looseValue(id), 64, w), w), nullptr, w};
  switch (e.op) {
    case EOp::Const: {
      const LogicVec& v = k.consts[e.a];
      LLVMValueRef b = literal(v.b(), w);
      if (zero(b)) return V{literal(v.a(), w), nullptr, w};
      return slow ? V{literal(v.a(), w), b, w} : unknown(w);
    }
    case EOp::Read: return readRef(k.rep(e.a), 0, 0, w);
    case EOp::ReadElem:
      o = k.rep(e.a);
      if (d.memory[o]) return readWord(o, e.b);
      if (d.varies(o, e.b)) return oneOf(o, e.b);
      d.element(o, e.b, elem);
      return elem >= k.objects[o].count ? unknown(w) : readRef(o, elem, 0, w);
    case EOp::PartSel: {
      const int64_t lo = static_cast<int32_t>(e.b);
      return c.direct(e.a, o, elem) ? readRef(o, elem, lo, w) : bitsOf(ex(e.a), lo, w);
    }
    case EOp::BitSel: {
      const Dim m = elab::dimAt(k.extra, e.c);
      int64_t at;
      if (d.constant(e.b, at)) {
        const int64_t lo = at == INT64_MIN ? -1 : m.offset(at);
        return c.direct(e.a, o, elem) ? readRef(o, elem, lo, 1) : bitsOf(ex(e.a), lo, 1);
      }
      V v = ex(e.a);
      LLVMValueRef good = num(1, 1), off = offset(e.b, m, 1, good, false, Use::Read);
      return selectBits(v, off, 1, good);
    }
    case EOp::IdxPartSel: {
      const Dim m = elab::dimAt(k.extra, e.c);
      const bool dn = k.extra[e.c + 4] != 0;
      int64_t at;
      V v = ex(e.a);
      if (d.constant(e.b, at)) return at == INT64_MIN ? unknown(w) : bitsOf(v, m.indexedLow(at, w, dn), w);
      Dim base = m;  // the lowest index of the part: the base (+:), or w - 1 below it (-:)
      const int64_t s = dn ? int64_t(w) - 1 : 0;
      base.left += s, base.right += s;
      LLVMValueRef in = num(1, 1), off = offset(e.b, base, w, in, false, Use::Read);
      if (full(in) || w == 1) return selectBits(v, off, w, in);
      if (!slow)
        return selectBits(v, off, w, in);  // partly outside its vector only some bits are x: all count as unknown
      V around = concat(unknown(w), concat(v, unknown(w)));  // x on either side
      in = num(1, 1);
      off = partlyAt(e.b, base, w, v.w, in);
      return selectBits(around, off, w, in);
    }
    case EOp::Concat: {
      LLVMValueRef a = nullptr, b = nullptr, u = nullptr;
      uint32_t pos = 0;
      for (uint32_t i = k.extra[e.a]; i-- > 0;) {
        V v = ex(k.extra[e.a + 1 + i]);
        a = Or(a, up(fit(v.a, v.w, w), pos));
        if (v.b) b = Or(b, up(fit(v.b, v.w, w), pos));
        u = Or(u, v.u);
        pos += v.w;
      }
      return V{joinedParts(x, a), b ? joinedParts(x, b) : nullptr, w, u};
    }
    case EOp::Repl: {
      V v = ex(e.b);
      if (v.w == 1 && w > 1) {
        auto spread = [&](LLVMValueRef p) -> LLVMValueRef {
          return p ? cut(LLVMBuildSExt(B(), p, ty(w), ""), w) : nullptr;
        };
        return V{spread(v.a), spread(v.b), w, v.u};
      }
      // By doubling: fewer steps, and LLVM comes back (joinedParts).
      V r = v;
      while (r.w < w) r = concat(resized(r, std::min(r.w, w - r.w)), r);
      return r;
    }
    case EOp::Resize: return extended(ex(e.a), w, e.isSigned());
    case EOp::SysCall: {  // $signed, $unsigned; $clog2 (17.11): the place above the top bit of v - 1
      V v = ex(k.extra[e.b + 1]);
      if (static_cast<Sys>(e.a) != Sys::Clog2) return extended(v, w, e.isSigned());
      LLVMValueRef unk = unknownIn(v);
      if (v.w == 1) return orX(num(w, 0), unk, w);
      LLVMTypeRef t = LLVMTypeOf(v.a);
      LLVMValueRef less1 = LLVMBuildSub(B(), v.a, LLVMConstInt(t, 1, 0), "");
      const uint32_t bits = LLVMGetIntTypeWidth(t);
      LLVMValueRef n =
          LLVMBuildSub(B(), LLVMConstInt(t, bits, 0), x.intrinsic("llvm.ctlz", {less1, LLVMConstInt(x.i1, 0, 0)}), "");
      n = sel(nonzero(v.a), n, LLVMConstNull(t));
      return orX(fit(n, bits, w), unk, w);
    }
    case EOp::Pow: {  // lv::pow; Table 5-6 for an exponent below zero
      if (w > 128) throw Refuse{"a power of more than 128 bits"};
      V p = ex(e.a), q = ex(e.b);
      const uint32_t we = q.w;
      LLVMValueRef unk = unknownIn(p, q), r = cut(power(p.a, q.a), w);
      if (e.c == 1) {
        LLVMValueRef below = nonzero(down(q.a, we - 1)), one = cmp(LLVMIntEQ, p.a, num(w, 1));
        LLVMValueRef v = sel(one, num(w, 1), num(w, 0));
        if (e.isSigned()) v = sel(cmp(LLVMIntEQ, p.a, onesOf(w)), sel(fit(q.a, we, 1), onesOf(w), num(w, 1)), v);
        r = sel(below, v, r);
        unk = Or(unk, And(below, Not(nonzero(p.a), 1)));
      }
      return orX(r, unk, w);
    }
    case EOp::BitNot: {
      V v = ex(e.a);
      LLVMValueRef r = Not(v.a, w);
      return V{v.b ? Or(r, v.b) : r, v.b, w, v.u};
    }
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: return bitwise(e.op, ex(e.a), ex(e.b));
    case EOp::Neg: {
      V v = ex(e.a);
      return orX(cut(LLVMBuildNeg(B(), v.a, ""), w), unknownIn(v), w);
    }
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul: {
      V p = ex(e.a), q = ex(e.b);
      LLVMValueRef r = e.op == EOp::Add   ? LLVMBuildAdd(B(), p.a, q.a, "")
                       : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "")
                                          : LLVMBuildMul(B(), p.a, q.a, "");
      return orX(cut(r, w), unknownIn(p, q), w);
    }
    case EOp::Div:
    case EOp::Mod: {  // lv::divmod: magnitudes, then the signs; by 0: x
      if (w > 128) throw Refuse{"a division of more than 128 bits"};
      V p = ex(e.a), q = ex(e.b);
      LLVMValueRef unk = Or(unknownIn(p, q), Not(nonzero(q.a), 1));
      if (w == 1) return orX(e.op == EOp::Div ? p.a : num(1, 0), unk, 1);
      const bool sgn = e.isSigned();
      auto negative = [&](V v) {
        return nonzero(down(v.a, w - 1));
      };
      LLVMValueRef pn = sgn ? negative(p) : nullptr, qn = sgn ? negative(q) : nullptr;
      auto magnitude = [&](V v, LLVMValueRef neg) {
        return sgn ? sel(neg, cut(LLVMBuildNeg(B(), v.a, ""), w), v.a) : v.a;
      };
      LLVMValueRef mp = magnitude(p, pn), mq = sel(unk, num(w, 1), magnitude(q, qn));
      LLVMValueRef r = e.op == EOp::Div ? LLVMBuildUDiv(B(), mp, mq, "") : LLVMBuildURem(B(), mp, mq, "");
      if (sgn) r = cut(sel(e.op == EOp::Div ? Xor(pn, qn) : pn, LLVMBuildNeg(B(), r, ""), r), w);
      return orX(r, unk, w);
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge: {
      sameWidth(e);
      V p = ex(e.a), q = ex(e.b);
      const bool sgn = e.c == 1;
      LLVMValueRef pa = sgn ? sext(p.a, p.w) : p.a, qa = sgn ? sext(q.a, q.w) : q.a;
      LLVMIntPredicate pr = e.op == EOp::Lt   ? (sgn ? LLVMIntSLT : LLVMIntULT)
                            : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                            : e.op == EOp::Gt ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                              : (sgn ? LLVMIntSGE : LLVMIntUGE);
      return orX(cmp(pr, pa, qa), unknownIn(p, q), 1);
    }
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe: {
      sameWidth(e);
      const bool caseOp = e.op == EOp::CaseEq || e.op == EOp::CaseNe, ne = e.op == EOp::Ne || e.op == EOp::CaseNe;
      if (caseOp && !slow)  // `^data === 1'bx`: not so while all of the other side is known
        for (uint32_t side : {e.a, e.b})
          if (k.exprs[side].op == EOp::Const && k.consts[k.exprs[side].a].hasUnknown())
            return V{num(1, ne), nullptr, 1, ex(side == e.a ? e.b : e.a).u};
      V p = ex(e.a), q = ex(e.b);
      if (!p.b && !q.b) return V{cmp(ne ? LLVMIntNE : LLVMIntEQ, p.a, q.a), nullptr, 1, Or(p.u, q.u)};
      if (caseOp) {
        LLVMValueRef diff = differ(p, q);
        return V{ne ? diff : Not(diff, 1), nullptr, 1};
      }
      LLVMValueRef unk = Or(p.b, q.b);
      LLVMValueRef d1 = nonzero(And(Xor(p.a, q.a), Not(unk, p.w)));
      LLVMValueRef same = And(Not(d1, 1), Not(nonzero(unk), 1));
      return ne ? bit3(d1, same) : bit3(same, d1);
    }
    case EOp::LogNot: {
      V v = ex(e.a);
      LLVMValueRef one, z;
      truth(v, one, z);
      return v.b ? bit3(z, one) : V{z, nullptr, 1, v.u};
    }
    case EOp::LogAnd:
    case EOp::LogOr: {
      LLVMValueRef p1, p0, q1, q0;
      V p = ex(e.a), q = ex(e.b);
      truth(p, p1, p0), truth(q, q1, q0);
      if (!p.b && !q.b) return logical(e.op == EOp::LogAnd, V{p1, nullptr, 1, p.u}, V{q1, nullptr, 1, q.u});
      return e.op == EOp::LogAnd ? bit3(And(p1, q1), Or(p0, q0)) : bit3(Or(p1, q1), And(p0, q0));
    }
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: {
      V v = ex(e.a);
      const bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
      LLVMValueRef one, z;
      if (e.op == EOp::RedXor || e.op == EOp::RedXnor) {
        LLVMValueRef odd = v.a;
        if (v.w > 1) odd = LLVMBuildTrunc(B(), x.intrinsic("llvm.ctpop", {v.a}), x.i1, "");
        return orX(inv ? Not(odd, 1) : odd, unknownIn(v), 1);
      }
      if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
        if (!v.b) return V{cmp(inv ? LLVMIntNE : LLVMIntEQ, v.a, onesOf(v.w)), nullptr, 1, v.u};
        z = nonzero(And(Not(v.a, v.w), Not(v.b, v.w)));
        one = And(Not(z, 1), Not(nonzero(v.b), 1));
      } else {
        truth(v, one, z);
      }
      if (!v.b) return V{inv ? z : one, nullptr, 1, v.u};
      return inv ? bit3(z, one) : bit3(one, z);
    }
    case EOp::Cond: {
      V cv = ex(e.a);
      LLVMValueRef c1, c0;
      truth(cv, c1, c0);
      if (full(c1) && !cv.u) return ex(e.b);
      if (full(c0) && !cv.u) return ex(e.c);
      V t = ex(e.b), f = ex(e.c);
      if (!cv.b) {
        V r = select(c1, t, f);
        r.u = Or(r.u, cv.u);
        return r;
      }
      LLVMValueRef unk = Or(Or(t.b, f.b), Xor(t.a, f.a));
      return select(c1, t, select(c0, f, V{Or(t.a, unk), unk, w}));
    }
    case EOp::Shl:
    case EOp::AShl:
    case EOp::Shr:
    case EOp::AShr: {
      const bool left = e.op == EOp::Shl || e.op == EOp::AShl, arithmetic = e.op == EOp::AShr && e.isSigned();
      V v = ex(e.a), s = ex(e.b);
      if (w == 1 && arithmetic) return s.b ? select(nonzero(s.b), unknown(1), v) : V{v.a, v.b, 1, Or(v.u, s.u)};
      const uint32_t m = std::max(w, 2u), t = bitsFor(m);
      auto move = [&](LLVMValueRef p) -> LLVMValueRef {
        if (!p) return nullptr;
        p = fit(p, w, m);
        return fit(shift(arithmetic ? sext(p, w) : p, s.a, s.w, t, left, arithmetic), t, w);
      };
      V r{move(v.a), move(v.b), w, Or(v.u, s.u)};
      return s.b ? select(nonzero(s.b), unknown(w), r) : r;
    }
    case EOp::Resolve: return plain(resolve(id));
    default: throw Refuse{"an operator the kernels do not have"};
  }
}

LLVMValueRef FlowBody::power(LLVMValueRef b, LLVMValueRef e) {
  LLVMTypeRef params[] = {LLVMTypeOf(b), LLVMTypeOf(e)}, type = LLVMFunctionType(params[0], params, 2, 0);
  const std::string name = std::format("vd.pow.{}.{}", LLVMGetIntTypeWidth(params[0]), LLVMGetIntTypeWidth(params[1]));
  LLVMValueRef f = LLVMGetNamedFunction(x.mod, name.c_str());
  if (!f) {
    f = LLVMAddFunction(x.mod, name.c_str(), type);
    LLVMSetLinkage(f, LLVMInternalLinkage);
    LLVMBasicBlockRef from = LLVMGetInsertBlock(B()), start = LLVMAppendBasicBlockInContext(x.c, f, ""),
                      turn = LLVMAppendBasicBlockInContext(x.c, f, ""),
                      done = LLVMAppendBasicBlockInContext(x.c, f, "");
    LLVMPositionBuilderAtEnd(B(), start);
    LLVMBuildBr(B(), turn);
    LLVMPositionBuilderAtEnd(B(), turn);
    LLVMValueRef r = LLVMBuildPhi(B(), params[0], ""), base = LLVMBuildPhi(B(), params[0], ""),
                 left = LLVMBuildPhi(B(), params[1], "");
    const bool bit = params[1] == x.i1;
    LLVMValueRef odd = bit ? left : LLVMBuildTrunc(B(), left, x.i1, "");
    LLVMValueRef r1 = LLVMBuildSelect(B(), odd, LLVMBuildMul(B(), r, base, ""), r, ""),
                 base1 = LLVMBuildMul(B(), base, base, ""),
                 left1 = bit ? LLVMConstNull(x.i1) : LLVMBuildLShr(B(), left, LLVMConstInt(params[1], 1, 0), "");
    LLVMBuildCondBr(B(), LLVMBuildICmp(B(), LLVMIntEQ, left1, LLVMConstNull(params[1]), ""), done, turn);
    LLVMValueRef in[][2] = {
        {LLVMConstInt(params[0], 1, 0), r1}, {LLVMGetParam(f, 0), base1}, {LLVMGetParam(f, 1), left1}};
    LLVMBasicBlockRef blocks[] = {start, turn};
    LLVMAddIncoming(r, in[0], blocks, 2), LLVMAddIncoming(base, in[1], blocks, 2),
        LLVMAddIncoming(left, in[2], blocks, 2);
    LLVMPositionBuilderAtEnd(B(), done);
    LLVMBuildRet(B(), r1);
    LLVMPositionBuilderAtEnd(B(), from);
  }
  LLVMValueRef args[] = {b, e};
  return LLVMBuildCall2(B(), type, f, args, 2, "");
}

void FlowBody::sameWidth(const Expr& e) const {
  if (k.exprs[e.a].width != k.exprs[e.b].width) throw Refuse{"a comparison of different widths"};
}

LLVMValueRef FlowBody::differ(V p, V q) {
  LLVMValueRef dx = Xor(p.a, q.a);
  if (p.b || q.b) dx = Or(dx, p.b && q.b ? Xor(p.b, q.b) : p.b ? p.b : q.b);
  return nonzero(dx);
}

V FlowBody::logical(bool conjunction, V p, V q) {
  LLVMValueRef u = nullptr;
  auto open1 = [&](V v) {
    return conjunction ? v.a : Not(v.a, 1);
  };  // it does not decide
  if (q.u) u = Or(u, And(q.u, open1(p)));
  if (p.u) u = Or(u, And(p.u, open1(q)));
  if (p.u && q.u) u = Or(u, And(p.u, q.u));
  return V{conjunction ? And(p.a, q.a) : Or(p.a, q.a), nullptr, 1, u};
}

V FlowBody::bitwise(EOp op, V p, V q) {
  const uint32_t w = p.w;
  if (!p.b && !q.b) {
    LLVMValueRef u = Or(p.u, q.u);
    switch (op) {
      case EOp::BitAnd: return w == 1 ? logical(true, p, q) : V{And(p.a, q.a), nullptr, w, u};
      case EOp::BitOr: return w == 1 ? logical(false, p, q) : V{Or(p.a, q.a), nullptr, w, u};
      case EOp::BitXor: return V{Xor(p.a, q.a), nullptr, w, u};
      default: return V{Not(Xor(p.a, q.a), w), nullptr, w, u};
    }
  }
  LLVMValueRef pb = p.b ? p.b : num(w, 0), qb = q.b ? q.b : num(w, 0);
  if (op == EOp::BitXor || op == EOp::BitXnor) {
    LLVMValueRef unk = Or(pb, qb), v = Xor(p.a, q.a);
    if (op == EOp::BitXnor) v = Not(v, w);
    return V{Or(v, unk), unk, w};
  }
  LLVMValueRef p1 = And(p.a, Not(pb, w)), q1 = And(q.a, Not(qb, w)), p0 = Not(Or(p.a, pb), w), q0 = Not(Or(q.a, qb), w);
  LLVMValueRef one = op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1), z = op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
  LLVMValueRef unk = Not(Or(one, z), w);
  return V{Or(one, unk), unk, w};
}

}  // namespace vams::be::cyc
