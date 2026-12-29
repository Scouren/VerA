// The node form's table: which rows and columns a module has, the entries of its matrix, its sources, limits and shorts
// (NodeTable, llvm_unit.h).
#include <algorithm>
#include <numeric>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../../../runtime/vams_model.h"
#include "deps.h"
#include "setup_plan.h"

namespace vams::be {

std::vector<uint8_t> directBranches(const AmirModule& m, const CfgDeps& D, uint32_t terminals) {
  std::vector<uint8_t> ok(D.flows, 0), shorts(D.flows, 0);
  for (uint32_t k = 0; k < D.flows; ++k)
    ok[k] = !m.flows[k].port && !m.flows[k].probeOnly && m.flows[k].pos != m.flows[k].neg;
  if (std::ranges::find(ok, 1) == ok.end()) return {};
  CardOnly cardOnly(m);
  ControlDeps on(m.body);
  for (uint32_t blk = 0; blk < m.body.blocks.size(); ++blk)
    for (uint32_t i = m.body.blocks[blk].first; i < m.body.blocks[blk].first + m.body.blocks[blk].count; ++i) {
      const ir::Inst& in = m.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      if (op == AOp::FlowUnknown) ok[in.a] = 0;
      if (op == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Ddx) {  // a derivative along it
        const uint32_t cell = m.body.insts[in.b].b, at = cell == kNone32 ? kNone32 : m.body.insts[cell].a;
        const double u =
            at != kNone32 && static_cast<AOp>(m.body.insts[at].op) == AOp::Const ? m.consts[m.body.insts[at].a] : -1.0;
        if (u >= D.nets && u < D.nets + D.flows) ok[static_cast<uint32_t>(u) - D.nets] = 0;
      }
      const uint32_t k = D.branchOf(in);
      if (k == kNone32) continue;
      const bool potential = op == AOp::ContribPotential || (op == AOp::ContribKeyed && in.b == 0);
      if (op == AOp::ContribIndirect || (potential && !isZeroConstant(m, in.c))) ok[k] = 0;
      shorts[k] |= potential && isZeroConstant(m, in.c);
      for (uint32_t a : on.of(blk)) {
        const ir::Inst& br = m.body.insts[m.body.blocks[a].first + m.body.blocks[a].count - 1];
        if (static_cast<AOp>(br.op) == AOp::CondBr && !cardOnly(br.a)) ok[k] = 0;
      }
    }
  std::vector<uint32_t> group(size_t(D.nets) + 1);  // what the shorts can join; the last: ground
  std::iota(group.begin(), group.end(), 0u);
  auto root = [&](uint32_t n) {
    for (n = std::min(n, D.nets); group[n] != n;) n = group[n] = group[group[n]];
    return n;
  };
  for (uint32_t k = 0; k < D.flows; ++k)
    if (shorts[k]) group[root(m.flows[k].pos)] = root(m.flows[k].neg);
  std::vector<uint32_t> fixed(group.size(), 0);
  for (uint32_t n = 0; n <= D.nets; ++n)
    if (n < terminals || n == D.nets) ++fixed[root(n)];
  for (uint32_t k = 0; k < D.flows; ++k) ok[k] = ok[k] && shorts[k] && fixed[root(m.flows[k].pos)] <= 1;
  return ok;
}

// The table of a node form, made step by step.
class TableMaker {
 public:
  TableMaker(const AmirModule& module, const CfgDeps& deps, const StringInterner& names)
      : m(module), D(deps), strings(names) {}

  NodeTable make() {
    t.nets = D.nets;
    t.flows = D.flows;
    t.implicit = D.implicit;
    t.state = m.memoryCells() + stringCellsOf(m);  // the numbers' and strings' cells, then the strings' lengths
    t.oneByOne = true;
    t.flowBranches = m.flows;
    nameTheNodes();
    t.resist.assign(t.size(), 0);
    t.react.assign(t.size(), 0);
    nodeRows();
    for (uint32_t k = 0; k < D.flows; ++k)
      if (!m.flows[k].port) flowRow(k);
    implicitRows();
    portRows();
    std::ranges::sort(
        entries, [](const NodeEntry& a, const NodeEntry& b) { return a.row != b.row ? a.row < b.row : a.col < b.col; });
    t.entries = std::move(entries);
    delayTerms();
    limitSites();
    sources();
    shorts();
    count();
    return std::move(t);
  }

