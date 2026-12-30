// The values of a kernel of lanes (digital_lanes.h): a plane of values and one of unknown bits, null while none can be
// unknown.
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>

#include "digital_lanes.h"

namespace vams::be::lanes {

void Emitter::take(const FlowKernel& f) {
  setLanes(1, 64);
  fields = f.fields, reads = f.reads, tileBytes = f.bytes, mayStop = false;
}

void Emitter::setLanes(unsigned w, unsigned t) {
  W = w, T = t;
  elemTy = LLVMIntTypeInContext(x.c, t);
  laneTy = w > 1 ? LLVMVectorType(elemTy, w) : elemTy;
  boolTy = w > 1 ? LLVMVectorType(x.i1, w) : x.i1;
  bitTy = w > 64 ? LLVMVectorType(x.i64, w / 64) : LLVMIntTypeInContext(x.c, w);
}

LLVMValueRef Emitter::And(LLVMValueRef p, LLVMValueRef q) {
  if (p == q || full(q) || zero(p)) return p;
  if (full(p) || zero(q)) return q;
  LLVMValueRef r = LLVMBuildAnd(B(), p, q, "");
  factors[r] = {p, q};
  return r;
}

bool Emitter::opposite(LLVMValueRef p, LLVMValueRef q) const {
  auto it = inverse.find(p);
  return it != inverse.end() && it->second == q;
}

LLVMValueRef Emitter::Or(LLVMValueRef p, LLVMValueRef q) {
  if (!p) return q;
  if (!q || p == q || zero(q) || full(p)) return p;
  if (zero(p) || full(q)) return q;
  if (opposite(p, q)) return LLVMConstAllOnes(LLVMTypeOf(p));
  // The two sides of a branch meet: m & c | m & ~c is m.
  if (auto f = factors.find(p), g = factors.find(q); f != factors.end() && g != factors.end() &&
                                                     f->second.first == g->second.first &&
                                                     opposite(f->second.second, g->second.second))
    return f->second.first;
  return LLVMBuildOr(B(), p, q, "");
}

LLVMValueRef Emitter::Xor(LLVMValueRef p, LLVMValueRef q) {
  if (zero(q)) return p;
  if (zero(p)) return q;
  return LLVMBuildXor(B(), p, q, "");
}

LLVMValueRef Emitter::Not(LLVMValueRef p) {
  if (auto it = inverse.find(p); it != inverse.end()) return it->second;
  LLVMValueRef r = LLVMBuildNot(B(), p, "");
  inverse[p] = r, inverse[r] = p;
  return r;
}

LLVMValueRef Emitter::toBool(LLVMValueRef bits) {
  if (W == 1) return bits;
  return zero(bits)   ? LLVMConstNull(boolTy)
         : full(bits) ? LLVMConstAllOnes(boolTy)
                      : LLVMBuildBitCast(B(), bits, boolTy, "");
}

LLVMValueRef Emitter::fromBool(LLVMValueRef v) {
  if (W == 1) return v;
  return zero(v) ? none() : full(v) ? all() : LLVMBuildBitCast(B(), v, bitTy, "");
}

LLVMValueRef Emitter::any(LLVMValueRef bits) {
  if (W == 1) return bits;
  if (W <= 64) return LLVMBuildICmp(B(), LLVMIntNE, bits, none(), "");
  const char* name = "llvm.vector.reduce.or";
  LLVMTypeRef ty = bitTy;
  LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID(name, std::strlen(name)), &ty, 1),
               args[] = {bits};
  return LLVMBuildICmp(B(), LLVMIntNE, LLVMBuildCall2(B(), LLVMFunctionType(x.i64, &ty, 1, 0), f, args, 1, ""),
                       x.ci64(0), "");
}

LLVMValueRef Emitter::lane(uint64_t v) const {
  LLVMValueRef e = LLVMConstInt(elemTy, v & ones(T), 0);
  if (W == 1) return e;
  std::vector<LLVMValueRef> es(W, e);
  return LLVMConstVector(es.data(), W);
}

void Emitter::note(uint32_t w) {
  if (w > 64) throw Refuse{"a value of more than 64 bits"};
  if (w > 1) widest = std::max(widest, w);
}

LLVMValueRef Emitter::cmp(LLVMIntPredicate p, LLVMValueRef a, LLVMValueRef b) {
  return fromBool(LLVMBuildICmp(B(), p, a, b, ""));
}

LLVMValueRef Emitter::splat(LLVMValueRef v, LLVMTypeRef vecTy, unsigned count) {
  LLVMValueRef u = LLVMGetPoison(vecTy);
  u = LLVMBuildInsertElement(B(), u, v, x.ci32(0), "");
  return LLVMBuildShuffleVector(B(), u, LLVMGetPoison(vecTy), LLVMConstNull(LLVMVectorType(x.i32, count)), "");
}

V Emitter::lit(uint64_t a, uint64_t b, uint32_t w) {
  note(w);
  return V{plane(a, w), b & ones(w) ? plane(b, w) : nullptr, w};
}

LLVMValueRef Emitter::sized(LLVMValueRef p, uint32_t w, uint32_t to) {
  if (!p || w == to) return p;
  if (w == 1) return LLVMBuildZExt(B(), toBool(p), laneTy, "");
  if (to == 1) return fromBool(LLVMBuildTrunc(B(), p, boolTy, ""));
  return to > w ? p : LLVMBuildAnd(B(), p, lane(ones(to)), "");
}

V Emitter::resized(V v, uint32_t to) {
  note(to);
  return V{sized(v.a, v.w, to), sized(v.b, v.w, to), to};
}

LLVMValueRef Emitter::signedPlane(LLVMValueRef p, uint32_t w) {
  LLVMValueRef v = sized(p, w, std::max(w, 2u));
  if (w >= T) return v;
  LLVMValueRef s = lane(T - w);
  return LLVMBuildAShr(B(), LLVMBuildShl(B(), v, s, ""), s, "");
}

