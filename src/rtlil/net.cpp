// Signals and cells of one RTLIL module, folded and hash-consed (net.h).
#include "net.h"

#include <algorithm>
#include <bit>
#include <cstdlib>

namespace vams::rtlil {

namespace {
constexpr char kBitChars[] = {'0', '1', 'z', 'x'};  // by vams::Bit
constexpr Bit bitOf(char c) {
  return c == '0' ? Bit::Zero : c == '1' ? Bit::One : c == 'z' ? Bit::Z : Bit::X;
}
constexpr uint64_t mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0x9E37'79B9'7F4A'7C15ull;
  return h ^ (h >> 29);
}

// Appends to a signal under construction at the end of `chunks`, joining neighbours.
void append(std::vector<Chunk>& chunks, uint32_t start, Chunk c) {
  if (c.width == 0) return;
  if (chunks.size() > start) {
    Chunk& last = chunks.back();
    if (last.wire == c.wire && last.lo + last.width == c.lo) {
      last.width += c.width;
      return;
    }
  }
  chunks.push_back(c);
}
}  // namespace

void Net::clear() {
  chunks.clear();
  wires.clear();
  cells.clear();
  bits.clear();
  table_.assign(1024, kNone32);
  entries_ = 0;
  node = 0;
}

// ---- signals ----------------------------------------------------------------------------------
Sig Net::make(std::span<const Chunk> cs) {  // not a span into `chunks`
  const uint32_t start = static_cast<uint32_t>(chunks.size());
  uint32_t width = 0;
  for (const Chunk& c : cs) {
    append(chunks, start, c);
    width += c.width;
  }
  return Sig{start, static_cast<uint32_t>(chunks.size()) - start, width};
}

Sig Net::constant(const LogicVec& v) {
  const uint32_t at = static_cast<uint32_t>(bits.size()), w = v.width();
  bits.resize(at + w);
  const uint64_t *a = v.a(), *b = v.b();
  for (uint32_t i = 0; i < w; ++i)
    bits[at + i] = kBitChars[((a[i >> 6] >> (i & 63)) & 1) | (((b[i >> 6] >> (i & 63)) & 1) << 1)];
  return make({Chunk{kConstWire, at, w}});
}

Sig Net::filled(uint32_t width, char bit) {
  const uint32_t at = static_cast<uint32_t>(bits.size());
  bits.append(width, bit);
  return make({Chunk{kConstWire, at, width}});
}

Sig Net::slice(Sig s, uint32_t lo, uint32_t width) {
  if (lo == 0 && width == s.width) return s;
  VAMS_ASSERT(uint64_t(lo) + width <= s.width);
  const uint32_t start = static_cast<uint32_t>(chunks.size());
  uint32_t pos = 0;
  for (uint32_t i = 0; i < s.n && pos < lo + width; ++i) {
    Chunk c = chunks[s.at + i];
    const uint32_t from = std::max(pos, lo), to = std::min(pos + c.width, lo + width);
    if (from < to) append(chunks, start, Chunk{c.wire, c.lo + (from - pos), to - from});
    pos += c.width;
  }
  return Sig{start, static_cast<uint32_t>(chunks.size()) - start, width};
}

Sig Net::select(Sig s, int64_t lo, uint32_t width) {
  if (lo >= 0 && lo + width <= s.width) return slice(s, static_cast<uint32_t>(lo), width);
  const int64_t from = std::clamp<int64_t>(lo, 0, s.width), to = std::clamp<int64_t>(lo + width, 0, s.width);
  if (from >= to) return filled(width, 'x');
  const Sig parts[] = {filled(static_cast<uint32_t>(from - lo), 'x'),
                       slice(s, static_cast<uint32_t>(from), static_cast<uint32_t>(to - from)),
                       filled(static_cast<uint32_t>(lo + width - to), 'x')};
  return concat(parts);
}

Sig Net::concat(std::span<const Sig> parts) {
  const uint32_t start = static_cast<uint32_t>(chunks.size());
  uint32_t width = 0;
  for (const Sig& s : parts) {
    for (uint32_t i = 0; i < s.n; ++i) append(chunks, start, Chunk(chunks[s.at + i]));
    width += s.width;
  }
  return Sig{start, static_cast<uint32_t>(chunks.size()) - start, width};
}

Sig Net::repeat(Sig s, uint32_t count) {
  if (count == 1) return s;
  if (s.width == 1 && isConst(s)) return filled(count, bitAt(s, 0));
  const uint32_t start = static_cast<uint32_t>(chunks.size());
  for (uint32_t k = 0; k < count; ++k)
    for (uint32_t i = 0; i < s.n; ++i) append(chunks, start, Chunk(chunks[s.at + i]));
  return Sig{start, static_cast<uint32_t>(chunks.size()) - start, s.width * count};
}

Sig Net::extend(Sig s, uint32_t width, bool sgn) {
  if (width <= s.width) return slice(s, 0, width);
  const uint32_t more = width - s.width;
  return concat({s, sgn && s.width ? repeat(slice(s, s.width - 1, 1), more) : filled(more, '0')});
}

Sig Net::replace(Sig s, uint32_t lo, Sig by) {
  if (lo == 0 && by.width == s.width) return by;
  const Sig low = slice(s, 0, lo), high = slice(s, lo + by.width, s.width - lo - by.width);
  return concat({low, by, high});
}

bool Net::isConst(Sig s) const {
  for (const Chunk& c : of(s))
    if (c.wire != kConstWire) return false;
  return true;
}

bool Net::isFilled(Sig s, char bit) const {
  for (const Chunk& c : of(s)) {
    if (c.wire != kConstWire) return false;
    for (uint32_t i = 0; i < c.width; ++i)
      if (bits[c.lo + i] != bit) return false;
  }
  return true;
}

bool Net::hasUnknown(Sig s) const {
  for (const Chunk& c : of(s))
    if (c.wire == kConstWire)
      for (uint32_t i = 0; i < c.width; ++i)
        if (bits[c.lo + i] > '1') return true;
  return false;
}

LogicVec Net::value(Sig s) const {
  LogicVec v(s.width);
  uint32_t pos = 0;
  for (const Chunk& c : of(s)) {
    for (uint32_t i = 0; i < c.width; ++i)
      if (char b = bits[c.lo + i]; b != '0') v.setBit(pos + i, bitOf(b));
    pos += c.width;
  }
  return v;
}

char Net::bitAt(Sig s, uint32_t i) const {
  for (const Chunk& c : of(s)) {
    if (i < c.width) return c.wire == kConstWire ? bits[c.lo + i] : char(0);
    i -= c.width;
  }
  return 0;
}

namespace {
// Calls f(position, width, chunk of a, chunk of b) for every run on which both signals stay
// inside one chunk. Chunks are read by index: f may add signals.
template <class F>
void walk(const std::vector<Chunk>& chunks, Sig a, Sig b, F&& f) {
  uint32_t ia = 0, ib = 0, ua = 0, ub = 0, pos = 0;
  while (ia < a.n && ib < b.n) {
    Chunk ca = chunks[a.at + ia], cb = chunks[b.at + ib];
    ca.lo += ua, ca.width -= ua, cb.lo += ub, cb.width -= ub;
    const uint32_t w = std::min(ca.width, cb.width);
    ua += w, ub += w;
    if (w == ca.width) ++ia, ua = 0;
    if (w == cb.width) ++ib, ub = 0;
    ca.width = cb.width = w;
    f(pos, w, ca, cb);
    pos += w;
  }
}
}  // namespace

