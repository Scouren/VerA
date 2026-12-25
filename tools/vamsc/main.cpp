// vamsc: the command-line driver. All behaviour lives in the library (runCompiler), so
// that tests, the fuzzer and the benchmark exercise exactly what this binary runs.
#include <pthread.h>
#include <unistd.h>

#include <cstdio>
#include <new>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

int main(int argc, char** argv) {
  std::set_new_handler(vams::outOfMemory);
  std::vector<std::string> args(argv + 1, argv + argc);
  auto options = vams::parseArgs(args, argc > 0 ? argv[0] : "vamsc");
  if (!options) {
    std::fprintf(stderr, "vamsc: %s\n", options.error().c_str());
    return 2;
  }
#ifdef VAMS_STDLIB_DIR
  options->includeDirs.push_back(VAMS_STDLIB_DIR);   // searched last: disciplines.vams, constants.vams
#endif
  std::string out, err;
  vams::sim::streamTranscript(out);
  bool terminal = isatty(STDERR_FILENO) != 0 && std::getenv("NO_COLOR") == nullptr;
  // The LRM bounds no nesting depth, and the parser and every later stage recurse on the
  // source's nesting: the compiler runs on a stack of its own, large enough for
  // Parser::kMaxDepth (reserved, not committed, until used).
  struct Job {
    vams::Options& options;
    std::string &out, &err;
    bool terminal;
    int code = 2;
  } job{*options, out, err, terminal};
  pthread_attr_t attr;
  pthread_t thread;
  bool started = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
                 pthread_create(&thread, &attr, [](void* p) -> void* {
                   Job& j = *static_cast<Job*>(p);
                   j.code = vams::runCompiler(j.options, j.out, j.err, j.terminal);
                   return nullptr;
                 }, &job) == 0;
  pthread_attr_destroy(&attr);
  if (started) pthread_join(thread, nullptr);
  else job.code = vams::runCompiler(*options, out, err, terminal);
  int code = job.code;
  vams::sim::printAll(out, stdout);
  std::fflush(stdout);
  vams::sim::printAll(err, stderr);
  return code;
}
