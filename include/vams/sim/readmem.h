// The data files of $readmemb and $readmemh (IEEE 1364-2005 17.2.8): white space and
// comments (`//`, `/* */`) between items; an item is a number in the base of the task
// (binary or hexadecimal digits, x, X, z, Z and _), or an address `@hex`.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

struct ReadmemItem {
  bool isAddress = false;
  uint64_t address = 0;   // isAddress
  LogicVec value;         // a data word, sized to the memory's word width
  uint32_t line = 1;
};

// Parses `text`. Returns "" or a description of the first error (with its line); the
// items before the error are in `items`.
std::string parseReadmem(std::string_view text, bool hex, uint32_t width, std::vector<ReadmemItem>& items);

}  // namespace vams::sim
