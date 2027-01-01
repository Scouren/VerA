// The AMIR interpreter as a device (see run/amir_device.h).
#include "vams/run/amir_device.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <numeric>
#include <utility>
#include <unordered_map>

#include "vams/base/int_semantics.h"
#include "vams/ir/noise.h"
#include "vams/sema/builtins.h"
#include "vams/sema/const_eval.h"
#include "vams/sim/testbench.h"

namespace vams {

AmirDevice::AmirDevice(const Compilation& c, size_t module)
    : c_(c),
      hir_(c.hir.modules[module]),
      amir_(c.amir.modules[module]),
      machine_(amir_, c.strings),
      name_(c.strings.str(hir_.name)) {
  auto str = [&](Symbol s) {
    return std::string(c_.strings.str(s));
  };
  auto netName = [&](uint32_t n) {
    return n == kNone32 ? std::string() : str(amir_.nets[n]);
  };
  auto shown = [&](uint32_t n) {
    return n == kNone32 ? std::string("gnd") : str(amir_.nets[n]);
  };
  auto discipline = [&](uint32_t n) -> InternId {
    return n != kNone32 && n < hir_.nets.size() ? hir_.nets[n].discipline : InternId();
  };
  auto natureAbstol = [&](InternId nature, double fallback) {
    if (!nature.valid()) return fallback;
    InternId a = c_.pool.nature(nature).abstol;
    return a.valid() ? c_.pool.value(a).asReal() : fallback;
  };
  for (uint32_t n = 0; n < amir_.nets.size(); ++n) {
    DeviceUnknown u;
    u.kind = DeviceUnknown::Potential;
    u.name = u.pos = netName(n);
    InternId d = discipline(n);
    u.abstol = natureAbstol(d.valid() ? c_.pool.discipline(d).potential : InternId(), 1e-6);
    // A flow-only signal-flow net (LRM 3.6.2.2) has no potential and no balance of flows: nothing to solve.
    if (d.valid() && !c_.pool.discipline(d).potential.valid() && c_.pool.discipline(d).flow.valid())
      u.abstol = INFINITY;
    if (n < hir_.nets.size() && hir_.nets[n].hasNodeset) {  // LRM 3.6.3.2
      u.hasNodeset = true;
      u.nodeset = hir_.nets[n].nodeset;
    }
    unknowns_.push_back(std::move(u));
  }
  for (const AmirModule::FlowBranch& f : amir_.flows) {
    DeviceUnknown u;
    u.kind = DeviceUnknown::Flow;
    u.name = "I(" + shown(f.pos) + (f.neg == kNone32 ? "" : "," + shown(f.neg)) + ")";
    u.pos = netName(f.pos);
    u.neg = netName(f.neg);
    if (f.port) {  // I(<p>): the runner finds it by "<p>"
      u.name = "I(<" + shown(f.pos) + ">)";
      u.pos = "<" + netName(f.pos) + ">";
    }
    InternId d = discipline(f.pos != kNone32 ? f.pos : f.neg);
    u.abstol = natureAbstol(d.valid() ? c_.pool.discipline(d).flow : InternId(), 1e-12);
    unknowns_.push_back(std::move(u));
  }
  // LRM 7.2.4: a node joined by segments of several disciplines takes the smallest abstol
  // of their natures (the flattener lists them, Compilation::netSegments); a flow unknown
  // the smallest flow abstol of the disciplines at its two nets.
  auto discAbstol = [&](Symbol disc, bool potential) {
    const HGlobals::Decl* dd = c_.hir.globals.findDiscipline(disc);
    if (!dd) return std::nan("");
    InternPool::DisciplineKey dk = c_.pool.discipline(dd->id);
    InternId nat = potential ? dk.potential : dk.flow;
    if (!nat.valid()) return std::nan("");
    InternId a = c_.pool.nature(nat).abstol;
    return a.valid() ? c_.pool.value(a).asReal() : std::nan("");
  };
  std::unordered_multimap<std::string_view, const hier::NetSegments*> segments;
  for (const hier::NetSegments& ns : c_.netSegments)
    if (ns.module == name_) segments.emplace(ns.net, &ns);
  auto segmentMin = [&](std::string_view net, bool potential, double& tol) {
    for (size_t end = net.size(); end != std::string_view::npos && end != 0;
         end = net.rfind('[', end - 1))  // the net, and the vector it is a bit of
      for (auto [at, last] = segments.equal_range(net.substr(0, end)); at != last; ++at)
        for (Symbol d : at->second->disciplines)
          if (double t = discAbstol(d, potential); std::isfinite(t)) tol = std::min(tol, t);
  };
  if (!segments.empty())
    for (DeviceUnknown& u : unknowns_) {
      if (u.kind == DeviceUnknown::Potential) {
        segmentMin(u.pos, true, u.abstol);
      } else {
        for (const std::string& n : {u.pos, u.neg})
          if (!n.empty() && n[0] != '<') segmentMin(n, false, u.abstol);
      }
    }
  // ddt$k (LRM 4.5.3: "The absolute tolerance ... applies to the output of the ddt
  // operator"): a ddt() whose value is not a term of a contribution is an unknown of the
  // device's equations as a host sees them; numbered in source order, an inlined function's site once.
  std::vector<std::pair<uint32_t, const AmirModule::DdtSite*>> sites;  // by the call's first token
  for (const AmirModule::DdtSite& s : amir_.ddts)
    if (s.unknown) sites.emplace_back(s.node ? c_.ast.firstToken(NodeId(s.node)) : 0, &s);
  std::ranges::stable_sort(sites, {}, [](const auto& s) { return std::pair(s.first, s.second->node); });
  sites.erase(std::ranges::unique(sites, {}, [](const auto& s) { return s.second->node; }).begin(), sites.end());
  for (const auto& [token, s] : sites) ddtAbstol_.push_back(s->abstol), ddtNode_.push_back(s->node);
  for (const HParam& hp : hir_.params) {
    DeviceParam p;
    p.name = str(hp.name);
    p.type = hp.type == Type::Integer || hp.type == Type::Long ? DeviceParam::Integer
             : hp.type == Type::String                         ? DeviceParam::String
                                                               : DeviceParam::Real;
    p.local = hp.local;
    if (hp.value.type == Type::String)
      p.defaultText = p.text = str(hp.value.s);
    else if (hp.value.isNumeric())
      p.defaultValue = p.value = hp.value.asReal();
    params_.push_back(std::move(p));
  }
  machine_.paramText.assign(params_.size(), std::string());
  for (size_t i = 0; i < params_.size(); ++i) machine_.paramText[i] = params_[i].text;
  for (const HAlias& al : hir_.aliases) {  // after the parameters: their indices stay those of hir_.params
    DeviceParam p;
    p.name = str(al.name);
    p.aliasOf = al.param != kNone32 ? str(hir_.params[al.param].name) : str(al.system);
    p.type = al.param != kNone32 ? params_[al.param].type : DeviceParam::Real;
    params_.push_back(std::move(p));
  }
  findChargeSites();
}

// What the module integrates over time, and how well each needs to be known: the tolerance of the
// nature a ddt() is contributed to, by itself, as a term or a choice, or times a factor that the default card gives.
void AmirDevice::findChargeSites() {
  const auto& insts = amir_.body.insts;
  std::vector<double> known(insts.size(), NAN);  // the values that follow from the default card alone
  for (size_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    auto of = [&](uint32_t v) {
      return v < i ? known[v] : NAN;
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::Const:
        if (in.type != Type::String && in.type != Type::Long) known[i] = amir_.consts[in.a];
        break;
      case AOp::Param:
        if (in.type != Type::String && in.type != Type::Long) known[i] = amir_.paramDefaults[in.a];
        break;
      case AOp::Neg: known[i] = -of(in.a); break;
      case AOp::Add: known[i] = of(in.a) + of(in.b); break;
      case AOp::Sub: known[i] = of(in.a) - of(in.b); break;
      case AOp::Mul: known[i] = of(in.a) * of(in.b); break;
      case AOp::Div: known[i] = of(in.a) / of(in.b); break;
      case AOp::IntToReal: known[i] = of(in.a); break;
      default: break;
    }
  }
  std::vector<double> tolerance(insts.size(), 0.0);  // of the value, where it reaches a contribution; 0: it does not
  for (size_t i = insts.size(); i-- > 0;) {
    const ir::Inst& in = insts[i];
    auto reaches = [&](uint32_t v, double tol) {
      if (v < i && tol > 0.0 && (tolerance[v] == 0.0 || tol < tolerance[v])) tolerance[v] = tol;
    };
    auto flowAbstol = [&](uint32_t pos, uint32_t neg, bool potential) {  // of the branch's discipline
      const uint32_t n = pos != kNone32 ? pos : neg;
      const InternId d = n < hir_.nets.size() ? hir_.nets[n].discipline : InternId();
      const InternId nature = !d.valid()  ? InternId()
                              : potential ? c_.pool.discipline(d).potential
                                          : c_.pool.discipline(d).flow;
      const InternId a = nature.valid() ? c_.pool.nature(nature).abstol : InternId();
      return a.valid() ? c_.pool.value(a).asReal() : potential ? 1e-6 : 1e-12;
    };
    auto over = [&](double tol, uint32_t factor) {
      return std::isnan(known[factor]) || known[factor] == 0.0 ? tol : tol / std::fabs(known[factor]);
    };
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: reaches(in.c, flowAbstol(in.a, in.b, false)); break;
      case AOp::ContribPotential: reaches(in.c, flowAbstol(in.a, in.b, true)); break;
      case AOp::ContribKeyed: reaches(in.c, flowAbstol(amir_.keyed[in.a].pos, amir_.keyed[in.a].neg, in.b == 0)); break;
      case AOp::Phi:
      case AOp::Add:
      case AOp::Sub: reaches(in.a, tolerance[i]), reaches(in.b, tolerance[i]); break;
      case AOp::Mul: reaches(in.a, over(tolerance[i], in.b)), reaches(in.b, over(tolerance[i], in.a)); break;
      case AOp::Div: reaches(in.a, tolerance[i] * (std::isnan(known[in.b]) ? 1.0 : std::fabs(known[in.b]))); break;
      case AOp::Neg: reaches(in.a, tolerance[i]); break;
      case AOp::Select: reaches(in.b, tolerance[i]), reaches(in.c, tolerance[i]); break;
      default: break;
    }
  }
  for (size_t i = 0; i < insts.size(); ++i) {
    const ir::Inst& in = insts[i];
    if (static_cast<AOp>(in.op) == AOp::Ddt) {
      ChargeSite s{ChargeSite::Charge, in.b, tolerance[i]};
      if (const auto at = std::ranges::lower_bound(amir_.ddts, in.b, {}, &AmirModule::DdtSite::state);
          at != amir_.ddts.end() && at->state == in.b && !std::isnan(at->abstol))
        s.abstol = at->abstol;
      sites_.push_back(s);
    } else if (static_cast<AOp>(in.op) == AOp::CallOp &&
               (static_cast<Builtin>(in.a) == Builtin::Idt || static_cast<Builtin>(in.a) == Builtin::Idtmod)) {
      ChargeSite s{ChargeSite::Integral, in.c, tolerance[i]};
      const uint32_t which = static_cast<Builtin>(in.a) == Builtin::Idt
                                 ? 3
                                 : 4;  // idt(x, ic, assert, abstol), idtmod(x, ic, modulus, offset, abstol)
      uint32_t cell = in.b;
      for (uint32_t k = 0; k < which && cell != kNone32; ++k) cell = insts[cell].b;
      if (cell != kNone32)
        if (const ir::Inst& a = insts[insts[cell].a]; !(insts[cell].c & argclass::kNull)) {
          if (static_cast<AOp>(a.op) == AOp::Const)
            s.abstol = amir_.consts[a.a];
          else if (static_cast<AOp>(a.op) == AOp::Param)
            s.abstol = amir_.paramDefaults[a.a];
        }
      sites_.push_back(s);
    } else if (static_cast<AOp>(in.op) == AOp::CallOp) {
      switch (static_cast<Builtin>(in.a)) {
        case Builtin::LaplaceZp:
        case Builtin::LaplaceZd:
        case Builtin::LaplaceNp:
        case Builtin::LaplaceNd: sites_.push_back(ChargeSite{ChargeSite::Output, in.c, tolerance[i]}); break;
        case Builtin::Absdelay: sites_.push_back(ChargeSite{ChargeSite::Sampled, in.c, tolerance[i]}); break;
        default: break;
      }
    }
  }
  std::ranges::sort(sites_, {}, [](const ChargeSite& s) { return std::pair(s.kind, s.state); });
  // A site inlined twice is one site of the state's number.
  sites_.erase(
      std::unique(sites_.begin(), sites_.end(),
                  [](const ChargeSite& a, const ChargeSite& b) { return a.kind == b.kind && a.state == b.state; }),
      sites_.end());
}

