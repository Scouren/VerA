// User-defined primitive tables (sim/udp.h) against the rules of IEEE 1364-2005 8.1.6 to 8.6 taken literally: a
// walk over the rows as they are written, symbol by symbol.
#include <optional>
#include <random>
#include <string>
#include <vector>

#include "ut.h"
#include "vams/sim/udp.h"

using namespace vams;

namespace {
// Whether a level symbol (Table 8-1) takes in the value `v` ('0', '1' or 'x').
bool takes(char symbol, char v) {
  switch (symbol) {
    case '?': return true;
    case 'b': return v != 'x';
    default: return symbol == v;
  }
}
// ... and an edge field (`(vw)` or a letter) the change from `f` to `t`.
bool takesEdge(const std::string& field, char f, char t) {
  if (f == t) return false;
  if (field[0] == '(') return takes(field[1], f) && takes(field[2], t);
  const std::string change{f, t};
  switch (field[0]) {
    case 'r': return change == "01";
    case 'f': return change == "10";
    case 'p': return change == "01" || change == "0x" || change == "x1";
    case 'n': return change == "10" || change == "1x" || change == "x0";
    default: return field[0] == '*';
  }
}
bool isEdge(const std::string& field) {
  return field.size() > 1 || std::string("rfpn*").contains(field[0]);
}

struct Written {
  std::vector<std::string> fields;
  char state = '?', out = 'x';
  std::string text(bool sequential) const {
    std::string s;
    for (const std::string& f : fields) s += f;
    return s + (sequential ? std::string(":") + state : "") + ":" + out;
  }
  int edge() const {
    for (size_t i = 0; i < fields.size(); ++i)
      if (isEdge(fields[i])) return static_cast<int>(i);
    return -1;
  }
  bool matches(const std::string& in, char st, int changed, char from) const {
    for (size_t i = 0; i < fields.size(); ++i)
      if (isEdge(fields[i]) ? static_cast<int>(i) != changed || !takesEdge(fields[i], from, in[i])
                            : !takes(fields[i][0], in[i]))
        return false;
    return takes(state, st);
  }
};
Bit bitOf(char c) {
  return c == '0' ? Bit::Zero : c == '1' ? Bit::One : Bit::X;
}

struct Case {
  uint32_t inputs;
  bool sequential;
  std::vector<Written> rows;
  // The output for `in`: 0 if no entry matches, '!' if two that match disagree.
  char output(const std::string& in, char state, int changed, char from) const {
    for (const bool edges : {false, true}) {  // level entries first (8.8)
      char found = 0;
      for (const Written& r : rows) {
        if ((r.edge() >= 0) != edges || !r.matches(in, state, changed, from)) continue;
        const char o = r.out == '-' ? state : r.out;
        if (found && found != o) return '!';
        found = o;
      }
      if (found) return found;
    }
    return 0;
  }
};
Case randomCase(std::mt19937& rng) {
  auto pick = [&](const std::string& of) {
    return of[rng() % of.size()];
  };
  Case c{1 + static_cast<uint32_t>(rng() % 4), rng() % 2 != 0, {}};
  const size_t rows = 1 + (rng() % 8 ? rng() % (rng() % 4 ? 8 : 150) : 700);
  const char usual = pick("01x");
  for (size_t i = 0; i < rows; ++i) {
    Written r;
    const uint32_t edgeAt = c.sequential && rng() % 2 ? static_cast<uint32_t>(rng() % c.inputs) : c.inputs;
    for (uint32_t k = 0; k < c.inputs; ++k)
      r.fields.push_back(k != edgeAt ? std::string(1, pick("0011x?b"))
                         : rng() % 2 ? std::string(1, pick("rfpn*"))
                                     : std::string{'(', pick("01x?b"), pick("01x?b"), ')'});
    if (c.sequential) r.state = pick("01x??b");
    r.out = rng() % 6 ? usual : pick(c.sequential ? "01x-" : "01x");
    c.rows.push_back(std::move(r));
  }
  return c;
}
}  // namespace

TEST(UdpTable_like_the_rows_read_literally) {
  std::mt19937 rng(7);
  int refused = 0, compared = 0;
  for (int round = 0; round < 1500; ++round) {
    const Case c = randomCase(rng);
    std::vector<std::string> rows;
    for (const Written& r : c.rows) rows.push_back(r.text(c.sequential));
    sim::UdpTable table;
    size_t bad = 0;
    const std::string why = table.build(c.inputs, c.sequential, rows, bad);
    bool conflict = false, differs = false;
    std::string in(c.inputs, '0');
    uint32_t count = 1;
    for (uint32_t k = 0; k < c.inputs; ++k) count *= 3;
    for (uint32_t v = 0; v < count; ++v) {
      for (uint32_t k = 0, rest = v; k < c.inputs; ++k, rest /= 3) in[k] = "01x"[rest % 3];
      std::vector<Bit> bits;
      for (char b : in) bits.push_back(bitOf(b));
      if (!c.sequential) {
        const char o = c.output(in, 'x', -1, 0);
        conflict |= o == '!';
        differs |= table.evalComb(bits) != bitOf(o ? o : 'x');
        continue;
      }
      for (char state : std::string("01x"))
        for (int k = 0; k < static_cast<int>(c.inputs); ++k)
          for (char from : std::string("01x")) {
            if (from == in[static_cast<size_t>(k)]) continue;
            const char o = c.output(in, state, k, from);
            conflict |= o == '!';
            differs |= table.evalSeq(bits, bitOf(state), k, bitOf(from)) != bitOf(o ? o : 'x');
          }
    }
    // (Two edge entries that disagree only where a level entry decides are refused all the same: 8.1.6 speaks of the entries.)
    if (conflict) CHECK(!why.empty());
    if (why.empty()) CHECK(!differs);
    ++(why.empty() ? compared : refused);
  }
  CHECK(refused > 200);
  CHECK(compared > 200);
}

TEST(UdpTable_names_the_first_conflict) {
  sim::UdpTable t;
  size_t bad = 0;
  std::vector<std::string> rows{"(01)0:?:0", "11:?:1", "r?:0:1", "f1:?:-", "?1:0:0"};
  const std::string why = t.build(2, true, rows, bad);
  CHECK_EQ(bad, size_t(2));  // `r?:0:1` against entry 1, before `?1:0:0` against entry 2
  CHECK(why.find("entry 1") != std::string::npos);
}
