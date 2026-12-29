// The arguments of a system task or function as src/sim reads them (runtime/vams_sim.h, vams_arg).
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

#include "vams/sim/context.h"

namespace vams::sim {

// Argument k as a number; one that is absent or none: `fallback`.
inline double number(const vams_arg* args, uint32_t nargs, uint32_t k, double fallback) {
  if (k >= nargs) return fallback;
  switch (static_cast<vams_arg_kind>(args[k].kind)) {
    case VAMS_ARG_REAL: return args[k].real;
    case VAMS_ARG_INTEGER: return static_cast<double>(args[k].integer);
    case VAMS_ARG_STRING:
    case VAMS_ARG_NULL: break;
  }
  return fallback;
}
// Argument k as text; empty if it is none.
inline std::string_view text(const vams_arg* args, uint32_t nargs, uint32_t k) {
  return k < nargs && args[k].kind == VAMS_ARG_STRING ? vams::view(args[k].string) : std::string_view();
}

// A display call's line: arguments `first` on, `what` as vams_sys_display takes it (sys_tasks.cpp). What is wrong with
// its format goes to the context's messages.
std::string displayLine(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs, uint32_t first);
// A $monitor check (a site number in `what`): true if the arguments other than times differ from what the site
// reported last; that is then remembered (LRM 9.4.1).
bool monitorChanged(vams_ctx* ctx, uint32_t what, const vams_arg* args, uint32_t nargs, uint32_t first);

// What the accepted evaluation did to the files, done (model_files.cpp).
void acceptFiles(vams_ctx* ctx);

}  // namespace vams::sim
