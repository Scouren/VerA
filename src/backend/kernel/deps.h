// Which unknowns the values of a module depend on (CfgDeps), and what else the kernel generator asks about a body.
#pragma once
#include <algorithm>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../../../runtime/vams_model.h"
#include "../../../runtime/vams_sim.h"
#include "vams/ir/observers.h"
#include "../llvm_unit.h"

namespace vams::be {

constexpr double kBoltzmann = 1.380649e-23, kCharge = 1.602176634e-19;

using Set = std::vector<uint32_t>;  // sorted unknown indices

struct CfgDeps {
  bool nodes = false;  // node form: a ddt reads its implicit unknown
  // Small signal (point form, eval_small_signal): the tangent columns are the real parts of
  // d/d x[u] (column u) and of d/d stimulus (column unknowns), then their imaginary parts
  // (column W + u, W = unknowns + 1), as the interpreter's complex tangents (amir_eval.cpp).
  bool ss = false;
  uint32_t W = 0;
  // S and the partner column (real <-> imaginary part) of each of its columns: what a
  // complex gain can reach.
  Set spread(const Set& from) const;
  uint32_t nets = 0, flows = 0, implicit = 0, unknowns = 0;
  std::vector<uint32_t> implicitOf;  // per state slot: its implicit unknown (index among the implicit ones), or kNone32
  std::vector<Set> dep;              // per instruction
  std::vector<Set> memDep;           // per memory variable: what its stores can depend on
  std::vector<std::pair<uint32_t, uint32_t>> flowList, probes;  // (pos, neg) of each flow unknown / probed flow source
  std::map<std::pair<uint32_t, uint32_t>, uint32_t> flowAt,
      probeAt;                       // the first of flowList / probes on two nets, in either order
  std::vector<uint32_t> keyedProbe;  // per keyed branch (AmirModule::keyed): the probe that reads it, or kNone32
  std::vector<uint32_t> keyedFlow;   // per keyed branch: its flow unknown, or kNone32
  std::vector<Set> probeDep;         // per probe: what the contributions to the branch depend on
  // Per probe: every read of it comes after every contribution to its branch, so what this pass has added up
  // so far is the flow the interpreter settles on, and no second pass has to confirm it. (Reading back the
  // device's own currents for its operating-point variables is the usual case; it cost the model twice.)
  std::vector<uint8_t> late;
  bool settles() const { return std::ranges::find(late, 0) != late.end(); }
  void findLateProbes(const AmirModule& m);
  std::vector<Set> branchDep;       // per flow unknown: what its branch equation's contributions depend on
  std::vector<Set> branchQ;         // ... and their charges (folded ddt values)
  std::vector<uint8_t> branchHasQ;  // a contribution to it carries a charge
  std::vector<uint8_t> direct;      // per flow unknown: none is needed (directBranches); empty: all are
  bool isDirect(uint32_t k) const { return k < direct.size() && direct[k]; }
  std::vector<Set> chargeDep;  // per implicit unknown: what the quantity under the ddt depends on
  // Auxiliary columns (node form only), after the unknowns: one per $limit call, noise
  // source call and ac_stim call. A value's tangent along such a column is its
  // derivative with respect to that call's result, so a row's tangent along it says how
  // the call enters the row: dRES/dlim for the limiting right-hand side, the transfer of a
  // noise or AC source. They never enter the Jacobian.
  enum class Aux : uint8_t {
    Limit,
    Noise,
    Ac,
    Dyn
  };  // Dyn: an absdelay, whose small-signal transfer depends on the frequency
  struct AuxCol {
    Aux kind;
    uint32_t inst, index;  // the call; its number among the calls of its kind
  };
  std::vector<AuxCol> aux;      // column unknowns + k
  std::vector<uint32_t> auxOf;  // per instruction: its aux column, or kNone32
  uint32_t numLimits = 0, numNoise = 0, numAc = 0, numDyn = 0;
  bool isAux(uint32_t u) const { return u >= unknowns; }
  // Linear ddt (node form): a ddt site whose every use is linear and ends in flow
  // contributions to branches without a flow unknown is no unknown: its quantity is a
  // charge of the nets it is contributed to (value = R + sum of k_s * ddt(x_s), each k_s
  // decided by the card). The other sites keep an implicit
  // unknown, also one whose contribution depends on the bias (`if (Vds > 0) I(d) <+ ddt_q; else
  // I(s) <+ ddt_q;`, EKV 2.6): the derivative is that of the operand, wherever it was contributed at
  // the last point.
  std::vector<uint8_t> folded;  // per state slot
  std::vector<uint8_t> lin;     // per instruction: carries folded ddt values linearly
  std::vector<Set> qdep;        // per instruction: what its charge depends on
  void classifyDdt(const AmirModule& m);
  std::vector<uint8_t> carries_;  // per memory variable: a value written in this evaluation is read back
  const AuxCol& auxCol(uint32_t u) const { return aux[u - unknowns]; }
  // A part of `whole`'s module (splitObservers): the same unknowns, charges and columns, what depends on them
  // anew. `values`: only the columns of small-signal sources count.
  bool sourcesOnly = false;
  // `order`: variable k of the part is order[k] of the module; empty: k.
  CfgDeps(const CfgDeps& whole, std::span<const uint32_t> order, const AmirModule& part, bool values);
  // `values`: no value depends on an unknown (eval_noise, which has no Jacobian).
  CfgDeps(const AmirModule& m, bool nodeForm, bool smallSignal = false, bool values = false);
  // A fixpoint: loops (phis whose input comes later), and memory variables and probes,
  // which carry what is stored or contributed anywhere in the body to every read.
  void propagate(const AmirModule& m) {
    for (bool changed = true; changed;) {
      changed = false;
      for (uint32_t i = 0; i < m.body.insts.size(); ++i) changed |= rule(m, i);
    }
  }
  // The interpreter's lookups (amir_eval.cpp): a port flow is no branch between nets, a keyed
  // probe is found by its key only.
  uint32_t flowOf(uint32_t pos, uint32_t neg, bool* reversed) const {
    return numberAt(flowAt, flowList, pos, neg, reversed);
  }
  uint32_t probeOf(uint32_t pos, uint32_t neg, bool* reversed) const {
    return numberAt(probeAt, probes, pos, neg, reversed);
  }
  uint32_t probeOfKey(uint32_t key) const { return keyedProbe[key]; }
  static uint32_t numberAt(const std::map<std::pair<uint32_t, uint32_t>, uint32_t>& at,
                           const std::vector<std::pair<uint32_t, uint32_t>>& list, uint32_t pos, uint32_t neg,
                           bool* reversed);
  // The flow unknown whose equation a contribution goes into, or kNone32.
  uint32_t branchOf(const ir::Inst& in) const;
  bool rule(const AmirModule& m, uint32_t i);
  bool ruleValue(const AmirModule& m, uint32_t i);

