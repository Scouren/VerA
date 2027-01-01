// User-defined primitive tables (sim/udp.h).
#include "vams/sim/udp.h"

#include <bit>
#include <utility>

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

// Reads one row. Returns "" or what is wrong with it.
std::string UdpTable::parse(const std::string& t, Row& r) const {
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
  if (r.level.size() != inputs_)
    return "the entry has " + std::to_string(r.level.size()) + " input field(s); the UDP has " +
           std::to_string(inputs_) + " input(s) (IEEE 1364-2005 8.1.6)";
  if (r.edgeAt >= 0 && !sequential_)
    return "a combinational UDP cannot have an edge in its table (IEEE 1364-2005 8.2)";
  if (i >= t.size()) return "the entry has no output field (IEEE 1364-2005 8.1.6)";
  ++i;  // ':'
  if (sequential_) {
    size_t c = t.find(':', i);
    if (c == std::string::npos || c != i + 1)
      return "an entry of a sequential UDP is `inputs : current state : next state` (IEEE 1364-2005 8.1.6)";
    r.state = levelMask(t[i]);
    if (!r.state)
      return std::string("`") + t[i] + "` is not a current state: 0, 1, x, ? or b (IEEE 1364-2005 Table 8-1)";
    i = c + 1;
  }
  if (i + 1 != t.size())
    return sequential_ ? "the next state is one symbol: 0, 1, x or - (IEEE 1364-2005 8.1.6)"
                      : "the output is one symbol: 0, 1 or x (IEEE 1364-2005 8.1.6)";
  char o = t[i];
  if (o == 'X') o = 'x';
  if (o == '-' && !sequential_)
    return "`-` (no change) is only a next state of a sequential UDP (IEEE 1364-2005 Table 8-1)";
  if (o != '0' && o != '1' && o != 'x' && o != '-')
    return std::string("`") + o + "` cannot be an output: an output is 0, 1 or x (IEEE 1364-2005 8.1.6)";
  r.out = o;
  return "";
}

std::string UdpTable::build(uint32_t inputs, bool sequential, std::span<const std::string> rows, size_t& badRow) {
  inputs_ = inputs;
  sequential_ = sequential;
  groups_.assign(inputs + 1, Group{});
  std::vector<std::vector<Row>> parsed(groups_.size());
  for (size_t i = 0; i < rows.size(); ++i) {
    Row r;
    if (std::string why = parse(rows[i], r); !why.empty()) {
      badRow = i;
      return why;
    }
    r.number = static_cast<uint32_t>(i);
    parsed[static_cast<size_t>(r.edgeAt + 1)].push_back(std::move(r));
  }
  Conflict first;
  for (size_t g = 0; g < groups_.size(); ++g) {
    std::vector<const Row*> all;
    for (const Row& r : parsed[g]) all.push_back(&r);
    groups_[g].fill(all, inputs);
    if (const Conflict c = firstConflict(all, inputs); c.a < first.a) first = c;
  }
  if (first.a == UINT32_MAX) return "";
  badRow = first.b;
  return "the entry conflicts with entry " + std::to_string(first.a + 1) + ": the same inputs give " +
         std::string(1, first.outA) + " and " + std::string(1, first.outB) + " (IEEE 1364-2005 8.1.6)";
}

// ---- the sets of a group ---------------------------------------------------------------------------------
void UdpTable::Group::fill(std::span<const Row* const> rows, uint32_t inputs) {
  words = (rows.size() + 63) / 64;
  sets.assign((inputs * 3 + kStates + kTransitions) * words, 0);
  out.clear();
  for (size_t i = 0; i < rows.size(); ++i) {
    const Row& r = *rows[i];
    auto put = [&](size_t first, uint32_t members) {
      for (; members; members &= members - 1)
        sets[(first + static_cast<size_t>(std::countr_zero(members))) * words + i / 64] |= uint64_t(1) << i % 64;
    };
    for (uint32_t k = 0; k < inputs; ++k) put(k * 3, r.level[k]);
    put(inputs * 3, r.state);
    put(inputs * 3 + kStates, r.edge);
    out.push_back(r.out);
  }
}

