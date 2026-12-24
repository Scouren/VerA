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
// other string is kept.
void streamTranscript(std::string& standardOutput);   // one for the process; before its threads start
void toTranscript(std::string& to, std::string_view text);
void letOut(std::string& collected);   // written and cleared, if it is the standard output (or a SideTranscript's)
void flushTranscript();                // out of stdio's buffer as well: before anything goes to the standard error
void printAll(std::string_view text, std::FILE* f);   // any bytes, 0 included

// Beside a VPI application the standard output is the application's and the transcript of the
// analog run goes to the standard error. If the process prints `standardOutput`, that is
// done as the run goes on as well, after what `err` has so far; else `transcript` is kept.
// What is left of it at the end is the caller's.
class SideTranscript {
 public:
  SideTranscript(std::string& transcript, const std::string& standardOutput, std::string& err);
  SideTranscript(const SideTranscript&) = delete;
  ~SideTranscript();
};

}  // namespace vams::sim
