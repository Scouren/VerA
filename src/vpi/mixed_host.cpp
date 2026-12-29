// The VPI of a mixed-signal run (analog_host.h, makeMixedHost): one host over the two
// halves of a split design. The analog half is the analog host (analog_host.cpp), made
// here and fed by the mixed runner through RunObserver; the digital half is the digital
// simulator's host (src/run/digital_vpi.cpp), which attaches itself when the runner
// builds a digital half for an analysis (Vpi::attach -> adopt) and goes with it (drop).
//
// Every handle records the half that made it (Obj::owner, from Vpi::maker): a call on a
// handle goes to its half. A call without one (vpi_handle_by_name, vpi_iterate(.., NULL),
// time callbacks) goes to the digital half first, then the analog half; the analog
// callbacks (acb*) and the analog controls go to the analog half.
#include "analog_host.h"

#include <algorithm>
#include <unordered_map>
#include <cstdarg>

namespace vams::vpi {
namespace {

bool analogReason(int32_t r) {
  return r >= acbInitialStep && r <= acbAcceptedPoint;
}

class MixedHost final : public Host, public RunObserver {
 public:
  MixedHost(std::unique_ptr<RunObserver> analog)
      : analogObs_(std::move(analog)), analog_(dynamic_cast<Host*>(analogObs_.get())) {
    Vpi::get().setComposite(this);
    Vpi::get().maker = analog_;
  }
  ~MixedHost() override {
    Vpi& v = Vpi::get();
    v.setComposite(nullptr);
    analogObs_.reset();
  }

  // ---- the halves ----
  void adopt(Host* half) override {
    if (half != analog_) digital_ = half;
    idle();
  }
  void drop(Host* half) override {
    if (half == digital_) digital_ = nullptr;
    idle();
  }

  // ---- RunObserver: the analog half's events ----
  void begin(const std::string& module, std::span<const DeviceUnknown> unknowns, AnalysisKind analysis,
             std::vector<double>& times) override {
    As a(this, analog_);
    analogObs_->begin(module, unknowns, analysis, times);
    Vpi::get().attach(this);  // the analog host attached itself: the composite stays the host
  }
  void accepted(double time, double dt, AnalysisKind analysis, bool initialStep, bool finalStep,
                const std::vector<double>& x) override {
    As a(this, analog_);
    analogObs_->accepted(time, dt, analysis, initialStep, finalStep, x);
  }
  int converged(double time, double dt, AnalysisKind analysis, const std::vector<double>& x) override {
    As a(this, analog_);
    return analogObs_->converged(time, dt, analysis, x);
  }
  void smallSignal(double freq, const std::vector<double>& re, const std::vector<double>& im) override {
    As a(this, analog_);
    analogObs_->smallSignal(freq, re, im);
  }
  void frequencies(double first, double last) override { analogObs_->frequencies(first, last); }
  bool stopRequested() override { return analogObs_->stopRequested() || Vpi::get().endRequested; }
  void end() override {
    As a(this, analog_);
    analogObs_->end();
  }

