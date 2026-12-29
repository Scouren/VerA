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

NodeTable cfgNodeTable(const AmirModule& m, const CfgDeps& D, const StringInterner& strings) {
  NodeTable t;
  t.nets = D.nets;
  t.flows = D.flows;
  t.implicit = D.implicit;
  t.state = m.memoryCells() + stringCellsOf(m);  // the numbers' and strings' cells, then the strings' lengths
  t.oneByOne = true;
  t.flowBranches = m.flows;
  const uint32_t N = t.size();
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
  t.resist.assign(N, 0);
  t.react.assign(N, 0);
  // (row, col) -> entry, found by hash and sorted at the end.
  std::vector<NodeEntry> entries;
  std::unordered_map<uint64_t, uint32_t> entryAt;
  auto entry = [&](uint32_t row, uint32_t col) -> NodeEntry& {
    auto [it, fresh] = entryAt.try_emplace(uint64_t(row) << 32 | col, static_cast<uint32_t>(entries.size()));
    if (fresh) entries.push_back(NodeEntry{row, col, false, false, BindingTime::Const, BindingTime::Const});
    return entries[it->second];
  };
  auto resist = [&](uint32_t row, uint32_t col, BindingTime time) {
    NodeEntry& e = entry(row, col);
    e.resist = true;
    e.resistTime = std::max(e.resistTime, time);
  };
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    AOp op = static_cast<AOp>(in.op);
    uint32_t pos = in.a, neg = in.b;
    if (op == AOp::ContribKeyed) {  // a keyed flow contribution without a flow unknown: its nets
      const AmirModule::KeyedBranch& kb = m.keyed[in.a];
      if (kb.flow != kNone32 || in.b == 0) continue;
      pos = kb.pos, neg = kb.neg;
    } else {
      if (op != AOp::ContribFlow && op != AOp::ContribPotential) continue;
      bool reversed = false;
      if (D.flowOf(in.a, in.b, &reversed) != kNone32) continue;  // the branch equation, below
      if (op != AOp::ContribFlow) continue;
    }
    for (uint32_t node : {pos, neg}) {
      if (node == kNone32 || node >= D.nets) continue;
      t.resist[node] = 1;
      for (uint32_t u : D.dep[in.c])
        if (!D.isAux(u)) resist(node, u, BindingTime::Bias);
      if (!D.lin[in.c]) continue;
      t.react[node] = 1;  // a folded ddt: a charge of the node
      for (uint32_t u : D.qdep[in.c])
        if (!D.isAux(u)) {
          NodeEntry& e = entry(node, u);
          e.react = true;
          e.reactTime = BindingTime::Bias;
        }
    }
  }
  for (uint32_t k = 0; k < D.flows; ++k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    const uint32_t row = D.nets + k;
    if (f.port) continue;  // below, once the node rows are complete
    if (D.isDirect(k)) {   // its contributions are the nodes'
      for (uint32_t node : {f.pos, f.neg}) {
        if (node == kNone32 || node >= D.nets) continue;
        t.resist[node] = 1;
        for (uint32_t u : D.branchDep[k])
          if (!D.isAux(u)) resist(node, u, BindingTime::Bias);
        if (!D.branchHasQ[k]) continue;
        t.react[node] = 1;
        for (uint32_t u : D.branchQ[k])
          if (!D.isAux(u)) {
            NodeEntry& e = entry(node, u);
            e.react = true;
            e.reactTime = BindingTime::Bias;
          }
      }
      continue;
    }
    t.resist[row] = 1;
    for (uint32_t node : {f.pos, f.neg})
      if (node != kNone32 && node < D.nets) {
        t.resist[node] = 1;
        resist(node, row, BindingTime::Const);  // the flow leaves pos and enters neg
        resist(row, node, BindingTime::Bias);   // V(pos) - V(neg) in a potential equation (which one holds can change)
      }
    resist(row, row, BindingTime::Bias);  // the flow in a flow equation
    for (uint32_t u : D.branchDep[k])
      if (!D.isAux(u)) resist(row, u, BindingTime::Bias);
    if (!D.branchHasQ[k]) continue;
    t.react[row] = 1;  // folded ddt values in its contributions
    for (uint32_t u : D.branchQ[k])
      if (!D.isAux(u)) {
        NodeEntry& e = entry(row, u);
        e.react = true;
        e.reactTime = BindingTime::Bias;
      }
  }
  for (uint32_t s = 0; s < D.implicit; ++s) {
    const uint32_t row = D.nets + D.flows + s;
    t.resist[row] = t.react[row] = 1;
    resist(row, row, BindingTime::Const);  // -y_s
    for (uint32_t u : D.chargeDep[s]) {
      if (D.isAux(u)) continue;
      NodeEntry& e = entry(row, u);
      e.react = true;
      e.reactTime = BindingTime::Bias;
    }
  }
  // Port branches (LRM 5.4.3): row nets + k is flow - (what the module sends out of p),
  // resistive and reactive: the flow's own column, and minus every entry of p's row.
  std::vector<NodeEntry> nodeRows;
  for (uint32_t k = 0; k < D.flows; ++k) {
    const AmirModule::FlowBranch& f = m.flows[k];
    if (!f.port || f.pos >= D.nets) continue;
    if (nodeRows.empty())
      nodeRows = entries,
      std::ranges::sort(nodeRows, {}, &NodeEntry::row);  // (this loop adds to the rows of port flows only)
    const uint32_t row = D.nets + k;
    t.resist[row] = 1;
    t.react[row] = t.react[f.pos];
    resist(row, row, BindingTime::Const);
    for (const NodeEntry& e : std::ranges::equal_range(nodeRows, f.pos, {}, &NodeEntry::row)) {
      if (e.resist) resist(row, e.col, e.resistTime);
      if (e.react) {
        NodeEntry& r = entry(row, e.col);
        r.react = true;
        r.reactTime = std::max(r.reactTime, e.reactTime);
      }
    }
  }
  std::ranges::sort(
      entries, [](const NodeEntry& a, const NodeEntry& b) { return a.row != b.row ? a.row < b.row : a.col < b.col; });
  t.entries = std::move(entries);
  t.dynSites = D.numDyn;
  std::vector<std::vector<uint32_t>> dynRows(D.numDyn);  // per absdelay: the rows its value reaches
  if (D.numDyn != 0)
    for (const ir::Inst& in : m.body.insts) {
      if (!isContribution(static_cast<AOp>(in.op))) continue;
      auto [pos, neg] = sourceRows(m, D, in);
      for (uint32_t u : D.dep[in.c])
        if (D.isAux(u) && D.auxCol(u).kind == CfgDeps::Aux::Dyn)
          for (uint32_t row : {pos, neg})
            if (row != kNone32) dynRows[D.auxCol(u).index].push_back(row);
    }
  // The contract's tables: $limit sites, noise and AC sources, collapsible branches,
  // the frequency-dependent terms of absdelay.
  for (const CfgDeps::AuxCol& a : D.aux) {
    const ir::Inst& call = m.body.insts[a.inst];
    std::vector<uint32_t> cells = argCellsOf(m, call);
    if (a.kind == CfgDeps::Aux::Dyn) {  // rows the delayed value reaches x columns its operand depends on
      std::vector<uint32_t>& rows = dynRows[a.index];
      std::ranges::sort(rows);
      rows.erase(std::ranges::unique(rows).begin(), rows.end());
      uint32_t operand = cells.empty() ? kNone32 : cells[0];
      for (uint32_t r : rows)
        for (uint32_t u : operand == kNone32 ? Set{} : D.dep[operand])
          if (!D.isAux(u)) t.dyn.push_back({r, u, a.index});
      continue;
    }
    if (a.kind != CfgDeps::Aux::Limit) continue;
    NodeTable::Limit l;
    if (cells.size() > 1)
      if (auto f = constantText(m, cells[1])) l.function = *f, l.kind = limitKind(*f);
    l.nargs = cells.size() > 2 ? static_cast<uint32_t>(cells.size() - 2) : 0;
    t.limits.push_back(std::move(l));
  }
  for (uint32_t i = 0; i < m.body.insts.size(); ++i) {
    const ir::Inst& in = m.body.insts[i];
    AOp op = static_cast<AOp>(in.op);
    if (!isContribution(op)) continue;
    auto [pos, neg] = sourceRows(m, D, in);
    for (uint32_t u : D.dep[in.c]) {
      if (!D.isAux(u) || D.auxCol(u).kind == CfgDeps::Aux::Limit || D.auxCol(u).kind == CfgDeps::Aux::Dyn) continue;
      const CfgDeps::AuxCol& a = D.auxCol(u);
      auto& list = a.kind == CfgDeps::Aux::Noise ? t.noise : t.ac;
      bool reversed = false;
      const uint32_t known = findSource(list, a.index, pos, neg, &reversed);
      if (a.kind == CfgDeps::Aux::Noise)
        t.noiseTerms.push_back(
            {i, a.inst, known != kNone32 ? known : static_cast<uint32_t>(list.size()),
             (known != kNone32 && reversed) !=
                 (pos != kNone32 && pos >= D.nets)});  // (an equation is the branch's quantity minus its contributions)
      if (known != kNone32) continue;
      const ir::Inst& call = m.body.insts[a.inst];
      std::vector<uint32_t> cells = argCellsOf(m, call);
      NodeTable::Source src;
      src.pos = pos;
      src.neg = neg;
      src.site = a.index;
      if (a.kind == CfgDeps::Aux::Noise) {
        Builtin b = static_cast<Builtin>(call.a);
        src.kind = b == Builtin::FlickerNoise ? VAMS_NOISE_FLICKER : VAMS_NOISE_WHITE;
        size_t label = b == Builtin::FlickerNoise ? 2 : 1;
        std::optional<std::string> text = cells.size() > label ? constantText(m, cells[label]) : std::nullopt;
        src.name = text ? *text : "noise" + std::to_string(a.index);
      } else {
        std::optional<std::string> text = cells.empty() ? std::nullopt : constantText(m, cells[0]);
        src.name = text ? *text : "ac";
      }
      list.push_back(std::move(src));
    }
  }
  {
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
  for (const NodeEntry& e : t.entries) {
    t.resistEntries += e.resist;
    t.reactEntries += e.react;
    t.constResist = t.constResist && !(e.resist && e.resistTime == BindingTime::Bias);
    t.constReact = t.constReact && !(e.react && e.reactTime == BindingTime::Bias);
  }
  return t;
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