bool Net::same(Sig a, Sig b) const {
  if (a.width != b.width) return false;
  if (a.at == b.at && a.n == b.n) return true;
  uint32_t ia = 0, ib = 0, ua = 0, ub = 0;
  while (ia < a.n && ib < b.n) {
    const Chunk &ca = chunks[a.at + ia], &cb = chunks[b.at + ib];
    const uint32_t w = std::min(ca.width - ua, cb.width - ub);
    if (ca.wire != cb.wire) return false;
    if (ca.wire == kConstWire ? bits.compare(ca.lo + ua, w, bits, cb.lo + ub, w) != 0 : ca.lo + ua != cb.lo + ub)
      return false;
    ua += w, ub += w;
    if (ua == ca.width) ++ia, ua = 0;
    if (ub == cb.width) ++ib, ub = 0;
  }
  return true;
}

bool Net::mayZ(Sig s) const {
  for (const Chunk& c : of(s)) {
    if (c.wire == kConstWire) {
      for (uint32_t i = 0; i < c.width; ++i)
        if (bits[c.lo + i] == 'z') return true;
    } else if (wires[c.wire].mayZ) {
      return true;
    }
  }
  return false;
}

// ---- cells ------------------------------------------------------------------------------------
uint64_t Net::hash(Sig s, uint64_t h) const {
  h = mix(h, s.width);
  for (const Chunk& c : of(s)) {
    if (c.wire == kConstWire) {
      uint64_t v = 0;  // neighbouring constants may be cut differently: position-free per bit
      for (uint32_t i = 0; i < c.width; ++i) v = v * 5 + static_cast<unsigned char>(bits[c.lo + i]), h = h * 31 + v;
    } else {
      h = mix(h, (uint64_t(c.wire) << 32) ^ (uint64_t(c.lo) << 8) ^ c.width);
    }
  }
  return h;
}

Sig Net::raw(Op op, uint8_t flags, uint32_t yWidth, std::initializer_list<Sig> in, uint32_t aux) {
  uint64_t h = mix(uint64_t(op) << 8 | flags, (uint64_t(yWidth) << 32) | aux);
  for (const Sig& s : in) h = hash(s, h);
  if (table_.empty()) table_.assign(1024, kNone32);
  const size_t mask = table_.size() - 1;
  size_t slot = (h ^ (h >> 32)) & mask;
  for (; table_[slot] != kNone32; slot = (slot + 1) & mask) {
    const Cell& c = cells[table_[slot]];
    if (c.op != op || c.flags != flags || c.aux != aux || wires[c.out].width != yWidth) continue;
    bool equal = true;
    uint32_t k = 0;
    for (const Sig& s : in) equal = equal && same(c.in[k++], s);
    if (equal) return whole(c.out);
  }
  Cell c;
  c.op = op;
  c.flags = flags;
  c.node = node;
  c.aux = aux;
  uint32_t k = 0;
  for (const Sig& s : in) c.in[k++] = s;
  c.out = addWire(yWidth);
  const uint32_t id = static_cast<uint32_t>(cells.size());
  wires[c.out].cell = id;
  if (op == Op::Mux || op == Op::Pmux) wires[c.out].mayZ = mayZ(c.in[0]) || mayZ(c.in[1]);
  cells.push_back(c);
  table_[slot] = id;
  if (++entries_ * 2 > table_.size()) {
    std::vector<uint32_t> old(table_.size() * 2, kNone32);
    old.swap(table_);
    const size_t m = table_.size() - 1;
    for (uint32_t e : old) {
      if (e == kNone32) continue;
      const Cell& x = cells[e];
      uint64_t g = mix(uint64_t(x.op) << 8 | x.flags, (uint64_t(wires[x.out].width) << 32) | x.aux);
      const uint32_t n = x.op == Op::Mux || x.op == Op::Pmux ? 3 : x.in[1].width ? 2 : 1;
      for (uint32_t i = 0; i < n; ++i) g = hash(x.in[i], g);
      size_t at = (g ^ (g >> 32)) & m;
      while (table_[at] != kNone32) at = (at + 1) & m;
      table_[at] = e;
    }
  }
  return whole(c.out);
}

// Drops the high bits of both operands that only extend them; `sgn` says how the cell is to
// extend them again.
void Net::narrow(Sig& a, Sig& b, bool& sgn) {
  auto zeroWidth = [&](Sig s) {
    uint32_t w = s.width;
    for (uint32_t i = s.n; i-- > 0;) {
      const Chunk& c = chunks[s.at + i];
      if (c.wire != kConstWire) break;
      uint32_t k = c.width;
      while (k > 0 && bits[c.lo + k - 1] == '0') --k;
      w -= c.width - k;
      if (k) break;
    }
    return std::max(w, 1u);
  };
  auto signWidth = [&](Sig s) {
    if (s.width < 2) return s.width;
    const Chunk& top = chunks[s.at + s.n - 1];
    const uint32_t bit = top.lo + top.width - 1;
    uint32_t w = s.width;
    if (top.wire == kConstWire) {
      const char v = bits[bit];
      while (w > 1 && bitAt(s, w - 2) == v) --w;
      return w;
    }
    for (uint32_t i = s.n - 1; i-- > 0;) {  // copies of the top bit are chunks of their own
      const Chunk& c = chunks[s.at + i];
      if (chunks[s.at + i + 1].width != 1) break;
      if (c.wire != top.wire || c.lo + c.width - 1 != bit) break;
      --w;
      if (c.width != 1) break;
    }
    return w;
  };
  a = slice(a, 0, sgn ? signWidth(a) : zeroWidth(a));
  b = slice(b, 0, sgn ? signWidth(b) : zeroWidth(b));
}

Sig Net::bitNot(Sig a) {
  if (isConst(a)) return constant(lv::bitNot(value(a)));
  if (a.n == 1)
    if (const Cell* c = driver(chunks[a.at].wire); c && c->op == Op::Not)
      return slice(c->in[0], chunks[a.at].lo, a.width);
  return raw(Op::Not, 0, a.width, {a});
}