// Dependent defaults are evaluated again with the overrides in place; ranges are checked.
// The card is computed by the module's parameter set-up code (AmirModule::setup), the
// same code a compiled model runs: the given values, the defaults that depend on earlier
// parameters evaluated again, the ranges checked.
bool AmirDevice::bind(std::span<const ParamSetting> settings, std::string& report) {
  auto str = [&](Symbol s) {
    return std::string(c_.strings.str(s));
  };
  const size_t n = hir_.params.size();
  std::vector<double> in(n, 0.0);
  std::vector<std::string> textIn(n);
  std::vector<uint8_t> given(n, 0);
  machine_.mfactor = 1.0;
  machine_.analogInitialPending = true;  // a new card runs the analog initial blocks again (LRM 5.2.1)
  for (const ParamSetting& setting : settings)
    if (setting.name == "$mfactor") machine_.mfactor = setting.value;  // through `aliasparam m = $mfactor`
  for (const ParamSetting& setting : settings)
    for (size_t i = 0; i < n; ++i) {
      const HParam& hp = hir_.params[i];
      if (c_.strings.str(hp.name) != setting.name) continue;
      if (setting.isString != (hp.type == Type::String)) {
        report += "error: parameter `" + setting.name + "` takes " +
                  (hp.type == Type::String ? "a string" : "a number") + "\n";
        return false;
      }
      given[i] = 1;
      if (hp.type == Type::String)
        textIn[i] = setting.text;
      else if (hp.type == Type::Long)
        in[i] = longSlot(realToInt64(setting.value));  // a 64-bit parameter: its bits (Type::Long)
      else if (hp.type == Type::Integer)
        in[i] = static_cast<double>(realToIntParam(setting.value));
      else
        in[i] = setting.value;
      break;
    }
  machine_.params = amir_.paramDefaults;
  machine_.params.resize(n, 0.0);
  machine_.paramText.assign(n, std::string());
  for (size_t i = 0; i < n; ++i)
    if (hir_.params[i].value.type == Type::String) machine_.paramText[i] = str(hir_.params[i].value.s);
  machine_.paramGiven = given;
  check(n == 0 || !amir_.setup.empty(), "AmirDevice: the module was lowered without its parameter set-up");
  if (n != 0) {
    if (!setup_) setup_ = std::make_unique<AmirMachine>(amir_.setup[0], c_.strings);
    AmirMachine& sm = *setup_;
    sm.params = machine_.params;
    sm.paramText = machine_.paramText;
    sm.paramGiven = given;
    sm.paramIn = in;
    sm.paramTextIn = textIn;
    sm.paramRangeFailures.clear();
    sm.reset();
    MachinePoint point;
    point.tangents = false;
    MachineResult result;
    sm.eval(point, result);
    if (!result.failure.empty()) {
      report += "error: the parameters of module `" + name_ + "` cannot be evaluated: " + result.failure + "\n";
      return false;
    }
    for (uint32_t i : sm.paramRangeFailures) {
      const HParam& hp = hir_.params[i];
      std::string shown =
          hp.type == Type::String ? "\"" + (i < sm.paramText.size() ? sm.paramText[i] : std::string()) + "\""
          : hp.type == Type::Long
              ? std::to_string(longOf(sm.params[i]))
              : formatConst(hp.type == Type::Integer ? ConstValue::integer(static_cast<int64_t>(sm.params[i]))
                                                     : ConstValue::real(sm.params[i]),
                            c_.strings);
      report += "error[VA0403]: value " + shown + " of parameter `" + str(hp.name) +
                "` is outside its declared range " + formatRanges(hp, c_.strings) + "\n";
    }
    if (!sm.paramRangeFailures.empty()) return false;
    machine_.params = sm.params;
    machine_.paramText = sm.paramText;
  }
  for (size_t i = 0; i < params_.size() && i < n; ++i) {
    params_[i].value =
        hir_.params[i].type == Type::Long ? static_cast<double>(longOf(machine_.params[i])) : machine_.params[i];
    params_[i].text = machine_.paramText[i];
    params_[i].given = machine_.paramGiven[i] != 0;
  }
  return true;
}

