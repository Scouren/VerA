// The C entry points of the VPI and the state they share (vpi.h).
#include "vpi.h"

#include <dlfcn.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <csignal>
#include <cstring>
#include <span>

#include "vams/sim/fileio.h"

namespace vams::vpi {

// ---- Host: what a host leaves out is an error, never a crash ---------------------------------------------
namespace {
Obj* unsupportedObj(const char* what) {
  Vpi::get().error(vpiError, "VPI-UNSUPPORTED", std::string(what) + " is not available in this run");
  return nullptr;
}
}  // namespace
Obj* Host::handle(int32_t, Obj*) { return unsupportedObj("vpi_handle"); }
Obj* Host::handleByName(const std::string&, Obj*) { return unsupportedObj("vpi_handle_by_name"); }
Obj* Host::handleByIndex(Obj*, int32_t) { return unsupportedObj("vpi_handle_by_index"); }
Obj* Host::handleByMultiIndex(Obj*, int32_t, const int32_t*) { return unsupportedObj("vpi_handle_by_multi_index"); }
Obj* Host::handleMulti(int32_t, Obj*, Obj*) { return unsupportedObj("vpi_handle_multi"); }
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
void Host::getValue(Obj*, p_vpi_value) { unsupportedObj("vpi_get_value"); }
Obj* Host::putValue(Obj*, p_vpi_value, p_vpi_time, int32_t) { return unsupportedObj("vpi_put_value"); }
void Host::getDelays(Obj*, p_vpi_delay) { unsupportedObj("vpi_get_delays"); }
void Host::putDelays(Obj*, p_vpi_delay) { unsupportedObj("vpi_put_delays"); }
void Host::getTime(Obj*, p_vpi_time t) {
  t->high = t->low = 0;
  t->real = 0.0;
}
void Host::getAnalogValue(Obj*, p_vpi_analog_value) { unsupportedObj("vpi_get_analog_value"); }
bool Host::addCallback(Callback&) {
  unsupportedObj("this callback reason");
  return false;
}
int32_t Host::control(int32_t, va_list) {
  unsupportedObj("vpi_control");
  return 0;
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
      err += "vamsc: --vpi=" + p + ": cannot load it: " + dlerror() + "\n";
      return false;
    }
    auto table = reinterpret_cast<void (**)()>(dlsym(lib, "vlog_startup_routines"));
    if (!table) {
      err += "vamsc: --vpi=" + p + ": it has no `vlog_startup_routines` array (IEEE 1364-2005 26.2.4)\n";
      return false;
    }
    tables.push_back(table);
  }
  loaded_ = true;
  startup_ = true;
  for (auto table : tables)
    for (size_t i = 0; table[i]; ++i) table[i]();
  std::fflush(stdout);
  return true;
}

void Vpi::writeStdout(const std::string& text) {
  std::fwrite(text.data(), 1, text.size(), stdout);
}

Obj* Vpi::makeIn(Obj* frame, Obj* object) {
  Obj*& known = inFrame_[{frame, object}];
  if (known) return known;
  known = &objs_.emplace_back();
  known_.insert(known);
  known->type = object->type, known->a = object->a, known->b = object->b, known->c = object->c;
  known->owner = object->owner;
  known->frame = frame;
  known->ref = object;
  return known;
}

Obj* Vpi::make(int32_t type, uint64_t a, uint64_t b, uint64_t c) {
  if (type != vpiIterator) {
    auto key = std::make_tuple(type, a, b, c, maker);
    auto it = interned_.find(key);
    if (it != interned_.end() && !it->second->freed) return it->second;
    Obj* o = &objs_.emplace_back();
    known_.insert(o);
    o->type = type, o->a = a, o->b = b, o->c = c;
    o->owner = maker;
    interned_[key] = o;
    return o;
  }
  Obj* o;
  if (!free_.empty()) {
    o = free_.back();
    free_.pop_back();
    *o = Obj{};
  } else {
    o = &objs_.emplace_back();
    known_.insert(o);
  }
  o->type = type, o->a = a, o->b = b, o->c = c;
  return o;
}

