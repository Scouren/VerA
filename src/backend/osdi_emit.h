// Shared by the files of the OSDI interface: osdi.cpp (a module's tables), osdi_callbacks.cpp (its callbacks) and
// osdi_registry.cpp (a library's descriptors).
#pragma once
#include <cstddef>

#include "../../runtime/vams_device.h"
#include "../../runtime/vams_osdi.h"
#include "llvm_unit.h"

namespace vams::be {

struct OsdiCallback {
  const char* name;
  char result;            // 'v' void, 'p' pointer, 'i' uint32_t
  const char* arguments;  // 'p' pointer, 'i' uint32_t, 'd' double, 's' size_t
  size_t offset;          // in the descriptor
  int since = 3;          // the OSDI version (0.x) that has it
};
// In descriptor order. EXTEND(osdi): a callback is a row here, a function in runtime/vams_osdi.c and its prototype in
// runtime/vams_osdi.h.
inline constexpr OsdiCallback kOsdiCallbacks[] = {
    {"access", 'p', "ppii", offsetof(OsdiDescriptor, access)},
    {"setup_model", 'v', "pppp", offsetof(OsdiDescriptor, setup_model)},
    {"setup_instance", 'v', "pppdipp", offsetof(OsdiDescriptor, setup_instance)},
    {"eval", 'i', "pppp", offsetof(OsdiDescriptor, eval)},
    {"load_noise", 'v', "ppdp", offsetof(OsdiDescriptor, load_noise)},
    {"load_residual_resist", 'v', "ppp", offsetof(OsdiDescriptor, load_residual_resist)},
    {"load_residual_react", 'v', "ppp", offsetof(OsdiDescriptor, load_residual_react)},
    {"load_limit_rhs_resist", 'v', "ppp", offsetof(OsdiDescriptor, load_limit_rhs_resist)},
    {"load_limit_rhs_react", 'v', "ppp", offsetof(OsdiDescriptor, load_limit_rhs_react)},
    {"load_spice_rhs_dc", 'v', "pppp", offsetof(OsdiDescriptor, load_spice_rhs_dc)},
    {"load_spice_rhs_tran", 'v', "ppppd", offsetof(OsdiDescriptor, load_spice_rhs_tran)},
    {"load_jacobian_resist", 'v', "pp", offsetof(OsdiDescriptor, load_jacobian_resist)},
    {"load_jacobian_react", 'v', "ppd", offsetof(OsdiDescriptor, load_jacobian_react)},
    {"load_jacobian_tran", 'v', "ppd", offsetof(OsdiDescriptor, load_jacobian_tran)},
    {"given_flag_model", 'i', "pi", offsetof(OsdiDescriptor, given_flag_model), 4},
    {"given_flag_instance", 'i', "pi", offsetof(OsdiDescriptor, given_flag_instance), 4},
    {"write_jacobian_array_resist", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_resist), 4},
    {"write_jacobian_array_react", 'v', "ppp", offsetof(OsdiDescriptor, write_jacobian_array_react), 4},
    {"load_jacobian_with_offset_resist", 'v', "pps", offsetof(OsdiDescriptor, load_jacobian_with_offset_resist), 4},
    {"load_jacobian_with_offset_react", 'v', "pps", offsetof(OsdiDescriptor, load_jacobian_with_offset_react), 4},
    {"load_noise_params", 'v', "pppp", offsetof(OsdiDescriptor, load_noise_params), 4},
    {"accept", 'v', "ppp", offsetof(OsdiDescriptor_0_5, tail) + offsetof(OsdiTail_0_5, accept), 5},
};

// What a module's callbacks are made of.
struct OsdiParts {
  const std::string& name;
  const AmirModule& m;
  const NodeTable& nodes;
  const vams_osdi_layout& layout;
  const vams_dev_layout& device;
  LLVMValueRef module;  // its vams_osdi_module
  bool needsEnv;        // the kernels read a vams_env
  bool observed;        // the op-vars and noise arguments have a kernel of their own
};
// <name>_osdi_<callback> for every callback.
void emitOsdiCallbacks(Unit& x, const OsdiParts& parts);

}  // namespace vams::be
