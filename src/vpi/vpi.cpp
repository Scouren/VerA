// The state of the VPI that its routines share (vpi.h): the applications, handles, errors, callbacks, system tasks.
#include "vpi.h"

#include <dlfcn.h>

#include <algorithm>
#include <bit>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <cstring>
#include <sstream>
#include <utility>

#include "vams/sim/fileio.h"
#include "vams/source/file_table.h"

namespace vams::vpi {

// ---- Host: what a host leaves out is an error, never a crash ---------------------------------------------
namespace {
Obj* unsupportedObj(const char* what) {
  Vpi::get().error(vpiError, "VPI-UNSUPPORTED", std::string(what) + " is not available in this run");
  return nullptr;
}
}  // namespace
Obj* Host::handle(int32_t, Obj*) {
  return unsupportedObj("vpi_handle");
}
Obj* Host::handleByName(const std::string&, Obj*) {
  return unsupportedObj("vpi_handle_by_name");
}
Obj* Host::handleByIndex(Obj*, int32_t) {
  return unsupportedObj("vpi_handle_by_index");
}
Obj* Host::handleByMultiIndex(Obj*, int32_t, const int32_t*) {
  return unsupportedObj("vpi_handle_by_multi_index");
}
Obj* Host::handleMulti(int32_t, Obj*, Obj*) {
  return unsupportedObj("vpi_handle_multi");
}
bool Host::iterate(int32_t, Obj*, std::vector<Obj*>&) {
  unsupportedObj("vpi_iterate");
  return false;
}
int32_t Host::get(int32_t, Obj*) {
  unsupportedObj("vpi_get");
  return vpiUndefined;
}
bool Host::getStr(int32_t, Obj*, std::string&) {
  unsupportedObj("vpi_get_str");
  return false;
}
double Host::getReal(int32_t, Obj*) {
  unsupportedObj("vpi_get_real");
  return vpiUndefined;
}
void Host::getValue(Obj*, p_vpi_value) {
  unsupportedObj("vpi_get_value");
}
Obj* Host::putValue(Obj*, p_vpi_value, p_vpi_time, int32_t) {
  return unsupportedObj("vpi_put_value");
}
void Host::getDelays(Obj*, p_vpi_delay) {
  unsupportedObj("vpi_get_delays");
}
void Host::putDelays(Obj*, p_vpi_delay) {
  unsupportedObj("vpi_put_delays");
}
void Host::getTime(Obj*, p_vpi_time t) {
  t->high = t->low = 0;
  t->real = 0.0;
}
void Host::getAnalogValue(Obj*, p_vpi_analog_value) {
  unsupportedObj("vpi_get_analog_value");
}
bool Host::addCallback(Callback&) {
  unsupportedObj("this callback reason");
  return false;
}
int32_t Host::control(int32_t, va_list) {
  unsupportedObj("vpi_control");
  return 0;
}

bool fail(const std::string& code, const std::string& message) {
  Vpi::get().error(vpiError, code, message);
  return false;
}
Obj* failObj(const std::string& code, const std::string& message) {
  fail(code, message);
  return nullptr;
}

// ---- the state -----------------------------------------------------------------------------------------
Vpi& Vpi::get() {
  static Vpi v;
  return v;
}

bool Vpi::load(const std::vector<std::string>& paths, std::string& err) {
  std::vector<void (**)()> tables;
  for (const std::string& p : paths) {
    std::string path = p.find('/') == std::string::npos ? "./" + p : p;
    void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
      err += argv[0] + ": --vpi=" + p + ": cannot load it: " + dlerror() + "\n";
      return false;
    }
    auto table = reinterpret_cast<void (**)()>(dlsym(lib, "vlog_startup_routines"));
    if (!table) {
      err += argv[0] + ": --vpi=" + p + ": it has no `vlog_startup_routines` array (IEEE 1364-2005 26.2.4)\n";
      return false;
    }
    tables.push_back(table);
  }
  linkRoutines();
  loaded_ = true;
  startup_ = true;
  for (auto table : tables)
    for (size_t i = 0; table[i]; ++i) table[i]();
  std::fflush(stdout);
  return true;
}