 private:
  void nameTheNodes() {
    auto netName = [&](uint32_t n) {
      return n == kNone32 ? std::string() : std::string(strings.str(m.nets[n]));
    };
    for (uint32_t i = 0; i < D.nets; ++i) t.names.push_back(netName(i));
    for (const AmirModule::FlowBranch& f : m.flows)
      t.names.push_back(f.port             ? "I(<" + netName(f.pos) + ">)"
                        : f.neg == kNone32 ? "I(" + netName(f.pos) + ")"
                                           : "I(" + netName(f.pos) + "," + netName(f.neg) + ")");
    for (uint32_t s = 0; s < D.implicit; ++s) t.names.push_back("ddt" + std::to_string(s));
    t.implicitNode.assign(D.implicit, 0);
    for (uint32_t i = 0; i < m.body.insts.size(); ++i)
      if (const ir::Inst& in = m.body.insts[i];
          static_cast<AOp>(in.op) == AOp::Ddt && in.b < D.implicitOf.size() && D.implicitOf[in.b] != kNone32)
        t.implicitNode[D.implicitOf[in.b]] = m.body.origin[i];
  }

  NodeEntry& entry(uint32_t row, uint32_t col) {
    auto [it, fresh] = entryAt.try_emplace(uint64_t(row) << 32 | col, static_cast<uint32_t>(entries.size()));
    if (fresh) entries.push_back(NodeEntry{row, col, false, false, BindingTime::Const, BindingTime::Const});
    return entries[it->second];
  }
  void resist(uint32_t row, uint32_t col, BindingTime time) {
    NodeEntry& e = entry(row, col);
    e.resist = true;
    e.resistTime = std::max(e.resistTime, time);
  }
  // Something is added to the row that depends on `unknowns`; to its charge.
  void resists(uint32_t row, const Set& unknowns) {
    t.resist[row] = 1;
    for (uint32_t u : unknowns)
      if (!D.isAux(u)) resist(row, u, BindingTime::Bias);
  }
  void reacts(uint32_t row, const Set& unknowns) {
    t.react[row] = 1;
    for (uint32_t u : unknowns) {
      if (D.isAux(u)) continue;
      NodeEntry& e = entry(row, u);
      e.react = true;
      e.reactTime = BindingTime::Bias;
    }
  }

  // Contributions to branches without an unknown for their flow: into the rows of their nets.
  void nodeRows() {
    for (const ir::Inst& in : m.body.insts) {
      const AOp op = static_cast<AOp>(in.op);
      const bool keyed = op == AOp::ContribKeyed && in.b != 0;
      if ((op != AOp::ContribFlow && !keyed) || D.branchOf(in) != kNone32) continue;
      for (uint32_t node : {keyed ? m.keyed[in.a].pos : in.a, keyed ? m.keyed[in.a].neg : in.b}) {
        if (node >= D.nets) continue;
        resists(node, D.dep[in.c]);
        if (D.lin[in.c]) reacts(node, D.qdep[in.c]);  // a folded ddt: a charge of the node
      }
    }
  }

  // Branch flow k: into the rows of its nets, and the equation of the branch (KernelEmitter::branchEquation).
  void flowRow(uint32_t k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    const uint32_t row = D.nets + k;
    if (D.isDirect(k)) {  // it has no equation: its contributions are the nodes'
      for (uint32_t node : {f.pos, f.neg}) {
        if (node >= D.nets) continue;
        resists(node, D.branchDep[k]);
        if (D.branchHasQ[k]) reacts(node, D.branchQ[k]);
      }
      return;
    }
    for (uint32_t node : {f.pos, f.neg}) {
      if (node >= D.nets) continue;
      t.resist[node] = 1;
      resist(node, row, BindingTime::Const);  // the flow leaves pos and enters neg
      resist(row, node, BindingTime::Bias);   // V(pos) - V(neg) in a potential equation (which one holds can change)
    }
    resist(row, row, BindingTime::Bias);  // the flow in a flow equation
    resists(row, D.branchDep[k]);
    if (D.branchHasQ[k]) reacts(row, D.branchQ[k]);  // folded ddt values in its contributions
  }

