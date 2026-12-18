// SPICE compatibility (LRM Annex E): see spice.cpp. Private to src/hier/.
#pragma once
#include <map>
#include <set>
#include <string>
#include <string_view>

namespace vams {
struct Compilation;
}

namespace vams::hier {

struct SpiceNames {
  std::set<std::string> spice;                          // lower-case names of SPICE definitions: primitives, subcircuits, model cards
  std::map<std::string, std::string> models;            // model card -> the module it is a paramset of
  std::map<std::string, std::string> unsupportedModels; // model card -> its type, which maps to nothing
  std::map<std::string, std::string> behaviourless;     // FET model card -> the interface-only primitive it names
};

bool hasSpiceNetlist(std::string_view source);
// Splices the SPICE definitions the design needs in front of the root's tokens.
void addSpiceDefinitions(Compilation& c, SpiceNames& names);

}  // namespace vams::hier
