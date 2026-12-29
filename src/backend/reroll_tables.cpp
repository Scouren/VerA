// The tables of a circuit of repeated components: reroll_tables.h.
#include "reroll_tables.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <numeric>

namespace vams::be {

RollTables::RollTables(Unit& unit, const RollInput& in, const RollTarget& to, const RollPlan& p,
                       const StringInterner& texts, const std::string& kernelName)
    : x(unit),
      input(in),
      m(in.m),
      target(to),
      plan(p),
      strings(texts),
      name(kernelName),
      W(std::max(unit.target.vectorWidth, 1u)),
      C(static_cast<uint32_t>(p.classes.size())),
      comps(static_cast<uint32_t>(p.classOf.size())),
      E(static_cast<uint32_t>(to.entries.size())),
      F(static_cast<uint32_t>(in.flows.size())),
      rowsOf{to.size(), to.size(), E, E, E, E} {}

bool RollTables::make() {
  for (uint32_t c = 0; c < C; ++c) {
    auto k = emitClassKernels(x, plan.classes[c].sub, strings, name + "_class" + std::to_string(c));
    if (!k) return false;
    kernels.push_back(std::move(*k));
  }
  if (!numberTheImplicit()) return false;
  outSlots.resize(C), react.resize(C);
  for (uint32_t c = 0; c < C; ++c) {
    react[c] = std::ranges::contains(kernels[c].hasReact, 1) ||
               std::ranges::any_of(kernels[c].entries, [](const NodeEntry& e) { return e.react; });
    outSlots[c] = (rows(c) + static_cast<uint32_t>(kernels[c].entries.size())) * (react[c] ? 2 : 1);
  }
  const char* asked = std::getenv("VAMSC_ROLL_TILE");  // (a test varies it)
  tileOf.resize(comps), lane.resize(comps);
  cut(asked ? std::max(static_cast<uint32_t>(std::strtoul(asked, nullptr, 10)), 1u) : kTile);

  termsOfTheNets();
  termsOfTheEquations();
  chooseCardEntries();
  termsOfTheFlows();
  if (!complete) return false;
  leaveCardEntriesToTheSetup();
  if (!sortTerms()) cut(UINT32_MAX);  // one tile
  tileOf.push_back(tiles - 1);        // of the flows (termsOfTheFlows)
  if (!layOutTiles()) return false;
  makeSums();
  // The results of a class are written from its row `inputs` on.
  for (uint32_t t = 0; t < tiles; ++t)
    for (uint32_t c = 0; c < C; ++c)
      for (Field k : {Res, Chg}) f(t, c, k) -= plan.classes[c].inputs * f(t, c, Count);
  findModes();
  listCardCopies();
  return true;
}

// The ddt()s that are unknowns are numbered by their state in the whole module.
bool RollTables::numberTheImplicit() {
  implicitOf.assign(m.numStates, kNone32);
  std::vector<uint8_t> isUnknown(m.numStates, 0);
  for (uint32_t c = 0; c < C; ++c)
    for (uint32_t i = 0; i < plan.classes[c].count; ++i)
      for (uint32_t s : kernels[c].implicit)
        isUnknown[plan.classes[c].state[size_t(i) * plan.classes[c].sub.numStates + s]] = 1;
  uint32_t n = 0;
  for (uint32_t s = 0; s < m.numStates; ++s)
    if (isUnknown[s]) implicitOf[s] = n++;
  return n == target.implicit;
}

uint32_t RollTables::entryOf(uint32_t row, uint32_t col) const {
  const auto it = std::ranges::lower_bound(target.entries, std::pair(row, col), {},
                                           [](const NodeEntry& e) { return std::pair(e.row, e.col); });
  return it != target.entries.end() && it->row == row && it->col == col
             ? static_cast<uint32_t>(it - target.entries.begin())
             : kNone32;
}

uint32_t RollTables::unknown(uint32_t c, uint32_t i, uint32_t j) const {
  const RollClass& r = plan.classes[c];
  if (j < r.inputs) return r.net[size_t(i) * r.inputs + j];
  j -= r.inputs;
  if (j < r.contribs) return kNone32;
  j -= r.contribs;
  if (j < r.sub.flows.size()) return target.nets + r.flow[i * r.sub.flows.size() + j];
  j -= static_cast<uint32_t>(r.sub.flows.size());
  return target.nets + target.flows + implicitOf[r.state[size_t(i) * r.sub.numStates + kernels[c].implicit[j]]];
}

bool RollTables::unread(uint32_t c, uint32_t j) const {
  const RollClass& r = plan.classes[c];
  const uint32_t f = j - r.inputs - r.contribs;
  return f < r.sub.flows.size() && std::ranges::none_of(r.sub.body.insts, [&](const ir::Inst& in) {
           return static_cast<AOp>(in.op) == AOp::ContribFlow &&
                  std::minmax(in.a, in.b) == std::minmax(r.sub.flows[f].pos, r.sub.flows[f].neg);
         });
}

// Runs of components whose results fill `limit` numbers at most.
void RollTables::cut(uint32_t limit) {
  auto fills = [&](uint32_t cls) {
    return outSlots[cls] + static_cast<uint32_t>(plan.classes[cls].loads.size());
  };
  std::vector<uint32_t> n(C, 0);
  uint32_t filled = 0;
  tiles = 0;
  for (uint32_t c = 0; c < comps; ++c) {
    const uint32_t cls = plan.classOf[c];
    if (filled != 0 && filled + fills(cls) > limit) {
      ++tiles;
      filled = 0;
      std::ranges::fill(n, 0);
    }
    tileOf[c] = tiles;
    lane[c] = n[cls]++;
    filled += fills(cls);
  }
  ++tiles;
}

void RollTables::entryTerm(Target to, uint32_t row, uint32_t col, uint32_t comp, size_t at, bool negative) {
  const uint32_t e = entryOf(row, col);
  if (e == kNone32)
    complete = false;
  else
    terms[to].push_back({e, comp, static_cast<uint32_t>(at), negative});
}

// What the contributions add to the rows of the nets, in the order of the body.
void RollTables::termsOfTheNets() {
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {  // in the order of the body
    const uint32_t comp = plan.component[i];
    if (comp == kNone32) continue;
    const ir::Inst& in = m.body.insts[i];
    const uint32_t cls = plan.classOf[comp], slot = plan.slot[i];
    const ClassKernels& k = kernels[cls];
    const RollClass& r = plan.classes[cls];
    if (slot == kNone32) continue;  // part of a branch equation
    const uint32_t own = r.inputs + slot;
    {
      for (int side = 0; side < 2; ++side) {
        const uint32_t row = side == 0 ? in.a : in.b;
        if (row == kNone32) continue;
        if (k.hasResist[own]) terms[ToRes].push_back({row, comp, slot, side == 1});
        if (k.hasReact[own]) terms[ToChg].push_back({row, comp, slot, side == 1});
        for (size_t e = 0; e < k.entries.size(); ++e) {
          if (k.entries[e].row != own) continue;
          const uint32_t col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
          if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, side == 1);
          if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, side == 1);
        }
      }
    }
  }
}

