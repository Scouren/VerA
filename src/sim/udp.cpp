// User-defined primitive tables (sim/udp.h).
#include "vams/sim/udp.h"

namespace vams::sim {

namespace {
int idx(Bit b) {
  return b == Bit::Zero ? 0 : b == Bit::One ? 1 : 2;
}  // z reads as x
uint8_t levelMask(char c) {
  switch (c) {
    case '0': return 1;
    case '1': return 2;
    case 'x':
    case 'X': return 4;
    case 'b':
    case 'B': return 3;
    case '?': return 7;
    default: return 0;
  }
}
uint16_t pairs(uint8_t from, uint8_t to) {
  uint16_t s = 0;
  for (int f = 0; f < 3; ++f)
    for (int t = 0; t < 3; ++t)
      if ((from >> f & 1) && (to >> t & 1) && f != t) s |= uint16_t(1u << (f * 3 + t));
  return s;
}
uint16_t edgeSymbol(char c) {
  switch (c) {
    case 'r':
    case 'R': return pairs(1, 2);
    case 'f':
    case 'F': return pairs(2, 1);
    case 'p':
    case 'P': return pairs(1, 6) | pairs(4, 2);  // (01) (0x) (x1)
    case 'n':
    case 'N': return pairs(2, 5) | pairs(4, 1);  // (10) (1x) (x0)
    case '*': return pairs(7, 7);
    default: return 0;
  }
}
}  // namespace

std::string UdpTable::build(uint32_t inputs, bool sequential, std::span<const std::string> rows, size_t& badRow) {
  inputs_ = inputs;
  sequential_ = sequential;
  rows_.clear();
  for (size_t ri = 0; ri < rows.size(); ++ri) {
    badRow = ri;
    const std::string& t = rows[ri];
    Row r;
    size_t i = 0;
    while (i < t.size() && t[i] != ':') {
      char c = t[i];
      if (c == '(') {
        if (i + 3 >= t.size() || t[i + 3] != ')')
          return "an edge is written `(vw)` with two level symbols (IEEE 1364-2005 8.1.6)";
        uint8_t a = levelMask(t[i + 1]), b = levelMask(t[i + 2]);
        if (!a || !b)
          return std::string("`") + t.substr(i, 4) +
                 "` is not an edge: its symbols are 0, 1, x, ? or b (IEEE 1364-2005 Table 8-1)";
        if (r.edgeAt >= 0) return "a table entry can have at most one edge (IEEE 1364-2005 8.1.6)";
        r.edgeAt = static_cast<int>(r.level.size());
        r.edge = pairs(a, b);
        r.level.push_back(0);
        i += 4;
        continue;
      }
      if (uint8_t m = levelMask(c)) {
        r.level.push_back(m);
      } else if (uint16_t e = edgeSymbol(c)) {
        if (r.edgeAt >= 0) return "a table entry can have at most one edge (IEEE 1364-2005 8.1.6)";
        r.edgeAt = static_cast<int>(r.level.size());
        r.edge = e;
        r.level.push_back(0);
      } else if (c == 'z' || c == 'Z') {
        return "`z` is not a symbol of a state table (IEEE 1364-2005 8.1.6)";
      } else if (c == '-') {
        return "`-` (no change) is only a next state of a sequential UDP (IEEE 1364-2005 Table 8-1)";
      } else {
        return std::string("`") + c + "` is not a symbol of a state table (IEEE 1364-2005 Table 8-1)";
      }
      ++i;
    }
    if (r.level.size() != inputs)
      return "the entry has " + std::to_string(r.level.size()) + " input field(s); the UDP has " +
             std::to_string(inputs) + " input(s) (IEEE 1364-2005 8.1.6)";
    if (r.edgeAt >= 0 && !sequential)
      return "a combinational UDP cannot have an edge in its table (IEEE 1364-2005 8.2)";
    if (i >= t.size()) return "the entry has no output field (IEEE 1364-2005 8.1.6)";
    ++i;  // ':'
    if (sequential) {
      size_t c = t.find(':', i);
      if (c == std::string::npos || c != i + 1)
        return "an entry of a sequential UDP is `inputs : current state : next state` (IEEE 1364-2005 8.1.6)";
      r.state = levelMask(t[i]);
      if (!r.state)
        return std::string("`") + t[i] + "` is not a current state: 0, 1, x, ? or b (IEEE 1364-2005 Table 8-1)";
      i = c + 1;
    }
    if (i + 1 != t.size())
      return sequential ? "the next state is one symbol: 0, 1, x or - (IEEE 1364-2005 8.1.6)"
                        : "the output is one symbol: 0, 1 or x (IEEE 1364-2005 8.1.6)";
    char o = t[i];
    if (o == 'X') o = 'x';
    if (o == '-' && !sequential)
      return "`-` (no change) is only a next state of a sequential UDP (IEEE 1364-2005 Table 8-1)";
    if (o != '0' && o != '1' && o != 'x' && o != '-')
      return std::string("`") + o + "` cannot be an output: an output is 0, 1 or x (IEEE 1364-2005 8.1.6)";
    r.out = o;
    rows_.push_back(std::move(r));
  }
  // Two entries for the same inputs (and state) must agree (8.1.6, 8.4).
  for (size_t a = 0; a < rows_.size(); ++a)
    for (size_t b = a + 1; b < rows_.size(); ++b) {
      const Row &x = rows_[a], &y = rows_[b];
      if (x.edgeAt != y.edgeAt) continue;  // level and edge entries, or edges on different inputs
      if (x.edgeAt >= 0 && !(x.edge & y.edge)) continue;
      bool overlap = true;
      for (uint32_t k = 0; k < inputs && overlap; ++k)
        if (static_cast<int>(k) != x.edgeAt) overlap = (x.level[k] & y.level[k]) != 0;
      if (!overlap) continue;
      uint8_t states = sequential ? (x.state & y.state) : 1;
      for (int s = 0; s < 3; ++s) {
        if (!(states >> s & 1)) continue;
        char sc = "01x"[s];
        char ox = x.out == '-' ? sc : x.out, oy = y.out == '-' ? sc : y.out;
        if (ox != oy) {
          badRow = b;
          return "the entry conflicts with entry " + std::to_string(a + 1) + ": the same inputs give " +
                 std::string(1, ox) + " and " + std::string(1, oy) + " (IEEE 1364-2005 8.1.6)";
        }
      }
    }
  badRow = 0;
  return "";
}

bool UdpTable::matches(const Row& r, std::span<const Bit> in, Bit state) const {
  for (uint32_t k = 0; k < inputs_; ++k)
    if (static_cast<int>(k) != r.edgeAt && !(r.level[k] >> idx(k < in.size() ? in[k] : Bit::X) & 1)) return false;
  return !sequential_ || (r.state >> idx(state) & 1);
}

Bit UdpTable::evalComb(std::span<const Bit> in) const {
  for (const Row& r : rows_)
    if (matches(r, in, Bit::X)) return r.out == '0' ? Bit::Zero : r.out == '1' ? Bit::One : Bit::X;
  return Bit::X;
}

Bit UdpTable::evalSeq(std::span<const Bit> in, Bit state, int changed, Bit from) const {
  auto result = [&](char o) {
    return o == '-' ? (state == Bit::Z ? Bit::X : state) : o == '0' ? Bit::Zero : o == '1' ? Bit::One : Bit::X;
  };
  for (const Row& r : rows_)
    if (r.edgeAt < 0 && matches(r, in, state)) return result(r.out);
  if (changed >= 0 && static_cast<uint32_t>(changed) < in.size()) {
    int f = idx(from), t = idx(in[changed]);
    if (f == t) return state == Bit::Z ? Bit::X : state;  // z <-> x is no change of the read value
    for (const Row& r : rows_)
      if (r.edgeAt == changed && (r.edge >> (f * 3 + t) & 1) && matches(r, in, state)) return result(r.out);
  }
  return Bit::X;
}

}  // namespace vams::sim