  void implicitRows() {
    for (uint32_t s = 0; s < D.implicit; ++s) {
      const uint32_t row = D.nets + D.flows + s;
      t.resist[row] = 1;
      resist(row, row, BindingTime::Const);  // -y_s
      reacts(row, D.chargeDep[s]);
    }
  }

  // Port branches (LRM 5.4.3): row nets + k is flow - (what the module sends out of p), resistive and reactive:
  // the flow's own column, and minus every entry of p's row.
  void portRows() {
    std::vector<NodeEntry> byRow;  // (this loop adds to the rows of port flows only)
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (!f.port || f.pos >= D.nets) continue;
      if (byRow.empty()) byRow = entries, std::ranges::sort(byRow, {}, &NodeEntry::row);
      const uint32_t row = D.nets + k;
      t.resist[row] = 1;
      t.react[row] = t.react[f.pos];
      resist(row, row, BindingTime::Const);
      for (const NodeEntry& e : std::ranges::equal_range(byRow, f.pos, {}, &NodeEntry::row)) {
        if (e.resist) resist(row, e.col, e.resistTime);
        if (e.react) {
          NodeEntry& r = entry(row, e.col);
          r.react = true;
          r.reactTime = std::max(r.reactTime, e.reactTime);
        }
      }
    }
  }

  // The terms of absdelay that depend on the frequency: the rows the delayed value reaches x the columns its operand
  // depends on.
  void delayTerms() {
    t.dynSites = D.numDyn;
    if (D.numDyn == 0) return;
    std::vector<Set> rows(D.numDyn);
    for (const ir::Inst& in : m.body.insts) {
      if (!isContribution(static_cast<AOp>(in.op))) continue;
      const auto [pos, neg] = sourceRows(m, D, in);
      for (uint32_t u : D.dep[in.c])
        if (D.isAux(u) && D.auxCol(u).kind == CfgDeps::Aux::Dyn)
          for (uint32_t row : {pos, neg})
            if (row != kNone32) rows[D.auxCol(u).index].push_back(row);
    }
    for (const CfgDeps::AuxCol& a : D.aux) {
      const uint32_t operand = m.body.insts[a.inst].b;
      if (a.kind != CfgDeps::Aux::Dyn || operand == kNone32) continue;
      Set& reached = rows[a.index];
      std::ranges::sort(reached);
      reached.erase(std::ranges::unique(reached).begin(), reached.end());
      for (uint32_t row : reached)
        for (uint32_t u : D.dep[operand])
          if (!D.isAux(u)) t.dyn.push_back({row, u, a.index});
    }
  }

  void limitSites() {
    for (const CfgDeps::AuxCol& a : D.aux) {
      if (a.kind != CfgDeps::Aux::Limit) continue;
      const std::vector<uint32_t> cells = argCellsOf(m, m.body.insts[a.inst]);
      NodeTable::Limit l;
      if (cells.size() > 1)
        if (auto f = constantText(m, cells[1])) l.function = *f, l.kind = limitKind(*f);
      l.nargs = cells.size() > 2 ? static_cast<uint32_t>(cells.size() - 2) : 0;
      t.limits.push_back(std::move(l));
    }
  }

