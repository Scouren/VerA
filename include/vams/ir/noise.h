// The structure of a module's noise generators, for the interpreter (AmirDevice::noise) and the
// kernels (cfgNoisePlan) alike: each contribution, in body order, names the noise calls its value
// depends on, left to right (through arguments, selects, phis and memory variables); a (branch,
// call) pair is a generator, a call is a source numbered by its first appearance.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "vams/ir/amir.h"

namespace vams {

struct NoiseStructure {
  struct Key {
    bool flow = false;
    uint32_t pos = 0, neg = 0;
    bool operator==(const Key&) const = default;
  };
  std::vector<Key> keys;              // the branches generators are on
  std::vector<uint32_t> keyOf;        // per instruction: the key a contribution adds to, or kNone32
  std::vector<uint32_t> sources;      // the noise calls, by first appearance
  struct Gen {
    uint32_t key = 0, source = 0;
    std::string row, col;             // VerA's names of unknowns: Z and two hex digits for anything but [A-Za-z0-9_]
  };
  std::vector<Gen> gens;
};
NoiseStructure noiseStructure(const AmirModule& m, const StringInterner& strings);

}  // namespace vams
