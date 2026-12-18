// The AMIR interpreter as a device (see run/amir_device.h).
#include "vams/run/amir_device.h"

#include <cmath>

#include "vams/base/int_semantics.h"
#include "vams/sema/const_eval.h"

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
  if (!amir_.setup.empty()) {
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

}  // namespace vams