// The equations of the flows and ddt()s that are unknowns: whole rows, each of one component, which knows when its entries
// are known.
void RollTables::termsOfTheEquations() {
  for (std::vector<uint8_t>& c : carded) c.assign(E, 0);
  for (uint32_t comp = 0; comp < comps; ++comp) {
    const uint32_t cls = plan.classOf[comp];
    const RollClass& r = plan.classes[cls];
    const ClassKernels& k = kernels[cls];
    const uint32_t own = r.inputs + r.contribs;
    for (uint32_t j = own; j < k.rows; ++j) {
      const uint32_t row = unknown(cls, plan.indexOf[comp], j);
      if (k.hasResist[j]) terms[ToRes].push_back({row, comp, j - r.inputs, false});
      if (k.hasReact[j]) terms[ToChg].push_back({row, comp, j - r.inputs, false});
    }
    for (size_t e = 0; e < k.entries.size(); ++e) {
      if (k.entries[e].row < own) continue;  // (a flow in the rows of its nets: below)
      const uint32_t row = unknown(cls, plan.indexOf[comp], k.entries[e].row),
                     col = unknown(cls, plan.indexOf[comp], k.entries[e].col);
      if (const uint32_t at = entryOf(row, col); at != kNone32) {
        carded[0][at] |= k.entries[e].resist && k.entries[e].resistTime != BindingTime::Bias;
        carded[1][at] |= k.entries[e].react && k.entries[e].reactTime != BindingTime::Bias;
      }
      if (k.entries[e].resist) entryTerm(ToJr, row, col, comp, e, false);
      if (k.entries[e].react) entryTerm(ToJq, row, col, comp, e, false);
    }
  }
}