bool Vpi::declare(const std::string& path, std::string& err) {
  auto text = readSource(path);
  auto fail = [&](const std::string& why) {
    err += argv[0] + ": --vpi-systf=" + path + ": " + why + "\n";
    return false;
  };
  if (!text) return fail(text.error());
  loaded_ = startup_ = true;
  std::istringstream lines(*text);
  for (std::string line; std::getline(lines, line);) {
    std::istringstream words(line);
    std::string name, type;
    int32_t width = 32;
    if (!(words >> name) || name[0] == '#') continue;
    static constexpr std::pair<std::string_view, int32_t> kTypes[] = {
        {"task", 0},           {"int", vpiIntFunc},     {"real", vpiRealFunc},
        {"time", vpiTimeFunc}, {"sized", vpiSizedFunc}, {"sizedsigned", vpiSizedSignedFunc}};
    words >> type;
    auto t = std::ranges::find(kTypes, type, &std::pair<std::string_view, int32_t>::first);
    if (t == std::end(kTypes) || (type.starts_with("sized") && (!(words >> width) || width < 1)))
      return fail("`" + line + "`: a line is `$name task|int|real|time`, or `$name sized|sizedsigned <width>`");
    s_vpi_systf_data d{};
    d.type = type == "task" ? vpiSysTask : vpiSysFunc;
    d.sysfunctype = t->second;
    d.tfname = name.data();
    if (!registerSystf(&d, nullptr)) return fail(errMessage_);
    systfs_.back().width = width;
  }
  return true;
}

void Vpi::writeStdout(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
}

// ---- the objects ------------------------------------------------------------------------------------------
Obj* ObjTable::add() {
  if (blocks_.empty() || blocks_.back().used == blocks_.back().size) {
    const size_t size = blocks_.empty() ? 1024 : blocks_.back().size * 2;
    blocks_.push_back({std::make_unique<Obj[]>(size), 0, size});
  }
  Block& b = blocks_.back();
  return &b.objs[b.used++];
}

bool ObjTable::holds(const Obj* o) const {
  const auto at = reinterpret_cast<uintptr_t>(o);
  return std::ranges::any_of(blocks_, [&](const Block& b) {
    const auto first = reinterpret_cast<uintptr_t>(b.objs.get());
    return at >= first && at < first + b.used * sizeof(Obj) && (at - first) % sizeof(Obj) == 0;
  });
}

Obj* ObjTable::intern(const Obj& like, bool& made) {
  auto hash = [](const Obj& o) {
    uint64_t h = static_cast<uint32_t>(o.type);
    for (uint64_t v : {o.a, o.b, o.c, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(o.owner)),
                       static_cast<uint64_t>(reinterpret_cast<uintptr_t>(o.frame))})
      h = (std::rotl(h, 23) ^ v) * 0x9E3779B97F4A7C15u;
    return h ^ h >> 32;
  };
  auto place = [&](const Obj& o) {  // its slot, or the free one where it goes
    size_t i = hash(o) & (slots_.size() - 1);
    for (; slots_[i]; i = (i + 1) & (slots_.size() - 1)) {
      const Obj& p = *slots_[i];
      if (!p.freed && p.type == o.type && p.a == o.a && p.b == o.b && p.c == o.c && p.owner == o.owner &&
          p.frame == o.frame)
        break;
    }
    return i;
  };
  if (interned_ * 2 >= slots_.size()) {
    const std::vector<Obj*> old = std::exchange(slots_, std::vector<Obj*>(std::max<size_t>(1024, slots_.size() * 2)));
    interned_ = 0;
    for (Obj* o : old)
      if (o && !o->freed) slots_[place(*o)] = o, ++interned_;
  }
  Obj*& slot = slots_[place(like)];
  made = !slot;
  if (made) *(slot = add()) = like, ++interned_;
  return slot;
}