V Emitter::extended(V v, uint32_t to, bool sgn) {
  if (!sgn || to <= v.w) return resized(v, to);
  note(to);
  auto ext = [&](LLVMValueRef p) -> LLVMValueRef {
    return p ? LLVMBuildAnd(B(), signedPlane(p, v.w), lane(ones(to)), "") : nullptr;
  };
  return V{ext(v.a), ext(v.b), to};
}

V Emitter::concat(V hi, V lo) {
  const uint32_t w = hi.w + lo.w;
  note(w);
  auto join = [&](LLVMValueRef h, LLVMValueRef l) -> LLVMValueRef {
    if (!h && !l) return nullptr;
    LLVMValueRef r = l ? sized(l, lo.w, w) : lane(0);
    return h ? Or(shifted(sized(h, hi.w, w), lo.w), r) : r;
  };
  return V{join(hi.a, lo.a), join(hi.b, lo.b), w};
}

V Emitter::part(V v, uint32_t lo, uint32_t w) {
  if (lo == 0) return resized(v, w);
  auto cut = [&](LLVMValueRef p) -> LLVMValueRef {
    return p ? sized(LLVMBuildLShr(B(), p, lane(lo), ""), v.w - lo > 1 ? v.w - lo : 2, w) : nullptr;
  };
  note(w);
  return V{cut(v.a), cut(v.b), w};
}

LLVMValueRef Emitter::selPlane(LLVMValueRef m, LLVMValueRef t, LLVMValueRef f, uint32_t w) {
  if (!t && !f) return nullptr;
  if (t == f || full(m)) return t;
  if (zero(m)) return f;
  if (!t) t = plane(0, w);
  if (!f) f = plane(0, w);
  if (w == 1) {
    if (W == 1) return LLVMBuildSelect(B(), m, t, f, "");
    return Or(And(t, m), And(f, Not(m)));
  }
  return LLVMBuildSelect(B(), toBool(m), t, f, "");
}

V Emitter::bit3(LLVMValueRef one, LLVMValueRef zeroBit) {
  LLVMValueRef nz = Not(zeroBit), unk = And(nz, Not(one));
  return V{nz, zero(unk) ? nullptr : unk, 1};
}

void Emitter::truth(V v, LLVMValueRef& one, LLVMValueRef& zeroBit) {
  if (!v.b) {
    one = nonzero(v.a, v.w), zeroBit = Not(one);
    return;
  }
  LLVMValueRef known = LLVMBuildAnd(B(), v.a, LLVMBuildNot(B(), v.b, ""), "");
  one = nonzero(known, v.w);
  zeroBit = Not(nonzero(LLVMBuildOr(B(), v.a, v.b, ""), v.w));
}

V Emitter::boolean(LLVMValueRef one, LLVMValueRef unk) {
  if (!unk || zero(unk)) return V{one, nullptr, 1};
  return V{Or(one, unk), unk, 1};
}

V Emitter::arith(LLVMValueRef r, LLVMValueRef unk, uint32_t w) {
  note(w);
  LLVMValueRef a = w < T ? LLVMBuildAnd(B(), r, lane(ones(w)), "") : r;
  if (!unk || zero(unk)) return V{a, nullptr, w};
  return V{selPlane(unk, lane(ones(w)), a, w), selPlane(unk, lane(ones(w)), lane(0), w), w};
}

LLVMValueRef Emitter::unknownIn(V p, V q) {
  if (!p.b && !q.b) return nullptr;
  return Or(p.b ? nonzero(p.b, p.w) : nullptr, q.b ? nonzero(q.b, q.w) : nullptr);
}

bool Emitter::uniform(uint32_t ref) const {
  for (const Shape* s : lanes)
    if (s->refs[ref] != c.refs[ref]) return false;
  return true;
}

V Emitter::readRef(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
  const Class cl = d.cls[o];
  if (scope.env)
    if (auto it = scope.env->find(Ref{o, elem}); it != scope.env->end()) return bitsOf(it->second.v, lo, w);
  if (cl == Class::Net) return netBits(o, elem, lo, w);
  if (cl == Class::Local) return unknown(w);
  const uint32_t r = refOf(o, elem);
  V v = cl == Class::State ? cur[r] : ext[scope.where][r];
  if (cl == Class::Ext && scope.where == InProcess)
    if (auto it = assumed.find(r); it != assumed.end()) v = lit(it->second, 0, 1);
  return bitsOf(v, lo, w);
}

V Emitter::netBits(uint32_t o, uint32_t elem, int64_t lo, uint32_t w) {
  if (lo < 0 || lo + int64_t(w) > int64_t(k.objects[o].width))
    return bitsOf(netBits(o, elem, 0, k.objects[o].width), lo, w);
  for (uint32_t u : d.driversOf(o, lo, w))
    if (c.drives(u, o, elem, lo, w)) unit(u);
  return joined(*this, piecesWithin(nets[Ref{o, elem}], lo, w), lo, w);
}

void Emitter::unit(uint32_t u) {
  if (evaluated.count(u)) return;
  if (!evaluating.insert(u).second) throw Refuse{"a loop of combinational logic"};
  Scope saved = scope;
  scope = Scope{InNet, nullptr};
  const Plan::Unit& un = k.plan.units[u];
  if (d.holds(u)) throw Refuse{"logic that may keep its value"};
  if (un.proc) {
    Env env;
    scope.env = &env;
    body(d.codeOf(un.id), all(), env, nullptr);
    for (auto& [r, def] : env) nets[r].push_back(Seg{0, def.v});
  } else {
    const ContAssign& a = k.assigns[un.id];
    uint32_t pos = k.lvals[a.lval].width;
    V v = resized(ex(a.expr, std::min(pos, k.exprs[a.expr].width)), pos);
    for (uint32_t x1 : a.drivers) {
      const Driver& r = k.drivers[x1];
      pos -= r.width;
      nets[Ref{k.rep(r.obj), r.elem}].push_back(Seg{static_cast<uint32_t>(r.lo), part(v, pos, r.width)});
    }
  }
  scope = saved;
  evaluated.insert(u);
}