// Two entries for the same inputs (and state) must agree (8.1.6, 8.4): the first that does not, with the
// first it disagrees with. Level and edge entries, or edges on different inputs, do not meet.
UdpTable::Conflict UdpTable::Group::conflict(std::span<const Row* const> rows) const {
  std::vector<std::vector<uint64_t>> sameOut(256);
  for (char o : {'0', '1', 'x', '-'}) sameOut[static_cast<uint8_t>(o)].assign(words, 0);
  for (size_t i = 0; i < rows.size(); ++i) sameOut[static_cast<uint8_t>(out[i])][i / 64] |= uint64_t(1) << i % 64;
  std::vector<std::vector<const uint64_t*>> columns;   // per column the row restricts: the sets it takes in
  for (size_t a = 0; a < rows.size(); ++a) {
    const Row& x = *rows[a];
    columns.clear();
    auto column = [&](size_t first, uint32_t members, uint32_t all) {
      if (members == all) return;
      columns.emplace_back();
      for (; members; members &= members - 1) columns.back().push_back(set(first + static_cast<size_t>(std::countr_zero(members))));
    };
    const size_t inputs = x.level.size();
    for (size_t k = 0; k < inputs; ++k)
      if (static_cast<int>(k) != x.edgeAt) column(k * 3, x.level[k], 7);
    column(inputs * 3, x.state, 7);
    if (x.edgeAt >= 0) column(inputs * 3 + kStates, x.edge, 0);
    const uint64_t* const same = sameOut[static_cast<uint8_t>(x.out)].data();
    for (size_t w = a / 64; w < words; ++w) {
      uint64_t meet = ~same[w];
      if (w == a / 64) meet &= ~uint64_t(0) << a % 64;
      for (size_t c = 0; c < columns.size() && meet; ++c) {
        uint64_t any = 0;
        for (const uint64_t* s : columns[c]) any |= s[w];
        meet &= any;
      }
      for (; meet; meet &= meet - 1) {
        const size_t b = w * 64 + static_cast<size_t>(std::countr_zero(meet));
        if (b >= rows.size()) break;
        const Row& y = *rows[b];
        for (int s = 0; s < 3; ++s) {
          if (!((x.state & y.state) >> s & 1)) continue;
          const char kept = "01x"[s];   // what `-` gives
          const char outA = x.out == '-' ? kept : x.out, outB = y.out == '-' ? kept : y.out;
          if (outA != outB) return {x.number, y.number, outA, outB};
        }
      }
    }
  }
  return {};
}

// The same for a large table: only entries that take a common value of an input can meet, so the entries are
// divided by the values of the input that separates them best, as long as that leaves fewer pairs to compare.
UdpTable::Conflict UdpTable::firstConflict(std::span<const Row* const> rows, uint32_t inputs) {
  constexpr size_t kSmall = 512;
  if (rows.size() > kSmall) {
    uint32_t best = inputs;
    size_t pairs = rows.size() * rows.size();
    for (uint32_t k = 0; k < inputs; ++k) {
      if (static_cast<int>(k) == rows[0]->edgeAt) continue;
      size_t taken[3] = {0, 0, 0};
      for (const Row* r : rows)
        for (int v = 0; v < 3; ++v) taken[v] += r->level[k] >> v & 1;
      const size_t left = taken[0] * taken[0] + taken[1] * taken[1] + taken[2] * taken[2];
      if (left < pairs) best = k, pairs = left;
    }
    if (best < inputs) {
      Conflict first;
      for (int v = 0; v < 3; ++v) {
        std::vector<const Row*> some;
        for (const Row* r : rows)
          if (r->level[best] >> v & 1) some.push_back(r);
        const Conflict c = firstConflict(some, inputs);
        if (std::pair(c.a, c.b) < std::pair(first.a, first.b)) first = c;
      }
      return first;
    }
  }
  Group group;
  group.fill(rows, inputs);
  return group.conflict(rows);
}

// ---- evaluation ------------------------------------------------------------------------------------------
// The output of the first entry of `group` that matches the inputs, the state and the transition on input
// `changed` (from * 3 + to); 0 if none does.
char UdpTable::find(const Group& group, std::span<const Bit> in, Bit state, int changed, int transition) const {
  for (size_t w = 0; w < group.words; ++w) {
    uint64_t match = group.set(inputs_ * 3 + static_cast<size_t>(idx(state)))[w];
    if (changed >= 0) match &= group.set(inputs_ * 3 + kStates + static_cast<size_t>(transition))[w];
    for (uint32_t k = 0; k < inputs_ && match; ++k)
      if (static_cast<int>(k) != changed) match &= group.set(k * 3 + static_cast<size_t>(idx(k < in.size() ? in[k] : Bit::X)))[w];
    if (match) return group.out[w * 64 + static_cast<size_t>(std::countr_zero(match))];
  }
  return 0;
}

Bit UdpTable::evalComb(std::span<const Bit> in) const {
  if (groups_.empty()) return Bit::X;
  const char o = find(groups_[0], in, Bit::X, -1, 0);
  return o == '0' ? Bit::Zero : o == '1' ? Bit::One : Bit::X;
}

Bit UdpTable::evalSeq(std::span<const Bit> in, Bit state, int changed, Bit from) const {
  if (groups_.empty()) return Bit::X;
  const Bit unchanged = state == Bit::Z ? Bit::X : state;
  char o = find(groups_[0], in, state, -1, 0);
  if (!o && changed >= 0 && static_cast<uint32_t>(changed) < in.size()) {
    const int f = idx(from), t = idx(in[static_cast<size_t>(changed)]);
    if (f == t) return unchanged;  // z <-> x is no change of the read value
    o = find(groups_[static_cast<size_t>(changed) + 1], in, state, changed, f * 3 + t);
  }
  return o == '-' ? unchanged : o == '0' ? Bit::Zero : o == '1' ? Bit::One : Bit::X;
}

}  // namespace vams::sim