Obj* Vpi::make(int32_t type, uint64_t a, uint64_t b, uint64_t c) {
  Obj like;
  like.type = type, like.a = a, like.b = b, like.c = c, like.owner = maker;
  bool made = false;
  return objs_.intern(like, made);
}

Obj* Vpi::makeIn(Obj* frame, Obj* object) {
  Obj like = *object;
  like.frame = frame;
  bool made = false;
  Obj* o = objs_.intern(like, made);
  if (made) o->ref = object;
  return o;
}

Obj* Vpi::makeIterator(int32_t type, Obj* ref, std::vector<Obj*> items) {
  Obj* it;
  if (idleIterators_.size() > kIdle) {
    it = idleIterators_.front();
    idleIterators_.pop_front();
    it->freed = false;
  } else {
    it = objs_.add();
    it->type = vpiIterator;
    it->a = iterations_.size();
    iterations_.emplace_back();
  }
  it->ref = ref;
  iterations_[it->a] = Iteration{std::move(items), 0, type};
  return it;
}

void Vpi::endIterator(Obj* it) {
  it->freed = true;
  iterations_[it->a] = Iteration{};
  idleIterators_.push_back(it);
}

void Vpi::error(int32_t level, const std::string& code, const std::string& message) {
  errCode_ = code;
  errMessage_ = message;
  err_ = s_vpi_error_info{};
  err_.state = vpiPLI;  // an error in a VPI routine call
  err_.level = level;
  err_.message = errMessage_.data();
  err_.code = errCode_.data();
  err_.product = const_cast<PLI_BYTE8*>("VerA");
  err_.file = nullptr;
  err_.line = 0;
  if (level >= vpiError) {
    // cbPLIError: an error in a VPI routine call (27.33 Table 27-9).
    static bool inside = false;
    if (!inside) {
      inside = true;
      s_vpi_error_info keep = err_;
      std::string m = errMessage_, c = errCode_;
      fireReason(cbPLIError);
      errMessage_ = m, errCode_ = c;
      err_ = keep;
      err_.message = errMessage_.data();
      err_.code = errCode_.data();
      inside = false;
    }
  }
}

int Vpi::runError(int32_t level, const std::string& code, const std::string& message, const std::string& file,
                  int32_t line) {
  errCode_ = code;
  errMessage_ = message;
  errFile_ = file;
  err_ = s_vpi_error_info{};
  err_.state = vpiRun;
  err_.level = level;
  err_.message = errMessage_.data();
  err_.code = errCode_.data();
  err_.product = const_cast<PLI_BYTE8*>("VerA");
  err_.file = errFile_.empty() ? nullptr : errFile_.data();
  err_.line = line;
  return level >= vpiError ? fireReason(cbError) : 0;
}

void Vpi::clearError() {
  err_ = s_vpi_error_info{};
}

int Vpi::fireReason(int32_t reason) {
  if (composite_ && (reason == cbEndOfCompile || reason == cbStartOfSimulation || reason == cbEndOfSimulation) &&
      !fired_.insert(reason).second)
    return 0;  // a mixed-signal run: each half reports these; the first is the run's
  int n = 0;
  eachCallback([&](Callback& cb) {
    if (cb.data.reason != reason) return;
    fire(cb, nullptr, nullptr, nullptr);
    ++n;
  });
  return n;
}

bool Vpi::fireUnresolved(std::string name) {
  bool any = false;
  eachCallback([&](Callback& cb) {
    if (cb.data.reason != cbUnresolvedSystf) return;
    PLI_BYTE8* mine = cb.data.user_data;
    cb.data.user_data = name.data();  // 27.33.3: the name of the task or function
    fire(cb, nullptr, nullptr, nullptr);
    cb.data.user_data = mine;
    any = true;
  });
  return any;
}