Sig Net::bitwise(Op op, Sig a, Sig b) {
  if (isConst(a) && isConst(b)) {
    const LogicVec x = value(a), y = value(b);
    return constant(op == Op::And   ? lv::bitAnd(x, y)
                    : op == Op::Or  ? lv::bitOr(x, y)
                    : op == Op::Xor ? lv::bitXor(x, y)
                                    : lv::bitXnor(x, y));
  }
  if (same(a, b)) return op == Op::And || op == Op::Or ? a : filled(a.width, op == Op::Xor ? '0' : '1');
  if (isConst(a)) std::swap(a, b);
  bool anyConst = false;
  for (const Chunk& c : of(b)) anyConst = anyConst || c.wire == kConstWire;
  for (const Chunk& c : of(a)) anyConst = anyConst || c.wire == kConstWire;
  if (!anyConst) return raw(op, 0, a.width, {a, b});
  // Runs of constant bits decide or drop out; what is left is one cell per run.
  struct Run {
    uint32_t lo, width;
    char k;  // the constant's bit, or 0
    bool constIsA;
  };
  std::vector<Run> runs;
  walk(chunks, a, b, [&](uint32_t pos, uint32_t w, Chunk ca, Chunk cb) {
    if (ca.wire != kConstWire && cb.wire != kConstWire) {
      if (!runs.empty() && runs.back().k == 0)
        runs.back().width += w;
      else
        runs.push_back({pos, w, 0, false});
      return;
    }
    const bool constIsA = ca.wire == kConstWire && cb.wire != kConstWire;
    const Chunk& k = constIsA ? ca : cb;
    for (uint32_t i = 0; i < w; ++i) {
      const char v = bits[k.lo + i];
      if (!runs.empty() && runs.back().k == v && runs.back().constIsA == constIsA)
        ++runs.back().width;
      else
        runs.push_back({pos + i, 1, v, constIsA});
    }
  });
  std::vector<Sig> out;
  for (const Run& r : runs) {
    const Sig x = slice(a, r.lo, r.width), y = slice(b, r.lo, r.width);
    if (r.k == 0) {
      out.push_back(raw(op, 0, r.width, {x, y}));
      continue;
    }
    const Sig other = r.constIsA ? y : x;
    if (isConst(other)) {
      out.push_back(bitwise(op, x, y));
      continue;
    }
    const bool unknown = r.k > '1';
    switch (op) {
      case Op::And:
        out.push_back(r.k == '1' ? other : filled(r.width, '0'));
        break;  // an x counts as 0, as `if` takes it
      case Op::Or: out.push_back(r.k != '1' ? other : filled(r.width, '1')); break;
      default:
        out.push_back(unknown ? filled(r.width, 'x') : (r.k == '1') == (op == Op::Xor) ? bitNot(other) : other);
        break;
    }
  }
  return concat(out);
}

namespace {
// k when v is 2**k, else -1.
int powerOfTwo(const LogicVec& v) {
  if (v.hasUnknown()) return -1;
  int at = -1;
  for (uint32_t i = 0; i < v.words(); ++i)
    if (uint64_t w = v.a()[i]) {
      if (at >= 0 || (w & (w - 1))) return -1;
      at = static_cast<int>(i * 64 + static_cast<uint32_t>(std::countr_zero(w)));
    }
  return at;
}
}  // namespace

Sig Net::arith(Op op, Sig a, Sig b, bool sgn) {
  const uint32_t w = a.width;
  if (isConst(a) && isConst(b)) {
    const LogicVec x = value(a), y = value(b);
    return constant(op == Op::Add   ? lv::add(x, y)
                    : op == Op::Sub ? lv::sub(x, y)
                    : op == Op::Mul ? lv::mul(x, y)
                    : op == Op::Div ? lv::div(x, y, sgn)
                                    : lv::mod(x, y, sgn));
  }
  if (hasUnknown(a) || hasUnknown(b)) return filled(w, 'x');
  if (op == Op::Mul && isConst(a)) std::swap(a, b);
  if (isFilled(b, '0')) {
    if (op == Op::Add || op == Op::Sub) return a;
    return op == Op::Mul ? b : filled(w, 'x');
  }
  if (op == Op::Add && isFilled(a, '0')) return b;
  if (isConst(b) && (op == Op::Mul || (!sgn && (op == Op::Div || op == Op::Mod)))) {
    if (int k = powerOfTwo(value(b)); k >= 0) {
      const uint32_t n = static_cast<uint32_t>(k);
      if (op == Op::Mul) return concat({filled(n, '0'), slice(a, 0, w - n)});
      if (op == Op::Div) return concat({slice(a, n, w - n), filled(n, '0')});
      return concat({slice(a, 0, n), filled(w - n, '0')});
    }
  }
  if (op == Op::Div || op == Op::Mod) {  // the sign is part of the operation
    narrow(a, b, sgn);
  } else {
    Sig ua = a, ub = b, sa = a, sb = b;
    bool no = false, yes = true;
    narrow(ua, ub, no);
    narrow(sa, sb, yes);
    sgn = sa.width + sb.width < ua.width + ub.width;
    a = sgn ? sa : ua, b = sgn ? sb : ub;
  }
  return raw(op, sgn ? F_Signed | F_BSigned : 0, w, {a, b});
}

Sig Net::neg(Sig a) {
  if (isConst(a)) return constant(lv::neg(value(a)));
  if (hasUnknown(a)) return filled(a.width, 'x');
  Sig sa = a, sb = a, ua = a, ub = a;
  bool yes = true, no = false;
  narrow(sa, sb, yes);
  narrow(ua, ub, no);
  return sa.width < ua.width ? raw(Op::Neg, F_Signed, a.width, {sa}) : raw(Op::Neg, 0, a.width, {ua});
}

Sig Net::power(Sig a, bool aSigned, Sig b, bool bSigned) {
  const uint32_t w = a.width;
  if (isConst(a) && isConst(b)) return constant(lv::pow(value(a), aSigned, value(b), bSigned));
  if (hasUnknown(a) || hasUnknown(b)) return filled(w, 'x');
  if (isConst(b)) {
    int64_t n = 0;
    if (toInt(b, bSigned, n) && n >= 0 && n <= 16) {
      Sig r = number(w, 1);
      for (int64_t i = 0; i < n; ++i) r = arith(Op::Mul, r, a, false);
      return r;
    }
  }
  if (isConst(a) && !bSigned) {
    if (value(a).isZero() || (aSigned && value(a).msb() == Bit::One))
      return raw(Op::Pow, aSigned ? F_Signed : 0, w, {a, b});
    if (int k = powerOfTwo(value(a)); k >= 0) {  // 2**k ** b = 1 << (k * b)
      if (k == 0) return a;
      const uint32_t wide = b.width + 32;
      return shift(Op::Shl, number(w, 1),
                   arith(Op::Mul, extend(b, wide, false), number(wide, static_cast<uint64_t>(k)), false));
    }
  }
  if (b.width <= 8) {  // by squares: Yosys has the cell $pow, but nothing to map it to
    Sig r = number(w, 1), square = a;
    const uint32_t digits = b.width - (bSigned ? 1 : 0);
    for (uint32_t i = 0; i < digits; ++i) {
      r = mux(slice(b, i, 1), r, arith(Op::Mul, r, square, false));
      if (i + 1 < digits) square = arith(Op::Mul, square, square, false);
    }
    if (!bSigned) return r;
    // Table 5-6, a negative exponent: 1 and -1 have inverses, the others give 0.
    const Sig one = number(w, 1), minus = filled(w, '1');
    Sig inverse = mux(compare(Op::Eq, a, one, false), filled(w, '0'), one);
    if (aSigned && w > 1) inverse = mux(compare(Op::Eq, a, minus, false), inverse, mux(slice(b, 0, 1), one, minus));
    return mux(slice(b, b.width - 1, 1), r, inverse);
  }
  return raw(Op::Pow, static_cast<uint8_t>((aSigned ? F_Signed : 0) | (bSigned ? F_BSigned : 0)), w, {a, b});
}