V Emitter::constPart(uint32_t i, uint32_t lo, uint32_t w) {
  bool same = true;
  const uint64_t first = c.consts[i] >> lo & ones(w);
  for (const Shape* s : lanes) same = same && (s->consts[i] >> lo & ones(w)) == first;
  if (same) return lit(first, 0, w);
  note(w);
  if (measuring) {  // a stand-in: loaded from anywhere
    constants.try_emplace({i, lo, w}, V{});
    V v{LLVMBuildLoad2(B(), laneTy, tile, ""), nullptr, 64};
    v.a = w == 1 ? fromBool(LLVMBuildTrunc(B(), v.a, boolTy, "")) : v.a;
    return V{v.a, nullptr, w};
  }
  auto it = constants.find({i, lo, w});
  if (it == constants.end()) throw Refuse{"a constant the trial run did not meet"};
  return it->second;
}

const uint32_t* Emitter::constantOf(uint32_t id) const {
  if (auto it = c.constN.find(id); it != c.constN.end()) return &it->second;
  uint32_t o, elem;
  if (!c.direct(id, o, elem) || d.cls[o] != Class::Net || d.drivers[o].size() != 1 || k.objects[o].count != 1)
    return nullptr;
  const Plan::Unit& u = k.plan.units[d.drivers[o][0]];
  if (u.proc) return nullptr;
  const ContAssign& a = k.assigns[u.id];
  if (a.drivers.size() != 1 || k.drivers[a.drivers[0]].lo != 0 || k.drivers[a.drivers[0]].width != k.objects[o].width ||
      k.exprs[a.expr].width < k.objects[o].width)
    return nullptr;
  auto it = c.constN.find(a.expr);
  return it != c.constN.end() ? &it->second : nullptr;
}

bool Emitter::fixedValue(V v, uint64_t& out) const {
  if (v.b || !LLVMIsConstant(v.a)) return false;
  if (v.w == 1) {
    if (!zero(v.a) && !full(v.a)) return false;
    return out = full(v.a), true;
  }
  LLVMValueRef e = W == 1 ? v.a : LLVMGetAggregateElement(v.a, 0);
  if (!e || !LLVMIsAConstantInt(e)) return false;
  return out = LLVMConstIntGetZExtValue(e), true;
}

LLVMValueRef Emitter::word(uint32_t o, uint32_t list, LLVMValueRef& good) {
  const Object& x1 = k.objects[o];
  good = all();
  LLVMValueRef at = nullptr;
  note(static_cast<uint32_t>(std::bit_width(uint64_t(x1.count))) + 1);
  for (uint32_t i = 0; i < k.extra[list]; ++i) {
    const Dim& m = x1.dims[i];
    const uint32_t e = k.extra[list + 1 + i];
    LLVMValueRef off = offset(e, m, 1, m.left >= m.right, good, true);
    at = at ? LLVMBuildAdd(B(), LLVMBuildMul(B(), at, lane(m.size()), ""), off, "") : off;
  }
  return full(good) ? at : selPlane(good, at, lane(0), T);
}

LLVMValueRef Emitter::offset(uint32_t e, const Dim& m, uint32_t width, bool down, LLVMValueRef& good, bool words) {
  const Expr& i = k.exprs[e];
  V v = ex(e, i.width);
  if (v.b) good = And(good, Not(nonzero(v.b, v.w)));
  const int64_t lo = std::min(m.left, m.right), hi = std::max(m.left, m.right);
  if (lo < INT32_MIN || hi > INT32_MAX) throw Refuse{"a range past 32 bits"};
  if (uint64_t known; fixedValue(v, known)) {  // a loop variable, mostly
    int64_t at = static_cast<int64_t>(known);
    if (i.isSigned() && i.width < 64 && (known >> (i.width - 1) & 1)) at -= int64_t(1) << i.width;
    if (at < lo || at > hi + 1 - int64_t(width)) return good = none(), lane(0);
    const int64_t off = words  ? (down ? m.left - at : at - m.left)
                        : down ? at - m.right
                               : m.right + 1 - int64_t(width) - at;
    note(std::max<uint32_t>(2, static_cast<uint32_t>(std::bit_width(static_cast<uint64_t>(off)))));
    return lane(static_cast<uint64_t>(off));
  }
  const bool simple = !i.isSigned() && lo == 0 && i.width <= 31 && ones(i.width) <= uint64_t(hi) + 1 - width;
  LLVMValueRef p = sized(v.a, v.w, std::max(v.w, 2u));
  const int64_t last = hi + 1 - int64_t(width);
  note(std::max<uint32_t>(2, static_cast<uint32_t>(std::bit_width(
                                 static_cast<uint64_t>(std::max({std::abs(lo), std::abs(hi), std::abs(last)})))) +
                                 1));  // the bounds, with a sign
  if (!simple) {
    if (i.isSigned()) {  // (as wide as the index: an `integer` does not ask for lanes of 64 bits)
      p = signedPlane(v.a, v.w);
      good = And(good, And(cmp(LLVMIntSGE, p, lane(static_cast<uint64_t>(lo))),
                           cmp(LLVMIntSLE, p, lane(static_cast<uint64_t>(last)))));
    } else {
      if (lo < 0 || last < 0) throw Refuse{"an unsigned index into a range with negative bounds"};
      if (lo > 0) good = And(good, cmp(LLVMIntUGE, p, lane(static_cast<uint64_t>(lo))));
      good = And(good, cmp(LLVMIntULE, p, lane(static_cast<uint64_t>(last))));
    }
  }
  if (words)
    return down ? LLVMBuildSub(B(), lane(static_cast<uint64_t>(m.left)), p, "")
           : lo ? LLVMBuildSub(B(), p, lane(static_cast<uint64_t>(m.left)), "")
                : p;
  return down ? (m.right ? LLVMBuildSub(B(), p, lane(static_cast<uint64_t>(m.right)), "") : p)
              : LLVMBuildSub(B(), lane(static_cast<uint64_t>(m.right) + 1 - width), p, "");
}

