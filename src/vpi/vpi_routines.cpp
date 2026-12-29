// The C routines of the VPI (vpi_user.h; IEEE 1364-2005 clause 27, Verilog-AMS clause 12). Each clears the error
// status, checks its arguments and hands on to the state (vpi.h) or to the host of the run.
#include <cstdio>
#include <cstring>
#include <vector>

#include "vpi.h"
#include "vams/sim/fileio.h"

namespace vams::vpi {

void linkRoutines() {}

namespace {
sim::FileTable& files() {
  Vpi& v = Vpi::get();
  if (v.host() && v.host()->files()) return *v.host()->files();
  static sim::FileTable own;
  static bool init = false;
  if (!init) {
    own.vpiChannels = true;
    own.toStdout = [](std::string_view t) {
      Vpi::get().writeStdout(std::string(t));
    };
    init = true;
  }
  return own;
}

std::string vformat(const char* fmt, va_list ap) {
  va_list copy;
  va_copy(copy, ap);
  int n = std::vsnprintf(nullptr, 0, fmt, copy);
  va_end(copy);
  if (n < 0) return {};
  std::string s(static_cast<size_t>(n), '\0');
  std::vsnprintf(s.data(), s.size() + 1, fmt, ap);
  return s;
}
}  // namespace

}  // namespace vams::vpi

using vams::vpi::Obj;
using vams::vpi::Vpi;

#define VPI_ENTRY      \
  Vpi& V = Vpi::get(); \
  V.clearError()
#define VPI_EXPORT extern "C" __attribute__((visibility("default")))

// ---- callbacks and registration (27.33, 27.34, 27.9, 27.10, 27.30) -----------------------------------------
VPI_EXPORT vpiHandle vpi_register_cb(p_cb_data cb_data_p) {
  VPI_ENTRY;
  return V.registerCb(cb_data_p);
}

VPI_EXPORT PLI_INT32 vpi_remove_cb(vpiHandle cb_obj) {
  VPI_ENTRY;
  if (!V.valid(cb_obj, "vpi_remove_cb")) return 0;
  return V.removeCb(V.obj(cb_obj));
}

VPI_EXPORT void vpi_get_cb_info(vpiHandle object, p_cb_data cb_data_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_cb_info")) return;
  Obj* o = V.obj(object);
  if (o->type != vpiCallback || !cb_data_p) {
    V.error(vpiError, "VPI-ARG", "vpi_get_cb_info: the handle is not a callback, or the structure pointer is NULL");
    return;
  }
  vams::vpi::Callback* cb = V.callbackOf(o);
  if (!cb) {
    V.error(vpiError, "VPI-HANDLE", "vpi_get_cb_info: the callback is over");
    return;
  }
  *cb_data_p = cb->data;
  cb_data_p->time = cb->hasTime ? &cb->time : nullptr;
  cb_data_p->value = cb->hasValue ? &cb->value : nullptr;
}

VPI_EXPORT vpiHandle vpi_register_systf(p_vpi_systf_data systf_data_p) {
  VPI_ENTRY;
  return V.registerSystf(systf_data_p, nullptr);
}

VPI_EXPORT vpiHandle vpi_register_analog_systf(p_vpi_analog_systf_data systf_data_p) {
  VPI_ENTRY;
  if (!systf_data_p) {
    V.error(vpiError, "VPI-ARG", "vpi_register_analog_systf: the structure pointer is NULL");
    return nullptr;
  }
  return V.registerSystf(nullptr, systf_data_p);
}

VPI_EXPORT void vpi_get_systf_info(vpiHandle object, p_vpi_systf_data systf_data_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_systf_info")) return;
  Obj* o = V.obj(object);
  // A call's handle leads to its registration (27.10).
  if (o->type == vpiSysTaskCall || o->type == vpiSysFuncCall) {
    Obj* u = V.host() ? V.host()->handle(vpiUserSystf, o) : nullptr;
    if (u) o = u;
  }
  if (o->type != vpiUserSystf || o->a >= V.systfs().size() || V.systfs()[o->a].analog || !systf_data_p) {
    V.error(vpiError, "VPI-ARG",
            "vpi_get_systf_info: the handle is not a digital system task or function registration");
    return;
  }
  *systf_data_p = V.systfs()[o->a].d;
  systf_data_p->tfname = V.systfs()[o->a].name.data();  // the kept copy (the vector may have moved it)
}

