// libvamstb, internal: what the testbench runner's device adapters share (vams_tb.cpp: the
// compiled point form; vams_tb_lib.cpp: a library loaded at run time, through the device
// contract or through OSDI 0.4). Not installed; no compiler code.
#pragma once
#include <bit>
#include <cmath>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "vams/sim/device.h"
#include "vams/sim/mixed.h"
#include "vams_model.h"

namespace vams::tb {

// A card as the runner gives it: every parameter's value (defaults, then the settings;
// an integer reduced as the interpreter reduces it), string texts, given flags, and the
// `$mfactor` an `aliasparam m = $mfactor` set.
struct CardValues {
  std::vector<double> values;
  std::vector<std::string> texts;
  std::vector<uint8_t> given;  // [num_params + 1]
  double mfactor = 1.0;
};
// A 64-bit integer parameter (VAMS_PARAM_LONG): cards and P hold the bits of its value,
// the runner gives and shows the number (realToInt64: rounded, saturating, NaN 0).
inline bool isLongParam(const vams_model* m, uint32_t i) {
  return m->param_info && (m->param_info[i].flags & VAMS_PARAM_LONG);
}
inline double longBits(double v) {
  int64_t k = v != v                                    ? 0
              : std::round(v) >= 9223372036854775807.0  ? INT64_MAX
              : std::round(v) <= -9223372036854775808.0 ? INT64_MIN
                                                        : static_cast<int64_t>(std::round(v));
  return std::bit_cast<double>(k);
}
inline double longNumber(double slot) {
  return static_cast<double>(std::bit_cast<int64_t>(slot));
}
// What a compiled model publishes (ABI 13), as AmirDevice::abstolOf / declMeta give it.
inline bool modelDdtAbstol(const vams_model* m, std::string_view name, double& out) {
  if (!name.starts_with("ddt$")) return false;
  uint32_t k = 0;
  for (char ch : name.substr(4)) {
    if (ch < '0' || ch > '9' || k > 100000000u) return false;
    k = k * 10u + static_cast<uint32_t>(ch - '0');
  }
  if (name.size() == 4 || k >= m->num_ddt_abstol) return false;
  out = m->ddt_abstol[k];
  return true;
}
inline void modelDeclMeta(const vams_model* m, std::vector<DeclMeta>& out) {
  for (uint32_t i = 0; i < m->num_meta; ++i) {
    const char* const* r = m->meta + 4 * i;
    DeclMeta d;
    d.kind = r[0];
    d.name = r[1];
    if ((d.hasDesc = r[2] != nullptr)) d.desc = r[2];
    if ((d.hasUnits = r[3] != nullptr)) d.units = r[3];
    out.push_back(std::move(d));
  }
}
bool readSettings(const vams_model* m, std::span<const DeviceParam> params, std::span<const ParamSetting> settings,
                  CardValues& card, std::string& report);
// Device::noise of a compiled model (vams_model ABI 11: noise_gens, noise_sites): the
// generators as the interpreter's device reports them. `probe(k, sums, args)` evaluates the
// model at the point with noise call k probed (-1: none) into sums[num_noise_keys] and
// args[2 num_noise_cells] (zeroed by the caller); false: the evaluation failed.
bool compiledNoise(const vams_model* m, const std::function<bool(int32_t, double*, double*)>& probe,
                   std::vector<NoiseGen>& out, std::string& why);
// "error[VA0403]: value V of parameter `p` is outside its declared range [lo:hi]", as the compiler words it.
std::string rangeError(const vams_model* m, std::span<const DeviceParam> params, uint32_t i, double v);

// `--device=lib:PATH` (a shared library built by `vamsc --emit=shared`, driven through the
// device contract) or `--device=osdi:PATH` (`vamsc --emit=osdi`, driven through OSDI 0.4):
// the model named as the program's own top model, with the program's unknowns and
// parameters (`like`). Null with `err` set if it cannot be loaded or does not match.
// `transcript`: where an OSDI library's log goes as it arrives (osdi_log: the text of an
// accepted point comes with the evaluation the host makes there, after the runner printed it).
std::unique_ptr<Device> openLibraryDevice(const std::string& spec, const vams_model* top, const Device& like,
                                          double temperature, std::string* transcript, std::string& err);

// A split mixed-signal design through `--device=lib:PATH`: the digital half the library
// exports (vams_library_mixed, ABI 9), and the memory cells of a device openLibraryDevice
// opened through the contract (null for any other device).
const vams_mixed* libraryMixed(const std::string& spec, std::string& err);
std::unique_ptr<AnalogCells> libraryCells(Device& device, uint32_t n);

}  // namespace vams::tb
