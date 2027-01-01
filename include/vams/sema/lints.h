// Warnings about the analog source that the LRM suggests but does not demand (kQuietGroups): VA0642, VA0643.
#pragma once

namespace vams {
struct Compilation;
void lintSource(Compilation& c);
}  // namespace vams
