// libvamstb, internal: what the testbench runner's device adapters share (vams_tb.cpp: the
// compiled point form; vams_tb_lib.cpp: a library loaded at run time, through the device
// contract or through OSDI 0.4). Not installed; no compiler code.
#pragma once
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
  std::vector<uint8_t> given;   // [num_params + 1]
  double mfactor = 1.0;
};
bool readSettings(const vams_model* m, std::span<const DeviceParam> params, std::span<const ParamSetting> settings, CardValues& card, std::string& report);
// "error[VA0403]: value V of parameter `p` is outside its declared range [lo:hi]", as the compiler words it.
std::string rangeError(const vams_model* m, std::span<const DeviceParam> params, uint32_t i, double v);

// `--device=lib:PATH` (a shared library built by `vamsc --emit=shared`, driven through the
// device contract) or `--device=osdi:PATH` (`vamsc --emit=osdi`, driven through OSDI 0.4):
// the model named as the program's own top model, with the program's unknowns and
// parameters (`like`). Null with `err` set if it cannot be loaded or does not match.
// `transcript`: where an OSDI library's log goes as it arrives (osdi_log: the text of an
// accepted point comes with the evaluation the host makes there, after the runner printed it).
std::unique_ptr<Device> openLibraryDevice(const std::string& spec, const vams_model* top, const Device& like, double temperature, std::string* transcript,
                                          std::string& err);

// A split mixed-signal design through `--device=lib:PATH`: the digital half the library
// exports (vams_library_mixed, ABI 9), and the memory cells of a device openLibraryDevice
// opened through the contract (null for any other device).
const vams_mixed* libraryMixed(const std::string& spec, std::string& err);
std::unique_ptr<AnalogCells> libraryCells(Device& device, uint32_t n);

}  // namespace vams::tb
