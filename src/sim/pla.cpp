// Programmable logic arrays (sim/pla.h).
#include "vams/sim/pla.h"

namespace vams::sim {

LogicVec evaluatePla(std::span<const LogicVec> rows, const LogicVec& inputs, PlaGate gate, bool plane) {
  uint32_t n = static_cast<uint32_t>(rows.size());
  LogicVec out(n);
  bool andLike = gate == PlaGate::And || gate == PlaGate::Nand;
  for (uint32_t r = 0; r < n; ++r) {
    const LogicVec& row = rows[r];
    Bit acc = andLike ? Bit::One : Bit::Zero;
    uint32_t w = std::min(row.width(), inputs.width());
    for (uint32_t i = 0; i < w; ++i) {
      Bit p = row.bit(row.width() - 1 - i), in = inputs.bit(inputs.width() - 1 - i);
      if (in == Bit::Z) in = Bit::X;
      Bit term;
      if (!plane) {
        if (p != Bit::One) continue;
        term = in;
      } else if (p == Bit::One) {
        term = in;
      } else if (p == Bit::Zero) {
        term = lv::invert(in);
      } else if (p == Bit::X) {
        term = Bit::X;
      } else {
        continue;
      }
      acc = andLike ? lv::logAnd(acc, term) : lv::logOr(acc, term);
    }
    if (gate == PlaGate::Nand || gate == PlaGate::Nor) acc = lv::invert(acc);
    out.setBit(n - 1 - r, acc);
  }
  return out;
}

}  // namespace vams::sim
