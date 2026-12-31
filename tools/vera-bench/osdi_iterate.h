// What a simulator does with an OSDI device at every iterate, for the counted run of the speed gate (gate.cpp).
#pragma once
#include <functional>
#include <string>

namespace vams::bench {

// Loads the library, sets one instance up and hands `count` iterates of each kind to `section`:
// ("dc", run) and ("tran", run). False with a message in `error`.
bool osdiIterates(const std::string& library, int count,
                  const std::function<void(const char* kind, const std::function<void()>& run)>& section,
                  std::string& error);

}  // namespace vams::bench