LLVMValueRef Emitter::wordPtr(const Field& f, LLVMValueRef at) {
  LLVMTypeRef ty = f.bytes ? LLVMIntTypeInContext(x.c, f.bytes * 8) : elemTy;
  LLVMValueRef base = bytePtr(tile, f.offset);
  const unsigned bits =
      W > 1 && T <= 32 ? 32 : 64;  // of the numbers (lanesThatFit): 16 lanes by one gather, not by two
  LLVMTypeRef idx1 = LLVMIntTypeInContext(x.c, bits), idxTy = W > 1 ? LLVMVectorType(idx1, W) : idx1;
  LLVMValueRef i = T == bits ? at : LLVMBuildZExt(B(), at, idxTy, "");
  if (W > 1) {
    std::vector<LLVMValueRef> num, w;
    for (unsigned l = 0; l < W; ++l) num.push_back(LLVMConstInt(idx1, l, 0)), w.push_back(LLVMConstInt(idx1, W, 0));
    i = LLVMBuildAdd(B(), LLVMBuildMul(B(), i, LLVMConstVector(w.data(), W), ""), LLVMConstVector(num.data(), W), "");
  }
  return LLVMBuildGEP2(B(), ty, base, &i, 1, "");
}

LLVMValueRef Emitter::bytePtr(LLVMValueRef p, uint64_t off) {
  LLVMValueRef i = x.ci64(off);
  return LLVMBuildGEP2(B(), x.i8, p, &i, 1, "");
}

LLVMValueRef Emitter::gather(const Field& f, LLVMValueRef at) {
  LLVMValueRef p = rowPtr(f, at);
  if (!p) p = wordPtr(f, at);
  if (f.bytes * 8 != T) {  // a view's elements are wider
    LLVMTypeRef have = LLVMIntTypeInContext(x.c, f.bytes * 8), all1 = W > 1 ? LLVMVectorType(have, W) : have;
    std::swap(elemTy, have), std::swap(laneTy, all1);
    const unsigned t = std::exchange(T, f.bytes * 8);
    LLVMValueRef v = gather(f, p, true);
    std::swap(elemTy, have), std::swap(laneTy, all1), T = t;
    return LLVMBuildZExt(B(), v, laneTy, "");
  }
  return gather(f, p, true);
}

LLVMValueRef Emitter::rowPtr(const Field& f, LLVMValueRef at) {
  if (W == 1 || !LLVMIsConstant(at)) return nullptr;
  LLVMValueRef first = LLVMGetAggregateElement(at, 0);
  if (!first || !LLVMIsAConstantInt(first)) return nullptr;
  for (unsigned l = 1; l < W; ++l)
    if (LLVMGetAggregateElement(at, l) != first) return nullptr;
  return bytePtr(tile, f.offset + uint64_t(LLVMConstIntGetZExtValue(first)) * W * f.bytes);
}

LLVMValueRef Emitter::gather(const Field&, LLVMValueRef p, bool) {
  if (W == 1) return LLVMBuildLoad2(B(), elemTy, p, "");
  if (LLVMGetTypeKind(LLVMTypeOf(p)) == LLVMPointerTypeKind) {
    LLVMValueRef v = LLVMBuildLoad2(B(), laneTy, p, "");
    LLVMSetAlignment(v, T / 8);
    return v;
  }
  return maskedGather(x, B(), laneTy, p, T / 8, LLVMConstAllOnes(boolTy), LLVMConstNull(laneTy));
}

void Emitter::scatter(const Field& f, LLVMValueRef at, LLVMValueRef v, LLVMValueRef mask) {
  if (LLVMValueRef row = rowPtr(f, at)) {
    const bool every = full(mask);
    LLVMValueRef was = every ? nullptr : gather(f, row, true);
    LLVMSetAlignment(LLVMBuildStore(B(), every ? v : LLVMBuildSelect(B(), toBool(mask), v, was, ""), row), T / 8);
    return;
  }
  LLVMValueRef p = wordPtr(f, at);
  if (W == 1) {
    LLVMValueRef fn = LLVMGetBasicBlockParent(LLVMGetInsertBlock(B()));
    LLVMBasicBlockRef then = LLVMAppendBasicBlockInContext(x.c, fn, "write"),
                      after = LLVMAppendBasicBlockInContext(x.c, fn, "written");
    LLVMBuildCondBr(B(), mask, then, after);
    LLVMPositionBuilderAtEnd(B(), then);
    LLVMBuildStore(B(), v, p);
    LLVMBuildBr(B(), after);
    LLVMPositionBuilderAtEnd(B(), after);
    return;
  }
  maskedScatter(x, B(), v, p, T / 8, toBool(mask));
}

V Emitter::readWord(uint32_t o, uint32_t list) {
  const uint32_t w = k.objects[o].width, r = refOf(o, kNone32);
  LLVMValueRef good;
  LLVMValueRef at = word(o, list, good);
  V v;
  if (small(o)) {
    v = rows.at({r, 0});
    for (uint32_t i = 1; i < k.objects[o].count; ++i) v = select(cmp(LLVMIntEQ, at, lane(i)), rows.at({r, i}), v);
  } else {
    note(w), note(2);
    const Field& f = fields[memField[r]];
    v = V{sized(gather(f, at), 2, std::max(w, 2u)), nullptr, std::max(w, 2u)};
    if (unknownWords) v.b = sized(gather(fields[memField[r] + 1], at), 2, std::max(w, 2u));
    if (w == 1) v = resized(v, 1);
  }
  return full(good) ? v : select(good, v, unknown(w));
}

