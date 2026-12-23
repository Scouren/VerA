// The text of a run, on its way to the standard output.
#pragma once
#include <cstdio>
#include <string>
#include <string_view>

namespace vams::sim {

// The transcript of a run ($display and what else goes to the standard output) is kept in
// a string of the caller's. A process that prints one as its standard output (vamsc, a
// generated program) names it: what goes there is let out as it comes, through stdio, so
// a run that is stopped has shown what it did, and a long one does not keep it all. Any
// other string is kept (the analog transcript beside a VPI application: src/run/run.cpp).
void streamTranscript(std::string& standardOutput);   // one for the process; before its threads start
void toTranscript(std::string& to, std::string_view text);
void letOut(std::string& collected);   // written and cleared, if it is the standard output
void flushTranscript();                // out of stdio's buffer as well: before anything goes to the standard error
void printAll(std::string_view text, std::FILE* f);   // any bytes, 0 included

}  // namespace vams::sim