VPI_EXPORT void vpi_get_analog_systf_info(vpiHandle object, p_vpi_analog_systf_data systf_data_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_analog_systf_info")) return;
  Obj* o = V.obj(object);
  if (o->type == vpiSysTaskCall || o->type == vpiSysFuncCall) {
    Obj* u = V.host() ? V.host()->handle(vpiUserSystf, o) : nullptr;
    if (u) o = u;
  }
  if (o->type != vpiUserSystf || o->a >= V.systfs().size() || !V.systfs()[o->a].analog || !systf_data_p) {
    V.error(vpiError, "VPI-ARG",
            "vpi_get_analog_systf_info: the handle is not an analog system task or function registration");
    return;
  }
  *systf_data_p = V.systfs()[o->a].ad;
  systf_data_p->tfname = V.systfs()[o->a].name.data();
}

// 26.3.5: relationships and properties of a protected object are an error, but for its type, whether
// it is protected, the size of an expression (26.6.26 c) and the arguments of a system call (26.6.19 h).
// A viewport that lets its value be read opens them (28.4.32).
static bool denied(Vpi& V, Obj* o, const char* routine) {
  if (!V.host() || !o) return false;
  const uint8_t p = V.host()->protection(o);
  if (!(p & vams::vpi::Host::kProtected) || (p & vams::vpi::Host::kViewRead)) return false;
  V.error(vpiError, "VPI-PROTECTED", std::string(routine) + ": the object is protected (IEEE 1364-2005 26.3.5)");
  return true;
}

// ---- traversal (27.11-27.21, 27.23, 27.31) ---------------------------------------------------------------
static bool needHost(Vpi& V, const char* routine) {
  if (V.host()) return true;
  V.error(vpiError, V.inStartup() ? "VPI-STARTUP" : "VPI-NODESIGN",
          std::string(routine) + ": the design does not exist yet" +
              (V.inStartup()
                   ? ": a startup routine may call only vpi_register_systf and vpi_register_cb (IEEE 1364-2005 26.2.4)"
                   : ""));
  return false;
}

VPI_EXPORT vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle) {
  VPI_ENTRY;
  if (refHandle && !V.valid(refHandle, "vpi_handle")) return nullptr;
  Obj* ref = refHandle ? V.obj(refHandle) : nullptr;
  if (ref && ref->type == vpiIterator && type == vpiUse) return ref->ref ? V.h(ref->ref) : nullptr;
  if (ref && ref->type == vpiCallback) {
    vams::vpi::Callback* cb = V.callbackOf(ref);
    if (type == vpiExpr || type == vpiParent) return cb && cb->data.obj ? cb->data.obj : nullptr;
  }
  if (!needHost(V, "vpi_handle") || denied(V, ref, "vpi_handle")) return nullptr;
  return V.h(V.host()->handle(type, ref));
}

VPI_EXPORT vpiHandle vpi_handle_by_name(PLI_BYTE8* name, vpiHandle scope) {
  VPI_ENTRY;
  if (!name) {
    V.error(vpiError, "VPI-ARG", "vpi_handle_by_name: the name is NULL");
    return nullptr;
  }
  if (scope && !V.valid(scope, "vpi_handle_by_name")) return nullptr;
  if (!needHost(V, "vpi_handle_by_name") || (scope && denied(V, V.obj(scope), "vpi_handle_by_name"))) return nullptr;
  return V.h(V.host()->handleByName(name, scope ? V.obj(scope) : nullptr));
}

VPI_EXPORT vpiHandle vpi_handle_by_index(vpiHandle object, PLI_INT32 indx) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_handle_by_index") || !needHost(V, "vpi_handle_by_index") ||
      denied(V, V.obj(object), "vpi_handle_by_index"))
    return nullptr;
  return V.h(V.host()->handleByIndex(V.obj(object), indx));
}