void AmirDevice::setSimParams(std::span<const SimParam> table) {
  vams_ctx* ctx = &machine_.context();
  vams_ctx_clear_simparams(ctx);
  for (const SimParam& sp : table) {
    if (sp.isString)
      vams_ctx_set_simparam_str(ctx, str(sp.name), str(sp.text));
    else
      vams_ctx_set_simparam(ctx, str(sp.name), sp.value);
  }
}

void AmirDevice::eval(const DevicePoint& point, DeviceResult& result) {
  MachinePoint p;
  static_cast<DevicePoint&>(p) = point;
  static_cast<DeviceResult&>(scratch_) = std::move(result);  // reuse the caller's buffers
  machine_.eval(p, scratch_);
  result = std::move(static_cast<DeviceResult&>(scratch_));
}

// The noise generators at a point (VerA 0.23's export form; noise.h says what they are). Values:
// each call is given the value 1 while the others are 0, and what each branch's
// contributions change by is its coefficient (exact: a contribution is linear in a
// small-signal source); the call's own arguments are read from the same evaluation.
bool AmirDevice::noise(const DevicePoint& point, std::vector<NoiseGen>& out, std::string& why) {
  const NoiseStructure noise = noiseStructure(amir_, c_.strings);
  const auto& insts = amir_.body.insts;
  MachinePoint p;
  static_cast<DevicePoint&>(p) = point;
  bool savedTrace = machine_.trace;
  machine_.trace = true;
  auto run = [&](uint32_t probe, MachineResult& r) {
    machine_.noiseProbe = probe;
    machine_.eval(p, r);
    machine_.noiseProbe = kNone32;
    return r.failure.empty();
  };
  auto sums = [&](const MachineResult& r) {  // per key
    std::vector<double> list(noise.keys.size(), 0.0);
    for (const MachineResult::Contribution& c : r.contributions)
      if (const uint32_t k = noise.keyOf[c.inst]; k != kNone32) list[k] += c.value;
    return list;
  };
  MachineResult base;
  bool ok = run(kNone32, base);
  const std::vector<double> zero = sums(base);
  std::vector<std::vector<double>> probed(noise.sources.size());
  std::vector<MachineResult> results(noise.sources.size());
  for (size_t k = 0; ok && k < results.size(); ++k) {
    ok = run(noise.sources[k], results[k]);
    if (ok) probed[k] = sums(results[k]);
  }
  machine_.trace = savedTrace;
  if (!ok) {
    why = "an evaluation at the operating point";
    return false;
  }
  for (const NoiseStructure::Gen& gen : noise.gens) {
    const MachineResult& r = results[gen.source];
    const ir::Inst& site = insts[noise.sources[gen.source]];
    std::vector<uint32_t> cells;
    for (uint32_t cl = site.b; cl != kNone32 && cl < insts.size(); cl = insts[cl].b) cells.push_back(cl);
    auto num = [&](size_t a) {
      return a < cells.size() && cells[a] < r.values.size() ? r.values[cells[a]] : 0.0;
    };
    auto text = [&](size_t a) {
      return a < cells.size() && cells[a] < r.values.size() ? std::string(machine_.stringValue(r.values[cells[a]]))
                                                            : std::string();
    };
    Builtin b = static_cast<Builtin>(site.a);
    NoiseGen g;
    g.coeff = probed[gen.source][gen.key] - zero[gen.key];
    double c2 = g.coeff * g.coeff;
    g.row = gen.row;
    g.col = gen.col;
    g.source = gen.source;
    if (b == Builtin::NoiseTable || b == Builtin::NoiseTableLog) {  // (name, file | f0, p0, f1, p1, ...)
      g.kind = "table";
      g.name = text(0);
      g.logTable = b == Builtin::NoiseTableLog;
      std::vector<std::pair<double, double>> points;
      if (cells.size() == 2 && insts[cells[1]].type == Type::String) {
        if (!readNoiseTable(text(1), points, why)) return false;
      } else {
        for (size_t a = 1; a + 1 < cells.size(); a += 2) points.emplace_back(num(a), num(a + 1));
      }
      std::ranges::sort(points, {}, &std::pair<double, double>::first);
      for (auto& pt : points) pt.second *= c2;
      g.points = std::move(points);
    } else if (b == Builtin::FlickerNoise) {  // (power, exponent [, name])
      g.kind = "flicker";
      g.flicker = c2 * num(0);
      g.ef = num(1);
      g.name = cells.size() > 2 ? text(2) : std::string();
    } else {  // (power [, name])
      g.kind = "thermal";
      g.white = c2 * num(0);
      g.name = cells.size() > 1 ? text(1) : std::string();
    }
    out.push_back(std::move(g));
  }
  return true;
}

