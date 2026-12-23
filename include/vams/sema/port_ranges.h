// The ranges of the two declarations of a vector port (LRM 6.5.2.2), on the source: VA0640, VA0641.
#pragma once

namespace vams {
struct Compilation;
void checkPortRanges(Compilation& c);
}  // namespace vams
