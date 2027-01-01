// Calls of the analog system tasks and functions a VPI application registers with
// vpi_register_analog_systf (Verilog-AMS LRM 2023 12.32), from an analog block.
//
// The chain: the application is loaded before semantic analysis (src/driver), so sema
// knows the names (findAnalogSystf) and makes every call site an HIR `Call` of the
// built-in `VpiSystf` whose first two arguments are the site and a mode (addAnalogSite
// numbers the sites, one per call in the source):
//   function call    $f(a, b)        ->  call VpiSystf(site, 0, a, b)            (the value)
//   task enable      $t(x, a)        ->  hidden = call VpiSystf(site, -1, x, a)  (the call)
//                                        x = call VpiSystf(site, 1)               (each variable argument, as put)
// The AMIR machine (src/ir/amir_eval.cpp) evaluates a call through callAnalogSystf, at
// every evaluation of the block, and carries the derivatives the application declared
// (derivtf) and put (vpi_put_value on a vpiDerivative handle) into the Jacobian.
// While calltf runs, the call, its arguments and its derivatives are VPI objects
// (systfObj*: the analog host forwards them here).
#pragma once
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "vpi.h"

namespace vams::vpi {

struct AnalogSystfFound {
  uint32_t index = 0;     // into Vpi::systfs()
  bool function = false;  // vpiAnalogSysFunc
  bool integer = false;   // sysfunctype vpiIntFunc
};
// A name a loaded application registered with vpi_register_analog_systf.
std::optional<AnalogSystfFound> findAnalogSystf(std::string_view name);
// A name registered with vpi_register_systf (digital): an analog block cannot call it.
bool isDigitalSystf(std::string_view name);

struct AnalogSiteArg {
  std::string text;  // as written
  int32_t type = 0;  // its VPI object type (vpiRealVar, vpiIntegerVar, vpiConstant, vpiOperation, ...)
  bool integer = false, string = false;
  bool omitted = false;
  std::string var;        // a variable argument: its name
  bool constant = false;  // its value is known when the design is built (a literal, a parameter's default)
  double value = 0.0;
  std::string constText;  // ... of a string
};
struct AnalogSite {
  uint32_t systf = 0;
  bool function = false, integer = false;
  std::string name, file, module;
  uint32_t line = 0;
  std::vector<AnalogSiteArg> args;
};
uint32_t addAnalogSite(AnalogSite site);
size_t analogSiteCount();
const AnalogSite& analogSite(uint32_t site);

// One call at `site`. `args` are the argument values (NaN for an omitted one). Fills
// `outs` (1 + args.size(): [0] the returned value, [k] argument k as the application put
// it, else as it came in) and `partials` ((1 + n) x n, row-major: d outs[i] / d args[j];
// an argument nobody put has d outs[k] / d args[k] = 1).
// The value of a string argument is the machine's number for its text: `strings` converts.
struct StringValues {
  virtual ~StringValues() = default;
  virtual std::string text(double value) = 0;
  virtual double value(const std::string& text) = 0;
};
void callAnalogSystf(uint32_t site, std::span<const double> args, std::vector<double>& outs,
                     std::vector<double>& partials, StringValues* strings = nullptr);

// compiletf of every site (before cbEndOfCompile).
void compileAnalogSites();

// The objects of a call while its calltf runs: the call (vpiSysFuncCall/vpiSysTaskCall),
// its arguments and its derivatives. kSystfTag in Obj::c's low half marks them.
constexpr uint64_t kSystfTag = 0x5379'7466;  // "Sytf"
bool isSystfObj(const Obj* o);
// An external host's instance (`*! instances`): the calls of each instance are objects of
// their own (Obj::c's high half), so each has its own user data (27.31).
void setAnalogHostInstance(uint32_t instance);
Obj* systfCurrentCall();
Obj* systfHandle(int32_t type, Obj* ref);
Obj* systfHandleByIndex(Obj* ref, int32_t index);
Obj* systfHandleMulti(int32_t type, Obj* a, Obj* b);
bool systfIterate(int32_t type, Obj* ref, std::vector<Obj*>& out);
int32_t systfGet(int32_t prop, Obj* o);
bool systfGetStr(int32_t prop, Obj* o, std::string& out);
void systfGetValue(Obj* o, p_vpi_value v);
Obj* systfPutValue(Obj* o, p_vpi_value v);

}  // namespace vams::vpi
