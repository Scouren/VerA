// The system tasks and functions of IEEE 1364-2005 clause 17 that the digital tools know:
// their names, whether they are functions, and the size and sign of a function's value
// (the table is include/vams/defs/digital_systf.def).
#pragma once
#include <cstdint>
#include <string_view>

#include "vams/base/config.h"
#include "vams/sim/dist.h"

namespace vams::elab {

// A system task or function an application registered (the VPI): EOp::SysCall and SOp::SysTask
// carry kUserSys | its index (it takes precedence over a built-in of the same name, 20.4).
inline constexpr uint32_t kUserSys = 0x4000'0000u;

enum class Sys : uint32_t {
#define DSYS(e, n, k, w, f) e,
#include "vams/defs/digital_systf.def"
#undef DSYS
  Count
};

struct SysInfo {
  std::string_view name;
  bool isFunction;
  uint32_t width;  // a function's result width (0: that of its argument)
  uint8_t flags;   // EF_Signed, EF_Real (elab/design.h)
};
extern const SysInfo kSysTable[];
extern const size_t kNumSys;

uint32_t sysTaskId(std::string_view name);  // kNone32 if not a system task
uint32_t sysFuncId(std::string_view name);  // kNone32 if not a system function
// Whether every call of the system function does something: reads a file, draws a number, writes an argument.
constexpr bool actsOnCall(uint32_t function) {
  auto among = [&](Sys first, Sys last) {
    return function >= static_cast<uint32_t>(first) && function <= static_cast<uint32_t>(last);
  };
  return among(Sys::Fopen, Sys::Ferror) || among(Sys::Random, Sys::RdistErlang) || among(Sys::QInitialize, Sys::QExam) ||
         among(Sys::ValuePlusargs, Sys::ValuePlusargs);
}

// $arandom and $rdist_* (Verilog-AMS 9.13): the number of their arguments without the type string.
constexpr bool drawsFromAnySeed(uint32_t function) {
  return function >= static_cast<uint32_t>(Sys::Arandom) && function <= static_cast<uint32_t>(Sys::RdistErlang);
}
constexpr dist::RealDist realDist(uint32_t function) {  // of $rdist_*
  return static_cast<dist::RealDist>(function - static_cast<uint32_t>(Sys::RdistUniform));
}
constexpr uint32_t drawArguments(uint32_t function) {
  if (function == static_cast<uint32_t>(Sys::Arandom)) return 1;
  return 1 + dist::parameterCount(realDist(function));
}

}  // namespace vams::elab