PLI_INT32 Vpi::fire(Callback& cb, Obj* obj, const s_vpi_time* time, const s_vpi_value* value, int32_t index) {
  if (cb.removed || !cb.data.cb_rtn) return 0;
  s_cb_data d = cb.data;
  s_vpi_time t{};
  s_vpi_value v{};
  d.obj = obj ? h(obj) : cb.data.obj;
  d.time = nullptr;
  d.value = nullptr;
  if (time) {
    t = *time;
    d.time = &t;
  }
  if (value) {
    v = *value;
    d.value = &v;
  }
  d.index =
      cb.data.reason == cbValueChange || index ? index : cb.data.index;  // other reasons give back the registered index
  std::fflush(stdout);
  ++cb.running;
  PLI_INT32 r = d.cb_rtn(&d);
  --cb.running;
  std::fflush(stdout);
  return r;
}

bool Vpi::silent(bool elaborated) const {
  return !endRequested && std::ranges::all_of(cbs_, [&](const std::unique_ptr<Callback>& cb) {
    return cb->removed || (elaborated && (cb->data.reason == cbEndOfCompile || cb->data.reason == cbUnresolvedSystf));
  });
}

const Systf* Vpi::findSystf(const std::string& name, bool analog) const {
  for (const Systf& s : systfs_)
    if (s.analog == analog && s.name == name) return &s;
  return nullptr;
}

char* Vpi::strBuf(std::string s) {
  if (strBuf_.capacity() < 1024) strBuf_.reserve(1024);  // one address for most results
  strBuf_.assign(s);                                     // in place: an earlier result reads the new string (27.12)
  return strBuf_.data();
}
char* Vpi::valueBuf(std::string s) {
  if (valueStr_.capacity() < 1024) valueStr_.reserve(1024);  // one address for most results
  valueStr_.assign(s);
  return valueStr_.data();
}
char* Vpi::analogBuf(std::string s, int which) {
  if (analogStr_[which & 1].capacity() < 1024) analogStr_[which & 1].reserve(1024);  // one address for most results
  analogStr_[which & 1].assign(s);
  return analogStr_[which & 1].data();
}
char* Vpi::mcdNameBuf(std::string s) {
  if (mcdName_.capacity() < 1024) mcdName_.reserve(1024);  // one address for most results
  mcdName_.assign(s);
  return mcdName_.data();
}
void* Vpi::valueMem(size_t bytes) {
  valueMem_.assign(bytes / 8 + 1, 0);
  return valueMem_.data();
}
void* Vpi::cbValueMem(size_t bytes) {
  cbValueMem_.assign(bytes / 8 + 1, 0);
  return cbValueMem_.data();
}

bool Vpi::valid(vpiHandle hd, const char* routine) {
  Obj* o = obj(hd);
  // Only a pointer this VPI gave out is read: anything else is not a handle at all.
  if (!hd || !objs_.holds(o)) {
    error(vpiError, "VPI-HANDLE",
          std::string(routine) + ": the handle is " + (hd ? "not a handle this simulator gave out" : "NULL"));
    return false;
  }
  if (o->freed) {
    error(vpiError, "VPI-HANDLE",
          std::string(routine) + ": the handle is " +
              (o->type == vpiCallback ? "not a live callback (it was removed)" : "not a live handle (it was freed)"));
    return false;
  }
  return true;
}

// cbSignal (27.33.3): the handler only notes the signal; the callbacks run at the next safe
// point, between two events or at the start of a time step (runSignals).
namespace {
volatile std::sig_atomic_t signalSeen[65];
}
volatile std::sig_atomic_t anySignal = 0;
bool Vpi::catchSignal(int32_t sig) {
  if (sig <= 0 || sig >= 65) return false;
  struct sigaction sa {};
  sa.sa_handler = [](int s) {
    signalSeen[s] = 1;
    anySignal = 1;
  };
  return sigaction(sig, &sa, nullptr) == 0;
}
void Vpi::runSignals() {
  anySignal = 0;
  for (int sig = 1; sig < 65; ++sig) {
    if (!signalSeen[sig]) continue;
    signalSeen[sig] = 0;
    eachCallback([&](Callback& cb) {
      if (cb.data.reason == cbSignal && cb.data.index == sig) fire(cb, nullptr, nullptr, nullptr, sig);
    });
  }
}

