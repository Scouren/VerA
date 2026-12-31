// Four-state logic vectors: the operators of IEEE 1364-2005 clause 5 (see base/logic.h).
#include "vams/base/logic.h"
#include "vams/base/digits.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <vector>

namespace vams {
namespace {

using u64 = uint64_t;
__extension__ typedef unsigned __int128 u128;

// ---- bit fields in word arrays ------------------------------------------------------------
// n is 1..64; the field must lie inside the array.
inline u64 getBits(const u64* p, uint64_t pos, unsigned n) {
  uint64_t w = pos >> 6;
  unsigned o = static_cast<unsigned>(pos & 63);
  u64 v = p[w] >> o;
  if (o + n > 64) v |= p[w + 1] << (64 - o);
  return n == 64 ? v : v & ((u64(1) << n) - 1);
}
inline void putBits(u64* p, uint64_t pos, unsigned n, u64 v) {
  uint64_t w = pos >> 6;
  unsigned o = static_cast<unsigned>(pos & 63);
  u64 m = n == 64 ? ~u64(0) : (u64(1) << n) - 1;
  v &= m;
  p[w] = (p[w] & ~(m << o)) | (v << o);
  if (o + n > 64) {
    unsigned r = o + n - 64;
    u64 m2 = (u64(1) << r) - 1;
    p[w + 1] = (p[w + 1] & ~m2) | (v >> (64 - o));
  }
}
void blit(u64* dst, uint64_t dpos, const u64* src, uint64_t spos, uint64_t n) {
  auto field = [&](uint64_t bits) {
    const unsigned k = static_cast<unsigned>(bits);
    putBits(dst, dpos, k, getBits(src, spos, k));
    dpos += k;
    spos += k;
    n -= k;
  };
  if (n > 64) {
    if (dpos & 63) field(64 - (dpos & 63));  // up to a word of dst, then whole words
    u64* const to = dst + (dpos >> 6);
    const u64* const from = src + (spos >> 6);
    const uint64_t words = n >> 6;
    const unsigned o = static_cast<unsigned>(spos & 63);
    if (o == 0)
      std::copy_n(from, words, to);
    else
      for (uint64_t w = 0; w < words; ++w) to[w] = from[w] >> o | from[w + 1] << (64 - o);
    dpos += words * 64;
    spos += words * 64;
    n &= 63;
  }
  if (n != 0) field(n);
}
void fillBits(u64* dst, uint64_t pos, uint64_t n, bool one) {
  while (n) {
    unsigned k = n > 64 ? 64 : static_cast<unsigned>(n);
    putBits(dst, pos, k, one ? ~u64(0) : 0);
    pos += k;
    n -= k;
  }
}

// ---- unsigned multi-word arithmetic (little-endian words) -------------------------------------
void addWords(u64* r, const u64* x, const u64* y, uint32_t n) {
  unsigned carry = 0;
  for (uint32_t i = 0; i < n; ++i) {
    u128 s = u128(x[i]) + y[i] + carry;
    r[i] = static_cast<u64>(s);
    carry = static_cast<unsigned>(s >> 64);
  }
}
void negWords(u64* r, const u64* x, uint32_t n) {
  unsigned carry = 1;
  for (uint32_t i = 0; i < n; ++i) {
    u128 s = u128(~x[i]) + carry;
    r[i] = static_cast<u64>(s);
    carry = static_cast<unsigned>(s >> 64);
  }
}
void subWords(u64* r, const u64* x, const u64* y, uint32_t n) {
  unsigned borrow = 0;
  for (uint32_t i = 0; i < n; ++i) {
    u128 d = u128(x[i]) - y[i] - borrow;
    r[i] = static_cast<u64>(d);
    borrow = static_cast<unsigned>((d >> 64) & 1);
  }
}
int cmpWords(const u64* x, const u64* y, uint32_t n) {
  for (uint32_t i = n; i-- > 0;)
    if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
  return 0;
}
void mulWords(u64* r, const u64* x, const u64* y, uint32_t n) {  // low n words of the product
  std::vector<u64> t(n, 0);
  for (uint32_t i = 0; i < n; ++i) {
    if (x[i] == 0) continue;
    u64 carry = 0;
    for (uint32_t j = 0; i + j < n; ++j) {
      u128 p = u128(x[i]) * y[j] + t[i + j] + carry;
      t[i + j] = static_cast<u64>(p);
      carry = static_cast<u64>(p >> 64);
    }
  }
  std::copy(t.begin(), t.end(), r);
}
// q = x / y, rem = x % y (unsigned, y != 0), bit-serial: enough for a reference simulator.
void divmodWords(u64* q, u64* rem, const u64* x, const u64* y, uint32_t n, uint32_t bits) {
  std::vector<u64> r(n + 1, 0), yy(y, y + n);
  yy.push_back(0);
  std::fill(q, q + n, 0);
  for (uint32_t i = bits; i-- > 0;) {
    for (uint32_t w = n; w > 0; --w) r[w] = (r[w] << 1) | (r[w - 1] >> 63);  // r = (r << 1) | x[i]
    r[0] = (r[0] << 1) | ((x[i >> 6] >> (i & 63)) & 1);
    if (cmpWords(r.data(), yy.data(), n + 1) >= 0) {
      subWords(r.data(), r.data(), yy.data(), n + 1);
      q[i >> 6] |= u64(1) << (i & 63);
    }
  }
  std::copy(r.begin(), r.begin() + n, rem);
}

bool signBit(const LogicVec& v) {
  return v.width() && ((v.a()[(v.width() - 1) >> 6] >> ((v.width() - 1) & 63)) & 1);
}

// All digits of `each` bits.
std::string digitsPow2(const LogicVec& v, uint32_t each) {
  if (v.width() == 0) return "0";
  const uint32_t n = (v.width() + each - 1) / each;
  std::string s(n + digits::kSlack, '0');
  digits::power2(s.data(), v.a(), v.b(), v.width(), each, n);
  s.resize(n);
  return s;
}

}  // namespace

// ---- construction -------------------------------------------------------------------------
LogicVec LogicVec::fromInt(uint32_t width, int64_t v) {
  LogicVec r(width);
  uint32_t n = r.words();
  if (n == 0) return r;
  r.a()[0] = static_cast<u64>(v);
  for (uint32_t i = 1; i < n; ++i) r.a()[i] = v < 0 ? ~u64(0) : 0;
  r.normalize();
  return r;
}
LogicVec LogicVec::filled(uint32_t width, Bit bit) {
  LogicVec r(width);
  uint8_t code = static_cast<uint8_t>(bit);
  for (uint32_t i = 0, n = r.words(); i < n; ++i) {
    r.a()[i] = (code & 1) ? ~u64(0) : 0;
    r.b()[i] = (code & 2) ? ~u64(0) : 0;
  }
  r.normalize();
  return r;
}
LogicVec LogicVec::fromString(std::string_view s) {
  if (s.empty()) return LogicVec(8);
  LogicVec r(static_cast<uint32_t>(s.size() * 8));
  for (size_t i = 0; i < s.size(); ++i) putBits(r.a(), (s.size() - 1 - i) * 8, 8, static_cast<uint8_t>(s[i]));
  return r;
}

namespace lv {

LogicVec resize(const LogicVec& v, uint32_t width, bool sgn) {
  if (width == v.width()) return v;
  LogicVec r(width);
  uint32_t keep = std::min(width, v.width());
  if (keep) {
    blit(r.a(), 0, v.a(), 0, keep);
    blit(r.b(), 0, v.b(), 0, keep);
  }
  if (width > v.width() && sgn && v.width()) {
    uint8_t m = static_cast<uint8_t>(v.msb());
    if (m & 1) fillBits(r.a(), v.width(), width - v.width(), true);
    if (m & 2) fillBits(r.b(), v.width(), width - v.width(), true);
  }
  return r;
}

// ---- bit-wise -------------------------------------------------------------------------------
LogicVec bitNot(const LogicVec& v) {
  LogicVec r(v.width());
  const u64 *va = v.a(), *vb = v.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = v.words(); i < n; ++i) {
    rb[i] = vb[i];
    ra[i] = ~va[i] | vb[i];
  }
  r.normalize();
  return r;
}
LogicVec bitAnd(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  LogicVec r(x.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 one = xa[i] & ~xb[i] & ya[i] & ~yb[i];
    u64 zero = (~xa[i] & ~xb[i]) | (~ya[i] & ~yb[i]);
    u64 unk = ~(one | zero);
    ra[i] = one | unk;
    rb[i] = unk;
  }
  r.normalize();
  return r;
}
LogicVec bitOr(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  LogicVec r(x.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 one = (xa[i] & ~xb[i]) | (ya[i] & ~yb[i]);
    u64 zero = ~xa[i] & ~xb[i] & ~ya[i] & ~yb[i];
    u64 unk = ~(one | zero);
    ra[i] = one | unk;
    rb[i] = unk;
  }
  r.normalize();
  return r;
}
LogicVec bitXor(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  LogicVec r(x.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 unk = xb[i] | yb[i];
    ra[i] = (xa[i] ^ ya[i]) | unk;
    rb[i] = unk;
  }
  r.normalize();
  return r;
}
LogicVec bitXnor(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  LogicVec r(x.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 unk = xb[i] | yb[i];
    ra[i] = ~(xa[i] ^ ya[i]) | unk;
    rb[i] = unk;
  }
  r.normalize();
  return r;
}

// ---- reduction ------------------------------------------------------------------------------
Bit redAnd(const LogicVec& v) {
  bool unknown = false;
  for (uint32_t i = 0, n = v.words(); i < n; ++i) {
    u64 m = i + 1 == n ? v.topMask() : ~u64(0);
    if (~v.a()[i] & ~v.b()[i] & m) return Bit::Zero;  // a known 0 decides
    unknown |= v.b()[i] != 0;
  }
  return unknown ? Bit::X : Bit::One;
}
Bit redOr(const LogicVec& v) {
  bool unknown = false;
  for (uint32_t i = 0, n = v.words(); i < n; ++i) {
    if (v.a()[i] & ~v.b()[i]) return Bit::One;  // a known 1 decides
    unknown |= v.b()[i] != 0;
  }
  return unknown ? Bit::X : Bit::Zero;
}
Bit redXor(const LogicVec& v) {
  unsigned parity = 0;
  for (uint32_t i = 0, n = v.words(); i < n; ++i) {
    if (v.b()[i]) return Bit::X;
    parity ^= static_cast<unsigned>(__builtin_parityll(v.a()[i]));
  }
  return parity ? Bit::One : Bit::Zero;
}
Bit truth(const LogicVec& v) {
  return redOr(v);
}

// ---- arithmetic -------------------------------------------------------------------------------
LogicVec add(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  if (x.hasUnknown() || y.hasUnknown()) return LogicVec::filled(x.width(), Bit::X);
  LogicVec r(x.width());
  addWords(r.a(), x.a(), y.a(), x.words());
  r.normalize();
  return r;
}
LogicVec sub(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  if (x.hasUnknown() || y.hasUnknown()) return LogicVec::filled(x.width(), Bit::X);
  LogicVec r(x.width());
  subWords(r.a(), x.a(), y.a(), x.words());
  r.normalize();
  return r;
}
LogicVec neg(const LogicVec& x) {
  if (x.hasUnknown()) return LogicVec::filled(x.width(), Bit::X);
  LogicVec r(x.width());
  negWords(r.a(), x.a(), x.words());
  r.normalize();
  return r;
}
LogicVec mul(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  if (x.hasUnknown() || y.hasUnknown()) return LogicVec::filled(x.width(), Bit::X);
  LogicVec r(x.width());
  if (x.width() <= 64) {
    if (x.width()) r.a()[0] = x.a()[0] * y.a()[0];
  } else {
    mulWords(r.a(), x.a(), y.a(), x.words());
  }
  r.normalize();
  return r;
}

namespace {
// Shared by div and mod: magnitudes divided unsigned, signs applied afterwards
// (truncation toward zero; the remainder takes the sign of the dividend).
LogicVec divmod(const LogicVec& x, const LogicVec& y, bool sgn, bool wantRem) {
  VAMS_DASSERT(x.width() == y.width());
  uint32_t w = x.width(), n = x.words();
  if (w == 0) return x;
  if (x.hasUnknown() || y.hasUnknown() || y.isZero()) return LogicVec::filled(w, Bit::X);
  bool nx = sgn && signBit(x), ny = sgn && signBit(y);
  LogicVec mx = nx ? neg(x) : x, my = ny ? neg(y) : y;
  LogicVec q(w), r(w);
  if (w <= 64) {
    q.a()[0] = mx.a()[0] / my.a()[0];
    r.a()[0] = mx.a()[0] % my.a()[0];
  } else {
    divmodWords(q.a(), r.a(), mx.a(), my.a(), n, w);
  }
  if (wantRem) return nx ? neg(r) : r;
  return nx != ny ? neg(q) : q;
}
}  // namespace
LogicVec div(const LogicVec& x, const LogicVec& y, bool sgn) {
  return divmod(x, y, sgn, false);
}
LogicVec mod(const LogicVec& x, const LogicVec& y, bool sgn) {
  return divmod(x, y, sgn, true);
}

LogicVec pow(const LogicVec& x, bool xSigned, const LogicVec& y, bool ySigned) {
  uint32_t w = x.width();
  if (x.hasUnknown() || y.hasUnknown()) return LogicVec::filled(w, Bit::X);
  if (y.isZero()) return LogicVec(w, 1);  // anything ** 0 is 1
  bool yNeg = ySigned && signBit(y);
  bool yOdd = y.width() && (y.a()[0] & 1);
  LogicVec one(w, 1), minusOne = LogicVec::filled(w, Bit::One);
  if (yNeg) {  // Table 5-6, the row for a negative exponent
    if (x.isZero()) return LogicVec::filled(w, Bit::X);
    if (x == one) return one;
    if (xSigned && x == minusOne) return yOdd ? minusOne : one;
    return LogicVec(w);  // |x| > 1: 1 / x**|y| truncates to 0
  }
  // y > 0: square and multiply modulo 2**w (two's complement makes the signed case the same).
  uint32_t top = 0;
  for (uint32_t i = 0; i < y.width(); ++i)
    if ((y.a()[i >> 6] >> (i & 63)) & 1) top = i;
  LogicVec result = one, base = x;
  for (uint32_t i = 0; i <= top; ++i) {
    if ((y.a()[i >> 6] >> (i & 63)) & 1) result = mul(result, base);
    if (i < top) base = mul(base, base);
  }
  return result;
}

// ---- comparison -------------------------------------------------------------------------------
int compare(const LogicVec& x, const LogicVec& y, bool sgn) {
  VAMS_DASSERT(x.width() == y.width());
  if (sgn) {
    bool nx = signBit(x), ny = signBit(y);
    if (nx != ny) return nx ? -1 : 1;
  }
  return cmpWords(x.a(), y.a(), x.words());  // equal signs: two's complement order is unsigned order
}
Bit lt(const LogicVec& x, const LogicVec& y, bool sgn) {
  if (x.hasUnknown() || y.hasUnknown()) return Bit::X;
  return compare(x, y, sgn) < 0 ? Bit::One : Bit::Zero;
}
Bit le(const LogicVec& x, const LogicVec& y, bool sgn) {
  if (x.hasUnknown() || y.hasUnknown()) return Bit::X;
  return compare(x, y, sgn) <= 0 ? Bit::One : Bit::Zero;
}
Bit eq(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  bool unknown = false;
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 unk = xb[i] | yb[i];
    if ((xa[i] ^ ya[i]) & ~unk) return Bit::Zero;  // two known bits differ
    unknown |= unk != 0;
  }
  return unknown ? Bit::X : Bit::One;
}
bool caseEq(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  return x == y;
}
bool caseMatch(const LogicVec& x, const LogicVec& y, bool zDontCare, bool xDontCare) {
  VAMS_DASSERT(x.width() == y.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 dont = 0;
    if (xDontCare)
      dont = xb[i] | yb[i];
    else if (zDontCare)
      dont = (~xa[i] & xb[i]) | (~ya[i] & yb[i]);
    if (((xa[i] ^ ya[i]) | (xb[i] ^ yb[i])) & ~dont) return false;
  }
  return true;
}

