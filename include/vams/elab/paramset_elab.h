// The elaborator with Verilog-AMS paramsets (LRM 6.4): which paramset an instance selects, and
// the module instance it makes. For the analog hierarchy (src/hier/) and for the digital
// half of a mixed design (src/run/digital_sim.h), which select alike.
#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/elab/elaborator.h"

namespace vams::elab {

class ParamsetElab : public Elaborator {
 public:
  using Elaborator::Elaborator;

  // Paramset declarations by name, in source order (several may share a name: overloads).
  std::unordered_map<uint32_t, std::vector<uint32_t>> paramsets;
  // A module instance reached through paramsets: the scopes of the paramsets selected,
  // outermost first. A paramset scope is a Module-kind scope whose defNode is the
  // Paramset and that has no instNode; the flattener writes its parameters and variables under
  // `<instance>$ps<k>`.
  std::unordered_map<uint32_t, std::vector<uint32_t>> paramsetChain;

  // A paramset scope's own path (`top.u$ps0`): its Scope::path is the instance's, so that
  // a defparam names the paramset's parameters (LRM 6.4.3).
  std::unordered_map<uint32_t, std::string> psPath;

  void collectParamsets(bool rules = true);  // rules: check their statements too (LRM 6.4.1)
  bool externalInstance(uint32_t scope, uint32_t node) override;

 private:
  struct Candidate {
    uint32_t paramset;
    uint32_t scope;  // its scope, parameters evaluated under the overrides
    uint32_t unoverridden;
    uint32_t openPorts = 0;
    uint32_t rangedLocals = 0;            // local parameters with a value range (LRM 6.4.2:8)
    size_t firstParam = 0, endParam = 0;  // its parameters are among params[firstParam, endParam)
  };
  // Selects among `candidates` the paramset for the overrides `ovNode` (read in `ovScope`)
  // and instantiates what it names; returns the module scope or kNone32 (reported).
  uint32_t instantiateParamset(Symbol name, const std::vector<uint32_t>& candidates, uint32_t ovNode, uint32_t ovScope,
                               uint32_t parent, Symbol instName, uint32_t body, uint32_t instanceNode,
                               std::vector<uint32_t>& chain, int depth);
  bool inRange(uint32_t scope, const elab::Param& p);
  bool boundValue(uint32_t scope, uint32_t node, double& out);
  uint32_t moduleOf(Symbol name, int depth);  // the module a paramset chain ends at, or 0
};

}  // namespace vams::elab