  // The source that call `a` is on rows (pos, neg), named by the call or numbered.
  NodeTable::Source sourceOf(const CfgDeps::AuxCol& a, uint32_t pos, uint32_t neg) const {
    const ir::Inst& call = m.body.insts[a.inst];
    const std::vector<uint32_t> cells = argCellsOf(m, call);
    const bool noise = a.kind == CfgDeps::Aux::Noise, flicker = static_cast<Builtin>(call.a) == Builtin::FlickerNoise;
    const size_t label = !noise ? 0 : flicker ? 2 : 1;
    const std::optional<std::string> text = cells.size() > label ? constantText(m, cells[label]) : std::nullopt;
    NodeTable::Source src;
    src.pos = pos;
    src.neg = neg;
    src.site = a.index;
    if (noise) src.kind = flicker ? VAMS_NOISE_FLICKER : VAMS_NOISE_WHITE;
    src.name = text ? *text : noise ? "noise" + std::to_string(a.index) : "ac";
    return src;
  }
  // Noise and AC sources: per call and branch that its value reaches, one.
  void sources() {
    SourceIndex noiseAt, acAt;
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      if (!isContribution(static_cast<AOp>(in.op))) continue;
      const auto [pos, neg] = sourceRows(m, D, in);
      for (uint32_t u : D.dep[in.c]) {
        if (!D.isAux(u)) continue;
        const CfgDeps::AuxCol& a = D.auxCol(u);
        const bool noise = a.kind == CfgDeps::Aux::Noise;
        if (!noise && a.kind != CfgDeps::Aux::Ac) continue;
        std::vector<NodeTable::Source>& list = noise ? t.noise : t.ac;
        SourceIndex& index = noise ? noiseAt : acAt;
        bool reversed = false;
        uint32_t k = index.find(a.index, pos, neg, &reversed);
        if (k == kNone32) {
          k = static_cast<uint32_t>(list.size());
          list.push_back(sourceOf(a, pos, neg));
          index.add(list.back(), k);
        }
        // (An equation is the branch's quantity minus its contributions.)
        const bool equation = pos != kNone32 && pos >= D.nets;
        if (noise) t.noiseTerms.push_back({i, a.inst, k, reversed != equation});
      }
    }
  }

  void shorts() {
    CardOnly cardOnly(m);
    std::vector<uint32_t> blockOf(m.body.insts.size(), 0);
    for (uint32_t k = 0; k < m.body.blocks.size(); ++k)
      for (uint32_t i = m.body.blocks[k].first; i < m.body.blocks[k].first + m.body.blocks[k].count; ++i)
        blockOf[i] = k;
    auto cardControlled = [&](uint32_t inst) {
      return cardOnly.runs(blockOf[inst]);
    };
    // One can be a short under some card: the card alone decides what is contributed, and one
    // of the contributions is the constant 0 V. Which ones ran the kernel says (flow_mode 4).
    std::vector<uint8_t> fixed(D.flows), zeroVolts(D.flows, 0);
    for (uint32_t k = 0; k < D.flows; ++k) fixed[k] = !m.flows[k].probeOnly && m.flows[k].pos != m.flows[k].neg;
    for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
      const ir::Inst& in = m.body.insts[i];
      const AOp op = static_cast<AOp>(in.op);
      const uint32_t k = D.branchOf(in);
      if (k == kNone32 || !fixed[k]) continue;
      if (op == AOp::ContribIndirect || !cardControlled(i)) fixed[k] = 0;  // (an indirect assignment is no plain short)
      if (op == AOp::ContribPotential || (op == AOp::ContribKeyed && in.b == 0))
        zeroVolts[k] |= isZeroConstant(m, in.c);
    }
    for (uint32_t k = 0; k < D.flows; ++k) {
      const AmirModule::FlowBranch& f = m.flows[k];
      if (!fixed[k] || !zeroVolts[k]) continue;
      NodeTable::Collapsible c;
      c.flow = D.nets + k;
      c.direct = D.isDirect(k);
      if (f.pos == kNone32 || f.neg == kNone32)
        c.node = f.pos == kNone32 ? f.neg : f.pos, c.into = kNone32;
      else
        c.node = std::max(f.pos, f.neg), c.into = std::min(f.pos, f.neg);
      t.collapsible.push_back(c);
    }
  }

  void count() {
    for (const NodeEntry& e : t.entries) {
      t.resistEntries += e.resist;
      t.reactEntries += e.react;
      t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
      t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
    }
  }

  const AmirModule& m;
  const CfgDeps& D;
  const StringInterner& strings;
  NodeTable t;
  std::vector<NodeEntry> entries;                  // sorted at the end
  std::unordered_map<uint64_t, uint32_t> entryAt;  // row << 32 | column -> its number
};

NodeTable cfgNodeTable(const AmirModule& m, const CfgDeps& D, const StringInterner& strings) {
  return TableMaker(m, D, strings).make();
}

NodeTable cfgNodeTableOf(const AmirModule& m, const StringInterner& strings) {
  const CfgDeps deps(m, true);
  NodeTable t = cfgNodeTable(m, deps, strings);
  tellTimes(m, deps, t);
  return t;
}

std::string describeCfgNodeForm(const AmirModule& m, const StringInterner& strings) {
  return describeNodeTable(cfgNodeTableOf(m, strings));
}

}  // namespace vams::be