Sig Net::compare(Op op, Sig a, Sig b, bool sgn) {
  if (isConst(a) && isConst(b)) {
    const LogicVec x = value(a), y = value(b);
    Bit r = Bit::X;
    switch (op) {
      case Op::Lt: r = lv::lt(x, y, sgn); break;
      case Op::Le: r = lv::le(x, y, sgn); break;
      case Op::Gt: r = lv::lt(y, x, sgn); break;
      case Op::Ge: r = lv::le(y, x, sgn); break;
      case Op::Eq: r = lv::eq(x, y); break;
      case Op::Ne: r = lv::invert(lv::eq(x, y)); break;
      default: r = lv::caseEq(x, y) == (op == Op::Eqx) ? Bit::One : Bit::Zero; break;
    }
    return constant(LogicVec::fromBit(r));
  }
  if (op == Op::Lt || op == Op::Le || op == Op::Gt || op == Op::Ge) {
    if (hasUnknown(a) || hasUnknown(b)) return filled(1, 'x');
    if (same(a, b)) return bit(op == Op::Le || op == Op::Ge);
    narrow(a, b, sgn);
    if (const Sig wide = a.width > b.width ? a : b;
        a.width != b.width && isConst(wide)) {  // a constant beyond what the other side can be
      const bool below = sgn && bitAt(wide, wide.width - 1) == '1';
      return bit(((a.width > b.width) != below) == (op == Op::Gt || op == Op::Ge));
    }
    return raw(op, sgn ? F_Signed | F_BSigned : 0, 1, {a, b});
  }
  // Equality: bits that are equal by construction drop out, constants that differ decide.
  const bool exact = op == Op::Eqx || op == Op::Nex, equal = op == Op::Eq || op == Op::Eqx;
  bool differ = false;
  std::vector<std::pair<uint32_t, uint32_t>> left;  // (position, width)
  auto keep = [&](uint32_t pos, uint32_t w) {
    if (!left.empty() && left.back().first + left.back().second == pos)
      left.back().second += w;
    else
      left.emplace_back(pos, w);
  };
  walk(chunks, a, b, [&](uint32_t pos, uint32_t w, const Chunk& ca, const Chunk& cb) {
    const bool ka = ca.wire == kConstWire, kb = cb.wire == kConstWire;
    if (!ka && !kb) {
      if (ca.wire != cb.wire || ca.lo != cb.lo) keep(pos, w);
      return;
    }
    for (uint32_t i = 0; i < w; ++i) {
      const char x = ka ? bits[ca.lo + i] : '0', y = kb ? bits[cb.lo + i] : '0';
      if (exact ? (x > '1' || y > '1') && !(ka && kb && x == y) : x > '1' || y > '1') {
        differ = differ || exact;  // hardware has no x: a signal never equals one (===); x with == is anything
        continue;
      }
      if (ka && kb)
        differ = differ || x != y;
      else
        keep(pos + i, 1);
    }
  });
  if (differ || left.empty()) return bit(differ ? !equal : equal);
  std::vector<Sig> xa, xb;
  for (auto [lo, w] : left) xa.push_back(slice(a, lo, w)), xb.push_back(slice(b, lo, w));
  a = concat(xa), b = concat(xb);
  if (isConst(a)) std::swap(a, b);
  if (a.width == 1) {
    if (isConst(b)) return (bitAt(b, 0) == '1') == equal ? a : bitNot(a);
    return bitwise(equal ? Op::Xnor : Op::Xor, a, b);
  }
  return raw(op, 0, 1, {a, b});
}

Sig Net::shift(Op op, Sig a, Sig amount) {
  const uint32_t w = a.width;
  if (isConst(amount)) {
    if (hasUnknown(amount)) return filled(w, 'x');
    uint64_t n = 0;
    if (!lv::toUint64(value(amount), n) || n > w) n = w;
    const uint32_t k = static_cast<uint32_t>(n);
    if (op == Op::Shl) return concat({filled(k, '0'), slice(a, 0, w - k)});
    return concat({slice(a, k, w - k), op == Op::Sshr ? repeat(slice(a, w - 1, 1), k) : filled(k, '0')});
  }
  if (hasUnknown(amount)) return filled(w, 'x');
  bool no = false;
  Sig unused = amount;
  narrow(amount, unused, no);
  if (op != Op::Sshr) {
    unused = a;
    narrow(a, unused, no);
  }
  return raw(op, op == Op::Sshr ? F_Signed : 0, w, {a, amount});
}

Net::Affine Net::affine(Sig s, bool sgn) {
  constexpr int64_t kLarge = int64_t(1) << 20;
  uint32_t lo = 0, hi = s.width;  // the bits between constant zeros
  while (hi > 1 && bitAt(s, hi - 1) == '0') --hi, sgn = false;
  while (lo + 1 < hi && lo < 20 && bitAt(s, lo) == '0') ++lo;
  const Affine plain{slice(s, lo, hi - lo), sgn, int64_t(1) << lo, 0};
  if (plain.of.n != 1) return plain;
  const Chunk out = chunks[plain.of.at];
  const Cell* d = driver(out.wire);
  if (!d || out.lo != 0 || (d->op != Op::Add && d->op != Op::Sub && d->op != Op::Mul)) return plain;
  const Cell cell = *d;
  const bool first = isConst(cell.in[0]), cellSigned = cell.flags & F_Signed;
  int64_t v = 0;
  if (!toInt(cell.in[first ? 0 : 1], cellSigned, v) || std::abs(v) > kLarge) return plain;
  Affine r = affine(cell.in[first ? 1 : 0], cellSigned);
  if (cell.op == Op::Mul)
    r.k *= v, r.c *= v;
  else if (cell.op == Op::Add)
    r.c += v;
  else if (first)
    r.k = -r.k, r.c = v - r.c;
  else
    r.c -= v;
  const auto large = [&] {
    return std::abs(r.k) > kLarge || std::abs(r.c) > (kLarge << 20);
  };
  if (r.of.width > 40 || r.k == 0 || large()) return plain;
  r.k <<= lo, r.c <<= lo;
  if (large()) return plain;
  // The cell keeps the low bits: the value itself where all of its values fit.
  const uint32_t w = std::min(plain.of.width + lo, 62u);
  const int64_t one = r.k * r.least() + r.c, other = r.k * r.most() + r.c;
  const int64_t least = sgn ? -(int64_t(1) << (w - 1)) : 0, most = (int64_t(1) << (sgn ? w - 1 : w)) - 1;
  return std::min(one, other) < least || std::max(one, other) > most ? plain : r;
}