// ---- shifts -----------------------------------------------------------------------------------
LogicVec shl(const LogicVec& x, uint64_t n) {
  uint32_t w = x.width();
  LogicVec r(w);
  if (n >= w) return r;
  blit(r.a(), n, x.a(), 0, w - n);
  blit(r.b(), n, x.b(), 0, w - n);
  return r;
}
LogicVec shr(const LogicVec& x, uint64_t n) {
  uint32_t w = x.width();
  LogicVec r(w);
  if (n >= w) return r;
  blit(r.a(), 0, x.a(), n, w - n);
  blit(r.b(), 0, x.b(), n, w - n);
  return r;
}
LogicVec ashr(const LogicVec& x, uint64_t n) {
  uint32_t w = x.width();
  if (w == 0) return x;
  uint8_t m = static_cast<uint8_t>(x.msb());
  if (n >= w) return LogicVec::filled(w, static_cast<Bit>(m));
  LogicVec r = shr(x, n);
  if (n) {
    if (m & 1) fillBits(r.a(), w - n, n, true);
    if (m & 2) fillBits(r.b(), w - n, n, true);
  }
  return r;
}

// ---- concatenation and selects -----------------------------------------------------------------
LogicVec concat(std::span<const LogicVec> parts) {
  uint64_t total = 0;
  for (const LogicVec& p : parts) total += p.width();
  LogicVec r(static_cast<uint32_t>(total));
  uint64_t pos = total;
  for (const LogicVec& p : parts) {
    pos -= p.width();
    if (p.width() == 0) continue;
    blit(r.a(), pos, p.a(), 0, p.width());
    blit(r.b(), pos, p.b(), 0, p.width());
  }
  return r;
}
LogicVec replicate(const LogicVec& v, uint32_t count) {
  LogicVec r(v.width() * count);
  if (v.width() == 0) return r;
  for (uint32_t i = 0; i < count; ++i) {
    blit(r.a(), uint64_t(i) * v.width(), v.a(), 0, v.width());
    blit(r.b(), uint64_t(i) * v.width(), v.b(), 0, v.width());
  }
  return r;
}
LogicVec select(const LogicVec& v, int64_t lo, uint32_t width) {
  int64_t srcLo = std::max<int64_t>(lo, 0), srcHi = std::min<int64_t>(lo + int64_t(width), v.width());
  if (srcLo >= srcHi) return LogicVec::filled(width, Bit::X);
  if (srcLo == lo && srcHi == lo + int64_t(width)) {  // entirely inside: no x fill
    LogicVec r(width);
    blit(r.a(), 0, v.a(), static_cast<uint64_t>(srcLo), width);
    blit(r.b(), 0, v.b(), static_cast<uint64_t>(srcLo), width);
    return r;
  }
  LogicVec r = LogicVec::filled(width, Bit::X);
  blit(r.a(), static_cast<uint64_t>(srcLo - lo), v.a(), static_cast<uint64_t>(srcLo),
       static_cast<uint64_t>(srcHi - srcLo));
  blit(r.b(), static_cast<uint64_t>(srcLo - lo), v.b(), static_cast<uint64_t>(srcLo),
       static_cast<uint64_t>(srcHi - srcLo));
  return r;
}
void assignPart(LogicVec& dst, int64_t lo, const LogicVec& src) {
  int64_t dLo = std::max<int64_t>(lo, 0), dHi = std::min<int64_t>(lo + int64_t(src.width()), dst.width());
  if (dLo >= dHi) return;
  blit(dst.a(), static_cast<uint64_t>(dLo), src.a(), static_cast<uint64_t>(dLo - lo), static_cast<uint64_t>(dHi - dLo));
  blit(dst.b(), static_cast<uint64_t>(dLo), src.b(), static_cast<uint64_t>(dLo - lo), static_cast<uint64_t>(dHi - dLo));
}