  // ---- Host ----
  Obj* handle(int32_t type, Obj* ref) override {
    if (ref) {
      if (Obj* twin = analogTwin(ref, type)) {
        As a(this, analog_);
        return analog_->handle(type, twin);
      }
      Obj* r = nullptr;
      {
        As a(this, of(ref));
        r = of(ref)->handle(type, ref);
      }
      return digitalScope(r);
    }
    return either([&](Host* h) { return h->handle(type, nullptr); });
  }
  Obj* handleByName(const std::string& name, Obj* scope) override {
    if (scope) {
      {
        As a(this, of(scope));
        if (Obj* r = of(scope)->handleByName(name, scope); r || of(scope) == analog_) return digitalScope(r);
      }
      Obj* twin = scopeTwin(scope);  // what only the analog half has: a named block, a branch
      if (!twin) return nullptr;
      Vpi::get().clearError();
      As a(this, analog_);
      return analog_->handleByName(name, twin);
    }
    // A net both halves hold (an electrical net the digital program declares too) is the
    // analog half's: its value is the analog solution.
    if (digital_) {
      Obj* d = nullptr;
      {
        As a(this, digital_);
        d = digital_->handleByName(name, nullptr);
      }
      Vpi::get().clearError();
      if (d && d->type != vpiNet) return d;
      As a(this, analog_);
      if (Obj* an = analog_->handleByName(name, nullptr); an && (!d || an->type == vpiNet)) return an;
      Vpi::get().clearError();
      if (d) return d;
    }
    As a(this, analog_);
    return analog_->handleByName(name, nullptr);
  }
  Obj* handleByIndex(Obj* o, int32_t index) override {
    As a(this, of(o));
    return of(o)->handleByIndex(o, index);
  }
  Obj* handleByMultiIndex(Obj* o, int32_t n, const int32_t* index) override {
    As a(this, of(o));
    return of(o)->handleByMultiIndex(o, n, index);
  }
  Obj* handleMulti(int32_t type, Obj* x, Obj* y) override {
    Host* h = x ? of(x) : y ? of(y) : first();
    As a(this, h);
    return h->handleMulti(type, x, y);
  }
  bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out) override {
    if (ref) {
      if (Obj* twin = analogTwin(ref, type)) {
        As a(this, analog_);
        return analog_->iterate(type, twin, out);
      }
      if (type == vpiInternalScope || type == vpiNamedBegin)
        if (Obj* twin = scopeTwin(
                ref)) {  // the scopes of both halves: the named blocks of the analog ones after the digital half's
          {
            As a(this, digital_);
            if (!digital_->iterate(type, ref, out)) return false;
          }
          std::vector<Obj*> more;
          As a(this, analog_);
          if (analog_->iterate(vpiNamedBegin, twin, more)) out.insert(out.end(), more.begin(), more.end());
          return true;
        }
      As a(this, of(ref));
      return of(ref)->iterate(type, ref, out);
    }
    // From NULL: the digital half's objects, then the analog half's (a module both halves
    // hold is listed once, as the digital half's).
    bool ok = false;
    std::vector<std::string> names;
    if (digital_) {
      As a(this, digital_);
      if (digital_->iterate(type, nullptr, out)) {
        ok = true;
        for (Obj* o : out) {
          std::string n;
          if (digital_->getStr(vpiFullName, o, n)) names.push_back(n);
        }
      }
      Vpi::get().clearError();
    }
    As a(this, analog_);
    std::vector<Obj*> more;
    if (analog_->iterate(type, nullptr, more)) {
      ok = true;
      for (Obj* o : more) {
        std::string n;
        if (type == vpiModule && analog_->getStr(vpiFullName, o, n) &&
            std::find(names.begin(), names.end(), n) != names.end())
          continue;
        out.push_back(o);
      }
    }
    if (ok) Vpi::get().clearError();
    return ok;
  }
  int32_t get(int32_t prop, Obj* o) override {
    Host* h = o ? of(o) : first();
    if (prop == vpiDomain && variableTwin(o)) return vpiContinuous;
    As a(this, h);
    return h->get(prop, o);
  }
  uint8_t protection(Obj* o) override { return o ? of(o)->protection(o) : 0; }
  bool getStr(int32_t prop, Obj* o, std::string& out) override {
    Host* h = o ? of(o) : first();
    As a(this, h);
    return h->getStr(prop, o, out);
  }
  double getReal(int32_t prop, Obj* o) override {
    Host* h = o ? of(o) : analog_;  // vpiStartTime ... of the analysis
    As a(this, h);
    return h->getReal(prop, o);
  }
  void getValue(Obj* o, p_vpi_value v) override {
    if (Obj* twin = variableTwin(o)) {
      As a(this, analog_);
      return analog_->getValue(twin, v);
    }
    As a(this, of(o));
    of(o)->getValue(o, v);
  }
  Obj* putValue(Obj* o, p_vpi_value v, p_vpi_time t, int32_t flags) override {
    if (Obj* twin = variableTwin(o)) {
      As a(this, analog_);
      return analog_->putValue(twin, v, t, flags);
    }
    As a(this, of(o));
    return of(o)->putValue(o, v, t, flags);
  }
  void getDelays(Obj* o, p_vpi_delay d) override {
    As a(this, of(o));
    of(o)->getDelays(o, d);
  }
  void putDelays(Obj* o, p_vpi_delay d) override {
    As a(this, of(o));
    of(o)->putDelays(o, d);
  }
  void getTime(Obj* o, p_vpi_time t) override {
    Host* h = o ? of(o) : first();
    As a(this, h);
    h->getTime(o, t);
  }
  void getAnalogValue(Obj* o, p_vpi_analog_value v) override {
    As a(this, of(o));
    of(o)->getAnalogValue(o, v);
  }
  double analogTime() override { return analog_->analogTime(); }
  double analogDelta() override { return analog_->analogDelta(); }
  double analogFreq() override { return analog_->analogFreq(); }
  bool addCallback(Callback& cb) override {
    Obj* o = cb.data.obj ? Vpi::get().obj(cb.data.obj) : nullptr;
    Host* h = analogReason(cb.data.reason) ? analog_ : o ? of(o) : first();
    As a(this, h);
    return h->addCallback(cb);
  }
  bool removeCallback(Callback& cb) override {
    Obj* o = cb.data.obj ? Vpi::get().obj(cb.data.obj) : nullptr;
    Host* h = analogReason(cb.data.reason) ? analog_ : o ? of(o) : first();
    As a(this, h);
    return h->removeCallback(cb);
  }
  int32_t control(int32_t op, va_list ap) override {
    if (op == vpiFinish || op == vpiStop) {  // both halves end
      int32_t r = 0;
      for (Host* h : {digital_, analog_}) {
        if (!h) continue;
        va_list copy;
        va_copy(copy, ap);
        As a(this, h);
        r |= h->control(op, copy);
        va_end(copy);
      }
      return r;
    }
    Host* h = op == vpiRejectTransientStep || op == vpiTransientFailConverge ? analog_ : first();
    As a(this, h);
    return h->control(op, ap);
  }
  bool compare(Obj* x, Obj* y) override { return x->owner == y->owner && of(x)->compare(x, y); }
  sim::FileTable* files() override { return digital_ ? digital_->files() : analog_->files(); }
  void release(Obj* o) override {
    As a(this, of(o));
    of(o)->release(o);
  }
  int32_t timePrecision() override { return digital_ ? digital_->timePrecision() : analog_->timePrecision(); }