// The entries that stand in the cache. (One alone in a vector is no less work to copy than to add up.)
void RollTables::chooseCardEntries() {
  if (!target.place.empty()) {  // (a caller's matrix, which it may clear)
    for (std::vector<uint8_t>& c : carded) std::ranges::fill(c, uint8_t(0));
    return;
  }
  for (int q = 0; q < 2; ++q) {
    for (uint32_t e = 0; e < E; ++e)
      if (const NodeEntry& n = target.entries[e]; n.row < target.nets)
        carded[q][e] = (q ? n.react : n.resist) && (q ? n.reactTime : n.resistTime) != BindingTime::Bias;
    for (uint32_t e = 0; e < E; e += W) {
      const auto block = std::span(carded[q]).subspan(e, std::min<size_t>(W, E - e));
      if (std::ranges::count(block, 1) <= W / 8) std::ranges::fill(block, uint8_t(0));
    }
  }
}

// Last, every flow that is an unknown leaves its first net and enters its second. The flows and a 1, their slope, stand
// behind the results (`flowsAt`), as those of a component `comps` of the last tile.
void RollTables::termsOfTheFlows() {
  for (uint32_t f = 0; f < F; ++f)
    for (int side = 0; side < 2; ++side)
      if (const uint32_t row = side == 0 ? input.flows[f].pos : input.flows[f].neg; row != kNone32) {
        terms[ToRes].push_back({row, comps, f, side == 1});
        entryTerm(ToJr, row, target.nets + f, comps, F, side == 1);
      }
}

// A class whose part of the matrix stands in the cache: only the set-up lets it compute that.
void RollTables::leaveCardEntriesToTheSetup() {
  for (uint32_t q = 0; q < 2; ++q) {
    std::vector<Term> biased;
    for (const Term& s : terms[ToJr + q]) (carded[q][s.row] ? terms[ToCardR + q] : biased).push_back(s);
    terms[ToJr + q] = std::move(biased);
  }
  std::vector<uint8_t> moves(C, 0);
  for (uint32_t t : {ToJr, ToJq})
    for (const Term& q : terms[t])
      if (q.component != comps) moves[plan.classOf[q.component]] = 1;
  evaluated = kernels;
  for (uint32_t c = 0; c < C; ++c)
    if (!moves[c] && !kernels[c].entries.empty())
      if (auto k =
              emitClassKernels(x, plan.classes[c].sub, strings, name + "_class" + std::to_string(c) + "_flows", false))
        evaluated[c] = std::move(*k);
}

