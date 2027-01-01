// The elaborator with Verilog-AMS paramsets (LRM 6.4): which paramset an instance selects, and
// the module instance it makes. For the analog hierarchy (src/hier/) and for the digital
// half of a mixed design (src/run/digital_sim.h), which select alike.
#pragma once
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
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
  using Overrides = std::vector<std::pair<Symbol, uint32_t>>;  // name, `.name(value)` or `.name = value;`
  // One use of the paramsets of a name: by an instance, or (depth > 0) by a paramset that names another.
  struct Use {
    Symbol name;
    uint32_t overrides = 0, overrideScope = kNone32;  // the ParamAssigns, and where they are read
    uint32_t parent = kNone32;
    Symbol instance;
    uint32_t body = 0, instanceNode = 0;
    int depth = 0;
    std::string path;           // the instance's
    Overrides named, allNamed;  // allNamed: with the system parameters
    std::vector<uint32_t> ordered;
    std::string pathOf(std::string_view param) const { return path + "." + std::string(param); }
  };
  struct Alias {
    Symbol name, target;
  };
  struct Declared {
    std::unordered_set<uint32_t> own, aliased;  // the names of its parameters (no localparam) and of its aliases
    uint32_t count = 0;                         // its parameters
    std::vector<Alias> aliases;
  };
  std::unordered_map<uint32_t, Declared> declared_;  // by paramset
  const Declared& declared(uint32_t paramset);
  struct Candidate {
    uint32_t paramset = 0;
    uint32_t scope = kNone32;  // its scope, parameters evaluated under the overrides
    uint32_t unoverridden = 0;
    uint32_t openPorts = 0;
    uint32_t rangedLocals = 0;            // local parameters with a value range (LRM 6.4.2:8)
    size_t firstParam = 0, endParam = 0;  // its parameters are among params[firstParam, endParam)
  };
  // Selects among `candidates` and instantiates what the paramset names; the module scope or kNone32 (reported).
  uint32_t instantiateParamset(Use use, const std::vector<uint32_t>& candidates, std::vector<uint32_t>& chain);
  bool readOverrides(Use& use);
  std::vector<Alias> aliasesOf(uint32_t paramset) const;
  Overrides throughAliases(const Use& use, const std::vector<Alias>& aliases);
  bool portsFit(uint32_t body, const std::vector<Symbol>& ports) const;
  std::optional<Candidate> candidate(const Use& use, uint32_t paramset, uint32_t module);
  uint32_t candidateScope(const Use& use, uint32_t paramset, const std::vector<Alias>& aliases, const Overrides& named);
  std::optional<Candidate> select(const Use& use, const std::vector<uint32_t>& paramsets);
  void takeDefparams(const Use& use, const Candidate& c);
  void checkRanges(const Candidate& c);
  void refuseDefparams(uint32_t scope);
  const DefparamValue* pendingDefparam(const std::string& full) const;  // the unused defparam of a parameter's path
  bool inRange(uint32_t scope, const elab::Param& p);
  bool boundValue(uint32_t scope, uint32_t node, double& out);
  uint32_t moduleOf(Symbol name, int depth);  // the module a paramset chain ends at, or 0
};

}  // namespace vams::elab
