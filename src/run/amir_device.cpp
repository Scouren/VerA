// The AMIR interpreter as a device (see run/amir_device.h).
#include "vams/run/amir_device.h"

#include <algorithm>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <functional>
#include <optional>

#include "vams/base/int_semantics.h"
#include "vams/sema/builtins.h"
#include "vams/sema/const_eval.h"
#include "vams/sim/testbench.h"

namespace vams {

AmirDevice::AmirDevice(const Compilation& c, size_t module)
    : c_(c), hir_(c.hir.modules[module]), amir_(c.amir.modules[module]), machine_(amir_, c.strings), name_(c.strings.str(hir_.name)) {
  auto str = [&](Symbol s) { return std::string(c_.strings.str(s)); };
  auto netName = [&](uint32_t n) { return n == kNone32 ? std::string() : str(amir_.nets[n]); };
  auto shown = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : str(amir_.nets[n]); };
  auto discipline = [&](uint32_t n) -> InternId { return n != kNone32 && n < hir_.nets.size() ? hir_.nets[n].discipline : InternId(); };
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
    if (d.valid() && !c_.pool.discipline(d).potential.valid() && c_.pool.discipline(d).flow.valid()) u.abstol = INFINITY;
    if (n < hir_.nets.size() && hir_.nets[n].hasNodeset) {   // LRM 3.6.3.2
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
    if (f.port) {   // I(<p>): the runner finds it by "<p>"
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
  auto segmentMin = [&](const std::string& net, bool potential, double& tol) {
    for (const hier::NetSegments& ns : c_.netSegments) {
      if (ns.module != name_ || !(ns.net == net || (net.starts_with(ns.net) && net[ns.net.size()] == '['))) continue;
      for (Symbol d : ns.disciplines)
        if (double t = discAbstol(d, potential); std::isfinite(t)) tol = std::min(tol, t);
    }
  };
  if (!c_.netSegments.empty())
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
  // device's equations as a host sees them; numbered in source order.
  {
    std::vector<uint8_t> spine(hir_.exprs.size(), 0);
    std::function<void(HExprId)> walk = [&](HExprId e) {
      switch (hir_.op(e)) {
        case HOp::Add:
        case HOp::Sub:
          walk(HExprId(hir_.a(e)));
          walk(HExprId(hir_.b(e)));
          break;
        case HOp::Neg: walk(HExprId(hir_.a(e))); break;
        case HOp::Call:
          if (static_cast<Builtin>(hir_.a(e)) == Builtin::Ddt) spine[e.v] = 1;
          break;
        default: break;
      }
    };
    for (uint32_t st = 0; st < hir_.stmts.size(); ++st)
      if (hir_.stmts.at<HModule::SKind>(st) == HStmtKind::Contribute) walk(HExprId(hir_.stmts.at<HModule::SB>(st)));
    struct Site {
      uint32_t first;   // token
      double tolerance;
      uint32_t node;
    };
    std::vector<Site> sites;
    std::vector<uint32_t> seenNodes;
    for (uint32_t e = 0; e < hir_.exprs.size(); ++e) {
      HExprId x(e);
      if (hir_.op(x) != HOp::Call || static_cast<Builtin>(hir_.a(x)) != Builtin::Ddt || spine[e]) continue;
      uint32_t node = hir_.nodeOf(x).v;
      if (std::find(seenNodes.begin(), seenNodes.end(), node) != seenNodes.end()) continue;   // an inlined function's site once
      seenNodes.push_back(node);
      double tol = std::nan("");
      uint32_t ex = hir_.b(x);
      if (hir_.extra[ex] >= 2) {
        HExprId t(hir_.extra[ex + 2]);
        if (hir_.op(t) == HOp::Const) tol = c_.pool.value(InternId(hir_.a(t))).asReal();
        else if (hir_.op(t) == HOp::ParamRef && hir_.a(t) < hir_.params.size() && hir_.params[hir_.a(t)].value.isNumeric()) tol = hir_.params[hir_.a(t)].value.asReal();
      }
      sites.push_back({node ? c_.ast.firstToken(NodeId(node)) : 0, tol, node});
    }
    std::stable_sort(sites.begin(), sites.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    for (const Site& s2 : sites) ddtAbstol_.push_back(s2.tolerance), ddtNode_.push_back(s2.node);
  }
  for (const HParam& hp : hir_.params) {
    DeviceParam p;
    p.name = str(hp.name);
    p.type = hp.type == Type::Integer || hp.type == Type::Long ? DeviceParam::Integer : hp.type == Type::String ? DeviceParam::String : DeviceParam::Real;
    if (hp.value.type == Type::String) p.defaultText = p.text = str(hp.value.s);
    else if (hp.value.isNumeric()) p.defaultValue = p.value = hp.value.asReal();
    params_.push_back(std::move(p));
  }
  machine_.paramText.assign(params_.size(), std::string());
  for (size_t i = 0; i < params_.size(); ++i) machine_.paramText[i] = params_[i].text;
  for (const HAlias& al : hir_.aliases) {   // after the parameters: their indices stay those of hir_.params
    DeviceParam p;
    p.name = str(al.name);
    p.aliasOf = al.param != kNone32 ? str(hir_.params[al.param].name) : str(al.system);
    p.type = al.param != kNone32 ? params_[al.param].type : DeviceParam::Real;
    params_.push_back(std::move(p));
  }
}

// Dependent defaults are evaluated again with the overrides in place; ranges are checked.
// The card is computed by the module's parameter set-up code (AmirModule::setup), the
// same code a compiled model runs: the given values, the defaults that depend on earlier
// parameters evaluated again, the ranges checked.
bool AmirDevice::bind(std::span<const ParamSetting> settings, std::string& report) {
  auto str = [&](Symbol s) { return std::string(c_.strings.str(s)); };
  const size_t n = hir_.params.size();
  std::vector<double> in(n, 0.0);
  std::vector<std::string> textIn(n);
  std::vector<uint8_t> given(n, 0);
  machine_.mfactor = 1.0;
  machine_.analogInitialPending = true;   // a new card runs the analog initial blocks again (LRM 5.2.1)
  for (const ParamSetting& setting : settings)
    if (setting.name == "$mfactor") machine_.mfactor = setting.value;   // through `aliasparam m = $mfactor`
  for (const ParamSetting& setting : settings)
    for (size_t i = 0; i < n; ++i) {
      const HParam& hp = hir_.params[i];
      if (c_.strings.str(hp.name) != setting.name) continue;
      if (setting.isString != (hp.type == Type::String)) {
        report += "error: parameter `" + setting.name + "` takes " + (hp.type == Type::String ? "a string" : "a number") + "\n";
        return false;
      }
      given[i] = 1;
      if (hp.type == Type::String) textIn[i] = setting.text;
      else if (hp.type == Type::Long) in[i] = longSlot(realToInt64(setting.value));   // a 64-bit parameter: its bits (Type::Long)
      else if (hp.type == Type::Integer)   // a whole number keeps its low 32 bits; a fraction is rounded, saturating
        in[i] = static_cast<double>(setting.value == std::trunc(setting.value) && std::fabs(setting.value) < 9.2e18 ? wrapInt32(static_cast<int64_t>(setting.value))
                                                                                                                  : realToInt32(setting.value));
      else in[i] = setting.value;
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
      std::string shown = hp.type == Type::String ? "\"" + (i < sm.paramText.size() ? sm.paramText[i] : std::string()) + "\""
                          : hp.type == Type::Long ? std::to_string(longOf(sm.params[i]))
                          : formatConst(hp.type == Type::Integer ? ConstValue::integer(static_cast<int64_t>(sm.params[i])) : ConstValue::real(sm.params[i]), c_.strings);
      report += "error[VA0403]: value " + shown + " of parameter `" + str(hp.name) + "` is outside its declared range " + formatRanges(hp, c_.strings) + "\n";
    }
    if (!sm.paramRangeFailures.empty()) return false;
    machine_.params = sm.params;
    machine_.paramText = sm.paramText;
  }
  for (size_t i = 0; i < params_.size() && i < n; ++i) {
    params_[i].value = hir_.params[i].type == Type::Long ? static_cast<double>(longOf(machine_.params[i])) : machine_.params[i];
    params_[i].text = machine_.paramText[i];
    params_[i].given = machine_.paramGiven[i] != 0;
  }
  return true;
}

void AmirDevice::setSimParams(std::span<const SimParam> table) {
  vams_ctx* ctx = &machine_.context();
  vams_ctx_clear_simparams(ctx);
  for (const SimParam& sp : table) {
    if (sp.isString) vams_ctx_set_simparam_str(ctx, str(sp.name), str(sp.text));
    else vams_ctx_set_simparam(ctx, str(sp.name), sp.value);
  }
}

void AmirDevice::eval(const DevicePoint& point, DeviceResult& result) {
  MachinePoint p;
  static_cast<DevicePoint&>(p) = point;
  static_cast<DeviceResult&>(scratch_) = std::move(result);   // reuse the caller's buffers
  machine_.eval(p, scratch_);
  result = std::move(static_cast<DeviceResult&>(scratch_));
}

// The noise generators at a point (VerA's export form). Structure: each contribution, in
// body order, names the noise calls its value depends on, left to right; a (branch, call)
// pair is a generator, and a call is a source numbered by its first appearance. Values:
// each call is given the value 1 while the others are 0, and what each branch's
// contributions change by is its coefficient (exact: a contribution is linear in a
// small-signal source); the call's own arguments are read from the same evaluation.
bool AmirDevice::noise(const DevicePoint& point, std::vector<NoiseGen>& out, std::string& why) {
  const AmirModule& m = amir_;
  const auto& insts = m.body.insts;
  auto isNoise = [&](uint32_t i) {
    if (static_cast<AOp>(insts[i].op) != AOp::CallN) return false;
    Builtin b = static_cast<Builtin>(insts[i].a);
    return b == Builtin::WhiteNoise || b == Builtin::FlickerNoise || b == Builtin::NoiseTable || b == Builtin::NoiseTableLog;
  };
  struct Key {
    bool flow;
    uint32_t pos, neg;
    bool operator==(const Key&) const = default;
  };
  auto keyOf = [&](const ir::Inst& in) -> std::optional<Key> {
    switch (static_cast<AOp>(in.op)) {
      case AOp::ContribFlow: return Key{true, in.a, in.b};
      case AOp::ContribPotential: return Key{false, in.a, in.b};
      case AOp::ContribKeyed: return Key{in.b != 0, m.keyed[in.a].pos, m.keyed[in.a].neg};
      default: return std::nullopt;
    }
  };
  // The structure.
  struct Pair {
    Key key;
    uint32_t site;
  };
  std::vector<Pair> pairs;
  std::vector<uint32_t> sources;   // site instruction per source number
  std::vector<std::vector<uint32_t>> storesOf(m.memory.size());
  for (uint32_t i = 0; i < insts.size(); ++i)
    if (static_cast<AOp>(insts[i].op) == AOp::Store && insts[i].a < storesOf.size()) storesOf[insts[i].a].push_back(i);
  for (uint32_t i = 0; i < insts.size(); ++i) {
    std::optional<Key> key = keyOf(insts[i]);
    if (!key) continue;
    std::vector<uint8_t> seen(insts.size(), 0);
    std::function<void(uint32_t)> walk = [&](uint32_t v) {
      if (v == kNone32 || v >= insts.size() || seen[v]) return;
      seen[v] = 1;
      if (isNoise(v)) {
        if (!std::ranges::contains(sources, v)) sources.push_back(v);
        if (!std::ranges::any_of(pairs, [&](const Pair& p) { return p.key == *key && p.site == v; })) pairs.push_back(Pair{*key, v});
        return;
      }
      const ir::Inst& in = insts[v];
      const ir::OpInfo& oi = kAmirOps[in.op];
      if (static_cast<AOp>(in.op) == AOp::Load) {   // a memory variable: what any store writes to it
        for (uint32_t st : storesOf[in.a]) walk(insts[st].c);
        return;
      }
      if (static_cast<AOp>(in.op) == AOp::Arg) {   // a cell: its value, then the rest of the list
        walk(in.a);
        walk(in.b);
        return;
      }
      if (oi.a == ir::Operand::V) walk(in.a);
      if (oi.b == ir::Operand::V || oi.b == ir::Operand::O) walk(in.b);
      if (oi.c == ir::Operand::V) walk(in.c);
    };
    walk(insts[i].c);
  }
  auto escape = [](std::string_view t) {   // VerA's unknown names: Z and two hex digits for anything but [A-Za-z0-9_]
    std::string r;
    for (unsigned char ch : t) {
      if (std::isalnum(ch) || ch == '_') {
        r += static_cast<char>(ch);
      } else {
        char buf[4];
        std::snprintf(buf, sizeof buf, "Z%02x", ch);
        r += buf;
      }
    }
    return r;
  };
  auto netName = [&](uint32_t n) { return n == kNone32 ? std::string("gnd") : std::string(c_.strings.str(m.nets[n])); };
  // The values.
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
  auto sums = [&](const MachineResult& r) {
    std::vector<std::pair<Key, double>> list;
    for (const MachineResult::Contribution& c : r.contributions) {
      std::optional<Key> k = keyOf(insts[c.inst]);
      if (!k) continue;
      auto it = std::ranges::find_if(list, [&](const auto& e) { return e.first == *k; });
      if (it == list.end()) list.emplace_back(*k, c.value);
      else it->second += c.value;
    }
    return list;
  };
  auto sumAt = [](const std::vector<std::pair<Key, double>>& list, const Key& k) {
    for (const auto& [key, v] : list)
      if (key == k) return v;
    return 0.0;
  };
  MachineResult base;
  bool ok = run(kNone32, base);
  std::vector<std::pair<Key, double>> zero = sums(base);
  std::vector<std::vector<std::pair<Key, double>>> probed(sources.size());
  std::vector<MachineResult> results(sources.size());
  for (size_t k = 0; ok && k < sources.size(); ++k) {
    ok = run(sources[k], results[k]);
    if (ok) probed[k] = sums(results[k]);
  }
  machine_.trace = savedTrace;
  if (!ok) {
    why = "an evaluation at the operating point";
    return false;
  }
  for (const Pair& pr : pairs) {
    size_t k = static_cast<size_t>(std::ranges::find(sources, pr.site) - sources.begin());
    const MachineResult& r = results[k];
    const ir::Inst& site = insts[pr.site];
    std::vector<uint32_t> cells;
    for (uint32_t cl = site.b; cl != kNone32 && cl < insts.size(); cl = insts[cl].b) cells.push_back(cl);
    auto num = [&](size_t a) { return a < cells.size() && cells[a] < r.values.size() ? r.values[cells[a]] : 0.0; };
    auto text = [&](size_t a) { return a < cells.size() && cells[a] < r.values.size() ? std::string(machine_.stringValue(r.values[cells[a]])) : std::string(); };
    Builtin b = static_cast<Builtin>(site.a);
    NoiseGen g;
    g.coeff = sumAt(probed[k], pr.key) - sumAt(zero, pr.key);
    double c2 = g.coeff * g.coeff;
    if (pr.key.flow) {
      g.row = escape(netName(pr.key.pos));
      g.col = escape(netName(pr.key.neg));
    } else {
      g.row = g.col = escape("flow(" + netName(pr.key.pos) + (pr.key.neg == kNone32 ? std::string() : "," + netName(pr.key.neg)) + ")");
    }
    g.source = static_cast<uint32_t>(k);
    if (b == Builtin::NoiseTable || b == Builtin::NoiseTableLog) {   // (name, file | f0, p0, f1, p1, ...)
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
    } else if (b == Builtin::FlickerNoise) {   // (power, exponent [, name])
      g.kind = "flicker";
      g.flicker = c2 * num(0);
      g.ef = num(1);
      g.name = cells.size() > 2 ? text(2) : std::string();
    } else {   // (power [, name])
      g.kind = "thermal";
      g.white = c2 * num(0);
      g.name = cells.size() > 1 ? text(1) : std::string();
    }
    out.push_back(std::move(g));
  }
  return true;
}

// A noise_table file (LRM 4.6.4.3): (frequency, power) pairs as numbers separated by white
// space; `#` starts a comment to the end of the line.
bool AmirDevice::readNoiseTable(const std::string& file, std::vector<std::pair<double, double>>& points, std::string& why) {
  FILE* f = std::fopen(file.c_str(), "r");
  if (!f) {
    why = "the noise_table file `" + file + "` (it cannot be opened)";
    return false;
  }
  std::string text;
  char buf[4096];
  for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
  std::fclose(f);
  std::vector<double> nums;
  size_t at = 0;
  while (at < text.size()) {
    char ch = text[at];
    if (ch == '#') {
      while (at < text.size() && text[at] != '\n') ++at;
      continue;
    }
    if (std::isspace(static_cast<unsigned char>(ch)) || ch == ',') {
      ++at;
      continue;
    }
    size_t end = at;
    while (end < text.size() && !std::isspace(static_cast<unsigned char>(text[end])) && text[end] != '#' && text[end] != ',') ++end;
    double v = 0.0;
    if (!parseTbNumber(std::string_view(text).substr(at, end - at), v)) {
      why = "the noise_table file `" + file + "` (`" + text.substr(at, end - at) + "` is not a number)";
      return false;
    }
    nums.push_back(v);
    at = end;
  }
  if (nums.size() % 2) {
    why = "the noise_table file `" + file + "` (an odd count of numbers)";
    return false;
  }
  for (size_t k = 0; k < nums.size(); k += 2) points.emplace_back(nums[k], nums[k + 1]);
  return true;
}

bool AmirDevice::callsLimit() const {
  return std::ranges::any_of(amir_.body.insts, [](const ir::Inst& in) { return static_cast<AOp>(in.op) == AOp::CallOp && static_cast<Builtin>(in.a) == Builtin::Limit; });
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