// By row, each row's terms still in the order of the body. False: a sum is made tile after tile, and the terms of some row do
// not stand in the order of the tiles.
bool RollTables::sortTerms() {
  for (uint32_t t = 0; t < kTargets; ++t) {
    std::vector<uint32_t>& begin = rowBegin[t];
    begin.assign(rowsOf[t] + 1, 0);
    for (const Term& q : terms[t]) ++begin[q.row + 1];
    std::partial_sum(begin.begin(), begin.end(), begin.begin());
    std::vector<Term> sorted(terms[t].size());
    std::vector<uint32_t> at(begin.begin(), begin.end() - 1);
    for (const Term& q : terms[t]) sorted[at[q.row]++] = q;
    terms[t] = std::move(sorted);
  }
  bool inOrder = true;
  for (uint32_t t = 0; t < kTargets; ++t)
    for (uint32_t r = 0; r < rowsOf[t] && inOrder; ++r)
      for (uint32_t q = rowBegin[t][r] + 1; q < rowBegin[t][r + 1]; ++q)
        inOrder &= terms[t][q].component == comps || tileOf[terms[t][q - 1].component] <= tileOf[terms[t][q].component];
  return inOrder;
}

// Where the inputs, cards, variables, cache and results of every class stand in every tile. False: a tile needs too much
// stack.
bool RollTables::layOutTiles() {
  layout.assign(size_t(tiles) * C * kFields, 0);
  std::vector<std::vector<uint32_t>> members(size_t(tiles) * C);
  for (uint32_t c = 0; c < comps; ++c) members[size_t(tileOf[c]) * C + plan.classOf[c]].push_back(plan.indexOf[c]);
  adjacent.resize(C);
  for (uint32_t c = 0; c < C; ++c) adjacent[c].assign(plan.classes[c].loads.size(), 1);
  written.assign(target.state, 0);
  for (uint32_t t = 0; t < tiles; ++t) {
    TileUse use;
    for (uint32_t c = 0; c < C; ++c)
      if (const std::vector<uint32_t>& own = members[size_t(t) * C + c]; !own.empty()) layOutClass(t, c, own, use);
    listInputs(use.inputs);
    mostInputs = std::max(mostInputs, static_cast<uint32_t>(use.inputs.size()));
    mostOut = std::max(mostOut, use.results);
    mostMemory = std::max(mostMemory, use.cells);
    mostCache = std::max(mostCache, numCache - cacheFrom.back());
    cacheFrom.push_back(numCache);
  }
  flowsAt = mostOut;
  mostOut += F + 1;
  return size_t(mostInputs) + mostOut + 2 * size_t(mostMemory) <= (size_t(1) << 17);  // a megabyte of stack
}

// The components `own` of class c in tile t, the last one again in the lanes left over.
void RollTables::layOutClass(uint32_t t, uint32_t c, const std::vector<uint32_t>& own, TileUse& use) {
  const RollClass& r = plan.classes[c];
  const uint32_t count = static_cast<uint32_t>(own.size()), s = padded(count), whole = count / W * W;
  auto member = [&](uint32_t i) -> size_t {
    return own[std::min(i, count - 1)];
  };
  f(t, c, Count) = s;
  f(t, c, Whole) = whole;
  f(t, c, Own) = count;

  f(t, c, Inputs) = static_cast<uint32_t>(use.inputs.size());
  for (uint32_t k = 0; k < kernels[c].rows; ++k)
    for (uint32_t i = 0; i < s; ++i)
      use.inputs.push_back(unread(c, k) ? kNone32 : unknown(c, static_cast<uint32_t>(member(i)), k));

  f(t, c, Card) = numCache;
  f(t, c, CardFrom) = static_cast<uint32_t>(cardIndex.size());
  f(t, c, TableFrom) = static_cast<uint32_t>(constants.size());
  for (uint32_t k = 0; k < r.cards; ++k)
    for (uint32_t i = 0; i < s; ++i) cardIndex.push_back(r.card[member(i) * r.cards + k]);
  for (uint32_t k = 0; k < r.tables; ++k)
    for (uint32_t i = 0; i < s; ++i) constants.push_back(r.constant[member(i) * r.tables + k]);
  numCache += (r.cards + r.tables) * s;

  f(t, c, Memory) = use.cells;
  f(t, c, MemoryFrom) = static_cast<uint32_t>(memoryIndex.size());
  for (size_t k = 0; k < r.loads.size(); ++k)
    for (uint32_t i = 0; i < s; ++i) {
      const uint32_t cell = input.memory[r.memory[member(i) * r.loads.size() + k]].first;
      if (i % W && i < whole) adjacent[c][k] &= cell == memoryIndex.back() + 1;
      if (r.stores[k]) written[cell] = 1;
      memoryIndex.push_back(cell);
    }
  use.cells += static_cast<uint32_t>(r.loads.size()) * s;
  f(t, c, Cache) = numCache;
  numCache += kernels[c].numCache * s;

  const uint32_t entries = static_cast<uint32_t>(kernels[c].entries.size());
  auto results = [&](Field field, uint32_t each) {
    f(t, c, field) = use.results;
    use.results += each * s;
  };
  results(Res, rows(c));
  results(Jr, entries);
  if (react[c]) results(Chg, rows(c)), results(Jq, entries);
}

