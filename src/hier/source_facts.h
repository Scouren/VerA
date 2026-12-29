// What the hierarchy stage reads from the source before it is elaborated. Private to src/hier/.
#pragma once
#include <string>
#include <string_view>
#include <unordered_set>

namespace vams {
struct Compilation;
}

namespace vams::hier {

// The values that a testbench (`//! param`) or --param gives parameters of the top level become their defaults
// (testbench_params.cpp). `only`: these parameters alone.
void addTestbenchOverrides(Compilation& c, const std::unordered_set<std::string>* only = nullptr);

// Compilation::shapeNames: the parameters the structure of the design depends on (shape_params.cpp).
void collectShapeNames(Compilation& c);

// Whether a string literal has the name of the scope it stands in, `%m` (LRM 9.4.4).
inline bool showsScope(std::string_view literal) {
  return literal.find("%m") != std::string_view::npos || literal.find("%M") != std::string_view::npos;
}

}  // namespace vams::hier
