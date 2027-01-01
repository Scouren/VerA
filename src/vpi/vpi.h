// The Verilog Procedural Interface (IEEE 1364-2005 clauses 26, 27; Verilog-AMS clauses 11,
// 12), the part that does not depend on a simulator.
//
// The C entry points (vpi_handle, vpi_get_value, ...) are in vpi_routines.cpp. They check their
// arguments, keep the error status of vpi_chk_error(), the string buffers, the callback
// and system task registrations and the iterators, and hand everything about the design
// to the `Host` of the run: the digital simulator (src/run/digital_vpi.h) or the analog
// runner. A handle is an `Obj`: a type and up to three numbers whose meaning is the host's.
//
// A run: Vpi::get().load(paths) loads the applications and calls their startup routines
// (vpi_register_systf and vpi_register_cb only, 26.2.4); the host then elaborates with
// the registered system tasks known, sets itself with attach(), fires cbEndOfCompile and
// cbStartOfSimulation, runs, fires cbEndOfSimulation and detaches.
#pragma once
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "vams/vpi/vpi_user.h"

namespace vams::sim {
class FileTable;
}

namespace vams::vpi {

struct Obj {
  int32_t type = 0;
  bool freed = false;
  uint64_t a = 0, b = 0, c = 0;  // the host's identity of the object; an iterator: a = its Iteration
  class Host* owner = nullptr;   // a mixed-signal run: the half that made it (Vpi::maker)
  Obj* frame = nullptr;          // an automatic variable as one activation has it (26.6.20): the vpiFrame it is of
  Obj* ref = nullptr;            // ... and the variable; an iterator: what it was made from
};
struct Iteration {  // an iterator's: what vpi_scan returns
  std::vector<Obj*> items;
  size_t next = 0;
  int32_t type = 0;
};

// Where the objects are. They stay where they are made, in blocks that grow, so that any pointer an
// application hands back can be told from a handle without being read.
class ObjTable {
 public:
  Obj* add();
  bool holds(const Obj* o) const;
  template <class F>
  void each(F&& f) {
    for (Block& b : blocks_)
      for (size_t i = 0; i < b.used; ++i) f(b.objs[i]);
  }
  // The one object of a type, numbers, owner and frame (`like`); `made`: it is new.
  Obj* intern(const Obj& like, bool& made);