VPI_EXPORT vpiHandle vpi_handle_by_multi_index(vpiHandle obj, PLI_INT32 num_index, PLI_INT32* index_array) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_handle_by_multi_index") || !needHost(V, "vpi_handle_by_multi_index") ||
      denied(V, V.obj(obj), "vpi_handle_by_multi_index"))
    return nullptr;
  if (num_index < 1 || !index_array) {
    V.error(vpiError, "VPI-ARG", "vpi_handle_by_multi_index: no indices");
    return nullptr;
  }
  return V.h(V.host()->handleByMultiIndex(V.obj(obj), num_index, index_array));
}

VPI_EXPORT vpiHandle vpi_handle_multi(PLI_INT32 type, vpiHandle refHandle1, vpiHandle refHandle2, ...) {
  VPI_ENTRY;
  if (!V.valid(refHandle1, "vpi_handle_multi") || !V.valid(refHandle2, "vpi_handle_multi") ||
      !needHost(V, "vpi_handle_multi"))
    return nullptr;
  return V.h(V.host()->handleMulti(type, V.obj(refHandle1), V.obj(refHandle2)));
}

VPI_EXPORT vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle) {
  VPI_ENTRY;
  if (refHandle && !V.valid(refHandle, "vpi_iterate")) return nullptr;
  if (!needHost(V, "vpi_iterate")) return nullptr;
  std::vector<Obj*> items;
  Obj* ref = refHandle ? V.obj(refHandle) : nullptr;
  if (!(ref && type == vpiArgument && (ref->type == vpiSysTaskCall || ref->type == vpiSysFuncCall)) &&
      denied(V, ref, "vpi_iterate"))
    return nullptr;
  if (!V.host()->iterate(type, ref, items) || items.empty()) return nullptr;
  return V.h(V.makeIterator(type, ref, std::move(items)));
}

VPI_EXPORT vpiHandle vpi_scan(vpiHandle iterator) {
  VPI_ENTRY;
  if (!V.valid(iterator, "vpi_scan")) return nullptr;
  Obj* it = V.obj(iterator);
  if (it->type != vpiIterator) {
    V.error(vpiError, "VPI-ARG", "vpi_scan: the handle is not an iterator");
    return nullptr;
  }
  vams::vpi::Iteration& list = V.iteration(it);
  if (list.next < list.items.size()) return V.h(list.items[list.next++]);
  V.endIterator(it);  // 27.21: the iterator is freed when vpi_scan returns NULL
  return nullptr;
}

// ---- properties (27.6, 27.7, 27.27) -------------------------------------------------------------------
VPI_EXPORT PLI_INT32 vpi_get(PLI_INT32 property, vpiHandle object) {
  VPI_ENTRY;
  if (!object && (property == vpiTimeUnit || property == vpiTimePrecision)) {
    if (!needHost(V, "vpi_get")) return vpiUndefined;
    return V.host()->timePrecision();
  }
  if (!V.valid(object, "vpi_get")) return vpiUndefined;
  Obj* o = V.obj(object);
  if (property == vpiType) return o->type;
  if (property == vpiIsProtected)
    return V.host() ? (V.host()->protection(o) & vams::vpi::Host::kProtected)
                    : 0;  // 26.3.5: the object is declared in a clause 28 envelope's cleartext
  if (o->type == vpiIterator) {
    if (property == vpiIteratorType) return V.iteration(o).type;
    V.error(vpiError, "VPI-PROP", "vpi_get: an iterator has no property " + std::to_string(property));
    return vpiUndefined;
  }
  if (o->type == vpiUserSystf && o->a < V.systfs().size()) {
    const vams::vpi::Systf& s = V.systfs()[o->a];
    if (property == vpiSysFuncType || property == vpiFuncType) return s.isFunction() ? s.funcType() : 0;
    if (property == vpiUserDefn) return 1;
  }
  if (o->type == vpiCallback) {
    vams::vpi::Callback* cb = V.callbackOf(o);
    if (property == vpiActive) return cb && !cb->removed;
  }
  if (!needHost(V, "vpi_get")) return vpiUndefined;
  if (property != vpiSize && denied(V, o, "vpi_get")) return vpiUndefined;
  return V.host()->get(property, o);
}