 private:
  bool ruleDdt(uint32_t i, const ir::Inst& in);
  bool ruleArguments(const AmirModule& m, uint32_t i, const ir::Inst& in);
  bool ruleFunction(const AmirModule& m, uint32_t i, const ir::Inst& in);
  bool ruleOperator(const AmirModule& m, uint32_t i, const ir::Inst& in);
  bool ruleContribution(const ir::Inst& in);
};

// ... and which of those need the run-time library.
bool callNNeedsEnv(Builtin b);

bool unwieldy(const AmirModule& m);

bool unite(Set& into, const Set& from);

bool isZeroConstant(const AmirModule& m, uint32_t value);

// A number variable that is no array.
bool plainLoad(const AmirModule& m, const ir::Inst& in);

// String variables that keep their value: each cell holds the bits of a pointer (to a
// constant of the model, a card's text, or a string of the run-time library's context,
// which lives until vams_ctx_reset), and its length is a cell of its own after the
// other state cells. stringCells: how many; stringCellOf: per memory variable, the index
// of its first length cell among them (kNone32 for a number variable).
uint32_t stringCellsOf(const AmirModule& m);

std::vector<uint32_t> stringCellOf(const AmirModule& m);

// ---- which unknowns each value can depend on ---------------------------------------------------
// The operator of a call whose small-signal transfer is not its large-signal partial
// (vams_op_ac_gain, runtime/vams_sim.h), or VAMS_AC_NONE.
uint32_t acOpOf(Builtin b);

// $simparam("name", number): the simulator's table answers it, with the default where that has no such name.
bool numberWithDefault(const AmirModule& m, const ir::Inst& in);
// `in`: a $simparam of a constant name (not the iteration's) that is an error where the simulator says nothing.
bool numberOrError(const AmirModule& m, const ir::Inst& in);

uint32_t limitKind(std::string_view f);
// How many arguments the function takes, by vams_lim_kind. A call may have two more: a sign and a value to begin at (vams_dev_limit).
inline constexpr uint32_t kLimitTakes[VAMS_LIM_KINDS] = {2, 1, 0, 1};

// The branch a contribution reaches, as the rows of a source: a flow contribution to a
// branch without a flow unknown: (pos, neg); a contribution to a branch whose flow is
// unknown k: (nets + k, ground), its branch equation.
std::pair<uint32_t, uint32_t> sourceRows(const AmirModule& m, const CfgDeps& D, const ir::Inst& in);

// A contribution of any kind (flow, potential, to a keyed branch, an indirect assignment).
bool isContribution(AOp op);

// The sources of a table (NodeTable::noise, NodeTable::ac) by their call and rows.
class SourceIndex {
 public:
  SourceIndex() = default;
  explicit SourceIndex(const std::vector<NodeTable::Source>& list);
  void add(const NodeTable::Source& source, uint32_t number);
  // The source of call `site` on rows (pos, neg), in either orientation, or kNone32.
  uint32_t find(uint32_t site, uint32_t pos, uint32_t neg, bool* reversed) const;
  struct Place {
    uint32_t pos, neg, number;
  };
  std::span<const Place> of(uint32_t site) const;  // a call reaches a few branches

 private:
  std::vector<std::vector<Place>> bySite_;
};

// The branches of an OSDI device that need no unknown for their flow: the card alone makes each a short of
// constant 0 V, whose nodes the simulator makes one, or a source of flow, which goes into the equations of its
// nodes; nothing reads the flow. Only where the nodes the shorts can join have one node at most that the
// simulator cannot merge with another (a terminal, ground): a short between two of those is a current to solve
// for (vams_osdi.c). The unknown keeps its number, without an equation, and is always collapsed into ground.
std::vector<uint8_t> directBranches(const AmirModule& m, const CfgDeps& D, uint32_t terminals);

// The node table of the CFG node form: nets, flows, implicit unknowns; the pattern.
NodeTable cfgNodeTable(const AmirModule& m, const CfgDeps& D, const StringInterner& strings);

// The first argument of a call, a constant index; kNone32: it is none.
uint32_t constantIndex(const AmirModule& m, const ir::Inst& in);

// The parameters $param_given asks about, or nothing if it asks by an index that is computed.
std::optional<std::vector<uint32_t>> cfgGiven(const AmirModule& m);

// Ops with nothing but a value: left out when no live instruction reads the value.
bool skippable(AOp op);

}  // namespace vams::be
