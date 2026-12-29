// The body of a process's main (driver/compilation.h, runCommand).
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include "vams/base/large_stack.h"
#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

namespace vams {

int runCommand(const std::function<int(std::string& out, std::string& err, bool terminal)>& command) {
  std::string out, err;
  const bool terminal = isatty(STDERR_FILENO) != 0 && std::getenv("NO_COLOR") == nullptr;
  int code = 2;
  sim::streamTranscript(out);
  onLargeStack([&] { code = command(out, err, terminal); });
  sim::printAll(out, stdout);
  std::fflush(stdout);
  sim::printAll(err, stderr);
  return code;
}

}  // namespace vams