void Vpi::error(int32_t level, const std::string& code, const std::string& message) {
  errCode_ = code;
  errMessage_ = message;
  err_ = s_vpi_error_info{};
  err_.state = vpiPLI;   // an error in a VPI routine call
  err_.level = level;
  err_.message = errMessage_.data();
  err_.code = errCode_.data();
  err_.product = const_cast<PLI_BYTE8*>("vamsc");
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

int Vpi::runError(int32_t level, const std::string& code, const std::string& message, const std::string& file, int32_t line) {
  errCode_ = code;
  errMessage_ = message;
  errFile_ = file;
  err_ = s_vpi_error_info{};
  err_.state = vpiRun;
  err_.level = level;
  err_.message = errMessage_.data();
  err_.code = errCode_.data();
  err_.product = const_cast<PLI_BYTE8*>("vamsc");
  err_.file = errFile_.empty() ? nullptr : errFile_.data();
  err_.line = line;
  return level >= vpiError ? fireReason(cbError) : 0;
}

void Vpi::clearError() { err_ = s_vpi_error_info{}; }

int Vpi::fireReason(int32_t reason) {
  if (composite_ && (reason == cbEndOfCompile || reason == cbStartOfSimulation || reason == cbEndOfSimulation) && !fired_.insert(reason).second)
    return 0;   // a mixed-signal run: each half reports these; the first is the run's
  int n = 0;
  for (size_t i = 0; i < cbs_.size(); ++i) {
    Callback& cb = *cbs_[i];
    if (cb.removed || cb.data.reason != reason) continue;
    fire(cb, nullptr, nullptr, nullptr);
    ++n;
  }
  return n;
}

bool Vpi::fireUnresolved(std::string name) {
  bool any = false;
  for (size_t i = 0; i < cbs_.size(); ++i) {
    Callback& cb = *cbs_[i];
    if (cb.removed || cb.data.reason != cbUnresolvedSystf) continue;
    PLI_BYTE8* mine = cb.data.user_data;
    cb.data.user_data = name.data();   // 27.33.3: the name of the task or function
    fire(cb, nullptr, nullptr, nullptr);
    cb.data.user_data = mine;
    any = true;
  }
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
  d.index = cb.data.reason == cbValueChange || index ? index : cb.data.index;   // other reasons give back the registered index
  std::fflush(stdout);
  PLI_INT32 r = d.cb_rtn(&d);
  std::fflush(stdout);
  return r;
}

const Systf* Vpi::findSystf(const std::string& name, bool analog) const {
  for (const Systf& s : systfs_)
    if (s.analog == analog && s.name == name) return &s;
  return nullptr;
}

char* Vpi::strBuf(std::string s) {
  if (strBuf_.capacity() < 1024) strBuf_.reserve(1024);   // one address for most results
  strBuf_.assign(s);   // in place: an earlier result reads the new string (27.12)
  return strBuf_.data();
}
char* Vpi::valueBuf(std::string s) {
  if (valueStr_.capacity() < 1024) valueStr_.reserve(1024);   // one address for most results
  valueStr_.assign(s);
  return valueStr_.data();
}
char* Vpi::analogBuf(std::string s, int which) {
  if (analogStr_[which & 1].capacity() < 1024) analogStr_[which & 1].reserve(1024);   // one address for most results
  analogStr_[which & 1].assign(s);
  return analogStr_[which & 1].data();
}
char* Vpi::mcdNameBuf(std::string s) {
  if (mcdName_.capacity() < 1024) mcdName_.reserve(1024);   // one address for most results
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
  if (!hd || !known_.count(o) || o->magic != kMagic) {
    error(vpiError, "VPI-HANDLE", std::string(routine) + ": the handle is " + (hd ? "not a handle this simulator gave out" : "NULL"));
    return false;
  }
  if (o->freed) {
    error(vpiError, "VPI-HANDLE", std::string(routine) + ": the handle is " + (o->type == vpiCallback ? "not a live callback (it was removed)" : "not a live handle (it was freed)"));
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
    for (size_t i = 0; i < cbs_.size(); ++i)
      if (!cbs_[i]->removed && cbs_[i]->data.reason == cbSignal && cbs_[i]->data.index == sig) fire(*cbs_[i], nullptr, nullptr, nullptr, sig);
  }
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
  auto cb = std::make_unique<Callback>();
  cb->data = *d;
  if (d->time) cb->time = *d->time, cb->hasTime = true;
  if (d->value) cb->value = *d->value, cb->hasValue = true;
  cb->id = static_cast<uint32_t>(cbs_.size());
  int32_t r = d->reason;
  bool simple = r == cbEndOfCompile || r == cbStartOfSimulation || r == cbEndOfSimulation || r == cbError || r == cbPLIError ||
                r == cbStartOfSave || r == cbEndOfSave || r == cbStartOfRestart || r == cbEndOfRestart || r == cbStartOfReset ||
                r == cbEndOfReset || r == cbEnterInteractive || r == cbExitInteractive || r == cbInteractiveScopeChange ||
                r == cbUnresolvedSystf || r == cbSignal;
  if (startup_ && !simple) {
    // 26.2.4: while the startup routines run, the design does not exist yet.
    error(vpiError, "VPI-STARTUP", "vpi_register_cb: only callbacks of simulator actions can be registered from a startup routine (IEEE 1364-2005 26.2.4)");
    return nullptr;
  }
  if (!simple && r != cbValueChange && r != cbStmt && r != cbForce && r != cbRelease && r != cbAtStartOfSimTime && r != cbReadWriteSynch &&
      r != cbReadOnlySynch && r != cbNextSimTime && r != cbAfterDelay && r != cbTchkViolation && r != cbAssign && r != cbDeassign &&
      r != cbDisable && r != cbNBASynch && r != cbAtEndOfSimTime && !(r >= acbInitialStep && r <= acbAcceptedPoint)) {
    error(vpiError, "VPI-REASON", "vpi_register_cb: " + std::to_string(r) + " is not a callback reason");
    return nullptr;
  }
  if (r == cbSignal && !catchSignal(d->index)) {
    error(vpiError, "VPI-ARG", "vpi_register_cb: signal " + std::to_string(d->index) + " (the index field) cannot be caught (IEEE 1364-2005 27.33.3)");
    return nullptr;
  }
  Callback* raw = cb.get();
  cbs_.push_back(std::move(cb));
  raw->handle = make(vpiCallback, raw->id);
  if (!simple) {
    if (!host_ || !host_->addCallback(*raw)) {
      if (!host_ && !hasError()) error(vpiError, "VPI-REASON", "vpi_register_cb: this reason needs a running design");
      raw->removed = true;
      raw->handle->freed = true;
      return nullptr;
    }
  }
  return h(raw->handle);
}

int32_t Vpi::removeCb(Obj* o) {
  if (o->type != vpiCallback || o->a >= cbs_.size()) {
    error(vpiError, "VPI-ARG", "vpi_remove_cb: the handle is not a callback");
    return 0;
  }
  Callback& cb = *cbs_[o->a];
  if (cb.removed) {
    error(vpiError, "VPI-HANDLE", "vpi_remove_cb: the callback was removed already");
    return 0;
  }
  cb.removed = true;
  if (host_) host_->removeCallback(cb);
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
    error(vpiError, "VPI-SYSTF", std::string(routine) + ": tfname must begin with `$` and name something (IEEE 1364-2005 27.34)");
    return nullptr;
  }
  if (std::strcmp(name, "$") == 0 || std::strncmp(name, "$$", 2) == 0) {
    error(vpiError, "VPI-SYSTF", std::string(routine) + ": `" + name + "` is not a system task or function name");
    return nullptr;
  }
  for (const char* p = name + 1; *p; ++p)
    if (!(std::isalnum(static_cast<unsigned char>(*p)) || *p == '_' || *p == '$')) {
      error(vpiError, "VPI-SYSTF", std::string(routine) + ": `" + name + "` is not a system task or function name (IEEE 1364-2005 3.7.3)");
      return nullptr;
    }
  bool ok = ad ? (type == vpiAnalogSysTask || type == vpiAnalogSysFunc) : (type == vpiSysTask || type == vpiSysFunc);
  if (!ok) {
    error(vpiError, "VPI-SYSTF", std::string(routine) + ": type " + std::to_string(type) + " is not " + (ad ? "vpiAnalogSysTask or vpiAnalogSysFunc" : "vpiSysTask or vpiSysFunc"));
    return nullptr;
  }
  if (s.isFunction()) {
    int32_t ft = s.funcType();
    bool known = ad ? (ft == vpiIntFunc || ft == vpiRealFunc)
                    : (ft == vpiIntFunc || ft == vpiRealFunc || ft == vpiTimeFunc || ft == vpiSizedFunc || ft == vpiSizedSignedFunc);
    if (!known) {
      error(vpiError, "VPI-SYSTF", std::string(routine) + ": `" + name + "`: sysfunctype " + std::to_string(ft) + " is not a function type");
      return nullptr;
    }
  }
  s.name = name;
  if (findSystf(s.name, s.analog)) {
    error(vpiError, "VPI-SYSTF", std::string(routine) + ": `" + s.name + "` is registered already (IEEE 1364-2005 27.34)");
    return nullptr;
  }
  // A registration after the design was compiled is kept (VerA keeps it; Verilog-AMS 12.33
  // does not refuse it), but no call of the compiled design can name it.
  s.handle = make(vpiUserSystf, systfs_.size(), s.analog ? 1 : 0);
  // The name is kept by value: the application's string may not outlive the call.
  systfs_.push_back(std::move(s));
  Systf& kept = systfs_.back();
  if (kept.analog) kept.ad.tfname = kept.name.data();
  else kept.d.tfname = kept.name.data();
  return h(kept.handle);
}

