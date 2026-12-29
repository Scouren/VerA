// The natures and disciplines of a source (LRM 3.6), read from the syntax tree: what the flattener has to
// know of them before sema does.
#pragma once
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "hier_elab.h"

namespace vams::hier {

struct DiscInfo {
  Symbol potential, flow;  // base natures (derived natures followed to their root)
  Symbol potentialAccess, flowAccess;
  bool discrete = false;
};

class DisciplineTable {
 public:
  void read(const elab::Elaborator& el);

  const DiscInfo* find(Symbol discipline) const {  // null: not declared
    auto it = discs_.find(discipline.v);
    return it == discs_.end() ? nullptr : &it->second;
  }
  bool compatible(Symbol a, Symbol b) const;
  bool bindsNature(Symbol discipline) const {
    const DiscInfo* d = find(discipline);
    return d && (d->potential.valid() || d->flow.valid());
  }
  // `access` is an access function of the discipline (of its natures or the natures they derive from).
  bool ownAccess(const DiscInfo& di, Symbol access) const;
  bool potentialAccess(Symbol name) const { return potentialAccess_.contains(name.v); }
  bool flowAccess(Symbol name) const { return flowAccess_.contains(name.v); }

 private:
  Symbol baseNature(Symbol n) const;
  Symbol accessFunction(Symbol nature) const;
  std::string unitsOf(Symbol nature) const;
  std::unordered_map<uint32_t, DiscInfo> discs_;         // by discipline
  std::unordered_map<uint32_t, uint32_t> natureParent_;  // nature -> parent nature
  std::unordered_map<uint32_t, uint32_t> accessOf_;      // nature -> access function
  std::unordered_map<uint32_t, std::string> unitsOf_;    // nature -> its `units` (as written)
  // access functions of natures bound as a flow, a potential
  std::unordered_set<uint32_t> flowAccess_, potentialAccess_;
};

}  // namespace vams::hier
