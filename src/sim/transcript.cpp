// The standard output of a run (vams/sim/transcript.h). Alone in this file: every program
// with a testbench has it, and it needs nothing else of the library.
#include "vams/sim/transcript.h"

namespace vams::sim {

static std::string *streamed = nullptr, *beside = nullptr;  // to the standard output, to the standard error
void streamTranscript(std::string& standardOutput) {
  streamed = &standardOutput;
}
void printAll(std::string_view text, std::FILE* f) {
  std::fwrite(text.data(), 1, text.size(), f);
}
void letOut(std::string& collected) {
  if (collected.empty() || (&collected != streamed && &collected != beside)) return;
  if (&collected == beside) std::fflush(stdout);
  printAll(collected, &collected == beside ? stderr : stdout);
  collected.clear();
}
void toTranscript(std::string& to, std::string_view text) {
  if (&to != streamed) {
    to += text;
    return;
  }
  letOut(to);  // from before the run
  printAll(text, stdout);
}
void flushTranscript() {
  if (streamed) letOut(*streamed), std::fflush(stdout);
}

SideTranscript::SideTranscript(std::string& transcript, const std::string& standardOutput, std::string& err) {
  if (&standardOutput != streamed || beside) return;
  std::fflush(stdout);
  printAll(err, stderr);
  err.clear();
  beside = &transcript;
}
SideTranscript::~SideTranscript() {
  beside = nullptr;
}

}  // namespace vams::sim