namespace {
sim::FileTable& files() {
  Vpi& v = Vpi::get();
  if (v.host() && v.host()->files()) return *v.host()->files();
  static sim::FileTable own;
  static bool init = false;
  if (!init) {
    own.vpiChannels = true;
    own.toStdout = [](std::string_view t) { Vpi::get().writeStdout(std::string(t)); };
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

static const std::pair<int32_t, const char*> kTypeNames[] = {
    {1, "vpiAlways"},
    {2, "vpiAssignStmt"},
    {3, "vpiAssignment"},
    {4, "vpiBegin"},
    {5, "vpiCase"},
    {6, "vpiCaseItem"},
    {7, "vpiConstant"},
    {8, "vpiContAssign"},
    {9, "vpiDeassign"},
    {10, "vpiDefParam"},
    {11, "vpiDelayControl"},
    {12, "vpiDisable"},
    {13, "vpiEventControl"},
    {14, "vpiEventStmt"},
    {15, "vpiFor"},
    {16, "vpiForce"},
    {17, "vpiForever"},
    {18, "vpiFork"},
    {19, "vpiFuncCall"},
    {20, "vpiFunction"},
    {21, "vpiGate"},
    {22, "vpiIf"},
    {23, "vpiIfElse"},
    {24, "vpiInitial"},
    {25, "vpiIntegerVar"},
    {616, "vpiStringVar"},
    {26, "vpiInterModPath"},
    {27, "vpiIterator"},
    {28, "vpiIODecl"},
    {29, "vpiMemory"},
    {30, "vpiMemoryWord"},
    {31, "vpiModPath"},
    {32, "vpiModule"},
    {33, "vpiNamedBegin"},
    {34, "vpiNamedEvent"},
    {35, "vpiNamedFork"},
    {36, "vpiNet"},
    {37, "vpiNetBit"},
    {38, "vpiNullStmt"},
    {39, "vpiOperation"},
    {40, "vpiParamAssign"},
    {41, "vpiParameter"},
    {42, "vpiPartSelect"},
    {43, "vpiPathTerm"},
    {44, "vpiPort"},
    {45, "vpiPortBit"},
    {46, "vpiPrimTerm"},
    {47, "vpiRealVar"},
    {48, "vpiReg"},
    {49, "vpiRegBit"},
    {50, "vpiRelease"},
    {51, "vpiRepeat"},
    {52, "vpiRepeatControl"},
    {53, "vpiSchedEvent"},
    {54, "vpiSpecParam"},
    {55, "vpiSwitch"},
    {56, "vpiSysFuncCall"},
    {57, "vpiSysTaskCall"},
    {58, "vpiTableEntry"},
    {59, "vpiTask"},
    {60, "vpiTaskCall"},
    {61, "vpiTchk"},
    {62, "vpiTchkTerm"},
    {63, "vpiTimeVar"},
    {64, "vpiTimeQueue"},
    {65, "vpiUdp"},
    {66, "vpiUdpDefn"},
    {67, "vpiUserSystf"},
    {68, "vpiVarSelect"},
    {69, "vpiWait"},
    {70, "vpiWhile"},
    {105, "vpiAttribute"},
    {106, "vpiBitSelect"},
    {107, "vpiCallback"},
    {108, "vpiDelayTerm"},
    {109, "vpiDelayDevice"},
    {110, "vpiFrame"},
    {111, "vpiGateArray"},
    {112, "vpiModuleArray"},
    {113, "vpiPrimitiveArray"},
    {114, "vpiNetArray"},
    {115, "vpiRange"},
    {116, "vpiRegArray"},
    {117, "vpiSwitchArray"},
    {118, "vpiUdpArray"},
    {128, "vpiContAssignBit"},
    {129, "vpiNamedEventArray"},
    {130, "vpiIndexedPartSelect"},
    {133, "vpiGenScopeArray"},
    {134, "vpiGenScope"},
    {135, "vpiGenVar"},
    {720, "vpiQuantity"},
    {721, "vpiBranch"},
    {726, "vpiNode"},
    {727, "vpiDiscipline"},
    {728, "vpiNature"},
    {733, "vpiAnalog"},
    {734, "vpiContrib"},
    {736, "vpiAccessFunc"}};

}  // namespace

const char* typeConstantName(int32_t property, int32_t value) {
  struct Name {
    int32_t value;
    const char* name;
  };
  static const Name net[] = {{vpiWire, "vpiWire"},
    {vpiWand, "vpiWand"},
    {vpiWor, "vpiWor"},
    {vpiTri, "vpiTri"},
    {vpiTri0, "vpiTri0"},
    {vpiTri1, "vpiTri1"},
    {vpiTriReg, "vpiTriReg"},
    {vpiTriAnd, "vpiTriAnd"},
    {vpiTriOr, "vpiTriOr"},
    {vpiSupply1, "vpiSupply1"},
    {vpiSupply0, "vpiSupply0"},
    {vpiUwire, "vpiUwire"}};
  static const Name op[] = {{vpiMinusOp, "vpiMinusOp"},
    {vpiPlusOp, "vpiPlusOp"},
    {vpiNotOp, "vpiNotOp"},
    {vpiBitNegOp, "vpiBitNegOp"},
    {vpiUnaryAndOp, "vpiUnaryAndOp"},
    {vpiUnaryNandOp, "vpiUnaryNandOp"},
    {vpiUnaryOrOp, "vpiUnaryOrOp"},
    {vpiUnaryNorOp, "vpiUnaryNorOp"},
    {vpiUnaryXorOp, "vpiUnaryXorOp"},
    {vpiUnaryXNorOp, "vpiUnaryXNorOp"},
    {vpiSubOp, "vpiSubOp"},
    {vpiDivOp, "vpiDivOp"},
    {vpiModOp, "vpiModOp"},
    {vpiEqOp, "vpiEqOp"},
    {vpiNeqOp, "vpiNeqOp"},
    {vpiCaseEqOp, "vpiCaseEqOp"},
    {vpiCaseNeqOp, "vpiCaseNeqOp"},
    {vpiGtOp, "vpiGtOp"},
    {vpiGeOp, "vpiGeOp"},
    {vpiLtOp, "vpiLtOp"},
    {vpiLeOp, "vpiLeOp"},
    {vpiLShiftOp, "vpiLShiftOp"},
    {vpiRShiftOp, "vpiRShiftOp"},
    {vpiAddOp, "vpiAddOp"},
    {vpiMultOp, "vpiMultOp"},
    {vpiLogAndOp, "vpiLogAndOp"},
    {vpiLogOrOp, "vpiLogOrOp"},
    {vpiBitAndOp, "vpiBitAndOp"},
    {vpiBitOrOp, "vpiBitOrOp"},
    {vpiBitXorOp, "vpiBitXorOp"},
    {vpiBitXNorOp, "vpiBitXNorOp"},
    {vpiConditionOp, "vpiConditionOp"},
    {vpiConcatOp, "vpiConcatOp"},
    {vpiMultiConcatOp, "vpiMultiConcatOp"},
    {vpiEventOrOp, "vpiEventOrOp"},
    {vpiNullOp, "vpiNullOp"},
    {vpiListOp, "vpiListOp"},
    {vpiMinTypMaxOp, "vpiMinTypMaxOp"},
    {vpiPosedgeOp, "vpiPosedgeOp"},
    {vpiNegedgeOp, "vpiNegedgeOp"},
    {vpiArithLShiftOp, "vpiArithLShiftOp"},
    {vpiArithRShiftOp, "vpiArithRShiftOp"},
    {vpiPowerOp, "vpiPowerOp"}};
  static const Name prim[] = {{vpiAndPrim, "vpiAndPrim"},
    {vpiNandPrim, "vpiNandPrim"},
    {vpiNorPrim, "vpiNorPrim"},
    {vpiOrPrim, "vpiOrPrim"},
    {vpiXorPrim, "vpiXorPrim"},
    {vpiXnorPrim, "vpiXnorPrim"},
    {vpiBufPrim, "vpiBufPrim"},
    {vpiNotPrim, "vpiNotPrim"},
    {vpiBufif0Prim, "vpiBufif0Prim"},
    {vpiBufif1Prim, "vpiBufif1Prim"},
    {vpiNotif0Prim, "vpiNotif0Prim"},
    {vpiNotif1Prim, "vpiNotif1Prim"},
    {vpiNmosPrim, "vpiNmosPrim"},
    {vpiPmosPrim, "vpiPmosPrim"},
    {vpiCmosPrim, "vpiCmosPrim"},
    {vpiRnmosPrim, "vpiRnmosPrim"},
    {vpiRpmosPrim, "vpiRpmosPrim"},
    {vpiRcmosPrim, "vpiRcmosPrim"},
    {vpiRtranPrim, "vpiRtranPrim"},
    {vpiRtranif0Prim, "vpiRtranif0Prim"},
    {vpiRtranif1Prim, "vpiRtranif1Prim"},
    {vpiTranPrim, "vpiTranPrim"},
    {vpiTranif0Prim, "vpiTranif0Prim"},
    {vpiTranif1Prim, "vpiTranif1Prim"},
    {vpiPullupPrim, "vpiPullupPrim"},
    {vpiPulldownPrim, "vpiPulldownPrim"},
    {vpiSeqPrim, "vpiSeqPrim"},
    {vpiCombPrim, "vpiCombPrim"}};
  static const Name tchk[] = {{vpiSetup, "vpiSetup"},
    {vpiHold, "vpiHold"},
    {vpiPeriod, "vpiPeriod"},
    {vpiWidth, "vpiWidth"},
    {vpiSkew, "vpiSkew"},
    {vpiRecovery, "vpiRecovery"},
    {vpiNoChange, "vpiNoChange"},
    {vpiSetupHold, "vpiSetupHold"},
    {vpiFullskew, "vpiFullskew"},
    {vpiRecrem, "vpiRecrem"},
    {vpiRemoval, "vpiRemoval"},
    {vpiTimeskew, "vpiTimeskew"}};
  auto find = [&](std::span<const Name> list) -> const char* {
    for (const Name& n : list)
      if (n.value == value) return n.name;
    return nullptr;
  };
  return property == vpiOpType ? find(op) : property == vpiPrimType ? find(prim) : property == vpiTchkType ? find(tchk) : find(net);
}

const char* typeName(int32_t type) {
  for (const auto& [v, n] : kTypeNames)
    if (v == type) return n;
  return nullptr;
}

namespace {
std::string identity(Obj* o) { return std::to_string(o->type) + ":" + std::to_string(o->a) + ":" + std::to_string(o->b) + ":" + std::to_string(o->c); }
}  // namespace

}  // namespace vams::vpi

using vams::vpi::Obj;
using vams::vpi::Vpi;

#define VPI_ENTRY Vpi& V = Vpi::get(); V.clearError()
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
  vams::vpi::Callback* cb = V.callback(static_cast<uint32_t>(o->a));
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
    V.error(vpiError, "VPI-ARG", "vpi_get_systf_info: the handle is not a digital system task or function registration");
    return;
  }
  *systf_data_p = V.systfs()[o->a].d;
  systf_data_p->tfname = V.systfs()[o->a].name.data();   // the kept copy (the vector may have moved it)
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
    V.error(vpiError, "VPI-ARG", "vpi_get_analog_systf_info: the handle is not an analog system task or function registration");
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
          std::string(routine) + ": the design does not exist yet" + (V.inStartup() ? ": a startup routine may call only vpi_register_systf and vpi_register_cb (IEEE 1364-2005 26.2.4)" : ""));
  return false;
}