 private:
  struct Block {
    std::unique_ptr<Obj[]> objs;
    size_t used = 0, size = 0;
  };
  std::vector<Block> blocks_;
  std::vector<Obj*> slots_;  // open addressing by what intern() compares
  size_t interned_ = 0;
};

// A callback registered with vpi_register_cb: a copy of what the application gave.
struct Callback {
  s_cb_data data{};
  s_vpi_time time{};
  s_vpi_value value{};
  bool hasTime = false, hasValue = false;
  bool removed = false;
  Obj* handle = nullptr;
  uint32_t id = 0;
  uint64_t when = 0;     // a time callback: the absolute time it is due (host units)
  uint32_t running = 0;  // calls of cb_rtn that have not returned
  uint32_t slot = 0;     // the host's
};

// A system task or function registered with vpi_register_systf / vpi_register_analog_systf.
struct Systf {
  s_vpi_systf_data d{};
  s_vpi_analog_systf_data ad{};
  bool analog = false;
  std::string name;
  Obj* handle = nullptr;
  int32_t width = 32;  // a sized function's without a sizetf
  bool isFunction() const { return analog ? ad.type == vpiAnalogSysFunc : d.type == vpiSysFunc; }
  int32_t funcType() const { return analog ? ad.sysfunctype : d.sysfunctype; }
};

bool isTimeReason(int32_t reason);    // a callback of a time or a region of it (27.33.2)
bool isActionReason(int32_t reason);  // of the simulator's actions and features (27.33.3): found by a NULL object
const char* typeName(int32_t type);   // "vpiModule", ... (vpi_get_str(vpiType))
const char* typeConstantName(int32_t property, int32_t value);  // 26.3.2: vpiNetType, vpiOpType, ...
extern volatile std::sig_atomic_t anySignal;                    // a signal with a cbSignal callback arrived

// Reports an error of a routine (vpi_chk_error); the result is what the caller returns.
bool fail(const std::string& code, const std::string& message);
Obj* failObj(const std::string& code, const std::string& message);

class Host {
 public:
  virtual ~Host() = default;
  // A mixed-signal run (Vpi::setComposite): a half attached (adopt) or went away (drop).
  virtual void adopt(Host* half) { (void)half; }
  virtual void drop(Host* half) { (void)half; }
  // IEEE 1364-2005 26.3.5, 28.4.32: kProtected if the object is declared in text decrypted
  // from a protected envelope, with kViewRead / kViewWrite if a viewport opens it.
  enum : uint8_t { kProtected = 1, kViewRead = 2, kViewWrite = 4 };
  virtual uint8_t protection(Obj* obj) {
    (void)obj;
    return 0;
  }
  virtual Obj* handle(int32_t type, Obj* ref);
  virtual Obj* handleByName(const std::string& name, Obj* scope);
  virtual Obj* handleByIndex(Obj* obj, int32_t index);
  virtual Obj* handleByMultiIndex(Obj* obj, int32_t n, const int32_t* index);
  virtual Obj* handleMulti(int32_t type, Obj* a, Obj* b);
  // False after an error was reported; an empty `out` is "no such objects".
  virtual bool iterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
  virtual int32_t get(int32_t prop, Obj* obj);
  virtual bool getStr(int32_t prop, Obj* obj, std::string& out);
  virtual double getReal(int32_t prop, Obj* obj);
  virtual void getValue(Obj* obj, p_vpi_value v);
  virtual Obj* putValue(Obj* obj, p_vpi_value v, p_vpi_time t, int32_t flags);
  virtual void getDelays(Obj* obj, p_vpi_delay d);
  virtual void putDelays(Obj* obj, p_vpi_delay d);
  virtual void getTime(Obj* obj, p_vpi_time t);
  virtual void getAnalogValue(Obj* obj, p_vpi_analog_value v);
  virtual double analogTime() { return 0.0; }
  virtual double analogDelta() { return 0.0; }
  virtual double analogFreq() { return 0.0; }
  // A callback of a reason the host schedules (value change, time, synchronisation, ...).
  // False after an error was reported.
  virtual bool addCallback(Callback& cb);
  // True: the host holds the callback's number nowhere any more.
  virtual bool removeCallback(Callback& cb) { return (void)cb, false; }
  virtual int32_t control(int32_t op, va_list ap);
  virtual bool compare(Obj* a, Obj* b) { return a->type == b->type && a->a == b->a && a->b == b->b && a->c == b->c; }
  virtual sim::FileTable* files() { return nullptr; }
  virtual void release(Obj* obj) { (void)obj; }  // vpi_free_object of a handle that holds something (a frame)
  virtual int32_t timePrecision() { return 0; }  // the simulation time unit, a power of ten
};

// Defined beside the C routines (vpi_routines.cpp): whoever calls it has them linked in, from a library too. Only
// applications call the routines, and they come later.
void linkRoutines();

class Vpi {
 public:
  static Vpi& get();

  // ---- the run ----
  bool load(const std::vector<std::string>& paths, std::string& err);  // dlopen + vlog_startup_routines
  bool active() const { return loaded_; }
  // The tasks and functions of an application that is not there while a program is compiled for it (--vpi-systf).
  bool declare(const std::string& path, std::string& err);
  // A host attaches itself once the design is built and detaches at the end. In a
  // mixed-signal run a composite host (src/vpi/mixed_host.cpp) is the host: the halves'
  // attach and detach go to it (adopt, drop), and the simulator actions it fires
  // (cbEndOfCompile, cbStartOfSimulation, cbEndOfSimulation) happen once.
  void attach(Host* h) {
    startup_ = false;
    if (composite_ && h != composite_)
      composite_->adopt(h);
    else
      host_ = h;
  }
  void detach() {
    if (!composite_) host_ = nullptr;
  }
  void detachHost(Host* h) {  // `h` goes away
    if (composite_)
      composite_->drop(h);
    else if (host_ == h)
      host_ = nullptr;
  }
  void setComposite(Host* h) {
    composite_ = h;
    host_ = h;
    fired_.clear();
    maker = nullptr;
  }
  Host* maker = nullptr;  // a mixed-signal run: the half whose objects make() makes now
  Host* host() const { return host_; }
  bool composite() const { return composite_ != nullptr; }
  bool inStartup() const { return startup_; }
  std::vector<std::string> argv{
      "vera"};  // what vpi_get_vlog_info reports: the simulator (a program: itself), the sources, the plusargs
  // The stdout channel: the transcript and vpi_printf, in the order they were written.
  void writeStdout(const std::string& text);
  bool endRequested = false;  // vpi_control(vpiFinish / vpiStop)
  // vpi_control(vpiReset) (Verilog-AMS 12.36, IEEE 1364-2005 C.7): the digital run ends
  // and a new one of the same design starts at time 0 (resetRequested); the new run's host
  // fires no cbEndOfCompile/cbStartOfSimulation and re-arms the callbacks on objects
  // (restarting).
  bool resetRequested = false, restarting = false;