bool Emitter::clean(uint32_t id, uint32_t need) const {
  const Expr& e = k.exprs[id];
  if (e.width <= need) return true;
  switch (e.op) {
    case EOp::Const: return k.consts[e.a].b()[0] == 0;
    case EOp::Resize: return !e.isSigned() && k.exprs[e.a].width <= need ? true : clean(e.a, need);
    case EOp::Read: return d.cls[k.rep(e.a)] == Class::State || d.cls[k.rep(e.a)] == Class::Ext;
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul:
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor: return clean(e.a, need) && clean(e.b, need);
    default: return false;
  }
}

V Emitter::ex(uint32_t id, uint32_t need) {
  const Expr& e = k.exprs[id];
  const uint32_t w = e.width;
  need = std::min(need, w);
  uint32_t o, elem;
  if (const uint32_t* i = constantOf(id)) return constPart(*i, 0, need);
  switch (e.op) {
    case EOp::Const: {
      const LogicVec& v = k.consts[e.a];
      return lit(v.a()[0], v.b()[0], need);
    }
    case EOp::Read: return readRef(k.rep(e.a), 0, 0, need);
    case EOp::ReadElem:
      o = k.rep(e.a);
      if (d.memory[o]) return resized(readWord(o, e.b), need);
      if (d.varies(o, e.b)) {
        LLVMValueRef good, at = word(o, e.b, good);
        V v = readRef(o, 0, 0, need);
        for (uint32_t i = 1; i < k.objects[o].count; ++i) {
          const V one = readRef(o, i, 0, need);
          note(static_cast<uint32_t>(std::bit_width(i)) + 1);
          v = select(cmp(LLVMIntEQ, at, lane(i)), one, v);
        }
        return full(good) ? v : select(good, v, unknown(need));
      }
      d.element(o, e.b, elem);
      if (elem >= k.objects[o].count) return unknown(need);
      return readRef(o, elem, 0, need);
    case EOp::PartSel: {
      const int64_t lo = static_cast<int32_t>(e.b);
      if (const uint32_t* i = constantOf(e.a); i && lo >= 0 && lo + int64_t(need) <= int64_t(k.exprs[e.a].width))
        return constPart(*i, static_cast<uint32_t>(lo), need);
      if (c.direct(e.a, o, elem)) return readRef(o, elem, lo, need);
      const uint32_t wa = k.exprs[e.a].width;
      if (lo >= 0 && lo + int64_t(need) <= int64_t(wa))
        return part(ex(e.a, static_cast<uint32_t>(lo) + need), static_cast<uint32_t>(lo), need);
      return bitsOf(ex(e.a, wa), lo, need);
    }
    case EOp::BitSel: {
      int64_t at;
      const Dim m = elab::dimAt(k.extra, e.c);
      const bool fixed = Design::constant(k, e.b, at) && !variesIn(e.b);
      if (fixed) {
        const int64_t lo = at == INT64_MIN ? -1 : m.offset(at);
        if (const uint32_t* i = constantOf(e.a); i && lo >= 0) return constPart(*i, static_cast<uint32_t>(lo), 1);
        if (c.direct(e.a, o, elem)) return readRef(o, elem, lo, 1);
        return bitsOf(ex(e.a, k.exprs[e.a].width), lo, 1);
      }
      V v = ex(e.a, k.exprs[e.a].width);
      LLVMValueRef good = all(), off = offset(e.b, m, 1, m.left >= m.right, good, false);
      return selectBits(v, off, 1, good);
    }
    case EOp::IdxPartSel: {
      const Dim m = elab::dimAt(k.extra, e.c);
      const bool down = k.extra[e.c + 4] != 0;
      int64_t at;
      V v = ex(e.a, k.exprs[e.a].width);
      if (Design::constant(k, e.b, at) && !variesIn(e.b))
        return at == INT64_MIN ? unknown(need) : resized(bitsOf(v, m.indexedLow(at, w, down), w), need);
      // The lowest index of the part: the base (+:), or w - 1 below it (-:).
      Dim base = m;
      const int64_t s = down ? int64_t(w) - 1 : 0;
      base.left += s, base.right += s;
      if (w > m.size()) throw Refuse{"a part select wider than its vector"};
      LLVMValueRef in = all(), off = offset(e.b, base, w, m.left >= m.right, in, false);
      if (!full(in))
        forced = Or(forced,
                    Not(in));  // partly outside its vector only some bits are x: the four-state code does that cycle
      return resized(selectBits(v, off, w, in), need);
    }
    case EOp::Concat: {
      if (need == 1) return ex(k.extra[e.a + k.extra[e.a]], 1);
      note(need);
      LLVMValueRef a = lane(0), unk = nullptr;
      uint32_t pos = 0;
      for (uint32_t i = k.extra[e.a]; i-- > 0 && pos < need;) {
        const uint32_t p = k.extra[e.a + 1 + i], wp = std::min(k.exprs[p].width, need - pos);
        LLVMValueRef bit = wp == 1 ? laneBit(p) : nullptr;
        if (bit) {
          a = Or(a, shifted(bit, pos));
        } else {
          V v = ex(p, wp);
          a = Or(a, shifted(sized(v.a, wp, need), pos));
          if (v.b) unk = Or(unk, shifted(sized(v.b, wp, need), pos));
        }
        pos += wp;
      }
      return V{a, unk, need};
    }
    case EOp::Repl: {
      V v = ex(e.b, std::min(k.exprs[e.b].width, need));
      if (v.w == 1) {  // sign-extension by hand, mostly
        note(need);
        auto spread = [&](LLVMValueRef p) -> LLVMValueRef {
          return p ? LLVMBuildAnd(B(), LLVMBuildSExt(B(), toBool(p), laneTy, ""), lane(ones(need)), "") : nullptr;
        };
        return need == 1 ? v : V{spread(v.a), spread(v.b), need};
      }
      V r = v;
      while (r.w < need) r = concat(resized(v, std::min(v.w, need - r.w)), r);
      return r;
    }
    case EOp::Resize: {
      const uint32_t from = k.exprs[e.a].width;
      if (need <= from) return ex(e.a, need);
      return extended(ex(e.a, from), need, e.isSigned());
    }
    case EOp::SysCall: {  // $signed, $unsigned
      const uint32_t a = k.extra[e.b + 1], from = k.exprs[a].width;
      if (static_cast<Sys>(e.a) == Sys::Clog2) {  // (17.11) the place above the top bit of v - 1
        note(std::max(from, 8u));
        const V v = ex(a, from);
        LLVMValueRef unk = v.b ? nonzero(v.b, from) : nullptr;
        if (from == 1) return resized(arith(lane(0), unk, w), need);
        LLVMTypeRef params[] = {laneTy, x.i1};
        LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctlz", 9), params, 1),
                     args[] = {LLVMBuildSub(B(), v.a, lane(1), ""), LLVMConstInt(x.i1, 0, 0)};
        LLVMValueRef n =
            LLVMBuildSub(B(), lane(T), LLVMBuildCall2(B(), LLVMFunctionType(laneTy, params, 2, 0), f, args, 2, ""), "");
        return resized(arith(selPlane(nonzero(v.a, from), n, lane(0), T), unk, w), need);
      }
      if (need <= from) return ex(a, need);
      return extended(ex(a, from), need, e.isSigned());
    }
    case EOp::BitNot: {
      V v = ex(e.a, need);
      LLVMValueRef r = need == 1 ? Not(v.a) : LLVMBuildXor(B(), v.a, lane(ones(need)), "");
      return V{v.b ? LLVMBuildOr(B(), r, v.b, "") : r, v.b, need};
    }
    case EOp::BitAnd:
    case EOp::BitOr:
    case EOp::BitXor:
    case EOp::BitXnor: return bitwise(e.op, ex(e.a, need), ex(e.b, need));
    case EOp::Neg: {
      if (!clean(e.a, need)) return resized(negate(ex(e.a, w)), need);
      return negate(ex(e.a, need));
    }
    case EOp::Add:
    case EOp::Sub:
    case EOp::Mul: {
      const uint32_t m = clean(e.a, need) && clean(e.b, need) ? need : w;
      V p = ex(e.a, m), q = ex(e.b, m);
      if (m == 1) return resized(boolean1(e.op == EOp::Mul ? And(p.a, q.a) : Xor(p.a, q.a), unknownIn(p, q)), need);
      LLVMValueRef r = e.op == EOp::Add   ? LLVMBuildAdd(B(), p.a, q.a, "")
                       : e.op == EOp::Sub ? LLVMBuildSub(B(), p.a, q.a, "")
                                          : LLVMBuildMul(B(), p.a, q.a, "");
      return resized(arith(r, unknownIn(p, q), m), need);
    }
    case EOp::Div:
    case EOp::Mod: {  // lv::divmod: magnitudes, then the signs; by 0: x
      V p = ex(e.a, w), q = ex(e.b, w);
      LLVMValueRef unk = Or(unknownIn(p, q), Not(nonzero(q.a, w)));
      if (w == 1) return boolean1(e.op == EOp::Div ? p.a : none(), unk);
      const bool sgn = e.isSigned();
      LLVMValueRef pn = sgn ? nonzero(LLVMBuildAnd(B(), p.a, lane(uint64_t(1) << (w - 1)), ""), w) : nullptr,
                   qn = sgn ? nonzero(LLVMBuildAnd(B(), q.a, lane(uint64_t(1) << (w - 1)), ""), w) : nullptr;
      auto magnitude = [&](V v, LLVMValueRef neg) {
        return sgn ? selPlane(neg, LLVMBuildAnd(B(), LLVMBuildNeg(B(), v.a, ""), lane(ones(w)), ""), v.a, w) : v.a;
      };
      LLVMValueRef mp = magnitude(p, pn), mq = selPlane(unk, lane(1), magnitude(q, qn), w);
      LLVMValueRef r = e.op == EOp::Div ? LLVMBuildUDiv(B(), mp, mq, "") : LLVMBuildURem(B(), mp, mq, "");
      if (sgn) r = selPlane(e.op == EOp::Div ? Xor(pn, qn) : pn, LLVMBuildNeg(B(), r, ""), r, w);
      return resized(arith(r, unk, w), need);
    }
    case EOp::Lt:
    case EOp::Le:
    case EOp::Gt:
    case EOp::Ge: {
      const uint32_t wo = sameWidth(e);
      V p = ex(e.a, wo), q = ex(e.b, wo);
      note(std::max(wo, 2u));
      const bool sgn = e.c == 1;
      LLVMValueRef pa = sgn ? signedPlane(p.a, wo) : sized(p.a, wo, std::max(wo, 2u)),
                   qa = sgn ? signedPlane(q.a, wo) : sized(q.a, wo, std::max(wo, 2u));
      LLVMIntPredicate pr = e.op == EOp::Lt   ? (sgn ? LLVMIntSLT : LLVMIntULT)
                            : e.op == EOp::Le ? (sgn ? LLVMIntSLE : LLVMIntULE)
                            : e.op == EOp::Gt ? (sgn ? LLVMIntSGT : LLVMIntUGT)
                                              : (sgn ? LLVMIntSGE : LLVMIntUGE);
      return boolean(cmp(pr, pa, qa), unknownIn(p, q));
    }
    case EOp::Eq:
    case EOp::Ne:
    case EOp::CaseEq:
    case EOp::CaseNe: {
      const uint32_t wo = sameWidth(e);
      V p = ex(e.a, wo), q = ex(e.b, wo);
      const bool caseOp = e.op == EOp::CaseEq || e.op == EOp::CaseNe, ne = e.op == EOp::Ne || e.op == EOp::CaseNe;
      if (caseOp || (!p.b && !q.b)) {
        LLVMValueRef diff = differ(p, q);
        return V{ne ? diff : Not(diff), nullptr, 1};
      }
      LLVMValueRef unk = LLVMBuildOr(B(), p.b ? p.b : plane(0, wo), q.b ? q.b : plane(0, wo), "");
      LLVMValueRef d1 = nonzero(LLVMBuildAnd(B(), LLVMBuildXor(B(), p.a, q.a, ""), LLVMBuildNot(B(), unk, ""), ""), wo);
      LLVMValueRef same = And(Not(d1), Not(nonzero(unk, wo)));
      return ne ? bit3(d1, same) : bit3(same, d1);
    }
    case EOp::LogNot: {
      LLVMValueRef one, z;
      truth(ex(e.a, k.exprs[e.a].width), one, z);
      return bit3(z, one);
    }
    case EOp::LogAnd:
    case EOp::LogOr: {
      LLVMValueRef p1, p0, q1, q0;
      V p = ex(e.a, k.exprs[e.a].width), q = ex(e.b, k.exprs[e.b].width);
      truth(p, p1, p0), truth(q, q1, q0);
      if (!p.b && !q.b) return V{e.op == EOp::LogAnd ? And(p1, q1) : Or(p1, q1), nullptr, 1};
      return e.op == EOp::LogAnd ? bit3(And(p1, q1), Or(p0, q0)) : bit3(Or(p1, q1), And(p0, q0));
    }
    case EOp::RedAnd:
    case EOp::RedNand:
    case EOp::RedOr:
    case EOp::RedNor:
    case EOp::RedXor:
    case EOp::RedXnor: {
      const uint32_t wo = k.exprs[e.a].width;
      V v = ex(e.a, wo);
      const bool inv = e.op == EOp::RedNand || e.op == EOp::RedNor || e.op == EOp::RedXnor;
      LLVMValueRef one, z;
      if (e.op == EOp::RedAnd || e.op == EOp::RedNand) {
        LLVMValueRef zeros = wo == 1 ? Not(v.a) : LLVMBuildXor(B(), v.a, lane(ones(wo)), "");
        if (v.b) zeros = LLVMBuildAnd(B(), zeros, LLVMBuildNot(B(), v.b, ""), "");
        z = nonzero(zeros, wo);
        one = v.b ? And(Not(z), Not(nonzero(v.b, wo))) : Not(z);
      } else if (e.op == EOp::RedOr || e.op == EOp::RedNor) {
        truth(v, one, z);
      } else {
        LLVMValueRef odd = v.a;
        if (wo > 1) {
          LLVMTypeRef ty = laneTy;
          LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1),
                       args[] = {v.a};
          odd = fromBool(
              LLVMBuildTrunc(B(), LLVMBuildCall2(B(), LLVMFunctionType(ty, &ty, 1, 0), f, args, 1, ""), boolTy, ""));
        }
        LLVMValueRef unk = v.b ? nonzero(v.b, wo) : nullptr;
        return boolean1(inv ? Not(odd) : odd, unk);
      }
      if (!v.b) return V{inv ? z : one, nullptr, 1};
      return inv ? bit3(z, one) : bit3(one, z);
    }
    case EOp::Cond: {
      LLVMValueRef c1, c0;
      V cv = ex(e.a, k.exprs[e.a].width);
      truth(cv, c1, c0);
      if (full(c1)) return ex(e.b, need);
      if (full(c0)) return ex(e.c, need);
      V t = ex(e.b, need), f = ex(e.c, need);
      if (!cv.b) return select(c1, t, f);
      LLVMValueRef tb = t.b ? t.b : plane(0, need), fb = f.b ? f.b : plane(0, need);
      LLVMValueRef unk = LLVMBuildOr(B(), LLVMBuildOr(B(), tb, fb, ""), LLVMBuildXor(B(), t.a, f.a, ""), "");
      V merged{LLVMBuildOr(B(), t.a, unk, ""), unk, need};
      return select(c1, t, select(c0, f, merged));
    }
    case EOp::Shl:
    case EOp::AShl:
    case EOp::Shr:
    case EOp::AShr: {
      const bool left = e.op == EOp::Shl || e.op == EOp::AShl, arithmetic = e.op == EOp::AShr && e.isSigned();
      const uint32_t wn = k.exprs[e.b].width;
      const uint32_t m = left ? need : w;
      V v = ex(e.a, m), s = ex(e.b, wn);
      if (w == 1 && arithmetic) return s.b ? select(nonzero(s.b, wn), unknown(1), v) : v;
      if (m == 1) v = resized(v, 2);
      note(std::max(2u, static_cast<uint32_t>(std::bit_width(uint64_t(w)))));
      LLVMValueRef amount = sized(s.a, wn, std::max(wn, 2u));
      // Counts of the element's width and more: LLVM leaves them open, here they give 0 (or the sign).
      const bool fits = wn < 32 && ones(wn) < T;
      LLVMValueRef big = fits ? none() : cmp(LLVMIntUGE, amount, lane(T));
      if (!fits) amount = arithmetic ? selPlane(big, lane(T - 1), amount, T) : selPlane(big, lane(0), amount, T);
      auto move = [&](LLVMValueRef p) -> LLVMValueRef {
        if (!p) return nullptr;
        if (arithmetic) return LLVMBuildAShr(B(), signedPlane(p, v.w), amount, "");
        LLVMValueRef r = left ? LLVMBuildShl(B(), p, amount, "") : LLVMBuildLShr(B(), p, amount, "");
        return selPlane(big, lane(0), r, T);
      };
      V r{move(v.a), move(v.b), std::max(v.w, 2u)};
      auto cut = [&](LLVMValueRef p) -> LLVMValueRef {
        return p ? LLVMBuildAnd(B(), p, lane(ones(r.w)), "") : nullptr;
      };
      r = resized(V{cut(r.a), cut(r.b), r.w}, need);
      return s.b ? select(nonzero(s.b, wn), unknown(need), r) : r;
    }
    default: throw Refuse{"an operator the kernels do not have"};
  }
}

