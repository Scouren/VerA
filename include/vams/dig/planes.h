// Values of at most 64 bits as two planes, and such pieces of wider vectors: what the event queue computes with.
#pragma once
#include <algorithm>
#include <cstdint>

#include "vams/base/logic.h"

namespace vams::dig {

inline uint64_t lowBits(uint32_t width) {
  return width >= 64 ? ~uint64_t(0) : (uint64_t(1) << width) - 1;
}

struct Planes {  // as LogicVec's: 0 is 00, 1 is 10, z is 01, x is 11 (a, b)
  uint64_t a, b;
  bool operator==(const Planes&) const = default;
};
inline Bit bitOf(const Planes& v) {  // the lowest
  return static_cast<Bit>((v.a & 1) | (v.b & 1) << 1);
}
// Table 9-2: 1 posedge, 2 negedge.
constexpr bool isEdge(uint8_t edge, Bit from, Bit to) {
  const Bit off = edge == 1 ? Bit::Zero : Bit::One, on = edge == 1 ? Bit::One : Bit::Zero;
  return (from == off && to != off) || (from != on && to == on);
}

inline Planes bitAnd(const Planes& x, const Planes& y) {
  const uint64_t some = (x.a | x.b) & (y.a | y.b);  // neither is a 0
  return {some, some & ~(x.a & ~x.b & y.a & ~y.b)};
}
inline Planes bitOr(const Planes& x, const Planes& y) {
  const uint64_t some = x.a | x.b | y.a | y.b;
  return {some, some & ~((x.a & ~x.b) | (y.a & ~y.b))};
}
inline Planes bitXor(const Planes& x, const Planes& y) {
  const uint64_t b = x.b | y.b;
  return {(x.a ^ y.a) | b, b};
}

// `width` bits of a plane of a vector, from bit `lo` on.
inline uint64_t bitsAt(const uint64_t* words, uint64_t lo, uint32_t width) {
  const uint64_t at = lo % 64, *w = words + lo / 64;
  uint64_t v = *w >> at;
  if (at + width > 64) v |= w[1] << (64 - at);
  return v & lowBits(width);
}
// ... those bits inverted where `diff` has a one.
inline void flipBits(uint64_t* words, uint64_t lo, uint32_t width, uint64_t diff) {
  const uint64_t at = lo % 64;
  uint64_t* const w = words + lo / 64;
  *w ^= diff << at;
  if (at + width > 64) w[1] ^= diff >> (64 - at);
}
// The same of both planes: which bits of `v` differ from those of `cur` from `lo` on, and these inverted.
inline Planes differing(const LogicVec& cur, uint64_t lo, uint32_t width, Planes v) {
  const uint64_t mask = lowBits(width);
  if (cur.isInline()) [[likely]]
    return {(cur.inlineA() >> lo ^ v.a) & mask, (cur.inlineB() >> lo ^ v.b) & mask};
  return {bitsAt(cur.a(), lo, width) ^ (v.a & mask), bitsAt(cur.b(), lo, width) ^ (v.b & mask)};
}
inline void flipBits(LogicVec& cur, uint64_t lo, uint32_t width, Planes diff) {
  if (cur.isInline()) [[likely]] {
    cur.inlineA() ^= diff.a << lo;
    cur.inlineB() ^= diff.b << lo;
    return;
  }
  flipBits(cur.a(), lo, width, diff.a);
  flipBits(cur.b(), lo, width, diff.b);
}

}  // namespace vams::dig