VPI_EXPORT PLI_BYTE8* vpi_get_str(PLI_INT32 property, vpiHandle object) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_str")) return nullptr;
  Obj* o = V.obj(object);
  if (property == vpiType) {
    if (const char* n = vams::vpi::typeName(o->type)) return V.strBuf(n);
  }
  if (o->type == vpiIterator) {
    V.error(vpiError, "VPI-PROP", "vpi_get_str: an iterator has no string property " + std::to_string(property));
    return nullptr;
  }
  if (o->type == vpiUserSystf && o->a < V.systfs().size() && property == vpiName)
    return V.strBuf(V.systfs()[o->a].name);
  if (!needHost(V, "vpi_get_str") || denied(V, o, "vpi_get_str")) return nullptr;
  std::string s;
  // 26.3.2: a type property as a string is the name of its constant.
  if (property == vpiNetType || property == vpiResolvedNetType || property == vpiOpType || property == vpiPrimType ||
      property == vpiTchkType) {
    const int32_t v = V.host()->get(property, o);
    if (V.hasError()) return nullptr;
    const char* n = vams::vpi::typeConstantName(property, v);
    return n ? V.strBuf(n) : nullptr;
  }
  if (!V.host()->getStr(property, o, s)) return nullptr;
  return V.strBuf(std::move(s));
}

VPI_EXPORT double vpi_get_real(PLI_INT32 property, vpiHandle object) {
  VPI_ENTRY;
  if (object && !V.valid(object, "vpi_get_real")) return vpiUndefined;
  if (!needHost(V, "vpi_get_real")) return vpiUndefined;
  return V.host()->getReal(property, object ? V.obj(object) : nullptr);
}

// ---- values, delays, time (27.14, 27.32, 27.8, 27.31, 27.16) -------------------------------------------------
VPI_EXPORT void vpi_get_value(vpiHandle expr, p_vpi_value value_p) {
  VPI_ENTRY;
  if (!V.valid(expr, "vpi_get_value")) return;
  if (!value_p) {
    V.error(vpiError, "VPI-ARG", "vpi_get_value: the s_vpi_value pointer is NULL");
    return;
  }
  if (!needHost(V, "vpi_get_value")) return;
  if (uint8_t p = V.host()->protection(V.obj(expr));
      (p & vams::vpi::Host::kProtected) && !(p & vams::vpi::Host::kViewRead)) {
    V.error(vpiError, "VPI-PROTECTED",
            "vpi_get_value: the object is protected (IEEE 1364-2005 clause 28) and no viewport of its envelope gives "
            "read access (28.4.32)");
    return;
  }
  V.host()->getValue(V.obj(expr), value_p);
}

VPI_EXPORT vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_put_value") || !needHost(V, "vpi_put_value")) return nullptr;
  if (uint8_t p = V.host()->protection(V.obj(object));
      (p & vams::vpi::Host::kProtected) && !(p & vams::vpi::Host::kViewWrite)) {
    V.error(vpiError, "VPI-PROTECTED",
            "vpi_put_value: the object is protected (IEEE 1364-2005 clause 28) and no viewport of its envelope gives "
            "write access (28.4.32)");
    return nullptr;
  }
  return V.h(V.host()->putValue(V.obj(object), value_p, time_p, flags));
}

VPI_EXPORT void vpi_get_analog_value(vpiHandle object, p_vpi_analog_value value_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_analog_value")) return;
  if (!value_p) {
    V.error(vpiError, "VPI-ARG", "vpi_get_analog_value: the s_vpi_analog_value pointer is NULL");
    return;
  }
  if (!needHost(V, "vpi_get_analog_value")) return;
  V.host()->getAnalogValue(V.obj(object), value_p);
}

VPI_EXPORT void vpi_get_delays(vpiHandle object, p_vpi_delay delay_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_get_delays") || !needHost(V, "vpi_get_delays")) return;
  if (!delay_p || !delay_p->da) {
    V.error(vpiError, "VPI-ARG", "vpi_get_delays: the s_vpi_delay pointer or its da array is NULL");
    return;
  }
  V.host()->getDelays(V.obj(object), delay_p);
}

VPI_EXPORT void vpi_put_delays(vpiHandle object, p_vpi_delay delay_p) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_put_delays") || !needHost(V, "vpi_put_delays")) return;
  if (!delay_p || !delay_p->da) {
    V.error(vpiError, "VPI-ARG", "vpi_put_delays: the s_vpi_delay pointer or its da array is NULL");
    return;
  }
  V.host()->putDelays(V.obj(object), delay_p);
}