// Arithmetic on the position goes into the order of what is chosen from: the words side by side, the
// first one first, each at a power of two. What is outside of `a` is x, so any word may be read there.
Sig Net::shiftx(Sig a, Sig low, bool lowSigned, uint32_t width) {
  if (isConst(low)) {
    int64_t at = 0;
    if (hasUnknown(low)) return filled(width, 'x');
    if (!toInt(low, lowSigned, at)) return filled(width, 'x');
    return select(a, std::clamp<int64_t>(at, -(int64_t(1) << 40), int64_t(1) << 40), width);
  }
  if (hasUnknown(low)) return filled(width, 'x');
  Affine p = affine(low, lowSigned);
  const auto down = [](int64_t x, int64_t y) {  // x / y, rounded down; y > 0
    return x / y - (x % y < 0);
  };
  if (p.of.width <= 40) {
    // The values of `of` that read something of `a`.
    const int64_t step = std::abs(p.k), lowest = 1 - int64_t(width), highest = int64_t(a.width) - 1;
    int64_t first = p.k > 0 ? -down(p.c - lowest, step) : -down(highest - p.c, step);
    int64_t last = p.k > 0 ? down(highest - p.c, step) : down(p.c - lowest, step);
    first = std::max(first, p.least()), last = std::min(last, p.most());
    if (first > last) return filled(width, 'x');
    if (first >= 0) {
      const uint32_t digits = std::max(1, 64 - std::countl_zero(static_cast<uint64_t>(last)));
      p.of = slice(p.of, 0, std::min(digits, p.of.width));
      if (p.k < 0) {  // ~of counts from the other end
        const int64_t top = (int64_t(1) << p.of.width) - 1;
        p.of = bitNot(p.of);
        p.c += p.k * top, p.k = step;
        last = top - first;
      }
      const uint32_t room = std::bit_ceil(width);
      if (step >= width && (last + 1) * room <= 2 * int64_t(a.width)) {
        std::vector<Sig> words;
        for (int64_t v = 0; v <= last; ++v) {
          words.push_back(select(a, p.k * v + p.c, width));
          if (v < last) words.push_back(filled(room - width, 'x'));
        }
        const Sig table = concat(words);
        return raw(Op::Shiftx, 0, width,
                   {table, concat({filled(static_cast<uint32_t>(std::countr_zero(room)), '0'), p.of})});
      }
    }
  }
  Sig unused = low;
  narrow(low, unused, lowSigned);
  return raw(Op::Shiftx, lowSigned ? F_BSigned : 0, width, {a, low});
}

Sig Net::reduce(Op op, Sig a) {
  if (isConst(a)) {
    const LogicVec v = value(a);
    return constant(LogicVec::fromBit(op == Op::ReduceAnd   ? lv::redAnd(v)
                                      : op == Op::ReduceXor ? lv::redXor(v)
                                                            : lv::redOr(v)));
  }
  bool odd = false, decided = false, unknown = false;
  std::vector<Sig> left;
  uint32_t pos = 0;
  for (uint32_t i = 0; i < a.n; ++i) {
    const Chunk c = chunks[a.at + i];
    if (c.wire != kConstWire) {
      left.push_back(slice(a, pos, c.width));
    } else {
      for (uint32_t k = 0; k < c.width; ++k) {
        const char v = bits[c.lo + k];
        if (v > '1')
          unknown = true;
        else if (op == Op::ReduceXor)
          odd ^= v == '1';
        else if ((v == '1') == (op != Op::ReduceAnd))
          decided = true;
      }
    }
    pos += c.width;
  }
  if (op == Op::ReduceXor) {
    if (unknown) return filled(1, 'x');
    const Sig s = concat(left), r = s.width == 1 ? s : raw(Op::ReduceXor, 0, 1, {s});
    return odd ? bitNot(r) : r;
  }
  if (decided) return bit(op != Op::ReduceAnd);
  const Sig s = concat(left);
  return s.width == 1 ? s : raw(op, 0, 1, {s});
}

Sig Net::truth(Sig a) {
  return a.width == 1 && !isConst(a) ? a : reduce(Op::ReduceBool, a);
}

Sig Net::andBit(Sig a, Sig b) {
  if (isConst(a)) std::swap(a, b);
  if (isConst(b)) return bitAt(b, 0) == '1' ? a : bitAt(b, 0) == '0' ? b : bitwise(Op::And, a, b);
  return bitwise(Op::And, a, b);
}
Sig Net::orBit(Sig a, Sig b) {
  if (isConst(a)) std::swap(a, b);
  if (isConst(b)) return bitAt(b, 0) == '0' ? a : bitAt(b, 0) == '1' ? b : bitwise(Op::Or, a, b);
  return bitwise(Op::Or, a, b);
}
Sig Net::muxBit(Sig s, Sig a, Sig b) {
  if (isConst(s) || same(a, b)) return mux(s, a, b);
  const char ka = bitAt(a, 0), kb = bitAt(b, 0);
  if (ka == '0') return andBit(s, b);
  if (ka == '1') return orBit(bitNot(s), b);
  if (kb == '0') return andBit(bitNot(s), a);
  if (kb == '1') return orBit(s, a);
  return mux(s, a, b);
}

// ---- multiplexers -----------------------------------------------------------------------------
Sig Net::muxRun(Sig s, Sig a, Sig b) {
  // A value already chosen by the same select.
  auto through = [&](Sig v, bool one) {
    if (v.n != 1) return v;
    const Chunk c = chunks[v.at];
    const Cell* d = driver(c.wire);
    if (!d || d->op != Op::Mux || !same(d->in[2], s)) return v;
    return slice(d->in[one ? 1 : 0], c.lo, c.width);
  };
  a = through(a, false), b = through(b, true);
  if (same(a, b)) return a;
  if (isFilled(a, '0') && isFilled(b, '1')) return repeat(s, a.width);  // an enable per bit
  if (isFilled(a, '1') && isFilled(b, '0')) return repeat(bitNot(s), a.width);
  return raw(Op::Mux, 0, a.width, {a, b, s});
}

Sig Net::mux(Sig s, Sig a, Sig b) {
  if (isConst(s)) return bitAt(s, 0) == '1' ? b : a;
  if (same(a, b)) return a;
  struct Run {
    uint32_t lo, width;
    uint8_t take;  // 0: a, 1: b, 2: choose
  };
  std::vector<Run> runs;
  walk(chunks, a, b, [&](uint32_t pos, uint32_t w, const Chunk& ca, const Chunk& cb) {
    auto allX = [&](const Chunk& c) {
      if (c.wire != kConstWire) return false;
      for (uint32_t i = 0; i < w; ++i)
        if (bits[c.lo + i] != 'x') return false;
      return true;
    };
    uint8_t take = 2;
    if (ca.wire == cb.wire && (ca.wire == kConstWire ? bits.compare(ca.lo, w, bits, cb.lo, w) == 0 : ca.lo == cb.lo))
      take = 0;
    else if (allX(ca))
      take = 1;
    else if (allX(cb))
      take = 0;
    if (!runs.empty() && runs.back().take == take)
      runs.back().width += w;
    else
      runs.push_back({pos, w, take});
  });
  if (runs.size() == 1) return runs[0].take == 0 ? a : runs[0].take == 1 ? b : muxRun(s, a, b);
  std::vector<Sig> out;
  for (const Run& r : runs) {
    const Sig x = slice(a, r.lo, r.width), y = slice(b, r.lo, r.width);
    out.push_back(r.take == 0 ? x : r.take == 1 ? y : muxRun(s, x, y));
  }
  return concat(out);
}

