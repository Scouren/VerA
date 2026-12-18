// The analog runner as a VPI host (analog_host.h).
//
// Handles: the top module (vpiModule, a = 0), a net (vpiNet, a = net index + 1), a branch
// flow (vpiBranch, a = unknown index + 1).
#include "analog_host.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "vams/sim/testbench.h"

namespace vams::vpi {
namespace {

bool fail(const std::string& code, const std::string& msg) {
  Vpi::get().error(vpiError, code, msg);
  return false;
}
Obj* failObj(const std::string& code, const std::string& msg) {
  Vpi::get().error(vpiError, code, msg);
  return nullptr;
}

std::string number(const char* fmt, double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, fmt, v);
  return buf;
}

class AnalogHost final : public Host, public RunObserver {
 public:
  ~AnalogHost() override {
    if (Vpi::get().host() == this) Vpi::get().detach();
  }

  // ---- RunObserver ----
  void begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis, std::vector<double>& times) override {
    module_ = module;
    unknowns_.assign(unknowns.begin(), unknowns.end());
    analysis_ = analysis;
    times_ = &times;
    for (const DeviceUnknown& u : unknowns_)
      for (const std::string& n : {u.pos, u.neg})
        if (!n.empty() && std::find(nets_.begin(), nets_.end(), n) == nets_.end()) nets_.push_back(n);
    x_.assign(unknowns_.size(), 0.0);
    Vpi& v = Vpi::get();
    v.attach(this);
    v.fireReason(cbEndOfCompile);
    v.fireReason(cbStartOfSimulation);
  }
  void accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep, const std::vector<double>& x) override {
    time_ = time;
    dt_ = dt;
    analysis_ = analysis;
    x_ = x;
    inPoint_ = true;
    if (initialStep) fireAll(acbInitialStep);
    fireAll(acbAcceptedPoint);
    // acbAbsTime / acbElapsedTime: once, at the point forced for them.
    for (size_t i = 0; i < timed_.size(); ++i) {
      auto [at, id] = timed_[i];
      if (std::fabs(at - time) > 1e-15 * std::max(1.0, std::fabs(at)) && at > time) continue;
      Callback* cb = Vpi::get().callback(id);
      timed_.erase(timed_.begin() + static_cast<std::ptrdiff_t>(i--));
      if (!cb || cb->removed) continue;
      fireOne(*cb);
      cb->removed = true;
    }
    if (finalStep) fireAll(acbFinalStep);
    inPoint_ = false;
  }
  bool stopRequested() override { return stop_; }
  void end() override {
    Vpi::get().fireReason(cbEndOfSimulation);
    std::fflush(stdout);
    Vpi::get().detach();
  }

  // ---- Host ----
  Obj* handle(int32_t type, Obj* ref) override {
    if (!ref) {
      if (type == vpiSysTfCall) return nullptr;
      return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " from NULL");
    }
    if ((ref->type == vpiNet || ref->type == vpiNode || ref->type == vpiBranch) && type == vpiModule) return module();
    if (ref->type == vpiBranch && (type == vpiPosNode || type == vpiNegNode)) {
      const DeviceUnknown& u = unknowns_[ref->a - 1];
      const std::string& n = type == vpiPosNode ? u.pos : u.neg;
      if (n.empty()) return nullptr;
      return net(n);
    }
    return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) + " here in an analog run");
  }
  Obj* handleByName(const std::string& name, Obj* scope) override {
    std::string rest = name;
    if (!scope) {
      if (rest == module_) return module();
      if (!rest.starts_with(module_ + ".")) return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
      rest = rest.substr(module_.size() + 1);
    }
    if (Obj* o = net(rest)) return o;
    for (size_t i = 0; i < unknowns_.size(); ++i)
      if (unknowns_[i].kind == DeviceUnknown::Flow && unknowns_[i].name == rest) return Vpi::get().make(vpiBranch, i + 1);
    return failObj("VPI-NAME", "vpi_handle_by_name: no object is named `" + name + "`");
  }
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override {
    if (!ref) {
      if (type == vpiModule) {
        out.push_back(module());
        return true;
      }
      if (type == vpiUserSystf) {
        for (Systf& f : Vpi::get().systfs()) out.push_back(f.handle);
        return true;
      }
      return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from NULL");
    }
    if (ref->type == vpiModule) {
      if (type == vpiNet || type == vpiNode) {
        for (const std::string& n : nets_) out.push_back(net(n, type));
        return true;
      }
      if (type == vpiBranch) {
        for (size_t i = 0; i < unknowns_.size(); ++i)
          if (unknowns_[i].kind == DeviceUnknown::Flow) out.push_back(Vpi::get().make(vpiBranch, i + 1));
        return true;
      }
      if (type == vpiModule) return true;
    }
    return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " here in an analog run");
  }
  int32_t get(int32_t prop, Obj* o) override {
    if (o->type == vpiModule && prop == vpiTopModule) return 1;
    if ((o->type == vpiNet || o->type == vpiNode) && prop == vpiSize) return 1;
    if (o->type == vpiBranch && prop == vpiSize) return 1;
    fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " here in an analog run");
    return vpiUndefined;
  }
  bool getStr(int32_t prop, Obj* o, std::string& out) override {
    std::string name;
    if (o->type == vpiModule) name = module_;
    else if (o->type == vpiNet || o->type == vpiNode) name = nets_[o->a - 1];
    else if (o->type == vpiBranch) name = unknowns_[o->a - 1].name;
    else return fail("VPI-PROP", "vpi_get_str: no string property here");
    if (prop == vpiName || (prop == vpiDefName && o->type == vpiModule)) return out = name, true;
    if (prop == vpiFullName) return out = o->type == vpiModule ? name : module_ + "." + name, true;
    return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " here");
  }
  double getReal(int32_t prop, Obj* o) override {
    if (o) {
      fail("VPI-PROP", "vpi_get_real: the analysis properties are asked of NULL (12.18)");
      return vpiUndefined;
    }
    const std::vector<double>& t = *times_;
    switch (prop) {
      case vpiStartTime: return t.empty() ? 0.0 : t.front();
      case vpiEndTime: return t.empty() ? 0.0 : t.back();
      case vpiTransientMaxStep: {
        double m = 0.0;
        for (size_t i = 1; i < t.size(); ++i) m = std::max(m, t[i] - t[i - 1]);
        return m;
      }
      case vpiStartFrequency:
      case vpiEndFrequency: return 0.0;
      default:
        fail("VPI-PROP", "vpi_get_real: no real property " + std::to_string(prop));
        return vpiUndefined;
    }
  }
  void getAnalogValue(Obj* o, p_vpi_analog_value v) override {
    double value;
    if (!valueOf(o, value)) return;
    Vpi& vp = Vpi::get();
    switch (v->format) {
      case vpiRealVal:
        v->real.real = value;
        v->imaginary.real = 0.0;
        return;
      case vpiExpStrVal:
        v->real.str = vp.analogBuf(number("%e", value), 0);
        v->imaginary.str = vp.analogBuf(number("%e", 0.0), 1);
        return;
      case vpiDecStrVal:
      case vpiStringVal:
        v->real.str = vp.analogBuf(number("%g", value), 0);
        v->imaginary.str = vp.analogBuf(number("%g", 0.0), 1);
        return;
      default:
        fail("VPI-FORMAT", "vpi_get_analog_value: the format is vpiRealVal, vpiExpStrVal, vpiDecStrVal or vpiStringVal");
    }
  }
  void getValue(Obj* o, p_vpi_value v) override {
    double value;
    if (!valueOf(o, value)) return;
    if (v->format == vpiRealVal || v->format == vpiObjTypeVal) {
      v->format = vpiRealVal;
      v->value.real = value;
      return;
    }
    fail("VPI-FORMAT", "vpi_get_value: an analog quantity reads as vpiRealVal (or with vpi_get_analog_value)");
  }
  void getTime(Obj*, p_vpi_time t) override {
    t->real = time_;
    t->high = t->low = 0;
  }
  double analogTime() override { return isDc() ? 0.0 : time_; }
  double analogDelta() override { return isDc() ? 0.0 : dt_; }
  double analogFreq() override { return 0.0; }
  bool addCallback(Callback& cb) override {
    switch (cb.data.reason) {
      case acbInitialStep:
      case acbFinalStep:
      case acbAcceptedPoint:
        return true;   // found by reason when a point is accepted
      case acbAbsTime:
      case acbElapsedTime: {
        if (!cb.hasTime) return fail("VPI-TIME", "vpi_register_cb: acbAbsTime and acbElapsedTime need a time");
        double at = cb.time.real + (cb.data.reason == acbElapsedTime ? time_ : 0.0);
        if (at < time_) return fail("VPI-TIME", "vpi_register_cb: acbAbsTime for a time that has passed");
        timed_.emplace_back(at, cb.id);
        force(at);
        return true;
      }
      default:
        return fail("VPI-REASON", "vpi_register_cb: reason " + std::to_string(cb.data.reason) + " is not supported in an analog run yet");
    }
  }
  int32_t control(int32_t op, va_list) override {
    if (op == vpiFinish || op == vpiStop) {
      stop_ = true;
      return 1;
    }
    fail("VPI-CONTROL", "vpi_control: operation " + std::to_string(op) + " is not supported in an analog run");
    return 0;
  }
  bool compare(Obj* a, Obj* b) override { return a->type == b->type && a->a == b->a; }

 private:
  bool isDc() const { return analysis_ != AnalysisKind::Tran; }
  Obj* module() { return Vpi::get().make(vpiModule, 0); }
  Obj* net(const std::string& n, int32_t type = vpiNet) {
    for (size_t i = 0; i < nets_.size(); ++i)
      if (nets_[i] == n) return Vpi::get().make(type, i + 1);
    return nullptr;
  }
  bool valueOf(Obj* o, double& value) {
    if (o->type == vpiNet || o->type == vpiNode) {
      const std::string& n = nets_[o->a - 1];
      for (size_t i = 0; i < unknowns_.size(); ++i)
        if (unknowns_[i].kind == DeviceUnknown::Potential && unknowns_[i].pos == n) return value = x_[i], true;
      value = 0.0;   // a net with no unknown of its own: ground
      return true;
    }
    if (o->type == vpiBranch) return value = x_[o->a - 1], true;
    return fail("VPI-VALUE", "this object has no analog value");
  }
  void force(double at) {
    if (!times_) return;
    std::vector<double>& t = *times_;
    if (t.empty() || at > t.back() || at <= time_) return;
    for (double v : t)
      if (std::fabs(v - at) <= 1e-15 * std::max(1.0, std::fabs(at))) return;
    t.insert(std::upper_bound(t.begin(), t.end(), at), at);
  }
  void fireOne(Callback& cb) {
    s_vpi_time t{};
    t.type = vpiAnalogTime;
    t.real = time_;
    Vpi::get().fire(cb, nullptr, &t, nullptr);
  }
  void fireAll(int32_t reason) {
    Vpi& v = Vpi::get();
    for (size_t i = 0; i < v.callbackCount(); ++i) {
      Callback* cb = v.callback(static_cast<uint32_t>(i));
      if (cb && !cb->removed && cb->data.reason == reason) fireOne(*cb);
    }
  }

  std::string module_;
  std::vector<DeviceUnknown> unknowns_;
  std::vector<std::string> nets_;
  std::vector<double> x_;
  std::vector<double>* times_ = nullptr;
  std::vector<std::pair<double, uint32_t>> timed_;
  AnalysisKind analysis_ = AnalysisKind::Dc;
  double time_ = 0.0, dt_ = 0.0;
  bool stop_ = false, inPoint_ = false;
};

}  // namespace

