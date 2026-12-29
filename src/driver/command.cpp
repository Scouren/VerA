#include <pthread.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>

#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

namespace vams {

int runCommand(const std::function<int(std::string& out, std::string& err, bool terminal)>& command) {
  // The LRM bounds no nesting depth, and the parser and every later stage recurse on the
  // source's nesting: the compiler runs on a stack of its own, large enough for
  // Parser::kMaxDepth (reserved, not committed, until used).
  struct Job {
    const std::function<int(std::string&, std::string&, bool)>& command;
    std::string out, err;
    bool terminal = isatty(STDERR_FILENO) != 0 && std::getenv("NO_COLOR") == nullptr;
    int code = 2;
    void run() { code = command(out, err, terminal); }
  } job{command, {}, {}};
  sim::streamTranscript(job.out);
  pthread_attr_t attr;
  pthread_t thread;
  bool started = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
                 pthread_create(
                     &thread, &attr,
                     [](void* p) -> void* {
                       static_cast<Job*>(p)->run();
                       return nullptr;
                     },
                     &job) == 0;
  pthread_attr_destroy(&attr);
  if (started)
    pthread_join(thread, nullptr);
  else
    job.run();
  sim::printAll(job.out, stdout);
  std::fflush(stdout);
  sim::printAll(job.err, stderr);
  return job.code;
}

}  // namespace vams