LogicVec merge(const LogicVec& x, const LogicVec& y) {
  VAMS_DASSERT(x.width() == y.width());
  LogicVec r(x.width());
  const u64 *xa = x.a(), *xb = x.b(), *ya = y.a(), *yb = y.b();
  u64 *ra = r.a(), *rb = r.b();
  for (uint32_t i = 0, n = x.words(); i < n; ++i) {
    u64 unk = xb[i] | yb[i] | (xa[i] ^ ya[i]);
    ra[i] = xa[i] | unk;
    rb[i] = unk;
  }
  r.normalize();
  return r;
}

// ---- conversions -------------------------------------------------------------------------------
bool toUint64(const LogicVec& v, uint64_t& out) {
  if (v.hasUnknown()) return false;
  for (uint32_t i = 1, n = v.words(); i < n; ++i)
    if (v.a()[i]) return false;
  out = v.words() ? v.a()[0] : 0;
  return true;
}
bool toInt64(const LogicVec& v, bool sgn, int64_t& out) {
  if (v.hasUnknown()) return false;
  uint32_t w = v.width();
  if (w == 0) {
    out = 0;
    return true;
  }
  if (!sgn) {
    uint64_t u;
    if (!toUint64(v, u) || u > static_cast<uint64_t>(INT64_MAX)) return false;
    out = static_cast<int64_t>(u);
    return true;
  }
  bool negative = signBit(v);
  if (w <= 64) {
    u64 u = v.a()[0];
    if (negative && w < 64) u |= ~u64(0) << w;
    out = static_cast<int64_t>(u);
    return true;
  }
  // Wider than 64 bits: representable only when the upper words are the sign extension.
  for (uint32_t i = 1, n = v.words(); i < n; ++i) {
    u64 want = negative ? ~u64(0) : 0;
    if (i + 1 == n) want &= v.topMask();
    if (v.a()[i] != want) return false;
  }
  if (((v.a()[0] >> 63) & 1) != (negative ? 1u : 0u)) return false;
  out = static_cast<int64_t>(v.a()[0]);
  return true;
}
double toReal(const LogicVec& v, bool sgn) {
  uint32_t n = v.words();
  if (n == 0) return 0.0;
  LogicVec known(v.width());
  for (uint32_t i = 0; i < n; ++i) known.a()[i] = v.a()[i] & ~v.b()[i];
  bool negative = sgn && signBit(known);
  if (negative) known = neg(known);
  // The 64 bits from the highest 1 on, the lowest of them also for all below: one rounding, to the nearest real.
  uint32_t top = n - 1;
  while (top > 0 && known.a()[top] == 0) --top;
  u64 bits = known.a()[top];
  int exponent = 0;
  if (top > 0) {
    const int up = std::countl_zero(bits);
    const u64 next = known.a()[top - 1];
    bool rest = next << up != 0;
    if (up > 0) bits = bits << up | next >> (64 - up);
    for (uint32_t i = 0; i + 1 < top; ++i) rest = rest || known.a()[i] != 0;
    bits |= rest;
    exponent = static_cast<int>(64 * top) - up;
  }
  const double r = std::ldexp(static_cast<double>(bits), exponent);
  return negative ? -r : r;
}
LogicVec fromReal(double r, uint32_t width) {
  LogicVec out(width);
  if (width == 0 || std::isnan(r) || std::isinf(r)) return out;
  double rounded = std::round(r);  // ties away from zero (4.8.2)
  bool negative = rounded < 0;
  double m = std::fabs(rounded);
  if (m < 18446744073709551616.0) {
    out.a()[0] = static_cast<u64>(m);
  } else {
    int exp = 0;
    double frac = std::frexp(m, &exp);                  // m = frac * 2**exp, frac in [0.5, 1)
    u64 mant = static_cast<u64>(std::ldexp(frac, 53));  // 53 significant bits
    int64_t shift = int64_t(exp) - 53;                  // m = mant << shift, shift > 0 here
    for (unsigned i = 0; i < 53; ++i)
      if (((mant >> i) & 1) && shift + i < int64_t(width)) out.setBit(static_cast<uint32_t>(shift + i), Bit::One);
  }
  out.normalize();
  return negative ? neg(out) : out;
}