VPI_EXPORT vpiHandle vpi_handle(PLI_INT32 type, vpiHandle refHandle) {
  VPI_ENTRY;
  if (refHandle && !V.valid(refHandle, "vpi_handle")) return nullptr;
  Obj* ref = refHandle ? V.obj(refHandle) : nullptr;
  if (ref && ref->type == vpiIterator && type == vpiUse) return ref->ref ? V.h(ref->ref) : nullptr;
  if (ref && ref->type == vpiCallback) {
    vams::vpi::Callback* cb = V.callback(static_cast<uint32_t>(ref->a));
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
  if (!V.valid(object, "vpi_handle_by_index") || !needHost(V, "vpi_handle_by_index") || denied(V, V.obj(object), "vpi_handle_by_index")) return nullptr;
  return V.h(V.host()->handleByIndex(V.obj(object), indx));
}

VPI_EXPORT vpiHandle vpi_handle_by_multi_index(vpiHandle obj, PLI_INT32 num_index, PLI_INT32* index_array) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_handle_by_multi_index") || !needHost(V, "vpi_handle_by_multi_index") || denied(V, V.obj(obj), "vpi_handle_by_multi_index")) return nullptr;
  if (num_index < 1 || !index_array) {
    V.error(vpiError, "VPI-ARG", "vpi_handle_by_multi_index: no indices");
    return nullptr;
  }
  return V.h(V.host()->handleByMultiIndex(V.obj(obj), num_index, index_array));
}