std::unique_ptr<RunObserver> makeAnalogHost() { return std::make_unique<AnalogHost>(); }

std::string bannerTestbench(const std::string& app, std::string& err) {
  std::string lines;
  int analyses = 0;
  for (size_t at = 0, lineNo = 1; at < app.size(); ++lineNo) {
    size_t eol = app.find('\n', at);
    std::string line = app.substr(at, eol == std::string::npos ? std::string::npos : eol - at);
    at = eol == std::string::npos ? app.size() : eol + 1;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    size_t p = line.find_first_not_of(" \t");
    if (p == std::string::npos || line.compare(p, 2, "*!") != 0) continue;
    std::vector<std::string> w;
    for (size_t i = p + 2; i < line.size();) {
      size_t b = line.find_first_not_of(" \t", i);
      if (b == std::string::npos) break;
      size_t e = line.find_first_of(" \t", b);
      w.push_back(line.substr(b, e == std::string::npos ? std::string::npos : e - b));
      i = e == std::string::npos ? line.size() : e;
    }
    if (w.empty() || w[0] == "design" || w[0] == "expect" || w[0] == "library" || w[0] == "instances" || w[0] == "external") continue;
    auto bad = [&](const std::string& why) {
      err += "line " + std::to_string(lineNo) + ": `*! " + line.substr(p + 2) + "`: " + why + "\n";
      return std::string();
    };
    if (w[0] != "analysis") {
      lines += "//!" + line.substr(p + 2) + "\n";
      continue;
    }
    if (++analyses > 1) return bad("one analysis per run (EXTEND: several analyses in order)");
    if (w.size() == 2 && w[1] == "op") {
      lines += "//! analysis static\n//! solve\n";
    } else if (w.size() >= 2 && w[1] == "tran") {
      double start = 0, stop = 0, step = 0;
      if (w.size() < 4 || w.size() > 5 || !parseTbNumber(w[2], start) || !parseTbNumber(w[3], stop) || (w.size() == 5 && !parseTbNumber(w[4], step)))
        return bad("the form is `tran <start> <stop> [<max step>]`");
      if (!(start >= 0) || !(stop > start) || !(step >= 0)) return bad("a window forward from 0 and a step that is not negative");
      if (step == 0) step = (stop - start) / 50.0;
      double n = std::ceil((stop - start) / step - 1e-9);
      if (!(n <= 1e6)) return bad("more than a million steps");
      lines += "//! analysis tran\n//! solve\n//! time ";
      char buf[40];
      for (size_t k = 0; k <= static_cast<size_t>(n); ++k) {
        double t = k == static_cast<size_t>(n) ? stop : start + static_cast<double>(k) * step;
        std::snprintf(buf, sizeof buf, "%s%.17g", k ? ", " : "", t);
        lines += buf;
      }
      lines += "\n";
    } else if (w.size() == 5 && w[1] == "ac") {
      lines += "//! analysis ac\n//! solve\n";   // EXTEND: the frequency sweep (the reference runner reports frequency 0)
    } else {
      return bad("the analyses are `op`, `tran <start> <stop> [<max step>]` and `ac <fstart> <fstop> <points>`");
    }
  }
  return lines;
}

}  // namespace vams::vpi