Sig Net::pmux(std::span<const Arm> arms, Sig other) {
  std::vector<Arm> live;
  for (const Arm& a : arms) {
    if (isConst(a.sel)) {
      if (bitAt(a.sel, 0) == '1') return a.val;
      continue;
    }
    if (!same(a.val, other)) live.push_back(a);
  }
  if (live.empty()) return other;
  if (live.size() == 1) return mux(live[0].sel, other, live[0].val);
  // Where the arms differ from `other`: runs of bits, joined where they overlap.
  std::vector<std::pair<uint32_t, uint32_t>> spans;  // [lo, hi)
  for (const Arm& a : live) {
    const size_t first = spans.size();
    walk(chunks, a.val, other, [&](uint32_t pos, uint32_t w, const Chunk& ca, const Chunk& cb) {
      if (ca.wire == cb.wire && (ca.wire == kConstWire ? bits.compare(ca.lo, w, bits, cb.lo, w) == 0 : ca.lo == cb.lo))
        return;
      if (spans.size() > first && spans.back().second == pos)
        spans.back().second += w;
      else
        spans.emplace_back(pos, pos + w);
    });
  }
  std::sort(spans.begin(), spans.end());
  size_t n = 0;
  for (size_t i = 1; i < spans.size(); ++i) {
    if (spans[i].first < spans[n].second)
      spans[n].second = std::max(spans[n].second, spans[i].second);
    else
      spans[++n] = spans[i];
  }
  spans.resize(n + 1);
  std::vector<Sig> out;
  uint32_t pos = 0;
  for (auto [lo, hi] : spans) {
    if (lo > pos) out.push_back(slice(other, pos, lo - pos));
    pos = hi;
    Sig rest = slice(other, lo, hi - lo);
    std::vector<Sig> sel, val;
    for (const Arm& a : live) {
      const Sig v = slice(a.val, lo, hi - lo);
      if (same(v, rest) || isFilled(v, 'x')) continue;
      sel.push_back(a.sel), val.push_back(v);
    }
    if (!sel.empty() && isFilled(rest, 'x')) {  // none selected: anything, so the last arm may be the rest
      rest = val.back();
      sel.pop_back(), val.pop_back();
      for (size_t i = sel.size(); i-- > 0;)
        if (same(val[i], rest))
          sel.erase(sel.begin() + static_cast<ptrdiff_t>(i)), val.erase(val.begin() + static_cast<ptrdiff_t>(i));
    }
    if (sel.empty())
      out.push_back(rest);
    else if (sel.size() == 1)
      out.push_back(mux(sel[0], rest, val[0]));
    else
      out.push_back(raw(Op::Pmux, 0, hi - lo, {rest, concat(val), concat(sel)}));
  }
  if (pos < other.width) out.push_back(slice(other, pos, other.width - pos));
  return concat(out);
}

Sig Net::lut(Sig in, const std::string& given) {
  // Inputs that do not matter go; x takes the side that makes them not matter.
  std::string table = given;
  std::vector<Sig> keep;
  uint32_t kept = 0;
  for (uint32_t i = 0; i < in.width; ++i) {
    const size_t half = size_t(1) << kept;  // inputs below are kept already
    const char known = bitAt(in, i);
    bool needed = known != '0' && known != '1';
    if (needed) {
      needed = false;
      for (size_t v = 0; v < table.size() && !needed; ++v)
        if (!(v & half)) needed = table[v] != 'x' && table[v | half] != 'x' && table[v] != table[v | half];
    }
    if (needed) {
      keep.push_back(slice(in, i, 1));
      ++kept;
      continue;
    }
    std::string less;
    for (size_t v = 0; v < table.size(); ++v)
      if (!(v & half))
        less += known == '1' ? table[v | half] : known == '0' || table[v] != 'x' ? table[v] : table[v | half];
    table = std::move(less);
  }
  if (kept == 0) return filled(1, table[0]);
  for (char& c : table)
    if (c == 'x') c = '0';
  if (kept == 1) return table[0] == '0' ? keep[0] : bitNot(keep[0]);
  const uint32_t at = static_cast<uint32_t>(bits.size());
  bits += table;
  return raw(Op::Lut, 0, 1, {concat(keep), make({Chunk{kConstWire, at, static_cast<uint32_t>(table.size())}})});
}

Sig Net::memrd(uint32_t memory, Sig addr, uint32_t width) {
  return raw(Op::Memrd, 0, width, {addr}, memory);
}

// ---- choices by one signal --------------------------------------------------------------------
// Whether `s` says that one signal, `of` where that is given, has one of some values, which are appended.
bool Net::isOneOf(Sig s, Sig& of, std::vector<std::string>& values) const {
  const Cell* d = s.n == 1 && s.width == 1 ? driver(chunks[s.at].wire) : nullptr;
  if (!d || wires[d->out].width != 1) return false;
  if (d->op == Op::Or) return isOneOf(d->in[0], of, values) && isOneOf(d->in[1], of, values);
  if (d->op != Op::Eq || !isConst(d->in[1]) || (of.width && !same(of, d->in[0]))) return false;
  of = d->in[0];
  std::string& v = values.emplace_back();
  for (const Chunk& c : this->of(d->in[1])) v.append(bits, c.lo, c.width);
  return true;
}

void Net::parallelChoices() {
  constexpr size_t kFewest = 4;  // below, two or three multiplexers in a row are smaller
  std::vector<uint8_t> absorbed(cells.size(), 0);
  for (size_t id = cells.size(); id-- > 0;) {
    if (cells[id].op != Op::Mux || absorbed[id]) continue;
    std::vector<Sig> sel, val;
    std::vector<std::string> values;
    std::unordered_set<std::string> taken;
    std::vector<uint32_t> chain;
    Sig by, rest = whole(cells[id].out);
    const uint32_t width = rest.width;
    while (rest.n == 1) {
      const Chunk c = chunks[rest.at];
      const Cell* d = driver(c.wire);
      if (!d || d->op != Op::Mux) break;
      const Cell cell = *d;
      values.clear();
      if (!isOneOf(cell.in[2], by, values) ||
          !std::ranges::all_of(values, [&](const std::string& v) { return taken.insert(v).second; }))
        break;
      sel.push_back(cell.in[2]), val.push_back(slice(cell.in[1], c.lo, width));
      if (c.lo == 0 && wires[c.wire].width == width) chain.push_back(wires[c.wire].cell);
      rest = slice(cell.in[0], c.lo, width);
    }
    if (sel.size() < kFewest) continue;
    for (uint32_t c : chain) absorbed[c] = 1;
    size_t n = 0;
    for (size_t i = 0; i < sel.size(); ++i)
      if (!same(val[i], rest)) sel[n] = sel[i], val[n++] = val[i];
    sel.resize(n), val.resize(n);
    Cell& c = cells[id];
    c.op = n > 1 ? Op::Pmux : Op::Mux;  // (n > 0: a choice between equals was never made a cell)
    c.in[0] = rest, c.in[1] = concat(val), c.in[2] = concat(sel);
  }
}