VPI_EXPORT vpiHandle vpi_handle_multi(PLI_INT32 type, vpiHandle refHandle1, vpiHandle refHandle2, ...) {
  VPI_ENTRY;
  if (!V.valid(refHandle1, "vpi_handle_multi") || !V.valid(refHandle2, "vpi_handle_multi") || !needHost(V, "vpi_handle_multi")) return nullptr;
  return V.h(V.host()->handleMulti(type, V.obj(refHandle1), V.obj(refHandle2)));
}

VPI_EXPORT vpiHandle vpi_iterate(PLI_INT32 type, vpiHandle refHandle) {
  VPI_ENTRY;
  if (refHandle && !V.valid(refHandle, "vpi_iterate")) return nullptr;
  if (!needHost(V, "vpi_iterate")) return nullptr;
  std::vector<Obj*> items;
  Obj* ref = refHandle ? V.obj(refHandle) : nullptr;
  if (!(ref && type == vpiArgument && (ref->type == vpiSysTaskCall || ref->type == vpiSysFuncCall)) && denied(V, ref, "vpi_iterate")) return nullptr;
  if (!V.host()->iterate(type, ref, items) || items.empty()) return nullptr;
  Obj* it = V.make(vpiIterator);
  it->items = std::move(items);
  it->ref = ref;
  it->iterType = type;
  return V.h(it);
}

