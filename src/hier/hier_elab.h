// The elaborator of the analog hierarchy: the language-neutral elaborator, plus the
// definitions that are not modules: Verilog-AMS paramsets (LRM 6.4) and, through them,
// SPICE models (Annex E). Private to src/hier/.
#pragma once
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/elab/elaborator.h"

namespace vams::hier {

class HierElab : public elab::Elaborator {
 public:
  using elab::Elaborator::Elaborator;

  // Paramset declarations by name, in source order (several may share a name: overloads).
  std::unordered_map<uint32_t, std::vector<uint32_t>> paramsets;
  // A module instance reached through paramsets: the scopes of the paramsets selected,
  // outermost first. A paramset scope is a Module-kind scope whose defNode is the
  // Paramset and that has no instNode; its parameters and variables are flattened under
  // `<instance>$ps<k>`.
  std::unordered_map<uint32_t, std::vector<uint32_t>> paramsetChain;
  // The `.name = value;` statements that gave each module or paramset scope its overrides:
  // the ParamAssigns node and the scope its values are read in (for system parameters).
  struct Overrides {
    uint32_t node = 0, scope = 0;
  };
  std::unordered_map<uint32_t, std::vector<Overrides>> sysOverrides;

  // A paramset scope's own path (`top.u$ps0`): its Scope::path is the instance's, so that
  // a defparam names the paramset's parameters (LRM 6.4.3).
  std::unordered_map<uint32_t, std::string> psPath;

  std::set<std::string> spiceNames;   // SPICE definitions (lower case), see spice.h

  void collectParamsets();
  bool externalInstance(uint32_t scope, uint32_t node) override;

 private:
  struct Candidate {
    uint32_t paramset;
    uint32_t scope;        // its scope, parameters evaluated under the overrides
    uint32_t unoverridden;
    uint32_t openPorts = 0;
    uint32_t rangedLocals = 0;   // local parameters with a value range (LRM 6.4.2:8)
  };
  // Selects among `candidates` the paramset for the overrides `ovNode` (read in `ovScope`)
  // and instantiates what it names; returns the module scope or kNone32 (reported).
  uint32_t instantiateParamset(Symbol name, const std::vector<uint32_t>& candidates, uint32_t ovNode, uint32_t ovScope, uint32_t parent, Symbol instName, uint32_t body,
                               uint32_t instanceNode, std::vector<uint32_t>& chain, int depth);
  bool inRange(uint32_t scope, const elab::Param& p);
  bool boundValue(uint32_t scope, uint32_t node, double& out);
  uint32_t moduleOf(Symbol name, int depth);   // the module a paramset chain ends at, or 0
};

}  // namespace vams::hier