// The unknowns a tile reads, a vector at a time: neighbours in V as one load, the rest by index.
void RollTables::listInputs(const std::vector<uint32_t>& inputs) {
  for (uint32_t i = 0; i < inputs.size(); i += W) {
    const uint32_t* from = &inputs[i];
    if (from[0] == kNone32) continue;  // nothing reads it
    bool slice = true;
    for (uint32_t l = 1; l < W; ++l) slice &= from[l] == from[0] + l;
    if (slice) {
      inputSlices.insert(inputSlices.end(), {i, from[0]});
    } else {
      inputIndex.push_back(i);
      inputIndex.insert(inputIndex.end(), from, from + W);
    }
  }
  slicesFrom.push_back(static_cast<uint32_t>(inputSlices.size()));
  inputsFrom.push_back(static_cast<uint32_t>(inputIndex.size()));
}

// The sums: rows that look alike in vectors (Group), the others one by one (LongRows).
void RollTables::makeSums() {
  std::vector<Piece> pieces;
  for (uint32_t t = 0; t < kTargets; ++t)
    for (uint32_t r = 0; r < rowsOf[t]; ++r) cutRow(static_cast<Target>(t), r, pieces);
  std::ranges::stable_sort(pieces, {}, [](const Piece& p) { return std::pair(p.key, p.tile); });
  std::vector<Piece> leftOver;
  for (size_t i = 0, end; i < pieces.size(); i = end) {
    for (end = i; end < pieces.size() && pieces[end].key == pieces[i].key; ++end) {
    }
    const std::span<const Piece> alike(&pieces[i], end - i);
    if (pieces[i].count > kLongestRun || alike.size() < 2)
      leftOver.insert(leftOver.end(), alike.begin(), alike.end());
    else
      groupInVectors(alike);
  }
  std::ranges::stable_sort(leftOver, {}, &Piece::tile);
  for (uint32_t t = 0; t < kTargets; ++t) listLongRows(static_cast<Target>(t), leftOver);
}

uint32_t RollTables::Piece::keyOf(Target to, bool goesOn, bool fromZero, uint32_t count, uint32_t signs) {
  const bool isLong = count > kLongestRun;
  return uint32_t(to) << 14 | uint32_t(goesOn) << 13 | uint32_t(fromZero) << 12 |
         (isLong ? kLongestRun + 1 : count) << 8 | (isLong ? 0 : signs);
}

