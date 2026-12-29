// Calls of user analog system tasks and functions (analog_systf.h).
#include "analog_systf.h"

#include <cmath>
#include <cstdio>

namespace vams::vpi {
namespace {

Vpi& V() {
  return Vpi::get();
}

struct SiteState {
  AnalogSite site;
  bool derivAsked = false;                            // derivtf ran (once per site)
  std::vector<std::pair<int32_t, int32_t>> declared;  // (of, wrt) pairs derivtf declared
  bool called = false;                                // its last call: what it read and returned
  std::vector<double> args, outs;
  std::vector<std::string> texts;  // per argument: the text of a string one, as the last call left it
};
std::vector<SiteState>& sites() {
  static std::vector<SiteState> s;
  return s;
}
}  // namespace
size_t analogSiteCount() {
  return sites().size();
}
const AnalogSite& analogSite(uint32_t site) {
  return sites()[site].site;
}
namespace {

// The call that is running (its calltf), and what it reads and puts.
struct Active {
  uint32_t site = UINT32_MAX;
  std::span<const double> args;
  std::vector<double>* outs = nullptr;
  std::vector<double>* partials = nullptr;
  std::vector<bool> put;  // outs[k] was put
};
Active active;

const Systf* systfOf(const SiteState& s) {
  auto& all = V().systfs();
  return s.site.systf < all.size() ? &all[s.site.systf] : nullptr;
}

s_cb_data callbackData(const SiteState& s, Obj* call) {
  s_cb_data d{};
  const Systf* f = systfOf(s);
  d.user_data = f ? f->ad.user_data : nullptr;
  d.obj = V().h(call);
  return d;
}

uint32_t hostInstance = 0;  // the external host's instance whose calls run (setAnalogHostInstance)
uint64_t tag() {
  return kSystfTag | (static_cast<uint64_t>(hostInstance) << 32);
}
Obj* callObj(uint32_t site) {
  const SiteState& s = sites()[site];
  return V().make(s.site.function ? vpiSysFuncCall : vpiSysTaskCall, site + 1, 0, tag());
}
Obj* argObj(uint32_t site, int32_t k) {
  return V().make(sites()[site].site.args[static_cast<size_t>(k - 1)].type, site + 1, static_cast<uint64_t>(k), tag());
}
bool isCall(const Obj* o) {
  return o->type == vpiSysFuncCall || o->type == vpiSysTaskCall;
}
bool isDeriv(const Obj* o) {
  return o->type == vpiDerivative && o->b >= 0x10000;
}
// Index of the output an object stands for: 0 the call, k an argument; -1 otherwise.
int32_t outIndex(const Obj* o) {
  if (isCall(o)) return 0;
  if (isDeriv(o)) return -1;
  return static_cast<int32_t>(o->b);
}
// The object must belong to the call that is running (12.32.2: the handles of a call
// exist while its calltf runs).
bool live(const Obj* o, const char* routine) {
  if (active.site == UINT32_MAX || o->a != active.site + 1)
    return fail(
        "VPI-STALE",
        std::string(routine) +
            ": this object belongs to a call of an analog system task or function that is not running (12.32.2)");
  return true;
}

}  // namespace

std::optional<AnalogSystfFound> findAnalogSystf(std::string_view name) {
  if (!V().active()) return std::nullopt;
  auto& all = V().systfs();
  for (size_t i = 0; i < all.size(); ++i)
    if (all[i].analog && all[i].name == name)
      return AnalogSystfFound{static_cast<uint32_t>(i), all[i].ad.type == vpiAnalogSysFunc,
                              all[i].ad.type == vpiAnalogSysFunc && all[i].ad.sysfunctype == vpiIntFunc};
  return std::nullopt;
}

bool isDigitalSystf(std::string_view name) {
  if (!V().active()) return false;
  for (const Systf& f : V().systfs())
    if (!f.analog && f.name == name) return true;
  return false;
}

uint32_t addAnalogSite(AnalogSite site) {
  SiteState st;
  st.site = std::move(site);
  sites().push_back(std::move(st));
  return static_cast<uint32_t>(sites().size() - 1);
}

void askPartials(uint32_t site);

void compileAnalogSites() {
  for (size_t i = 0; i < sites().size(); ++i) {
    const Systf* f = systfOf(sites()[i]);
    if (!f || !f->ad.compiletf) continue;
    Active saved = active;
    active = Active{};
    active.site = static_cast<uint32_t>(i);
    s_cb_data d = callbackData(sites()[i], callObj(static_cast<uint32_t>(i)));
    std::fflush(stdout);
    f->ad.compiletf(&d);
    std::fflush(stdout);
    active = saved;
  }
  for (size_t i = 0; i < sites().size(); ++i) askPartials(static_cast<uint32_t>(i));
}

// 12.32.2: derivtf declares the partials of a site, once, while the design is built.
void askPartials(uint32_t site) {
  SiteState& s = sites()[site];
  if (s.derivAsked) return;
  s.derivAsked = true;
  const Systf* f = systfOf(s);
  if (!f || !f->ad.derivtf) return;
  const int32_t n = static_cast<int32_t>(s.site.args.size());
  Active saved = active;
  active = Active{};
  active.site = site;
  s_cb_data d = callbackData(s, callObj(site));
  std::fflush(stdout);
  p_vpi_stf_partials p = f->ad.derivtf(&d);
  std::fflush(stdout);
  active = saved;
  if (p && p->count > 0 && p->derivative_of && p->derivative_wrt)
    for (int32_t i = 0; i < p->count; ++i) {
      int32_t of = p->derivative_of[i], wrt = p->derivative_wrt[i];
      if (of < 0 || of > n || wrt < 1 || wrt > n) {
        V().error(vpiError, "VPI-DERIV",
                  "derivtf of `" + s.site.name + "`: the partial d(" + std::to_string(of) + ")/d(" +
                      std::to_string(wrt) + ") names no output and argument of this call (12.32.2)");
        continue;
      }
      s.declared.emplace_back(of, wrt);
    }
}

void callAnalogSystf(uint32_t site, std::span<const double> args, std::vector<double>& outs,
                     std::vector<double>& partials, StringValues* strings) {
  const size_t n = args.size();
  outs.assign(1 + n, 0.0);
  partials.assign((1 + n) * n, 0.0);
  for (size_t k = 0; k < n; ++k) outs[1 + k] = args[k];
  if (site >= sites().size()) return;
  SiteState& s = sites()[site];
  const Systf* f = systfOf(s);
  if (!f) return;
  Active saved = active;
  active = Active{};
  active.site = site;
  active.args = args;
  active.outs = &outs;
  active.partials = &partials;
  active.put.assign(1 + n, false);
  s.texts.resize(n);
  for (size_t k = 0; k < n && k < s.site.args.size(); ++k)
    if (s.site.args[k].string) s.texts[k] = strings ? strings->text(args[k]) : s.site.args[k].constText;
  Obj* call = callObj(site);
  s_cb_data d = callbackData(s, call);
  askPartials(site);
  if (f->ad.calltf) {
    std::fflush(stdout);
    f->ad.calltf(&d);
    std::fflush(stdout);
  }
  // An argument the application did not put passes through.
  for (size_t k = 0; k < n; ++k)
    if (!active.put[1 + k])
      partials[(1 + k) * n + k] = 1.0;
    else if (s.site.args[k].string && strings)
      outs[1 + k] = strings->value(s.texts[k]);
  s.called = true;
  s.args.assign(args.begin(), args.end());
  s.outs = outs;
  active = saved;
}

bool isSystfObj(const Obj* o) {
  return o && (o->c & 0xffff'ffffu) == kSystfTag;
}

void setAnalogHostInstance(uint32_t instance) {
  hostInstance = instance;
}

Obj* systfCurrentCall() {
  return active.site == UINT32_MAX ? nullptr : callObj(active.site);
}

Obj* systfHandle(int32_t type, Obj* ref) {
  if (!ref) return type == vpiSysTfCall ? systfCurrentCall() : nullptr;
  uint32_t site = static_cast<uint32_t>(ref->a - 1);
  const SiteState& s = sites()[site];
  if (type == vpiUserSystf) return systfOf(s) ? systfOf(s)->handle : nullptr;
  if (isCall(ref) && type == vpiScope) return nullptr;
  return failObj("VPI-REL", "vpi_handle: no relationship " + std::to_string(type) +
                                " from this analog system task or function call");
}

Obj* systfHandleByIndex(Obj* ref, int32_t index) {
  if (!isCall(ref)) return failObj("VPI-ARG", "vpi_handle_by_index: only a call's arguments are indexed here");
  uint32_t site = static_cast<uint32_t>(ref->a - 1);
  const SiteState& s = sites()[site];
  if (index == 0 && s.site.function) return ref;  // 12.32.2: argument 0 is the returned value
  if (index < 1 || static_cast<size_t>(index) > s.site.args.size())
    return failObj("VPI-INDEX", "vpi_handle_by_index: `" + s.site.name + "` has " + std::to_string(s.site.args.size()) +
                                    " arguments, not " + std::to_string(index));
  return argObj(site, index);
}

Obj* systfHandleMulti(int32_t type, Obj* a, Obj* b) {
  if (type != vpiDerivative)
    return failObj("VPI-REL", "vpi_handle_multi: no relationship " + std::to_string(type) + " of analog call objects");
  if (!isSystfObj(a) || !isSystfObj(b) || a->a != b->a || isDeriv(a) || isDeriv(b))
    return failObj(
        "VPI-DERIV",
        "vpi_handle_multi(vpiDerivative): the two handles are an output and an argument of the same call (12.22.1)");
  if (!live(a, "vpi_handle_multi")) return nullptr;
  int32_t of = outIndex(a), wrt = outIndex(b);
  if (wrt == 0)
    return failObj("VPI-DERIV",
                   "vpi_handle_multi(vpiDerivative): a partial derivative is taken with respect to an argument, not "
                   "the call (12.22.1)");
  uint32_t site = static_cast<uint32_t>(a->a - 1);
  const SiteState& s = sites()[site];
  if (of == 0 && !s.site.function)
    return failObj("VPI-DERIV", "vpi_handle_multi(vpiDerivative): a system task returns no value (12.32.2)");
  for (auto [o, w] : s.declared)
    if (o == of && w == wrt)
      return V().make(vpiDerivative, site + 1,
                      0x10000u * static_cast<uint32_t>(of) + 0x10000u * 0x100u + static_cast<uint32_t>(wrt), tag());
  return failObj("VPI-DERIV", "vpi_handle_multi(vpiDerivative): d(" +
                                  std::string(of ? "argument " + std::to_string(of) : "the returned value") +
                                  ")/d(argument " + std::to_string(wrt) + ") of `" + s.site.name +
                                  "` was not declared by its derivtf (12.22.1)");
}

bool systfIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  if (isCall(ref) && type == vpiArgument) {
    uint32_t site = static_cast<uint32_t>(ref->a - 1);
    for (size_t k = 1; k <= sites()[site].site.args.size(); ++k) out.push_back(argObj(site, static_cast<int32_t>(k)));
    return true;
  }
  return fail("VPI-REL", "vpi_iterate: no relationship " + std::to_string(type) + " from this analog call object");
}

namespace {
int32_t derivOf(const Obj* o) {
  return static_cast<int32_t>((o->b - 0x1000000u) / 0x10000u);
}
// The text of string argument k: the running or last call's, else what is known when the design is built.
const std::string& textOf(const SiteState& s, uint64_t k) {
  return s.called || active.outs ? s.texts[k - 1] : s.site.args[k - 1].constText;
}
int32_t derivWrt(const Obj* o) {
  return static_cast<int32_t>(o->b & 0xFFu);
}
}  // namespace

int32_t systfGet(int32_t prop, Obj* o) {
  uint32_t site = static_cast<uint32_t>(o->a - 1);
  const SiteState& s = sites()[site];
  if (isCall(o)) {
    switch (prop) {
      case vpiUserDefn: return 1;
      case vpiLineNo: return static_cast<int32_t>(s.site.line);
      case vpiSysFuncType: return s.site.function ? (s.site.integer ? vpiIntFunc : vpiRealFunc) : 0;
      case vpiSize: return s.site.function && s.site.integer ? 32 : 1;
      default: break;
    }
  } else if (!isDeriv(o)) {
    const AnalogSiteArg& a = s.site.args[o->b - 1];
    switch (prop) {
      case vpiSize: return a.string ? static_cast<int32_t>(8 * textOf(s, o->b).size()) : a.integer ? 32 : 1;
      case vpiLineNo: return static_cast<int32_t>(s.site.line);
      case vpiConstType:
        if (a.type == vpiConstant) return a.string ? vpiStringConst : a.integer ? vpiIntConst : vpiRealConst;
        break;
      default: break;
    }
  }
  fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of this analog call object");
  return vpiUndefined;
}

bool systfGetStr(int32_t prop, Obj* o, std::string& out) {
  uint32_t site = static_cast<uint32_t>(o->a - 1);
  const SiteState& s = sites()[site];
  if (isCall(o)) {
    if (prop == vpiName) return out = s.site.name, true;
    if (prop == vpiFile) return out = s.site.file, true;
  } else if (!isDeriv(o)) {
    const AnalogSiteArg& a = s.site.args[o->b - 1];
    if (prop == vpiName && !a.var.empty()) return out = a.var, true;
    if (prop == vpiDecompile) return out = a.text, true;
    if (prop == vpiFile) return out = s.site.file, true;
  }
  return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " of this analog call object");
}