VPI_EXPORT void vpi_get_time(vpiHandle object, p_vpi_time time_p) {
  VPI_ENTRY;
  if (!time_p) {
    V.error(vpiError, "VPI-ARG", "vpi_get_time: the s_vpi_time pointer is NULL");
    return;
  }
  if (object && !V.valid(object, "vpi_get_time")) return;
  if (time_p->type != vpiSimTime && time_p->type != vpiScaledRealTime && time_p->type != vpiAnalogTime) {
    V.error(vpiError, "VPI-ARG",
            "vpi_get_time: the time type " + std::to_string(time_p->type) +
                " is not vpiSimTime, vpiScaledRealTime or vpiAnalogTime");
    return;
  }
  if (!needHost(V, "vpi_get_time")) return;
  V.host()->getTime(object ? V.obj(object) : nullptr, time_p);
}

VPI_EXPORT double vpi_get_analog_time(void) {
  VPI_ENTRY;
  return V.host() ? V.host()->analogTime() : 0.0;
}
VPI_EXPORT double vpi_get_analog_delta(void) {
  VPI_ENTRY;
  return V.host() ? V.host()->analogDelta() : 0.0;
}
VPI_EXPORT double vpi_get_analog_freq(void) {
  VPI_ENTRY;
  return V.host() ? V.host()->analogFreq() : 0.0;
}

// ---- files and printing (27.22-27.26, 27.28) ---------------------------------------------------------------
VPI_EXPORT PLI_UINT32 vpi_mcd_open(PLI_BYTE8* fileName) {
  VPI_ENTRY;
  if (!fileName || !*fileName) {
    V.error(vpiError, "VPI-ARG", "vpi_mcd_open: no file name");
    return 0;
  }
  vams::sim::FileTable& f = vams::vpi::files();
  if (uint32_t m = f.findMcd(fileName)) return m;
  uint32_t m = f.openMcd(fileName);
  if (!m) V.error(vpiError, "VPI-FILE", std::string("vpi_mcd_open: cannot open `") + fileName + "`");
  return m;
}

VPI_EXPORT PLI_UINT32 vpi_mcd_close(PLI_UINT32 mcd) {
  VPI_ENTRY;
  uint32_t left = vams::vpi::files().closeMcd(mcd);
  if (left) V.error(vpiError, "VPI-FILE", "vpi_mcd_close: some channels are not open or cannot be closed");
  return left;
}

VPI_EXPORT PLI_BYTE8* vpi_mcd_name(PLI_UINT32 cd) {
  VPI_ENTRY;
  std::string n;
  if (!vams::vpi::files().name(cd, n)) {
    V.error(vpiError, "VPI-FILE", "vpi_mcd_name: " + std::to_string(cd) + " is not one open channel");
    return nullptr;
  }
  return V.mcdNameBuf(std::move(n));
}

VPI_EXPORT PLI_INT32 vpi_mcd_vprintf(PLI_UINT32 mcd, PLI_BYTE8* format, va_list ap) {
  VPI_ENTRY;
  if (!format) {
    V.error(vpiError, "VPI-ARG", "vpi_mcd_printf: the format is NULL");
    return EOF;
  }
  std::string s = vams::vpi::vformat(format, ap);
  if (mcd & vams::sim::FileTable::kFdBit) {  // a file descriptor is not an mcd: nothing is written (27.27)
    V.error(vpiError, "VPI-FILE", "vpi_mcd_printf: a file descriptor is not a multichannel descriptor");
    return EOF;
  }
  // 27.27 / Verilog-AMS 12.27: every channel the mcd names must be open.
  for (uint32_t bit = 0; bit < 31; ++bit) {
    std::string name;
    if ((mcd & (1u << bit)) && !vams::vpi::files().name(1u << bit, name)) {
      V.error(vpiError, "VPI-FILE", "vpi_mcd_printf: channel " + std::to_string(bit + 1) + " of the mcd is not open");
      return EOF;
    }
  }
  vams::vpi::files().write(mcd, s);
  return static_cast<PLI_INT32>(s.size());
}

VPI_EXPORT PLI_INT32 vpi_mcd_printf(PLI_UINT32 mcd, PLI_BYTE8* format, ...) {
  va_list ap;
  va_start(ap, format);
  PLI_INT32 n = vpi_mcd_vprintf(mcd, format, ap);
  va_end(ap);
  return n;
}

