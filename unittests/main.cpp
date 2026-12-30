// Runs the tests whose names contain the argument: each in a process of its own (they set environment variables, name
// their directories by the process, and may crash), as many at a time as there are processors, or $VAMSC_TEST_JOBS.
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <thread>

#include "ut.h"

namespace {

using Clock = std::chrono::steady_clock;
struct Running {
  const char* name;
  std::FILE* output;
  Clock::time_point began;
};

pid_t start(const ut::Test& t, std::FILE* output) {
  std::cout.flush();
  std::fflush(nullptr);
  const pid_t pid = fork();
  if (pid != 0) return pid;
  dup2(fileno(output), 1);
  dup2(fileno(output), 2);
  t.fn();
  std::cout.flush();
  std::fflush(nullptr);
  std::exit(ut::failures ? 1 : 0);
}

void copyTo(std::ostream& out, std::FILE* from) {
  std::rewind(from);
  char buffer[4096];
  while (size_t n = std::fread(buffer, 1, sizeof buffer, from)) out.write(buffer, static_cast<std::streamsize>(n));
  std::fclose(from);
}

}  // namespace

int main(int argc, char** argv) {
  const char* filter = argc > 1 ? argv[1] : "";
  std::vector<ut::Test> tests;
  for (const ut::Test& t : ut::registry())
    if (std::strstr(t.name, filter)) tests.push_back(t);
  const char* asked = std::getenv("VAMSC_TEST_JOBS");
  const size_t jobs =
      std::max(1u, asked ? static_cast<unsigned>(std::atoi(asked)) : std::thread::hardware_concurrency());

  std::map<pid_t, Running> running;
  int failed = 0;
  std::pair<double, const char*> slowest{0, ""};
  for (size_t next = 0; next < tests.size() || !running.empty();) {
    if (next < tests.size() && running.size() < jobs) {
      std::FILE* output = std::tmpfile();
      const pid_t pid = output ? start(tests[next], output) : -1;
      if (pid < 0) {
        std::perror("vamsc-unittests");
        return 2;
      }
      running[pid] = {tests[next++].name, output, Clock::now()};
      continue;
    }
    int status = 0;
    const auto done = running.find(wait(&status));
    if (done == running.end()) continue;
    const Running& t = done->second;
    slowest = std::max(slowest, {std::chrono::duration<double>(Clock::now() - t.began).count(), t.name});
    copyTo(std::cout, t.output);
    if (status != 0) {
      ++failed;
      std::cout << "FAIL  " << t.name;
      if (WIFSIGNALED(status)) std::cout << " (" << strsignal(WTERMSIG(status)) << ")";
      std::cout << "\n";
    }
    running.erase(done);
  }
  std::cout << tests.size() << " unit tests, " << failed << " failed";
  if (tests.size() > 1) std::cout << std::format("; the slowest: {} ({:.1f} s)", slowest.second, slowest.first);
  std::cout << "\n";
  return failed ? 1 : 0;
}