// ---- cofactors --------------------------------------------------------------------------------
Sig Net::rebuild(const Cell& c, const Sig* in, uint32_t w) {
  const bool sgn = c.flags & F_Signed;
  switch (c.op) {
    case Op::Not: return bitNot(in[0]);
    case Op::And:
    case Op::Or:
    case Op::Xor:
    case Op::Xnor: return bitwise(c.op, in[0], in[1]);
    case Op::Neg: return neg(extend(in[0], w, sgn));
    case Op::ReduceAnd:
    case Op::ReduceOr:
    case Op::ReduceXor:
    case Op::ReduceBool: return reduce(c.op, in[0]);
    case Op::Add:
    case Op::Sub:
    case Op::Mul:
    case Op::Div:
    case Op::Mod: return arith(c.op, extend(in[0], w, sgn), extend(in[1], w, sgn), sgn);
    case Op::Lt:
    case Op::Le:
    case Op::Gt:
    case Op::Ge: {
      const uint32_t m = std::max(in[0].width, in[1].width);
      return compare(c.op, extend(in[0], m, sgn), extend(in[1], m, sgn), sgn);
    }
    case Op::Eq:
    case Op::Ne:
    case Op::Eqx:
    case Op::Nex: return compare(c.op, in[0], in[1], false);
    case Op::Pow: return power(in[0], sgn, in[1], c.flags & F_BSigned);
    case Op::Shl:
    case Op::Shr:
    case Op::Sshr: return shift(c.op, extend(in[0], w, false), in[1]);
    case Op::Shiftx: return shiftx(in[0], in[1], c.flags & F_BSigned, w);
    case Op::Mux: return mux(in[2], in[0], in[1]);
    case Op::Pmux: {
      std::vector<Arm> arms;
      for (uint32_t i = 0; i < in[2].width; ++i) arms.push_back({slice(in[2], i, 1), slice(in[1], i * w, w)});
      return pmux(arms, in[0]);
    }
    case Op::Lut: {
      std::string table;
      for (uint32_t i = 0; i < in[1].width; ++i) table += bitAt(in[1], i);
      return lut(in[0], table);
    }
    case Op::Memrd: return memrd(c.aux, in[0], w);
    default: break;
  }
  VAMS_ASSERT(false);
  return in[0];
}

Sig Net::cofactor(Sig s, Cofactor& f) {
  std::vector<Sig> out;
  bool changed = false;
  uint32_t pos = 0;
  for (uint32_t i = 0; i < s.n; ++i) {
    const Chunk c = chunks[s.at + i];
    const Sig self = slice(s, pos, c.width);
    pos += c.width;
    if (c.wire == f.wire && f.bit >= c.lo && f.bit < c.lo + c.width) {
      out.push_back(replace(self, f.bit - c.lo, filled(1, f.value)));
      changed = true;
      continue;
    }
    if (!driver(c.wire)) {
      out.push_back(self);
      continue;
    }
    const uint32_t id = wires[c.wire].cell;
    auto it = f.memo.find(id);
    if (it == f.memo.end()) {
      const Cell cell = cells[id];
      Sig in[5];
      bool any = false;
      for (uint32_t k = 0; k < 3; ++k) {
        in[k] = cell.in[k].width ? cofactor(cell.in[k], f) : cell.in[k];
        any = any || (in[k].width && !same(in[k], cell.in[k]));
      }
      const uint32_t saved = node;
      node = cell.node;
      it = f.memo.emplace(id, any ? rebuild(cell, in, wires[cell.out].width) : whole(cell.out)).first;
      node = saved;
    }
    const Sig part = slice(it->second, c.lo, c.width);
    changed = changed || !same(part, self);
    out.push_back(part);
  }
  return changed ? concat(out) : s;
}

bool Net::dependsCell(uint32_t id, uint32_t wire, uint32_t bit, std::unordered_map<uint32_t, bool>& memo) const {
  if (auto it = memo.find(id); it != memo.end()) return it->second;
  bool found = false;
  for (uint32_t k = 0; k < 3 && !found; ++k)
    found = cells[id].in[k].width && dependsOn(cells[id].in[k], wire, bit, memo);
  memo[id] = found;
  return found;
}
bool Net::dependsOn(Sig s, uint32_t wire, uint32_t bit, std::unordered_map<uint32_t, bool>& memo) const {
  for (uint32_t i = 0; i < s.n; ++i) {
    const Chunk c = chunks[s.at + i];
    if (c.wire == wire && bit >= c.lo && bit < c.lo + c.width) return true;
    if (driver(c.wire) && dependsCell(wires[c.wire].cell, wire, bit, memo)) return true;
  }
  return false;
}

// ---- values with holes ------------------------------------------------------------------------
struct Net::PartState {
  const Hole& h;
  std::vector<uint32_t> at;                                // the cuts
  std::unordered_map<uint64_t, char> seen;                 // (cell, position of its bit 0)
  std::unordered_map<uint64_t, std::pair<Sig, Sig>> memo;  // (cell, position), for the part `lo`
};

bool Net::isHole(const Chunk& c, uint32_t pos, const Hole& h) const {
  if (h.kind == Hole::Z) return c.wire == kConstWire && bits[c.lo] == 'z';
  return c.wire != kConstWire && c.wire >= h.wire && c.wire - h.wire < h.count &&
         uint64_t(c.wire - h.wire) * h.width + c.lo == pos;
}

void Net::cuts(Sig s, uint32_t pos, PartState& st) {
  for (uint32_t i = 0; i < s.n; ++i) {
    const Chunk c = chunks[s.at + i];
    if (c.wire == kConstWire && st.h.kind == Hole::Z) {
      for (uint32_t k = 0; k < c.width; ++k)
        if (k == 0 || (bits[c.lo + k] == 'z') != (bits[c.lo + k - 1] == 'z')) st.at.push_back(pos + k);
      st.at.push_back(pos + c.width);
    } else if (isHole(c, pos, st.h)) {
      st.at.push_back(pos), st.at.push_back(pos + c.width);
    } else if (const Cell* d = driver(c.wire); d && (d->op == Op::Mux || d->op == Op::Pmux)) {
      st.at.push_back(pos), st.at.push_back(pos + c.width);
      const uint32_t w = wires[c.wire].width, base = pos - c.lo;  // may wrap: only compared
      if (st.seen.emplace((uint64_t(wires[c.wire].cell) << 32) | base, 1).second && pos >= c.lo) {
        const Cell cell = *d;
        cuts(cell.in[0], base, st);
        for (uint32_t k = 0; k * w < cell.in[1].width; ++k) cuts(slice(cell.in[1], k * w, w), base, st);
      } else if (pos < c.lo) {  // the cell starts below the value: its slice only
        const Cell cell = *d;
        cuts(slice(cell.in[0], c.lo, c.width), pos, st);
        for (uint32_t k = 0; k * w < cell.in[1].width; ++k) cuts(slice(cell.in[1], k * w + c.lo, c.width), pos, st);
      }
    }
    pos += c.width;
  }
}