LLVMValueRef Emitter::laneBit(uint32_t id) {
  std::map<LLVMValueRef, uint64_t> bits;  // element -> the bits of it that are exclusive-ored
  std::vector<uint32_t> todo{id};
  bool inverted = false;
  while (!todo.empty()) {
    const Expr& e = k.exprs[todo.back()];
    todo.pop_back();
    if (e.width != 1 || constantOf(static_cast<uint32_t>(&e - k.exprs.data()))) return nullptr;
    if (e.op == EOp::BitXor || e.op == EOp::BitXnor) {
      inverted ^= e.op == EOp::BitXnor;
      todo.push_back(e.a), todo.push_back(e.b);
      continue;
    }
    if (e.op == EOp::BitNot) {
      inverted = !inverted;
      todo.push_back(e.a);
      continue;
    }
    uint32_t o, elem;
    int64_t at;
    if ((e.op != EOp::BitSel && e.op != EOp::PartSel) || !c.direct(e.a, o, elem) || d.cls[o] == Class::Net ||
        k.objects[o].width < 2 || constantOf(e.a))
      return nullptr;
    if (e.op == EOp::PartSel)
      at = static_cast<int32_t>(e.b);
    else if (!Design::constant(k, e.b, at) || variesIn(e.b) || at == INT64_MIN)
      return nullptr;
    else
      at = elab::dimAt(k.extra, e.c).offset(at);
    V v = readRef(o, elem, 0, k.objects[o].width);
    if (at < 0 || at >= int64_t(v.w) || v.b) return nullptr;
    bits[v.a] ^= uint64_t(1) << at;
  }
  LLVMValueRef r = lane(inverted);
  for (auto& [v, m] : bits) {
    LLVMValueRef x1;
    if (std::popcount(m) >= 3) {
      LLVMTypeRef ty = laneTy;
      LLVMValueRef f = LLVMGetIntrinsicDeclaration(x.mod, LLVMLookupIntrinsicID("llvm.ctpop", 10), &ty, 1),
                   args[] = {LLVMBuildAnd(B(), v, lane(m), "")};
      x1 = LLVMBuildCall2(B(), LLVMFunctionType(ty, &ty, 1, 0), f, args, 1, "");
    } else {
      x1 = lane(0);
      for (uint64_t left = m; left; left &= left - 1)
        x1 = Xor(x1, LLVMBuildLShr(B(), v, lane(static_cast<uint64_t>(std::countr_zero(left))), ""));
    }
    r = Xor(r, x1);
  }
  return LLVMBuildAnd(B(), r, lane(1), "");
}