bool isTimeReason(int32_t r) {
  return r == cbAtStartOfSimTime || r == cbReadWriteSynch || r == cbReadOnlySynch || r == cbNextSimTime ||
         r == cbAfterDelay || r == cbNBASynch || r == cbAtEndOfSimTime;
}

bool isActionReason(int32_t r) {
  return r == cbEndOfCompile || r == cbStartOfSimulation || r == cbEndOfSimulation || r == cbError ||
         r == cbTchkViolation || r == cbStartOfSave || r == cbEndOfSave || r == cbStartOfRestart ||
         r == cbEndOfRestart || r == cbStartOfReset || r == cbEndOfReset || r == cbEnterInteractive ||
         r == cbExitInteractive || r == cbInteractiveScopeChange || r == cbUnresolvedSystf || r == cbPLIError ||
         r == cbSignal;
}

vpiHandle Vpi::registerCb(p_cb_data d) {
  if (!d) {
    error(vpiError, "VPI-ARG", "vpi_register_cb: the s_cb_data pointer is NULL");
    return nullptr;
  }
  if (!d->cb_rtn) {
    error(vpiError, "VPI-ARG", "vpi_register_cb: cb_rtn is NULL");
    return nullptr;
  }
  int32_t r = d->reason;
  const bool simple = isActionReason(r) && r != cbTchkViolation;  // no host has to know of it
  if (startup_ && !simple) {
    // 26.2.4: while the startup routines run, the design does not exist yet.
    error(vpiError, "VPI-STARTUP",
          "vpi_register_cb: only callbacks of simulator actions can be registered from a startup routine (IEEE "
          "1364-2005 26.2.4)");
    return nullptr;
  }
  if (!isActionReason(r) && !isTimeReason(r) && r != cbValueChange && r != cbStmt && r != cbForce && r != cbRelease &&
      r != cbAssign && r != cbDeassign && r != cbDisable && !(r >= acbInitialStep && r <= acbAcceptedPoint)) {
    error(vpiError, "VPI-REASON", "vpi_register_cb: " + std::to_string(r) + " is not a callback reason");
    return nullptr;
  }
  if (r == cbSignal && !catchSignal(d->index)) {
    error(vpiError, "VPI-ARG",
          "vpi_register_cb: signal " + std::to_string(d->index) +
              " (the index field) cannot be caught (IEEE 1364-2005 27.33.3)");
    return nullptr;
  }
  if (!simple && d->obj && !valid(d->obj, "vpi_register_cb")) return nullptr;
  uint32_t id = static_cast<uint32_t>(cbs_.size());
  if (idleCallbacks_.size() > kIdle && cbs_[idleCallbacks_.front()]->running == 0) {
    id = idleCallbacks_.front();
    idleCallbacks_.pop_front();
  } else {
    cbs_.push_back(std::make_unique<Callback>());
  }
  Callback& cb = *cbs_[id];
  cb = Callback{};
  cb.data = *d;
  if (d->time) cb.time = *d->time, cb.hasTime = true;
  if (d->value) cb.value = *d->value, cb.hasValue = true;
  cb.id = id;
  cb.handle = objs_.add();
  cb.handle->type = vpiCallback;
  cb.handle->a = id;
  if (!simple && (!host_ || !host_->addCallback(cb))) {
    if (!host_ && !hasError()) error(vpiError, "VPI-REASON", "vpi_register_cb: this reason needs a running design");
    cb.handle->freed = true;
    retire(cb);
    return nullptr;
  }
  return h(cb.handle);
}

void Vpi::retire(Callback& cb) {
  cb.removed = true;
  idleCallbacks_.push_back(cb.id);
}

Callback* Vpi::callbackOf(const Obj* handle) {
  Callback* cb = callback(static_cast<uint32_t>(handle->a));
  return cb && cb->handle == handle ? cb : nullptr;
}