// ---- text ----------------------------------------------------------------------------------------
std::string toBinary(const LogicVec& v) {
  return digitsPow2(v, 1);
}
std::string toOctal(const LogicVec& v) {
  return digitsPow2(v, 3);
}
std::string toHex(const LogicVec& v) {
  return digitsPow2(v, 4);
}
std::string toDecimal(const LogicVec& v, bool sgn) {
  if (v.width() == 0) return "0";
  if (const char c = digits::unknown(v.a(), v.b(), v.width())) return std::string(1, c);
  const bool negative = sgn && signBit(v);
  LogicVec m = negative ? neg(v) : v;
  std::string s(digits::decimalRoom(v.width()) + 1, '\0');
  char *const end = s.data() + s.size(), *at = digits::decimal(end, m.a(), m.words());
  if (negative) *--at = '-';
  return {at, end};
}
std::string toChars(const LogicVec& v) {
  std::string s;
  uint32_t w = v.width();
  uint32_t chars = (w + 7) / 8;
  for (uint32_t i = chars; i-- > 0;) {
    uint32_t lo = i * 8, n = std::min<uint32_t>(8, w - lo);
    u64 known = getBits(v.a(), lo, n) & ~getBits(v.b(), lo, n);
    s += static_cast<char>(known);
  }
  return s;
}