// The terms of row r, tile by tile. A row without any is 0, where something reads it.
void RollTables::cutRow(Target t, uint32_t r, std::vector<Piece>& pieces) const {
  const uint32_t begin = rowBegin[t][r], end = rowBegin[t][r + 1];
  if (begin == end) {
    if (isRead(t, r)) pieces.push_back({Piece::keyOf(t, false, false, 0, 0), 0, r, begin, 0});
    return;
  }
  for (uint32_t q = begin, last; q < end; q = last) {
    const uint32_t tile = tileOf[terms[t][q].component];
    uint32_t signs = 0;
    for (last = q; last < end && tileOf[terms[t][last].component] == tile; ++last)
      if (last - q < kLongestRun) signs |= uint32_t(terms[t][last].negative) << (last - q);
    const bool goesOn = q != begin;
    pieces.push_back({Piece::keyOf(t, goesOn, !goesOn && fromZero(t, r), last - q, signs), tile, r, q, last - q});
  }
}
bool RollTables::isRead(Target t, uint32_t r) const {
  switch (t) {
    case ToRes:
    case ToChg: return true;
    case ToJr: return !carded[0][r] && target.entries[r].resist;
    case ToJq: return !carded[1][r] && target.entries[r].react;
    default: return carded[t - ToCardR][r] != 0;
  }
}
// Where a term stands among the results of its tile.
uint32_t RollTables::position(Target t, const Term& q) {
  if (q.component == comps) return flowsAt + q.at;
  const uint32_t tile = tileOf[q.component], c = plan.classOf[q.component];
  static constexpr Field kWhere[] = {Res, Chg, Jr, Jq, Jr, Jq};
  return f(tile, c, kWhere[t]) + q.at * f(tile, c, Count) + lane[q.component];
}
// Column c of a piece: its row, then where its terms stand.
uint32_t RollTables::number(const Piece& p, uint32_t c) {
  return c == 0 ? placeOf(p.to(), p.row) : position(p.to(), terms[p.to()][p.first + c - 1]);
}

// The vectors of each tile: first the runs of rows whose numbers are consecutive in some
// columns, then what is left, W rows at a time (the last one again in lanes left over: it
// computes the same).
void RollTables::groupInVectors(std::span<const Piece> alike) {
  RowVectors v;
  v.columns = alike[0].count + 1;
  const uint32_t by = alike[0].count ? 1 : 0;  // the column that makes a run (rows without a term: their own numbers)
  for (size_t at = 0; at < alike.size();) {
    const uint32_t tile = alike[at].tile;
    size_t last = at;
    while (last < alike.size() && alike[last].tile == tile) ++last;
    std::vector<Piece> rest;
    for (size_t run; at < last; at += run) {  // rows whose results stand side by side
      run = 1;
      while (run < W && at + run < last && number(alike[at + run], by) == number(alike[at], by) + run) ++run;
      const std::span<const Piece> rows = alike.subspan(at, run);
      if (run == W)
        addVector(v, rows);
      else
        rest.insert(rest.end(), rows.begin(), rows.end());
    }
    for (size_t r = 0; r < rest.size(); r += W)
      addVector(v, std::span(rest).subspan(r, std::min<size_t>(W, rest.size() - r)));
  }
  // One loop for the slices most vectors have, one for the others.
  std::array<uint32_t, 1u << (kLongestRun + 1)> having{};
  for (const RowVectors::One& one : v.list) ++having[one.slices];
  const uint32_t common = static_cast<uint32_t>(std::ranges::max_element(having) - having.begin());
  addGroup(v, alike[0], common, true);
  if (common != 0) addGroup(v, alike[0], common, false);
}
void RollTables::addVector(RowVectors& v, std::span<const Piece> rows) {
  RowVectors::One one{rows[0].tile, 0, v.lanes.size()};
  for (uint32_t c = 0; c < v.columns; ++c) {
    bool slice = true;
    for (uint32_t l = 0; l < W; ++l) {
      v.lanes.push_back(number(rows[std::min<size_t>(l, rows.size() - 1)], c));
      slice &= v.lanes.back() == v.lanes[v.lanes.size() - 1 - l] + l;
    }
    one.slices |= uint32_t(slice) << c;
  }
  v.list.push_back(one);
}
// Of the vectors `v` those that have the slices `common`, or those that do not.
void RollTables::addGroup(const RowVectors& v, const Piece& shape, uint32_t common, bool having) {
  Group g{shape.to(), shape.goesOn(), shape.fromZero(), shape.count, shape.signs(), having ? common : 0, {}, {}, 0};
  auto width = [&](uint32_t c) {
    return g.slices >> c & 1 ? 1 : W;
  };
  for (uint32_t c = 0; c < v.columns; ++c) g.words += width(c);
  uint32_t made = 0;
  size_t at = 0;
  for (uint32_t t = 0; t < tiles; ++t) {
    g.range.push_back(made);
    for (; at < v.list.size() && v.list[at].tile == t; ++at) {
      if (((v.list[at].slices & common) == common) != having) continue;
      for (uint32_t c = 0; c < v.columns; ++c) {
        const auto from = v.lanes.begin() + static_cast<ptrdiff_t>(v.list[at].first + size_t(c) * W);
        g.index.insert(g.index.end(), from, from + width(c));
      }
      ++made;
    }
    g.range.push_back(made);
  }
  if (made) groups.push_back(std::move(g));
}