void systfGetValue(Obj* o, p_vpi_value v) {
  // The call and its arguments read as at the running call, else as at the site's last
  // call (an argument known when the design is built reads as that before any call); a
  // derivative exists only while its call runs (12.22.1).
  uint32_t site = static_cast<uint32_t>(o->a - 1);
  const SiteState& s = sites()[site];
  bool running = active.site == site && active.outs;
  if (!isCall(o) && !isDeriv(o) && s.site.args[o->b - 1].string) {
    const AnalogSiteArg& a = s.site.args[o->b - 1];
    if (!running && !s.called && !a.constant)
      fail("VPI-VALUE", "vpi_get_value: `" + s.site.name + "` has not been called yet, so this has no value");
    else if (v->format != vpiStringVal && v->format != vpiObjTypeVal)
      fail("VPI-FORMAT", "vpi_get_value: a string argument reads as vpiStringVal");
    else
      v->format = vpiStringVal, v->value.str = V().valueBuf(running || s.called ? s.texts[o->b - 1] : a.constText);
    return;
  }
  if (isDeriv(o) && !running && !live(o, "vpi_get_value")) return;
  double x = 0.0;
  bool integer = false;
  if (isDeriv(o)) {
    size_t n = active.args.size();
    x = (*active.partials)[static_cast<size_t>(derivOf(o)) * n + static_cast<size_t>(derivWrt(o) - 1)];
  } else {
    int32_t k = outIndex(o);
    integer = k == 0 ? s.site.integer : s.site.args[static_cast<size_t>(k - 1)].integer;
    if (k > 0 && s.site.args[static_cast<size_t>(k - 1)].omitted) {
      fail("VPI-VALUE", "vpi_get_value: the argument is omitted");
      return;
    }
    if (running)
      x = (*active.outs)[static_cast<size_t>(k)];
    else if (s.called)
      x = s.outs[static_cast<size_t>(k)];
    else if (k > 0 && s.site.args[static_cast<size_t>(k - 1)].constant)
      x = s.site.args[static_cast<size_t>(k - 1)].value;
    else {
      fail("VPI-VALUE", "vpi_get_value: `" + s.site.name + "` has not been called yet, so this has no value");
      return;
    }
  }
  switch (v->format) {
    case vpiObjTypeVal:
      if (integer) {
        v->format = vpiIntVal;
        v->value.integer = static_cast<PLI_INT32>(x);
      } else {
        v->format = vpiRealVal;
        v->value.real = x;
      }
      return;
    case vpiRealVal: v->value.real = x; return;
    case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(std::llround(x)); return;
    default: fail("VPI-FORMAT", "vpi_get_value: an analog call object reads as vpiRealVal or vpiIntVal");
  }
}

