// Net resolution with strengths (IEEE 1364-2005 4.6, 7.9 to 7.13).
//
// A bit on a net is a range on the strength scale -7 (supply 0) ... 0 (high impedance)
// ... +7 (supply 1): a driven 0 of strength s is [-s, -s], a 1 is [s, s], an x is
// [-s0, s1], z is [0, 0]. Drivers combine by 7.10 to 7.12 (the stronger wins; equal
// strengths of opposite values give the range between them, or the wired-logic value on
// a wand / wor); the net type then adds what it supplies when undriven (4.6).
#pragma once
#include <cstdint>
#include <span>

#include "vams/base/logic.h"

namespace vams::sim {

enum class NetKind : uint8_t { Wire, Tri, Tri0, Tri1, Wand, Triand, Wor, Trior, Trireg, Supply0, Supply1, Uwire };

// Strength levels (7.9): supply 7, strong 6, pull 5, large 4, weak 3, medium 2, small 1, highz 0.
struct SRange {
  int8_t lo = 0, hi = 0;
  bool operator==(const SRange&) const = default;
};

SRange rangeOf(Bit v, uint8_t strength0, uint8_t strength1);  // a driven value
SRange combine(SRange a, SRange b, NetKind type);             // two drivers of one bit
Bit valueOf(SRange r);                                        // the logic value of a range
inline uint8_t packRange(SRange r) {
  return static_cast<uint8_t>((r.lo + 7) | ((r.hi + 7) << 4));
}
inline SRange unpackRange(uint8_t b) {
  return SRange{static_cast<int8_t>(int(b & 15) - 7), static_cast<int8_t>(int(b >> 4) - 7)};
}

// One bit of a net: its drivers combined, then what the net type adds. `previous` is the
// bit's last value and `charge` the trireg's charge strength (1 small, 2 medium, 4 large):
// an undriven trireg keeps its value at that strength.
SRange resolveBit(std::span<const SRange> drivers, NetKind type, Bit previous, uint8_t charge);

// A trireg bit whose drivers may all be off (one end of `r` is high impedance: a switch with an
// unknown control): it then keeps the charge it had, so that belongs to the range (4.6.3, 7.13).
// `before` is the range it had, `charge` the charge strength.
inline SRange withCharge(SRange r, SRange before, uint8_t charge) {
  if (r.lo == 0 && r.hi > 0 && before.lo < 0)
    r.lo = static_cast<int8_t>(-charge);
  else if (r.hi == 0 && r.lo < 0 && before.hi > 0)
    r.hi = static_cast<int8_t>(charge);
  return r;
}

// The plain case: drivers of equal strong strength on a wire (4.6.1): equal values stand,
// different ones are x, z yields.
inline Bit resolveWire(Bit a, Bit b) {
  return a == Bit::Z ? b : b == Bit::Z ? a : (a == b && a != Bit::X) ? a : Bit::X;
}

}  // namespace vams::sim