bool AmirDevice::callsLimit() const {
  return std::ranges::any_of(amir_.body.insts, [](const ir::Inst& in) {
    return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Limit;
  });
}

// The arguments of every call of $limit at a point; a call on a way that the evaluation does not take has none.
bool AmirDevice::limitPlan(const DevicePoint& point, LimitPlan& plan, LimitArguments& args, std::string& why) {
  const auto& insts = amir_.body.insts;
  const uint32_t nets = static_cast<uint32_t>(amir_.nets.size());
  if (nets > 63) return why = "the limits of a model of more than 63 nets", false;
  std::vector<uint8_t> unknownOf(nets);
  std::iota(unknownOf.begin(), unknownOf.end(), uint8_t(0));
  uint32_t ports = 0;
  while (ports < nets && ports < hir_.nets.size() && hir_.nets[ports].isPort) ++ports;
  plan = planLimits(amir_, unknownOf, nets, ports);

  MachinePoint p;
  static_cast<DevicePoint&>(p) = point;
  MachineResult r;
  const bool traced = std::exchange(machine_.trace, true);
  machine_.eval(p, r);
  machine_.trace = traced;
  if (!r.failure.empty()) return why = "an evaluation for the arguments of $limit", false;
  std::vector<uint8_t> comes(amir_.body.blocks.size(), 0);
  std::vector<uint32_t> work{0};
  while (!work.empty()) {
    const ir::Block& block = amir_.body.blocks[work.back()];
    if (std::exchange(comes[work.back()], 1)) {
      work.pop_back();
      continue;
    }
    work.pop_back();
    const uint32_t last = block.first + block.count - 1;
    const ir::Inst& in = insts[last];
    if (static_cast<AOp>(in.op) == AOp::Br) work.push_back(in.a);
    if (static_cast<AOp>(in.op) == AOp::CondBr) work.push_back(r.values[in.a] != 0.0 ? in.b : in.c);
  }
  args.clear();
  for (size_t b = 0; b < amir_.body.blocks.size(); ++b)
    for (uint32_t i = amir_.body.blocks[b].first; i < amir_.body.blocks[b].first + amir_.body.blocks[b].count; ++i) {
      if (static_cast<AOp>(insts[i].op) != AOp::CallOp || static_cast<Builtin>(insts[i].a) != Builtin::Limit) continue;
      std::array<double, 5> of{comes[b] ? 1.0 : 0.0};
      const std::vector<uint32_t> cells = argCellsOf(amir_, insts[i]);
      for (size_t k = 2; comes[b] && k < cells.size() && k < 6; ++k) of[k - 1] = r.values[cells[k]];
      args.push_back(of);
    }
  return true;
}
bool AmirDevice::limit(const DevicePoint& before, std::span<const double> now, std::vector<double>& to,
                       std::string& why) {
  LimitPlan plan;
  LimitArguments args;
  if (!limitPlan(before, plan, args, why)) return false;
  const size_t nets = amir_.nets.size();
  std::vector<double> cur(now.begin(), now.begin() + static_cast<std::ptrdiff_t>(nets)),
      old(before.x.begin(), before.x.begin() + static_cast<std::ptrdiff_t>(nets));
  cur.push_back(0.0), old.push_back(0.0);  // ground
  const std::vector<double> x = limitPoint(plan, args, cur, old);
  to.assign(now.begin(), now.end());
  std::copy_n(x.begin(), nets, to.begin());
  return true;
}
bool AmirDevice::seed(const DevicePoint& point, std::vector<double>& to, std::vector<uint8_t>& set, std::string& why) {
  LimitPlan plan;
  LimitArguments args;
  if (!limitPlan(point, plan, args, why)) return false;
  const uint32_t nets = static_cast<uint32_t>(amir_.nets.size());
  const std::vector<double> x = seedPoint(plan, args, nets);
  to.assign(point.x.size(), 0.0), set.assign(point.x.size(), 0);
  for (uint32_t u = 0; u < nets; ++u) to[u] = x[u], set[u] = plan.seeds >> u & 1;
  return true;
}