 private:
  // While a half answers, the objects it makes are its own.
  struct As {
    MixedHost* m;
    Host* saved;
    As(MixedHost* host, Host* h) : m(host), saved(Vpi::get().maker) { Vpi::get().maker = h; }
    ~As() { Vpi::get().maker = saved; }
  };
  // A module of the digital half asked for what only the analog half holds (its branches,
  // nodes): the analog half's module of the same name.
  Obj* analogTwin(Obj* ref, int32_t type) { return type == vpiBranch || type == vpiNode ? scopeTwin(ref) : nullptr; }
  // The analog half's object for a module or generate block of the digital half.
  Obj* scopeTwin(Obj* ref) {
    if (!digital_ || ref->owner != digital_ || (ref->type != vpiModule && ref->type != vpiGenScope)) return nullptr;
    std::string name;
    {
      As a(this, digital_);
      if (!digital_->getStr(vpiFullName, ref, name)) return nullptr;
    }
    As a(this, analog_);
    Obj* twin = analog_->handleByName(name, nullptr);
    Vpi::get().clearError();
    return twin && twin->type == ref->type ? twin : nullptr;
  }
  // A module or generate block that both halves have is one object, the digital half's.
  Obj* digitalScope(Obj* o) {
    if (!digital_ || !o || o->owner != analog_ || (o->type != vpiModule && o->type != vpiGenScope)) return o;
    std::string name;
    {
      As a(this, analog_);
      if (!analog_->getStr(vpiFullName, o, name)) return o;
    }
    As a(this, digital_);
    Obj* twin = digital_->handleByName(name, nullptr);
    Vpi::get().clearError();
    return twin && twin->type == o->type ? twin : o;
  }
  Obj* variableTwin(Obj* o) {
    if (!digital_ || !o || o->owner == analog_ ||
        (o->type != vpiRealVar && o->type != vpiIntegerVar && o->type != vpiStringVar && o->type != vpiVarSelect))
      return nullptr;
    auto [it, fresh] = twins_.try_emplace(o, nullptr);
    if (!fresh) return it->second;
    std::string name;
    {
      As a(this, digital_);
      if (!digital_->getStr(vpiFullName, o, name)) name.clear();
    }
    if (!name.empty()) {
      As a(this, analog_);
      Obj* twin = analog_->handleByName(name, nullptr);
      if (twin && twin->type == o->type) it->second = twin;
    }
    Vpi::get().clearError();
    return it->second;
  }
  std::unordered_map<const Obj*, Obj*> twins_;
  // Outside a call (the digital half's events): the digital half's objects.
  void idle() { Vpi::get().maker = digital_ ? digital_ : analog_; }
  Host* first() { return digital_ ? digital_ : analog_; }
  Host* of(Obj* o) {
    if (o->owner == analog_ || (o->owner && o->owner == digital_)) return o->owner;
    return first();
  }
  // The digital half's answer, else the analog half's.
  template <class F>
  Obj* either(F&& f) {
    if (digital_) {
      As a(this, digital_);
      if (Obj* r = f(digital_)) return r;
    }
    Vpi::get().clearError();
    As a(this, analog_);
    return f(analog_);
  }

  std::unique_ptr<RunObserver> analogObs_;
  Host* analog_ = nullptr;
  Host* digital_ = nullptr;
};

}  // namespace

std::unique_ptr<RunObserver> makeMixedHost(const Compilation& c, size_t top, AmirDevice* device) {
  return std::make_unique<MixedHost>(makeAnalogHost(c, top, device));
}

}  // namespace vams::vpi