bool parseDigits(std::string_view digits, unsigned base, LogicVec& out, char& bad) {
  bad = 0;
  if (base == 10) {
    // decimal_number: unsigned_number | x_digit {_} | z_digit {_}
    std::string clean;
    for (char c : digits)
      if (c != '_') clean += c;
    if (clean.size() == 1 && (clean[0] == 'x' || clean[0] == 'X')) {
      out = LogicVec::fromBit(Bit::X);
      return true;
    }
    if (clean.size() == 1 && (clean[0] == 'z' || clean[0] == 'Z' || clean[0] == '?')) {
      out = LogicVec::fromBit(Bit::Z);
      return true;
    }
    std::vector<u64> words(1, 0);
    for (char c : clean) {
      if (c < '0' || c > '9') {
        bad = c;
        return false;
      }
      u128 carry = static_cast<unsigned>(c - '0');
      for (u64& w : words) {
        u128 p = u128(w) * 10 + carry;
        w = static_cast<u64>(p);
        carry = p >> 64;
      }
      if (carry) words.push_back(static_cast<u64>(carry));
    }
    uint32_t bits = 1;
    for (size_t i = words.size(); i-- > 0;)
      if (words[i]) {
        bits = static_cast<uint32_t>(i * 64 + 64 - static_cast<unsigned>(__builtin_clzll(words[i])));
        break;
      }
    out = LogicVec(bits);
    for (uint32_t i = 0; i < out.words(); ++i) out.a()[i] = words[i];
    out.normalize();
    return true;
  }
  unsigned per = base == 2 ? 1 : base == 8 ? 3 : 4;
  uint32_t count = 0;
  for (char c : digits) count += c != '_';
  out = LogicVec(std::max<uint32_t>(1, count * per));
  uint32_t pos = count * per;
  for (char c : digits) {
    if (c == '_') continue;
    pos -= per;
    if (c == 'x' || c == 'X') {
      putBits(out.a(), pos, per, ~u64(0));
      putBits(out.b(), pos, per, ~u64(0));
      continue;
    }
    if (c == 'z' || c == 'Z' || c == '?') {
      putBits(out.b(), pos, per, ~u64(0));
      continue;
    }
    unsigned d = 99;
    if (c >= '0' && c <= '9')
      d = static_cast<unsigned>(c - '0');
    else if (c >= 'a' && c <= 'f')
      d = static_cast<unsigned>(c - 'a' + 10);
    else if (c >= 'A' && c <= 'F')
      d = static_cast<unsigned>(c - 'A' + 10);
    if (d >= base) {
      bad = c;
      return false;
    }
    putBits(out.a(), pos, per, d);
  }
  return true;
}

}  // namespace lv
}  // namespace vams