VPI_EXPORT vpiHandle vpi_scan(vpiHandle iterator) {
  VPI_ENTRY;
  if (!V.valid(iterator, "vpi_scan")) return nullptr;
  Obj* it = V.obj(iterator);
  if (it->type != vpiIterator) {
    V.error(vpiError, "VPI-ARG", "vpi_scan: the handle is not an iterator");
    return nullptr;
  }
  if (it->pos < it->items.size()) return V.h(it->items[it->pos++]);
  it->freed = true;   // 27.21: the iterator is freed when vpi_scan returns NULL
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
  if (property == vpiIsProtected) return V.host() ? (V.host()->protection(o) & vams::vpi::Host::kProtected) : 0;   // 26.3.5: the object is declared in a clause 28 envelope's cleartext
  if (o->type == vpiIterator) {
    if (property == vpiIteratorType) return o->iterType;
    V.error(vpiError, "VPI-PROP", "vpi_get: an iterator has no property " + std::to_string(property));
    return vpiUndefined;
  }
  if (o->type == vpiUserSystf && o->a < V.systfs().size()) {
    const vams::vpi::Systf& s = V.systfs()[o->a];
    if (property == vpiSysFuncType || property == vpiFuncType) return s.isFunction() ? s.funcType() : 0;
    if (property == vpiUserDefn) return 1;
  }
  if (o->type == vpiCallback) {
    vams::vpi::Callback* cb = V.callback(static_cast<uint32_t>(o->a));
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
  if (o->type == vpiUserSystf && o->a < V.systfs().size() && property == vpiName) return V.strBuf(V.systfs()[o->a].name);
  if (!needHost(V, "vpi_get_str") || denied(V, o, "vpi_get_str")) return nullptr;
  std::string s;
  // 26.3.2: a type property as a string is the name of its constant.
  if (property == vpiNetType || property == vpiResolvedNetType || property == vpiOpType || property == vpiPrimType || property == vpiTchkType) {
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
  if (uint8_t p = V.host()->protection(V.obj(expr)); (p & vams::vpi::Host::kProtected) && !(p & vams::vpi::Host::kViewRead)) {
    V.error(vpiError, "VPI-PROTECTED", "vpi_get_value: the object is protected (IEEE 1364-2005 clause 28) and no viewport of its envelope gives read access (28.4.32)");
    return;
  }
  V.host()->getValue(V.obj(expr), value_p);
}

VPI_EXPORT vpiHandle vpi_put_value(vpiHandle object, p_vpi_value value_p, p_vpi_time time_p, PLI_INT32 flags) {
  VPI_ENTRY;
  if (!V.valid(object, "vpi_put_value") || !needHost(V, "vpi_put_value")) return nullptr;
  if (uint8_t p = V.host()->protection(V.obj(object)); (p & vams::vpi::Host::kProtected) && !(p & vams::vpi::Host::kViewWrite)) {
    V.error(vpiError, "VPI-PROTECTED", "vpi_put_value: the object is protected (IEEE 1364-2005 clause 28) and no viewport of its envelope gives write access (28.4.32)");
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
    V.error(vpiError, "VPI-ARG", "vpi_get_time: the time type " + std::to_string(time_p->type) + " is not vpiSimTime, vpiScaledRealTime or vpiAnalogTime");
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
  if (mcd & vams::sim::FileTable::kFdBit) {   // a file descriptor is not an mcd: nothing is written (27.27)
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
  if (a->frame != b->frame) return 0;   // the same variable of two activations
  return V.host() ? V.host()->compare(a, b) : (a->type == b->type && a->a == b->a && a->b == b->b && a->c == b->c);
}

VPI_EXPORT PLI_INT32 vpi_chk_error(p_vpi_error_info error_info_p) {
  Vpi& V = Vpi::get();   // no reset: 27.4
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
  if (o->type == vpiIterator) o->freed = true;
  if (o->type == vpiFrame && V.host()) V.host()->release(o), o->freed = true;   // 26.6.20: a frame's handle keeps its activation until it is freed
  return 1;
}

VPI_EXPORT PLI_INT32 vpi_release_handle(vpiHandle object) { return vpi_free_object(object); }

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
  if (!V.inSave) {   // 27.29: from a cbStartOfSave or cbEndOfSave callback only; this simulator does not save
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
  if (!V.inRestart) {   // 27.8: from a restart callback only; this simulator does not restart
    V.error(vpiError, "VPI-SAVE", "vpi_get_data: only a restart callback can read saved data, and this simulator does not restart");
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

static bool isCall(Obj* o) { return o->type == vpiSysTaskCall || o->type == vpiSysFuncCall; }

VPI_EXPORT void* vpi_get_userdata(vpiHandle obj) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_get_userdata")) return nullptr;
  if (!isCall(V.obj(obj))) {   // 27.13: the user data of a system task or function call
    V.error(vpiError, "VPI-ARG", "vpi_get_userdata: the handle is not a system task or function call");
    return nullptr;
  }
  auto it = V.userdata.find(vams::vpi::identity(V.obj(obj)));
  return it == V.userdata.end() ? nullptr : it->second;
}

VPI_EXPORT PLI_INT32 vpi_put_userdata(vpiHandle obj, void* userdata) {
  VPI_ENTRY;
  if (!V.valid(obj, "vpi_put_userdata")) return 0;
  if (!isCall(V.obj(obj))) {   // 27.31
    V.error(vpiError, "VPI-ARG", "vpi_put_userdata: the handle is not a system task or function call");
    return 0;
  }
  V.userdata[vams::vpi::identity(V.obj(obj))] = userdata;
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