VPI_EXPORT PLI_INT32 vpi_vprintf(PLI_BYTE8* format, va_list ap) {
  VPI_ENTRY;
  if (!format) {
    V.error(vpiError, "VPI-ARG", "vpi_printf: the format is NULL");
    return EOF;
  }
  std::string s = vams::vpi::vformat(format, ap);
  // Verilog-AMS 12.28: to the standard output and the product's log file (mcd 4).
  vams::vpi::files().write(vams::vpi::files().vpiChannels ? 1 | 4 : 1, s);
  return static_cast<PLI_INT32>(s.size());
}

VPI_EXPORT PLI_INT32 vpi_printf(const PLI_BYTE8* format, ...) {
  va_list ap;
  va_start(ap, format);
  PLI_INT32 n = vpi_vprintf(const_cast<PLI_BYTE8*>(format), ap);
  va_end(ap);
  return n;
}

VPI_EXPORT PLI_INT32 vpi_flush(void) {
  VPI_ENTRY;
  std::fflush(stdout);
  vams::vpi::files().flush(0);
  return 0;
}

VPI_EXPORT PLI_INT32 vpi_mcd_flush(PLI_UINT32 mcd) {
  VPI_ENTRY;
  vams::sim::FileTable& f = vams::vpi::files();
  // Every channel named must be open (27.23).
  for (uint32_t bit = 0; bit < 31; ++bit) {
    uint32_t m = 1u << bit;
    std::string ignored;
    if ((mcd & m) && !f.name(m, ignored)) {
      V.error(vpiError, "VPI-FILE", "vpi_mcd_flush: channel " + std::to_string(m) + " is not open");
      return 1;
    }
  }
  if (mcd & vams::sim::FileTable::kFdBit) {
    V.error(vpiError, "VPI-FILE", "vpi_mcd_flush: a file descriptor is not a multichannel descriptor");
    return 1;
  }
  if (mcd & 1u) std::fflush(stdout);
  f.flush(mcd);
  return 0;
}

// ---- utilities (27.5, 27.13, 27.15, 27.17, 27.29, 27.36) -------------------------------------------------
VPI_EXPORT PLI_INT32 vpi_compare_objects(vpiHandle object1, vpiHandle object2) {
  VPI_ENTRY;
  if (!V.valid(object1, "vpi_compare_objects") || !V.valid(object2, "vpi_compare_objects")) return 0;
  Obj* a = V.obj(object1);
  Obj* b = V.obj(object2);
  if (a == b) return 1;
  if (a->type == vpiIterator || b->type == vpiIterator) return 0;
  if (a->type == vpiCallback || a->type == vpiUserSystf) return a->type == b->type && a->a == b->a && a->b == b->b;
  if (a->frame != b->frame) return 0;  // the same variable of two activations
  return V.host() ? V.host()->compare(a, b) : (a->type == b->type && a->a == b->a && a->b == b->b && a->c == b->c);
}

VPI_EXPORT PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p) {
  Vpi& V = Vpi::get();  // no reset: 27.4
  if (!V.err_.level) return 0;
  if (error_info_p) *error_info_p = V.err_;
  return V.err_.level;
}

VPI_EXPORT PLI_INT32 vpi_free_object(vpiHandle object) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_free_object")) return 0;
  Obj* o = V.obj(object);
  if (o->type == vpiCallback) {
    // 27.12: a callback handle is freed, the callback stays registered.
    return 1;
  }
  if (o->type == vpiIterator) V.endIterator(o);
  if (o->type == vpiFrame && V.host())
    V.host()->release(o), o->freed = true;  // 26.6.20: a frame's handle keeps its activation until it is freed
  return 1;
}

VPI_EXPORT PLI_INT32 vpi_release_handle(vpiHandle object) {
  return vpi_free_object(object);
}

