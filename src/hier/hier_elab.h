// The elaborator of the analog hierarchy: the one with paramsets (elab/paramset_elab.h) and,
// through them, SPICE models (Annex E). Private to src/hier/.
#pragma once
#include <set>
#include <string>

#include "vams/elab/paramset_elab.h"

namespace vams::hier {

class HierElab : public elab::ParamsetElab {
 public:
  using elab::ParamsetElab::ParamsetElab;

  std::set<std::string> spiceNames;   // SPICE definitions (lower case), see spice.h
};

}  // namespace vams::hier
