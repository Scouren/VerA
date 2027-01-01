// SetupPlan: what the card and the temperature determine of a module, computed once per instance and read by its kernels.
#pragma once
#include <algorithm>
#include <map>
#include <tuple>
#include <vector>

#include "card_only.h"

namespace vams::be {

// What the card and the temperature determine of a module's body: `<m>_setup` computes it once per
// instance and the node kernels read it from `cache`. An
// instruction is set-up time when all it reads is and it does nothing but compute; a phi, when the branch
// that decides between its inputs is too (it becomes a select). Everything set-up time is computed whether
// or not its block would have run: it has no effect, and what the block guards is still guarded.
struct SetupPlan {
  std::vector<uint8_t> is;  // per instruction
  std::vector<uint32_t>
      slot;  // where the kernels find it in the cache; kNone32: they do not read it, or compute it (a constant, a parameter)
  std::vector<uint32_t> decides;  // per phi that `is`: the condition, and which input it chooses when true
  std::vector<uint8_t> whenTrue;
  std::vector<uint8_t> needed;  // what the set-up kernel computes
  std::vector<uint8_t> read;    // what the kernels read, of the set-up or not
  std::vector<uint8_t>
      likely;  // per branch: where the default card goes: 1 the true side, 2 the false one, 0 not known
  // A value that is only tested against 0 is one bit (most of a compact model's: the conditions of its
  // switches): `bits` of them in the first `words` cells, then the numbers, those that every evaluation reads first.
  // An instance's cache is what an evaluation in a large circuit waits for.
  std::vector<uint8_t> bit;  // the slot is a bit's number
  uint32_t bits = 0, words = 0;
  uint32_t count = 0;           // cache cells
  bool env = false;             // reads the given flags, the connected ports or $mfactor
  std::vector<uint32_t> depth;  // per value of the cache: how many decisions stand before its first use
  std::vector<uint8_t>
      usual;  // per value: a kernel reads it on the way the default card takes (usualCells; empty: not known)
  std::vector<uint8_t>
      atStart;  // the set-up computes it, as it is at the initial step, for a settled phi; no kernel reads it from there
  std::vector<uint8_t>
      settled;  // the phis of settledPhis: the value the first input has (an OSDI instance that is set up again starts afresh)
  // An OSDI instance has its cache in two blocks (runtime/vams_device.h), each shared by the instances it is equal for:
  // what follows from the model's card and the temperature alone, the first `card` cells, and what the parameters an
  // instance has of its own (its geometry) decide. A kernel finds the first block through a pointer that stands before the
  // cells of the second one. 0: one array.
  uint32_t card = 0;
  // One more bit, not a value of the body: the entries of the matrix behind the first group are 0 (CardPattern).
  bool wantsNarrow = false;
  uint32_t narrow = kNone32;       // its number
  std::vector<double> usualValue;  // per value: what it is for the default card (defaultCard), where usualKnown
  std::vector<uint8_t> usualKnown;
  std::vector<uint32_t> wordCells;  // the cells that hold bits
  // What follows from the card, the temperature and one potential V(pivot) alone: the temperature scaling of a model with
  // self-heating, a fifth of its evaluation. With V(pivot) = +0, as where the card has no self-heating and the node is
  // ground, these values and their derivatives by it are numbers of the set-up; else <m>_warm computes them all, once per
  // evaluation, into a copy of the cache. Either way the kernels read them as cells.
  uint32_t pivot = kNone32;
  std::vector<uint8_t> warm, warmed;  // per instruction: it is one; ... and <m>_warm computes it
  std::vector<uint32_t> slope;        // per value with a cell: the cell of its derivative, or kNone32
  uint32_t zeros =
      kNone32;  // the cell with the bits V(pivot) must not have for the numbers in the cache to be its: all, or all but the sign
  bool isWarm(uint32_t i) const { return i < warm.size() && warm[i]; }
  // Per value the card decides and something of the bias is divided by: the cell of its reciprocal, or kNone32. d(a / c) is
  // da * (1 / c): the slope is the card's where the quotient is not.
  std::vector<uint32_t> reciprocal;
  uint32_t reciprocalOf(uint32_t i) const { return i < reciprocal.size() ? reciprocal[i] : kNone32; }
  // Entries of the matrix that the card decides (a conductance, a fixed capacitance): the whole sum is a number of the
  // set-up, and nothing of it is left in the kernels. Sorted: resistive ones first, then by row and column.
  struct Entry {
    bool react;
    uint32_t row, col, cell;
    uint32_t same;  // the first entry with the same sum, whose cell it is
    uint32_t
        turned;  // an earlier entry whose sum has every sign turned, or kNone32: 0 less that one has the bits of this one (a sum starts from 0, and
    // rounding knows no sign). A batch takes that: a column less to read. One instance has a cell for each: neighbours are one vector.
    auto key() const { return std::tuple(react, row, col); }
  };
  std::vector<Entry> entries;
  std::vector<uint8_t> linear;  // per value: the set-up computes its derivatives for them
  const Entry* entry(bool react, uint32_t row, uint32_t col) const {
    const auto e = std::ranges::lower_bound(entries, std::tuple(react, row, col), {}, &Entry::key);
    return e != entries.end() && e->key() == std::tuple(react, row, col) ? &*e : nullptr;
  }
  // The numbers of the slots. `first`: per instruction, whether its cell belongs to the ones that come first (null: all
  // do); `own`: whether it depends on a parameter of the instance (null: one array).
  void number(const std::vector<uint8_t>* first, const std::vector<uint8_t>* own = nullptr);
  bool cached(uint32_t i) const { return i < slot.size() && slot[i] != kNone32; }
  bool isBit(uint32_t i) const { return cached(i) && bit[i]; }
};

// When the entries of the matrix are known, for a sum of flows that no condition guards, each a potential times and over
// what the card decides. `is(v)`: v is known at set-up. Everything else: with the bias.
struct EntryTimes {
  // Per value: the latest time of what its derivatives (its charge's) are made of. Const also where it has none.
  std::vector<BindingTime> slope, capacitance;
  std::map<std::tuple<bool, uint32_t, uint32_t>, BindingTime> of;  // (react, row, column)
  std::vector<BindingTime>
      equation[2];  // [react], per branch flow that is an unknown: of its row (empty: with the bias)
  // `loose`: per value: it is read where it may not have been computed (planSetup). `flows`: a branch flow that is an
  // unknown counts as a potential does; a set-up has no entries of such.
  template <class Is>
  EntryTimes(const AmirModule& m, const CfgDeps& D, const std::vector<uint8_t>& loose, Is&& is, bool flows = false) {
    const ir::Body& body = m.body;
    const uint32_t n = static_cast<uint32_t>(body.insts.size());
    if (D.settles()) return;
    std::vector<uint8_t> warm(n, 0);  // depends on the temperature (or, to be safe, on a choice)
    for (uint32_t i = 0; i < n; ++i) {
      const ir::Inst& in = body.insts[i];
      const uint32_t traits = kAmirTraits[in.op];
      warm[i] = static_cast<AOp>(in.op) == AOp::SysQuery || static_cast<AOp>(in.op) == AOp::Phi ||
                static_cast<AOp>(in.op) == AOp::CallN || (traits & ir::kRefA && in.a < n && warm[in.a]) ||
                (traits & ir::kRefB && in.b < n && warm[in.b]) || (traits & ir::kRefC && in.c < n && warm[in.c]);
    }
    auto card = [&](uint32_t v) {
      if (static_cast<AOp>(body.insts[v].op) == AOp::Const) return BindingTime::Const;
      return !is(v) || body.insts[v].type != Type::Real || !D.dep[v].empty() ? BindingTime::Bias
             : warm[v]                                                       ? BindingTime::Temp
                                                                             : BindingTime::Param;
    };
    slope.assign(n, BindingTime::Const), capacitance.assign(n, BindingTime::Const);
    for (uint32_t i = 0; i < n; ++i) {  // operands come first, but for what goes round a loop: phis
      const ir::Inst& in = body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (!D.dep[i].empty()) {
        const bool left = op != AOp::Mul || D.dep[in.b].empty();
        switch (op) {
          case AOp::Potential: break;
          case AOp::FlowUnknown: slope[i] = flows ? BindingTime::Const : BindingTime::Bias; break;
          case AOp::Neg: slope[i] = slope[in.a]; break;
          case AOp::Add:
          case AOp::Sub: slope[i] = std::max(slope[in.a], slope[in.b]); break;
          case AOp::Mul:
          case AOp::Div: slope[i] = std::max(slope[left ? in.a : in.b], card(left ? in.b : in.a)); break;
          default: slope[i] = BindingTime::Bias; break;
        }
        if (in.type != Type::Real || loose[i]) slope[i] = BindingTime::Bias;
      }
      if (D.lin[i]) switch (op) {
          case AOp::Ddt: capacitance[i] = slope[in.a]; break;
          case AOp::Neg: capacitance[i] = capacitance[in.a]; break;
          case AOp::Add:
          case AOp::Sub: capacitance[i] = std::max(capacitance[in.a], capacitance[in.b]); break;
          case AOp::Mul:
            capacitance[i] =
                D.lin[in.a] ? std::max(capacitance[in.a], card(in.b)) : std::max(capacitance[in.b], card(in.a));
            break;
          case AOp::Div: capacitance[i] = std::max(capacitance[in.a], card(in.b)); break;
          default: capacitance[i] = BindingTime::Bias; break;
        }
    }
    std::vector<uint8_t> spoilt(D.nets, 0),
        again(body.blocks.size(), 0);  // rows something else adds to; blocks of a loop
    auto spoil = [&](uint32_t net) {
      if (net < D.nets) spoilt[net] = 1;
    };
    for (uint32_t k = 0; k < D.flows; ++k)
      if (m.flows[k].port || D.isDirect(k))
        spoil(m.flows[k].pos), spoil(m.flows[k].neg);  // (another flow has a column of its own)
    for (const AmirModule::KeyedBranch& k : m.keyed) spoil(k.pos), spoil(k.neg);
    for (uint32_t k = 0; k < body.blocks.size(); ++k)
      for (uint32_t before : body.blocks[k].pred)
        if (before != kNone32 && before >= k) std::fill(again.begin() + k, again.begin() + before + 1, uint8_t(1));
    for (auto& rows : equation) rows.assign(D.flows, BindingTime::Const);
    const ir::Dominators after(body, true);
    bool reversed = false;
    for (uint32_t k = 0; k < body.blocks.size(); ++k) {
      const bool always = after.dominates(k, 0) && !again[k];
      for (uint32_t i = body.blocks[k].first; i < body.blocks[k].first + body.blocks[k].count; ++i) {
        const ir::Inst& in = body.insts[i];
        if (!isContribution(static_cast<AOp>(in.op))) continue;
        const uint32_t flow =
            static_cast<AOp>(in.op) == AOp::ContribKeyed ? m.keyed[in.a].flow : D.flowOf(in.a, in.b, &reversed);
        if (flow != kNone32) {  // V(pos) - V(neg) - what is contributed, unless a flow can be, too
          const bool potential = static_cast<AOp>(in.op) == AOp::ContribPotential && always;
          if (!potential || !D.dep[in.c].empty())
            equation[0][flow] = std::max(equation[0][flow], potential ? slope[in.c] : BindingTime::Bias);
          if (!potential || D.lin[in.c])
            equation[1][flow] = std::max(equation[1][flow], potential ? capacitance[in.c] : BindingTime::Bias);
        }
        if (static_cast<AOp>(in.op) != AOp::ContribFlow || flow != kNone32) continue;
        for (uint32_t row : {in.a, in.b}) {
          if (row >= D.nets) continue;
          for (bool react : {false, true}) {
            if (react && !D.lin[in.c]) continue;
            for (uint32_t u : react ? D.qdep[in.c] : D.dep[in.c]) {
              BindingTime& t = of[{react, row, u}];
              t = std::max(t, spoilt[row] || !always || D.isAux(u) ? BindingTime::Bias
                              : react                              ? capacitance[in.c]
                                                                   : slope[in.c]);
            }
          }
        }
      }
    }
  }
  void tell(NodeTable& t) const;
};

// Where the branches of a compact model go with every parameter at its default, 27 C: most of them are decided by the
// card and never change, and what they cost is the layout of the code.
void defaultCard(const AmirModule& m, SetupPlan& p);

// Which values of the set-up the kernels read where the default card leads (defaultCard's branches; where the bias
// decides, both ways): they stand together in the cache, so that an evaluation touches fewer of its lines.
void usualCells(const AmirModule& m, SetupPlan& p);

// Per instruction of the set-up: it depends on one of these parameters, or on what else is an instance's own.
std::vector<uint8_t> dependsOn(const AmirModule& m, const SetupPlan& p, const std::vector<uint8_t>& params);

std::vector<uint32_t> blocksOf(const ir::Body& body);

// Per value: it is read where its definition may not have run, and reads as 0 there (KernelEmitter::computeSpills).
std::vector<uint8_t> looseValues(const AmirModule& m, const std::vector<uint32_t>& blockOf, const ir::Dominators& dom);

struct PlanOptions {
  bool domainChecks = false;  // --domain-errors: an operation that is checked stays in the kernels
  bool skipSysTasks = false;
  bool packed = false;                // conditions as bits
  bool cardCells = false;             // the parameters the kernels read have cells too
  std::vector<uint8_t> settled = {};  // SetupPlan::settled
  bool shared = false;                // a card of --emit=core: it has what $simparam reads, and serves many instances:
                                      // $mfactor is no number of it
  std::vector<uint32_t> reads = {};   // values that another module of the same instructions reads besides
  uint32_t warmth = 0;                // the least work that makes values of a potential worth cells; 0: none
};
SetupPlan planSetup(const AmirModule& m, const CfgDeps& deps, const PlanOptions& options);

// The entries that become numbers of the set-up (SetupPlan::entries, linear); returns the set-up values they are made of
// (card_entries.cpp).
std::vector<uint32_t> cardEntries(const AmirModule& m, const CfgDeps& D, SetupPlan& p, const EntryTimes& times);

// The parameters the kernels read from the card's row: those of no set-up value and not in the cache themselves.
std::vector<uint32_t> cardReads(const AmirModule& m, const SetupPlan* plan);

// Which entries of the table the card decides.
void tellTimes(const AmirModule& m, const CfgDeps& D, NodeTable& t);

}  // namespace vams::be