void RollTables::listLongRows(Target t, std::span<const Piece> pieces) {
  LongRows& l = longRows[t];
  size_t at = 0;
  for (uint32_t tile = 0; tile < tiles; ++tile) {
    l.range.push_back(static_cast<uint32_t>(l.row.size()));
    for (; at < pieces.size() && pieces[at].tile == tile; ++at) {
      const Piece& p = pieces[at];
      if (p.to() != t) continue;
      l.row.push_back(placeOf(t, p.row) | (p.goesOn() ? kNegative : 0) | (p.fromZero() ? kFromZero : 0));
      l.begin.push_back(static_cast<uint32_t>(l.terms.size()));
      for (uint32_t k = 0; k < p.count; ++k) {
        const Term& q = terms[t][p.first + k];
        l.terms.push_back(position(t, q) | (q.negative ? kNegative : 0));
      }
    }
    l.range.push_back(static_cast<uint32_t>(l.row.size()));
  }
  l.begin.push_back(static_cast<uint32_t>(l.terms.size()));
}

// What the module contributes to each branch whose flow is an unknown (vams_env.flow_mode): the kind of the last
// contribution. They all run at every evaluation.
void RollTables::findModes() {
  modes.assign(input.flows.size(), 0);
  if (!modes.empty()) {
    const FlowOf flowOf(input);
    for (const ir::Inst& in : m.body.insts)
      if (static_cast<AOp>(in.op) == AOp::ContribFlow || static_cast<AOp>(in.op) == AOp::ContribPotential)
        if (const uint32_t f = flowOf(in); f != kNone32) {
          uint8_t& mode = modes[f];  // 4: a constant 0 V and nothing else
          const ir::Inst& v = m.body.insts[in.c];
          const bool nought = static_cast<AOp>(v.op) == AOp::Const && m.consts[v.a] == 0.0;
          mode = static_cast<AOp>(in.op) != AOp::ContribPotential ? 1 : nought && (mode < 2 || mode == 4) ? 4 : 2;
        }
  }
}

void RollTables::listCardCopies() {
  for (int q = 0; q < 2; ++q) {
    auto& [runs, some, single] = copies[q];
    for (uint32_t e = 0; e < E; e += W) {
      uint32_t which = 0;
      for (uint32_t k = 0; k < W && e + k < E; ++k) which |= uint32_t(carded[q][e + k]) << k;
      if (which == (1u << W) - 1 && !runs.empty() && runs.back() == e)
        runs.back() += W;
      else if (which == (1u << W) - 1)
        runs.insert(runs.end(), {e, e + W});
      else if (which && e + W <= E && W > 2)
        some.insert(some.end(), {e, which});
      else
        for (uint32_t k = 0; k < W; ++k)
          if (which >> k & 1) single.push_back(e + k);
    }
  }
}

}  // namespace vams::be