int32_t Vpi::removeCb(Obj* o) {
  if (o->type != vpiCallback) {
    error(vpiError, "VPI-ARG", "vpi_remove_cb: the handle is not a callback");
    return 0;
  }
  Callback* cb = callbackOf(o);
  if (!cb || cb->removed) {
    error(vpiError, "VPI-HANDLE", "vpi_remove_cb: the callback was removed already");
    return 0;
  }
  cb->removed = true;
  if (host_ && host_->removeCallback(*cb)) retire(*cb);
  o->freed = true;
  return 1;
}

vpiHandle Vpi::registerSystf(const s_vpi_systf_data* d, const s_vpi_analog_systf_data* ad) {
  const char* routine = ad ? "vpi_register_analog_systf" : "vpi_register_systf";
  if (!d && !ad) {
    error(vpiError, "VPI-ARG", std::string(routine) + ": the structure pointer is NULL");
    return nullptr;
  }
  Systf s;
  s.analog = ad != nullptr;
  if (d) s.d = *d;
  if (ad) s.ad = *ad;
  const char* name = ad ? ad->tfname : d->tfname;
  int32_t type = ad ? ad->type : d->type;
  if (!name || name[0] != '$' || !name[1]) {
    error(vpiError, "VPI-SYSTF",
          std::string(routine) + ": tfname must begin with `$` and name something (IEEE 1364-2005 27.34)");
    return nullptr;
  }
  if (std::strcmp(name, "$") == 0 || std::strncmp(name, "$$", 2) == 0) {
    error(vpiError, "VPI-SYSTF", std::string(routine) + ": `" + name + "` is not a system task or function name");
    return nullptr;
  }
  for (const char* p = name + 1; *p; ++p)
    if (!(std::isalnum(static_cast<unsigned char>(*p)) || *p == '_' || *p == '$')) {
      error(vpiError, "VPI-SYSTF",
            std::string(routine) + ": `" + name + "` is not a system task or function name (IEEE 1364-2005 3.7.3)");
      return nullptr;
    }
  bool ok = ad ? (type == vpiAnalogSysTask || type == vpiAnalogSysFunc) : (type == vpiSysTask || type == vpiSysFunc);
  if (!ok) {
    error(vpiError, "VPI-SYSTF",
          std::string(routine) + ": type " + std::to_string(type) + " is not " +
              (ad ? "vpiAnalogSysTask or vpiAnalogSysFunc" : "vpiSysTask or vpiSysFunc"));
    return nullptr;
  }
  if (s.isFunction()) {
    int32_t ft = s.funcType();
    bool known = ad ? (ft == vpiIntFunc || ft == vpiRealFunc)
                    : (ft == vpiIntFunc || ft == vpiRealFunc || ft == vpiTimeFunc || ft == vpiSizedFunc ||
                       ft == vpiSizedSignedFunc);
    if (!known) {
      error(vpiError, "VPI-SYSTF",
            std::string(routine) + ": `" + name + "`: sysfunctype " + std::to_string(ft) + " is not a function type");
      return nullptr;
    }
  }
  s.name = name;
  if (findSystf(s.name, s.analog)) {
    error(vpiError, "VPI-SYSTF",
          std::string(routine) + ": `" + s.name + "` is registered already (IEEE 1364-2005 27.34)");
    return nullptr;
  }
  // A registration after the design was compiled is kept (VerA 0.23 keeps it; Verilog-AMS 12.33
  // does not refuse it), but no call of the compiled design can name it.
  s.handle = make(vpiUserSystf, systfs_.size(), s.analog ? 1 : 0);
  // The name is kept by value: the application's string may not outlive the call.
  systfs_.push_back(std::move(s));
  Systf& kept = systfs_.back();
  if (kept.analog)
    kept.ad.tfname = kept.name.data();
  else
    kept.d.tfname = kept.name.data();
  return h(kept.handle);
}

}  // namespace vams::vpi
