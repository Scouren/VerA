// Reference interpreter for AMIR, the Jacobian checker built on it, and --eval output.
#include <algorithm>
#include <cmath>
#include <map>

#include "vams/ir/amir.h"

namespace vams {

namespace {
constexpr double kBoltzmann = 1.380649e-23, kCharge = 1.602176634e-19;
}

void evaluate(const AmirModule& m, const EvalInput& in, EvalOutput& out) {
  const ir::Body& body = m.body;
  out.values.assign(body.insts.size(), 0.0);
  out.executed.assign(body.insts.size(), 0);
  out.contributions.clear();
  out.jacobian.clear();
  auto potential = [&](uint32_t net) { return net == kNone32 || net >= in.netPotentials.size() ? 0.0 : in.netPotentials[net]; };
  std::vector<double>& val = out.values;

  uint32_t block = 0, prev = kNone32;
  for (size_t guard = 0; guard <= body.blocks.size(); ++guard) {   // acyclic: each block runs at most once
    const ir::Block& blk = body.blocks[block];
    uint32_t next = kNone32;
    for (uint32_t i = blk.first; i < blk.first + blk.count; ++i) {
      const ir::Inst& inst = body.insts[i];
      AOp op = static_cast<AOp>(inst.op);
      out.executed[i] = 1;
      // EXTEND(amir-op): run-time meaning of a new non-arithmetic op.
      switch (op) {
        case AOp::Phi: val[i] = val[blk.pred[0] == prev ? inst.a : inst.b]; break;
        case AOp::Br: next = inst.a; break;
        case AOp::CondBr: next = val[inst.a] != 0.0 ? inst.b : inst.c; break;
        case AOp::Ret: return;
        case AOp::Const: val[i] = m.consts[inst.a]; break;
        case AOp::Param: val[i] = inst.a < in.params.size() ? in.params[inst.a] : m.paramDefaults[inst.a]; break;
        case AOp::Potential: val[i] = potential(inst.a) - potential(inst.b); break;
        case AOp::SysQuery:
          switch (static_cast<Builtin>(inst.a)) {
            case Builtin::Temperature: val[i] = in.temperature; break;
            case Builtin::Vt: val[i] = kBoltzmann * in.temperature / kCharge; break;
            case Builtin::Abstime: val[i] = in.abstime; break;
            default: val[i] = 0.0; break;
          }
          break;
        case AOp::Ddt: val[i] = inst.b < in.ddt.size() ? in.ddt[inst.b] : 0.0; break;
        case AOp::Select: val[i] = val[inst.a] != 0.0 ? val[inst.b] : val[inst.c]; break;
        case AOp::Call: val[i] = evalBuiltin(static_cast<Builtin>(inst.a), val[inst.b], inst.c == kNone32 ? 0.0 : val[inst.c]); break;
        case AOp::ContribFlow:
        case AOp::ContribPotential:
          out.contributions.push_back(EvalOutput::Contribution{i, op == AOp::ContribFlow, inst.a, inst.b, val[inst.c]});
          break;
        case AOp::JacResist:
        case AOp::JacReact:
          out.jacobian.push_back(EvalOutput::JacEntry{inst.a, inst.b, op == AOp::JacReact, val[inst.c]});
          break;
        default:   // arithmetic: one shared definition
          val[i] = evalArith(op, inst.type, val[inst.a], inst.b == kNone32 ? 0.0 : val[inst.b]);
          break;
      }
    }
    if (next == kNone32) return;
    prev = block;
    block = next;
  }
}

namespace {
double contributionValue(const EvalOutput& o, uint32_t inst, bool* found) {
  for (const EvalOutput::Contribution& c : o.contributions)
    if (c.inst == inst) {
      *found = true;
      return c.value;
    }
  *found = false;
  return 0.0;
}
}  // namespace

bool checkJacobian(const AmirModule& m, const EvalInput& in, double relTolerance, std::string& report) {
  EvalOutput base;
  evaluate(m, in, base);
  // Sum the Jacobian instructions per (contribution, net, channel).
  std::map<std::pair<uint32_t, uint32_t>, double> adResist, adReact;
  for (const EvalOutput::JacEntry& j : base.jacobian) (j.reactive ? adReact : adResist)[{j.contribInst, j.net}] += j.value;

  std::vector<std::pair<uint32_t, uint32_t>> ddts;   // (state slot, operand instruction)
  for (uint32_t i = 0; i < m.body.insts.size(); ++i)
    if (static_cast<AOp>(m.body.insts[i].op) == AOp::Ddt && base.executed[i]) ddts.emplace_back(m.body.insts[i].b, m.body.insts[i].a);

  bool ok = true;
  char line[256];
  auto compare = [&](const char* what, uint32_t contrib, uint32_t net, double ad, double fd) {
    double scale = std::max({1.0, std::fabs(ad), std::fabs(fd)});
    bool match = std::fabs(ad - fd) <= relTolerance * scale;
    std::snprintf(line, sizeof(line), "  %s  d(@%u)/dV(net %u): autodiff %.9g, finite difference %.9g  %s\n", what, contrib, net, ad, fd, match ? "ok" : "MISMATCH");
    report += line;
    ok = ok && match;
  };

  for (uint32_t net = 0; net < m.nets.size(); ++net) {
    EvalInput plus = in, minus = in;
    plus.netPotentials.resize(m.nets.size(), 0.0);
    minus.netPotentials.resize(m.nets.size(), 0.0);
    double h = 1e-6 * std::max(1.0, std::fabs(plus.netPotentials[net]));
    plus.netPotentials[net] += h;
    minus.netPotentials[net] -= h;
    EvalOutput op, om;
    evaluate(m, plus, op);
    evaluate(m, minus, om);
    for (const EvalOutput::Contribution& c : base.contributions) {
      bool fp, fm;
      double vp = contributionValue(op, c.inst, &fp), vm = contributionValue(om, c.inst, &fm);
      if (!fp || !fm) continue;   // the step crossed a branch: no derivative to compare
      double fdResist = (vp - vm) / (2 * h);
      double ad = adResist.count({c.inst, net}) ? adResist[{c.inst, net}] : 0.0;
      if (ad != 0.0 || std::fabs(fdResist) > 1e-12) compare("resistive", c.inst, net, ad, fdResist);

      // Reactive: sum over ddt states of dC/d(ddt_s) * d(q_s)/dV(net).
      double fdReact = 0.0;
      for (const auto& d : ddts) {
        EvalInput dp = in, dm = in;
        dp.ddt.resize(m.numStates, 0.0);
        dm.ddt.resize(m.numStates, 0.0);
        dp.ddt[d.first] += 1e-3;
        dm.ddt[d.first] -= 1e-3;
        EvalOutput odp, odm;
        evaluate(m, dp, odp);
        evaluate(m, dm, odm);
        bool a, b;
        double dCdD = (contributionValue(odp, c.inst, &a) - contributionValue(odm, c.inst, &b)) / 2e-3;
        double dQdV = (op.values[d.second] - om.values[d.second]) / (2 * h);
        if (a && b) fdReact += dCdD * dQdV;
      }
      double adQ = adReact.count({c.inst, net}) ? adReact[{c.inst, net}] : 0.0;
      if (adQ != 0.0 || std::fabs(fdReact) > 1e-12) compare("reactive ", c.inst, net, adQ, fdReact);
    }
  }
  return ok;
}

void dumpEval(const AmirModule& m, const EvalInput& in, const StringInterner& strings, std::string& out) {
  EvalOutput o;
  evaluate(m, in, o);
  auto net = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : std::string(strings.str(m.nets[n])); };
  out += "module " + std::string(strings.str(m.name)) + "\n";
  for (const EvalOutput::Contribution& c : o.contributions) {
    out += std::string("  ") + (c.flow ? "I(" : "V(") + net(c.pos) + ", " + net(c.neg) + ") <+ " + formatReal(c.value) + "\n";
    std::map<std::pair<bool, uint32_t>, double> sums;   // (reactive, net) -> value
    for (const EvalOutput::JacEntry& j : o.jacobian)
      if (j.contribInst == c.inst) sums[{j.reactive, j.net}] += j.value;
    for (const auto& s : sums)
      out += std::string("    ") + (s.first.first ? "d(charge)/dV(" : "d/dV(") + net(s.first.second) + ") = " + formatReal(s.second) + "\n";
  }
}

