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
    unknowns_.push_back(std::move(u));
  }
  for (const AmirModule::FlowBranch& f : amir_.flows) {
    DeviceUnknown u;
    u.kind = DeviceUnknown::Flow;
    u.name = "I(" + shown(f.pos) + (f.neg == kNone32 ? "" : "," + shown(f.neg)) + ")";
    u.pos = netName(f.pos);
    u.neg = netName(f.neg);
    InternId d = discipline(f.pos != kNone32 ? f.pos : f.neg);
    u.abstol = natureAbstol(d.valid() ? c_.pool.discipline(d).flow : InternId(), 1e-12);
    unknowns_.push_back(std::move(u));
  }
  for (const HParam& hp : hir_.params) {
    DeviceParam p;
    p.name = str(hp.name);
    p.type = hp.type == Type::Integer ? DeviceParam::Integer : hp.type == Type::String ? DeviceParam::String : DeviceParam::Real;
    if (hp.value.type == Type::String) p.defaultText = p.text = str(hp.value.s);
    else if (hp.value.isNumeric()) p.defaultValue = p.value = hp.value.asReal();
    params_.push_back(std::move(p));
  }
  machine_.paramText.assign(params_.size(), std::string());
  for (size_t i = 0; i < params_.size(); ++i) machine_.paramText[i] = params_[i].text;
}

// Dependent defaults are evaluated again with the overrides in place; ranges are checked.
bool AmirDevice::bind(std::span<const ParamSetting> settings, std::string& report) {
  auto str = [&](Symbol s) { return std::string(c_.strings.str(s)); };
  std::vector<ParamOverride> overrides;
  std::vector<std::pair<size_t, std::string>> lateText;
  for (const ParamSetting& setting : settings)
    for (const HParam& hp : hir_.params) {
      if (c_.strings.str(hp.name) != setting.name) continue;
      if (setting.isString != (hp.type == Type::String)) {
        report += "error: parameter `" + setting.name + "` takes " + (hp.type == Type::String ? "a string" : "a number") + "\n";
        return false;
      }
      if (hp.type == Type::String && !c_.strings.find(setting.text).valid()) {
        // A text the compilation never saw: no default depends on it by value, so it is set after evaluation.
        lateText.emplace_back(static_cast<size_t>(&hp - hir_.params.data()), setting.text);
        break;
      }
      ConstValue cv = hp.type == Type::String    ? ConstValue::string(c_.strings.find(setting.text))
                      : hp.type == Type::Integer ? ConstValue::integer(setting.value == std::trunc(setting.value) && std::fabs(setting.value) < 9.2e18
                                                                             ? wrapInt32(static_cast<int64_t>(setting.value))   // a whole number: its low 32 bits
                                                                             : realToInt32(setting.value))
                                                 : ConstValue::real(setting.value);
      bool replaced = false;
      for (ParamOverride& o : overrides)
        if (o.name == hp.name) o.value = cv, replaced = true;
      if (!replaced) overrides.push_back(ParamOverride{hp.name, cv});
      break;
    }
  std::vector<ConstValue> values;
  std::vector<ParamIssue> issues;
  evalModuleParams(hir_, c_.pool, overrides, values, issues);
  for (const ParamIssue& issue : issues) {
    const HParam& hp = hir_.params[issue.param.v];
    if (issue.kind == ParamIssue::OutOfRange)
      report += "error[VA0403]: value " + formatConst(values[issue.param.v], c_.strings) + " of parameter `" + str(hp.name) + "` is outside its declared range " + formatRange(hp.range) + "\n";
    else
      report += "error[VA0401]: the value of parameter `" + str(hp.name) + "` cannot be evaluated\n";
  }
  if (!issues.empty()) return false;
  machine_.params.assign(values.size(), 0.0);
  machine_.paramText.assign(values.size(), std::string());
  for (size_t i = 0; i < values.size(); ++i) {
    if (values[i].type == Type::String) machine_.paramText[i] = str(values[i].s);
    machine_.params[i] = values[i].isNumeric() ? values[i].asReal() : 0.0;
  }
  machine_.paramGiven.assign(values.size(), 0);
  for (const auto& [i, text] : lateText) {
    machine_.paramText[i] = text;
    machine_.paramGiven[i] = 1;
  }
  for (const ParamOverride& o : overrides)
    for (size_t i = 0; i < hir_.params.size(); ++i)
      if (hir_.params[i].name == o.name) machine_.paramGiven[i] = 1;
  for (size_t i = 0; i < params_.size() && i < values.size(); ++i) {
    params_[i].value = machine_.params[i];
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