VPI_EXPORT PLI_INT32 vpi_get_vlog_info(p_vpi_vlog_info vlog_info_p) {
  VPI_ENTRY;
  if (!vlog_info_p) {
    V.error(vpiError, "VPI-ARG", "vpi_get_vlog_info: the structure pointer is NULL");
    return 0;
  }
  static std::vector<std::string> keep;
  static std::vector<char*> ptrs;
  keep = V.argv;
  ptrs.clear();
  for (std::string& s : keep) ptrs.push_back(s.data());
  ptrs.push_back(nullptr);
  vlog_info_p->argc = static_cast<PLI_INT32>(keep.size());
  vlog_info_p->argv = ptrs.data();
  vlog_info_p->product = const_cast<PLI_BYTE8*>("vamsc");
  vlog_info_p->version = const_cast<PLI_BYTE8*>("0.1");
  return 1;
}

VPI_EXPORT PLI_INT32 vpi_put_data(PLI_INT32 id, PLI_BYTE8* dataLoc, PLI_INT32 numOfBytes) {
  VPI_ENTRY;
  if (!V.inSave) {  // 27.29: from a cbStartOfSave or cbEndOfSave callback only; this simulator does not save
    V.error(vpiError, "VPI-SAVE", "vpi_put_data: only a save callback can save data, and this simulator does not save");
    return 0;
  }
  if (id <= 0 || !dataLoc || numOfBytes <= 0) {
    V.error(vpiError, "VPI-ARG", "vpi_put_data: needs an id above 0, a buffer and a size");
    return 0;
  }
  if (V.saved.size() < static_cast<size_t>(id)) V.saved.resize(id);
  std::vector<char>& d = V.saved[id - 1];
  d.insert(d.end(), dataLoc, dataLoc + numOfBytes);
  return numOfBytes;
}

VPI_EXPORT PLI_INT32 vpi_get_data(PLI_INT32 id, PLI_BYTE8* dataLoc, PLI_INT32 numOfBytes) {
  VPI_ENTRY;
  if (!V.inRestart) {  // 27.8: from a restart callback only; this simulator does not restart
    V.error(vpiError, "VPI-SAVE",
            "vpi_get_data: only a restart callback can read saved data, and this simulator does not restart");
    return 0;
  }
  if (id <= 0 || static_cast<size_t>(id) > V.saved.size() || !dataLoc || numOfBytes <= 0) {
    V.error(vpiError, "VPI-ARG", "vpi_get_data: no data saved under this id");
    return 0;
  }
  std::vector<char>& d = V.saved[id - 1];
  size_t n = std::min<size_t>(d.size(), static_cast<size_t>(numOfBytes));
  std::memcpy(dataLoc, d.data(), n);
  d.erase(d.begin(), d.begin() + static_cast<std::ptrdiff_t>(n));
  return static_cast<PLI_INT32>(n);
}

static bool isCall(Obj* o) {
  return o->type == vpiSysTaskCall || o->type == vpiSysFuncCall;
}

VPI_EXPORT void* vpi_get_userdata(vpiHandle obj) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_get_userdata")) return nullptr;
  if (!isCall(V.obj(obj))) {  // 27.13: the user data of a system task or function call
    V.error(vpiError, "VPI-ARG", "vpi_get_userdata: the handle is not a system task or function call");
    return nullptr;
  }
  auto it = V.userdata.find(V.obj(obj));
  return it == V.userdata.end() ? nullptr : it->second;
}

VPI_EXPORT PLI_INT32 vpi_put_userdata(vpiHandle obj, void* userdata) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_put_userdata")) return 0;
  if (!isCall(V.obj(obj))) {  // 27.31
    V.error(vpiError, "VPI-ARG", "vpi_put_userdata: the handle is not a system task or function call");
    return 0;
  }
  V.userdata[V.obj(obj)] = userdata;
  return 1;
}

VPI_EXPORT PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  VPI_ENTRY;
  if (!needHost(V, "vpi_control")) return 0;
  va_list ap;
  va_start(ap, operation);
  PLI_INT32 r = V.host()->control(operation, ap);
  va_end(ap);
  return r;
}

// Verilog-AMS 12.36 names the routine vpi_sim_control; it is IEEE 1364-2005's vpi_control.
VPI_EXPORT PLI_INT32 vpi_sim_control(PLI_INT32 operation, ...) {
  VPI_ENTRY;
  if (!needHost(V, "vpi_sim_control")) return 0;
  va_list ap;
  va_start(ap, operation);
  PLI_INT32 r = V.host()->control(operation, ap);
  va_end(ap);
  return r;
}