  // ---- for hosts ----
  Obj* make(int32_t type, uint64_t a = 0, uint64_t b = 0,
            uint64_t c = 0);  // one handle per object: equal ones are one pointer
  Obj* makeIterator(int32_t type, Obj* ref, std::vector<Obj*> items);
  Iteration& iteration(const Obj* iterator) { return iterations_[iterator->a]; }
  void endIterator(Obj* iterator);
  // Ends the handles `gone` says true of: what they stood for is no more (after vpiReset).
  template <class F>
  void forget(F&& gone) {
    objs_.each([&](Obj& o) { o.freed = o.freed || gone(o); });
  }
  Obj* makeIn(Obj* frame, Obj* object);  // `object` as the activation `frame` has it
  void error(int32_t level, const std::string& code, const std::string& message);
  // An error of the simulation itself (state vpiRun) at a source position; fires cbError.
  // Returns how many cbError callbacks ran.
  int runError(int32_t level, const std::string& code, const std::string& message, const std::string& file,
               int32_t line);
  void clearError();
  bool hasError() const { return err_.level != 0; }
  // Calls every live callback of a reason that needs no object or time (cbEndOfCompile,
  // cbStartOfSimulation, cbEndOfSimulation, cbError, ...). Returns how many ran.
  int fireReason(int32_t reason);
  // Calls one callback; `obj`, `time` and `value` are what it reports (null: none).
  // Returns what cb_rtn returned (0 for a callback not called).
  PLI_INT32 fire(Callback& cb, Obj* obj, const s_vpi_time* time, const s_vpi_value* value, int32_t index = 0);
  Callback* callback(uint32_t id) { return id < cbs_.size() ? cbs_[id].get() : nullptr; }
  Callback* callbackOf(const Obj* handle);  // null: it is over, and its number was given to another
  // Calls f(callback) for every live one, those that f registers among them.
  template <class F>
  void eachCallback(F&& f) {
    for (size_t i = 0; i < cbs_.size(); ++i)
      if (!cbs_[i]->removed) f(*cbs_[i]);
  }
  // Whether the applications are not called any more, unless by a system task of theirs: no callback is left, but for those of an
  // elaboration (`elaborated`: it is over).
  bool silent(bool elaborated) const;
  void retire(Callback& cb);  // it is over, and no host holds its number: a later one may take it
  std::vector<Systf>& systfs() { return systfs_; }
  const Systf* findSystf(const std::string& name, bool analog) const;
  // The buffers routines hand to the application (each valid until the next call of its
  // routine, 27.12, 27.14).
  char* strBuf(std::string s);                // vpi_get_str
  char* valueBuf(std::string s);              // vpi_get_value
  char* analogBuf(std::string s, int which);  // vpi_get_analog_value (real, imaginary)
  char* mcdNameBuf(std::string s);            // vpi_mcd_name
  void* valueMem(size_t bytes);               // vpi_get_value's vectors and strengths
  void* cbValueMem(size_t bytes);             // what a value-change callback reports

  // ---- the C entry points' helpers ----
  bool valid(vpiHandle h, const char* routine);  // a live handle, else an error
  Obj* obj(vpiHandle h) { return reinterpret_cast<Obj*>(h); }
  vpiHandle h(Obj* o) { return reinterpret_cast<vpiHandle>(o); }
  vpiHandle registerCb(p_cb_data d);
  bool catchSignal(int32_t sig);  // cbSignal
  void runSignals();
  bool fireUnresolved(std::string name);  // cbUnresolvedSystf; false: no such callback
  int32_t removeCb(Obj* o);
  vpiHandle registerSystf(const s_vpi_systf_data* d, const s_vpi_analog_systf_data* ad);
  s_vpi_error_info err_{};
  std::string errMessage_, errCode_, errFile_;
  std::unordered_map<const Obj*, void*> userdata;  // vpi_put_userdata
  std::vector<std::vector<char>> saved;            // vpi_put_data / vpi_get_data
  bool inSave = false, inRestart = false;          // inside a save / restart callback (never: no save or restart)

 private:
  bool loaded_ = false, startup_ = false;
  Host* host_ = nullptr;
  Host* composite_ = nullptr;
  std::unordered_set<int32_t> fired_;  // the simulator actions a composite run has fired
  ObjTable objs_;
  std::vector<Iteration> iterations_;
  // Iterators and callbacks that are over are used again, the oldest first and not before kIdle others are over:
  // a handle that an application keeps too long is still told to be none.
  static constexpr size_t kIdle = 1024;
  std::deque<Obj*> idleIterators_;
  std::deque<uint32_t> idleCallbacks_;
  std::vector<std::unique_ptr<Callback>> cbs_;
  std::vector<Systf> systfs_;
  std::string strBuf_, valueStr_, analogStr_[2], mcdName_;
  std::vector<uint64_t> valueMem_, cbValueMem_;
};

}  // namespace vams::vpi