// (enable, value) of a run of bits with one structure. A hole has the value x.
std::pair<Sig, Sig> Net::held(Sig s, uint32_t pos, PartState& st) {
  if (s.n == 1) {
    const Chunk c = chunks[s.at];
    if (isHole(c, pos, st.h)) return {bit(false), filled(s.width, 'x')};
    const Cell* d = driver(c.wire);
    if (d && (d->op == Op::Mux || d->op == Op::Pmux)) {
      const uint64_t key = (uint64_t(wires[c.wire].cell) << 32) | c.lo;
      if (auto it = st.memo.find(key); it != st.memo.end()) return it->second;
      const Cell cell = *d;
      const uint32_t w = wires[c.wire].width;
      const uint32_t saved = node;
      node = cell.node;
      std::pair<Sig, Sig> r;
      const auto a = held(slice(cell.in[0], c.lo, c.width), pos, st);
      if (cell.op == Op::Mux) {
        const auto b = held(slice(cell.in[1], c.lo, c.width), pos, st);
        if (isFilled(a.first, '1') && isFilled(b.first, '1'))
          r = {bit(true), s};
        else if (isFilled(a.first, '0') && isFilled(b.first, '0'))
          r = {bit(false), filled(s.width, 'x')};
        else if (isFilled(a.first, '0'))
          r = {andBit(cell.in[2], b.first), b.second};
        else if (isFilled(b.first, '0'))
          r = {andBit(bitNot(cell.in[2]), a.first), a.second};
        else
          r = {muxBit(cell.in[2], a.first, b.first), mux(cell.in[2], a.second, b.second)};
      } else {
        std::vector<Arm> data, on;
        std::vector<Sig> loads, holds;  // selects of the arms that differ from the rest
        bool plain = true, all = isFilled(a.first, '1');
        for (uint32_t k = 0; k < cell.in[2].width; ++k) {
          const Sig sel = slice(cell.in[2], k, 1);
          const auto b = held(slice(cell.in[1], k * w + c.lo, c.width), pos, st);
          const bool one = isFilled(b.first, '1'), zero = isFilled(b.first, '0');
          all = all && one;
          plain = plain && (one || zero);
          if (one) loads.push_back(sel);
          if (zero)
            holds.push_back(sel);
          else
            data.push_back({sel, b.second});
          on.push_back({sel, b.first});
        }
        const bool aOne = isFilled(a.first, '1'), aZero = isFilled(a.first, '0');
        if (all)
          r = {bit(true), s};
        else if (plain && aZero && loads.empty())
          r = {bit(false), filled(s.width, 'x')};
        else {
          const Sig d2 = pmux(data, a.second);
          if (plain && aZero)
            r = {reduce(Op::ReduceOr, concat(loads)), d2};
          else if (plain && aOne)
            r = {bitNot(reduce(Op::ReduceOr, concat(holds))), d2};
          else
            r = {pmux(on, a.first), d2};
        }
      }
      node = saved;
      st.memo[key] = r;
      return r;
    }
  }
  return {bit(true), s};
}

bool Net::picksConstants(Sig s, uint32_t pos, const Hole& h, std::unordered_set<uint64_t>& seen) {
  for (uint32_t i = 0; i < s.n; ++i) {
    const Chunk c = chunks[s.at + i];
    if (c.wire != kConstWire && !isHole(c, pos, h)) {
      const Cell* d = driver(c.wire);
      if (!d || (d->op != Op::Mux && d->op != Op::Pmux)) return false;
      if (seen.insert((uint64_t(c.wire) << 32) | pos).second) {
        const Cell cell = *d;
        const uint32_t w = wires[c.wire].width;
        if (!picksConstants(slice(cell.in[0], c.lo, c.width), pos, h, seen)) return false;
        for (uint32_t k = 0; k * w < cell.in[1].width; ++k)
          if (!picksConstants(slice(cell.in[1], k * w + c.lo, c.width), pos, h, seen)) return false;
      }
    }
    pos += c.width;
  }
  return true;
}

Sig Net::withoutResets(Sig s, const Hole& h, std::vector<Reset>& out) {
  std::vector<Sig> rest;
  // Appends bits [pos, pos + v.width); `given`: the reset they are under already.
  auto peel = [&](auto&& self, Sig v, uint32_t pos, Reset given) -> void {
    const Cell* d = v.n == 1 ? driver(chunks[v.at].wire) : nullptr;
    if (v.n > 1) {
      for (uint32_t i = 0, lo = 0; i < v.n; ++i) {
        const uint32_t w = chunks[v.at + i].width;
        self(self, slice(v, lo, w), pos + lo,
             given.on.width ? Reset{0, 0, given.on, slice(given.value, lo, w)} : given);
        lo += w;
      }
      return;
    }
    if (d && d->op == Op::Mux) {
      const Cell cell = *d;
      const uint32_t lo = chunks[v.at].lo;
      const Sig a = slice(cell.in[0], lo, v.width), b = slice(cell.in[1], lo, v.width);
      std::vector<std::pair<uint32_t, uint32_t>> runs;
      walk(chunks, a, b, [&](uint32_t at, uint32_t w, const Chunk&, const Chunk&) { runs.emplace_back(at, w); });
      if (runs.size() > 1) {
        for (const auto& [at, w] : runs)
          self(self, slice(v, at, w), pos + at,
               given.on.width ? Reset{0, 0, given.on, slice(given.value, at, w)} : given);
        return;
      }
      const bool first = isConst(a);
      const Sig value = first ? a : b, other = first ? b : a;
      if (first != isConst(b) && !hasUnknown(value) && !isHole(chunks[other.at], pos, h) &&
          (!given.on.width || same(given.value, value))) {
        const Sig on = first ? bitNot(cell.in[2]) : cell.in[2];
        return self(self, other, pos, Reset{0, 0, given.on.width ? orBit(given.on, on) : on, value});
      }
    }
    if (given.on.width) out.push_back({pos, v.width, given.on, given.value});
    rest.push_back(v);
  };
  peel(peel, s, 0, Reset{});
  return concat(rest);
}

std::vector<Net::Part> Net::parts(Sig s, const Hole& h) {
  PartState st{h, {}, {}, {}};
  st.at.push_back(0), st.at.push_back(s.width);
  cuts(s, 0, st);
  std::sort(st.at.begin(), st.at.end());
  st.at.erase(std::unique(st.at.begin(), st.at.end()), st.at.end());
  std::vector<Part> out;
  for (size_t i = 0; i + 1 < st.at.size() && st.at[i] < s.width; ++i) {
    const uint32_t lo = st.at[i], w = std::min(st.at[i + 1], s.width) - lo;
    st.memo.clear();  // the memo is for one part
    const auto [en, d] = held(slice(s, lo, w), lo, st);
    // Neighbours that turned out to have one enable are one register.
    if (!out.empty() && same(out.back().en, en)) {
      out.back().d = concat({out.back().d, d});
      out.back().width += w;
    } else {
      out.push_back({lo, w, en, d});
    }
  }
  return out;
}

}  // namespace vams::rtlil