bool Emitter::variesIn(uint32_t id) const {
  auto it = c.constN.find(id);
  if (it == c.constN.end()) return false;  // an x: the text is the same in all
  for (const Shape* s : lanes)
    if (s->consts[it->second] != c.consts[it->second]) return true;
  return false;
}

uint32_t Emitter::sameWidth(const Expr& e) const {
  if (k.exprs[e.a].width != k.exprs[e.b].width) throw Refuse{"a comparison of different widths"};
  return k.exprs[e.a].width;
}

V Emitter::negate(V v) {
  if (v.w == 1) return v.b ? boolean1(v.a, v.b) : v;
  return arith(LLVMBuildNeg(B(), v.a, ""), v.b ? nonzero(v.b, v.w) : nullptr, v.w);
}

LLVMValueRef Emitter::differ(V p, V q) {
  LLVMValueRef dx = LLVMBuildXor(B(), p.a, q.a, "");
  if (p.b || q.b)
    dx = LLVMBuildOr(B(), dx, LLVMBuildXor(B(), p.b ? p.b : plane(0, p.w), q.b ? q.b : plane(0, p.w), ""), "");
  return nonzero(dx, p.w);
}

V Emitter::bitwise(EOp op, V p, V q) {
  const uint32_t w = p.w;
  LLVMValueRef m = plane(~uint64_t(0), w);
  auto N = [&](LLVMValueRef v) {
    return w == 1 ? Not(v) : LLVMBuildXor(B(), v, m, "");
  };
  if (!p.b && !q.b) {
    switch (op) {
      case EOp::BitAnd: return V{And(p.a, q.a), nullptr, w};
      case EOp::BitOr: return V{Or(p.a, q.a), nullptr, w};
      case EOp::BitXor: return V{Xor(p.a, q.a), nullptr, w};
      default: return V{N(Xor(p.a, q.a)), nullptr, w};
    }
  }
  LLVMValueRef pb = p.b ? p.b : plane(0, w), qb = q.b ? q.b : plane(0, w);
  if (op == EOp::BitXor || op == EOp::BitXnor) {
    LLVMValueRef unk = Or(pb, qb), v = Xor(p.a, q.a);
    if (op == EOp::BitXnor) v = N(v);
    return V{Or(v, unk), unk, w};
  }
  LLVMValueRef p1 = And(p.a, N(pb)), q1 = And(q.a, N(qb)), p0 = And(N(p.a), N(pb)), q0 = And(N(q.a), N(qb));
  LLVMValueRef one = op == EOp::BitAnd ? And(p1, q1) : Or(p1, q1), z = op == EOp::BitAnd ? Or(p0, q0) : And(p0, q0);
  LLVMValueRef unk = N(Or(one, z));
  return V{Or(one, unk), unk, w};
}

V Emitter::selectBits(V v, LLVMValueRef off, uint32_t w, LLVMValueRef good) {
  if (!full(good)) off = selPlane(good, off, lane(0), T);
  auto cut = [&](LLVMValueRef p) -> LLVMValueRef {
    if (!p) return nullptr;
    LLVMValueRef r = LLVMBuildLShr(B(), sized(p, v.w, std::max(v.w, 2u)), off, "");
    return w == 1 ? fromBool(LLVMBuildTrunc(B(), r, boolTy, "")) : LLVMBuildAnd(B(), r, lane(ones(w)), "");
  };
  note(w), note(std::max(v.w, 2u));
  V r{cut(v.a), cut(v.b), w};
  return full(good) ? r : select(good, r, unknown(w));
}

}  // namespace vams::be::lanes