Obj* systfPutValue(Obj* o, p_vpi_value v) {
  if (!live(o, "vpi_put_value")) return nullptr;
  if (!v) return failObj("VPI-ARG", "vpi_put_value: no value");
  if (!isCall(o) && !isDeriv(o) && sites()[active.site].site.args[o->b - 1].string) {
    SiteState& st = sites()[active.site];
    if (st.site.args[o->b - 1].var.empty())
      return failObj("VPI-VALUE", "vpi_put_value: argument " + std::to_string(o->b) + " of `" + st.site.name +
                                      "` is not a variable, so it takes no value");
    if (v->format != vpiStringVal || !v->value.str)
      return failObj("VPI-FORMAT", "vpi_put_value: a string argument takes vpiStringVal");
    st.texts[o->b - 1] = v->value.str;
    active.put[o->b] = true;
    return nullptr;
  }
  double x;
  if (v->format == vpiRealVal)
    x = v->value.real;
  else if (v->format == vpiIntVal)
    x = v->value.integer;
  else
    return failObj("VPI-FORMAT", "vpi_put_value: an analog call object takes vpiRealVal or vpiIntVal");
  const SiteState& s = sites()[active.site];
  size_t n = active.args.size();
  if (isDeriv(o)) {
    size_t of = static_cast<size_t>(derivOf(o)), wrt = static_cast<size_t>(derivWrt(o) - 1);
    (*active.partials)[of * n + wrt] = x;
    if (of > 0) active.put[of] = true;
    return nullptr;
  }
  int32_t k = outIndex(o);
  if (k == 0 && !s.site.function) return failObj("VPI-VALUE", "vpi_put_value: a system task call returns no value");
  if (k > 0 && s.site.function)
    return failObj("VPI-VALUE", "vpi_put_value: the arguments of a system function are its inputs (12.32.2)");
  if (k > 0 && s.site.args[static_cast<size_t>(k - 1)].var.empty())
    return failObj("VPI-VALUE", "vpi_put_value: argument " + std::to_string(k) + " of `" + s.site.name +
                                    "` is not a variable, so it takes no value");
  if (k == 0 && s.site.integer) x = std::trunc(x);
  (*active.outs)[static_cast<size_t>(k)] = x;
  active.put[static_cast<size_t>(k)] = true;
  return nullptr;
}

}  // namespace vams::vpi
