// Net resolution with strengths (sim/net.h).
#include "vams/sim/net.h"

#include <algorithm>

namespace vams::sim {

SRange rangeOf(Bit v, uint8_t s0, uint8_t s1) {
  switch (v) {
    case Bit::Zero: return SRange{static_cast<int8_t>(-int(s0)), static_cast<int8_t>(-int(s0))};
    case Bit::One: return SRange{static_cast<int8_t>(s1), static_cast<int8_t>(s1)};
    case Bit::Z: return SRange{0, 0};
    default: return SRange{static_cast<int8_t>(-int(s0)), static_cast<int8_t>(s1)};
  }
}

SRange combine(SRange a, SRange b, NetKind type) {
  constexpr SRange kNothing{0, 0};
  if (b == kNothing) return a;
  if (a == kNothing) return b;
  int lo = 8, hi = -8;
  auto add = [&](int p) {
    lo = std::min(lo, p);
    hi = std::max(hi, p);
  };
  for (int p = a.lo; p <= a.hi; ++p)
    for (int q = b.lo; q <= b.hi; ++q) {
      int ap = p < 0 ? -p : p, aq = q < 0 ? -q : q;
      if (ap > aq)
        add(p);
      else if (aq > ap)
        add(q);
      else if (p == q)
        add(p);
      else if (type == NetKind::Wand || type == NetKind::Triand)
        add(p < 0 ? p : q);
      else if (type == NetKind::Wor || type == NetKind::Trior)
        add(p > 0 ? p : q);
      else
        add(p), add(q);
    }
  return SRange{static_cast<int8_t>(lo), static_cast<int8_t>(hi)};
}

Bit valueOf(SRange r) {
  if (r.lo == 0 && r.hi == 0) return Bit::Z;
  if (r.hi < 0) return Bit::Zero;
  if (r.lo > 0) return Bit::One;
  return Bit::X;  // spans both sides, or reaches high impedance from one side (L, H)
}

SRange resolveBit(std::span<const SRange> drivers, NetKind type, Bit previous, uint8_t charge) {
  SRange r;
  for (const SRange& d : drivers) r = combine(r, d, type);
  switch (type) {
    case NetKind::Tri0:  // 4.6.4: a wire with a continuous pull0 driver of its own
      r = combine(r, SRange{-5, -5}, NetKind::Wire);
      break;
    case NetKind::Tri1: r = combine(r, SRange{5, 5}, NetKind::Wire); break;
    case NetKind::Supply0: r = combine(r, SRange{-7, -7}, NetKind::Wire); break;
    case NetKind::Supply1: r = combine(r, SRange{7, 7}, NetKind::Wire); break;
    case NetKind::Trireg:
      if (r.lo == 0 && r.hi == 0) {  // undriven: the charge keeps the last value (4.6.3)
        int8_t s = static_cast<int8_t>(charge ? charge : 2);
        r = previous == Bit::Zero  ? SRange{static_cast<int8_t>(-s), static_cast<int8_t>(-s)}
            : previous == Bit::One ? SRange{s, s}
                                   : SRange{static_cast<int8_t>(-s), s};
      }
      break;
    default: break;
  }
  return r;
}

}  // namespace vams::sim