std::expected<EvalInput, std::string> parseEvalPoint(const AmirModule& m, const StringInterner& strings, std::string_view text) {
  EvalInput in;
  in.netPotentials.assign(m.nets.size(), 0.0);
  in.params = m.paramDefaults;
  while (!text.empty()) {
    size_t comma = text.find_first_of(", ");
    std::string_view item = text.substr(0, comma);
    text = comma == std::string_view::npos ? std::string_view() : text.substr(comma + 1);
    if (item.empty()) continue;
    size_t eq = item.find('=');
    if (eq == std::string_view::npos) return std::unexpected("expected name=value, got `" + std::string(item) + "`");
    std::string_view name = item.substr(0, eq);
    double value = std::strtod(std::string(item.substr(eq + 1)).c_str(), nullptr);
    bool found = false;
    for (size_t i = 0; i < m.nets.size(); ++i)
      if (strings.str(m.nets[i]) == name) {
        in.netPotentials[i] = value;
        found = true;
      }
    for (size_t i = 0; i < m.params.size(); ++i)
      if (strings.str(m.params[i]) == name) {
        in.params[i] = value;
        found = true;
      }
    if (name == "$temperature") {
      in.temperature = value;
      found = true;
    }
    if (!found) return std::unexpected("module `" + std::string(strings.str(m.name)) + "` has no net or parameter named `" + std::string(name) + "`");
  }
  return in;
}

}  // namespace vams