bool AmirDevice::abstolOf(std::string_view name, double& out) const {
  if (name.starts_with("ddt$")) {
    size_t k = 0;
    auto r = std::from_chars(name.data() + 4, name.data() + name.size(), k);
    if (r.ec != std::errc() || r.ptr != name.data() + name.size() || k >= ddtAbstol_.size()) return false;
    out = ddtAbstol_[k];
    return true;
  }
  return Device::abstolOf(name, out);
}

// Parameters, then output variables, then described nets, each in declaration order.
bool AmirDevice::declMeta(std::vector<DeclMeta>& out, std::string& why) const {
  (void)why;
  auto row = [&](const char* kind, Symbol name, Symbol desc, Symbol units) {
    DeclMeta m;
    m.kind = kind;
    m.name = std::string(c_.strings.str(name));
    if ((m.hasDesc = desc.valid())) m.desc = std::string(c_.strings.str(desc));
    if ((m.hasUnits = units.valid())) m.units = std::string(c_.strings.str(units));
    out.push_back(std::move(m));
  };
  for (const HParam& p : hir_.params)
    if (!p.local && (p.desc.valid() || p.units.valid())) row("parameter", p.name, p.desc, p.units);
  for (const HVar& v : hir_.vars)
    if (v.output && v.function == kNone32) row("variable", v.name, v.desc, v.units);
  for (const HNet& n : hir_.nets)
    if (n.desc.valid()) row("net", n.name, n.desc, Symbol());
  return true;
}

}  // namespace vams
