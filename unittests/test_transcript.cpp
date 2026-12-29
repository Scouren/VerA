// What a run has shown when it ends early, and in which order (toTranscript, vams/sim/transcript.h):
// through the vamsc binary and through a program it builds, as only a process has a standard output.
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "ut.h"

namespace {
namespace fs = std::filesystem;

struct Scratch {
  fs::path path = fs::temp_directory_path() / ("vamsc-transcript-" + std::to_string(getpid()));
  Scratch() { fs::create_directories(path); }
  ~Scratch() {
    std::error_code ignored;
    fs::remove_all(path, ignored);
  }
};
std::string slurp(const fs::path& p) {
  std::ostringstream s;
  s << std::ifstream(p, std::ios::binary).rdbuf();
  return s.str();
}
pid_t start(std::vector<std::string> args, const fs::path& out, const fs::path& err) {
  std::vector<char*> argv;
  for (std::string& a : args) argv.push_back(a.data());
  argv.push_back(nullptr);
  posix_spawn_file_actions_t files;
  posix_spawn_file_actions_init(&files);
  posix_spawn_file_actions_addopen(&files, 1, out.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_APPEND, 0644);
  if (out == err)
    posix_spawn_file_actions_adddup2(&files, 1, 2);
  else
    posix_spawn_file_actions_addopen(&files, 2, err.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
  pid_t pid = -1;
  if (posix_spawn(&pid, argv[0], &files, nullptr, argv.data(), environ) != 0) pid = -1;
  posix_spawn_file_actions_destroy(&files);
  return pid;
}
// The two ways to run a design: `vamsc --run`, and the program `vamsc --emit=exe` makes.
std::vector<std::vector<std::string>> routes(const Scratch& d, const std::string& design, const char* name = "t.v") {
  const fs::path src = d.path / name, program = d.path / "t.exe";
  std::ofstream(src) << design;
  const pid_t pid = start({VAMS_VAMSC, "-w", "--no-cache", "--emit=exe", "-o", program.string(), src.string()},
                          d.path / "cc.out", d.path / "cc.err");
  int status = -1;
  if (pid > 0) waitpid(pid, &status, 0);
  if (status != 0) ut::fail(__FILE__, __LINE__, "the program was not built: " + slurp(d.path / "cc.err"));
  return {{VAMS_VAMSC, "-w", "--run", src.string()}, {program.string()}};
}
}  // namespace

// SIGKILL: nothing in the process can still write. What $fflush let out is there, and what
// follows it is a beginning of the rest.
TEST(a_killed_run_has_shown_its_output_up_to_the_last_flush) {
  Scratch d;
  const std::string flushed = "first\nsecond\n";
  for (const auto& args : routes(d,
                                 "module t; initial begin $display(\"first\"); #1 $display(\"second\"); $fflush; "
                                 "$display(\"third\"); forever #1; end endmodule\n")) {
    const fs::path out = d.path / "out";
    const pid_t pid = start(args, out, d.path / "err");
    CHECK(pid > 0);
    if (pid <= 0) return;
    for (int k = 0; k < 3000 && slurp(out).size() < flushed.size() && waitpid(pid, nullptr, WNOHANG) == 0; ++k)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    const std::string text = slurp(out);
    CHECK(text.starts_with(flushed));
    CHECK(std::string("first\nsecond\nthird\n").starts_with(text));
  }
}

// Without $fflush, a long output leaves in pieces: it is not kept to the end.
TEST(a_long_output_leaves_while_the_run_goes_on) {
  Scratch d;
  for (const auto& args : routes(d,
                                 "module t; integer i; initial begin for (i = 0; i < 20000; i = i + 1) $display(\"line "
                                 "%0d\", i); forever #1; end endmodule\n")) {
    const fs::path out = d.path / "out";
    const pid_t pid = start(args, out, d.path / "err");
    CHECK(pid > 0);
    if (pid <= 0) return;
    for (int k = 0; k < 3000 && slurp(out).size() < 100000 && waitpid(pid, nullptr, WNOHANG) == 0; ++k)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    kill(pid, SIGKILL);
    waitpid(pid, nullptr, 0);
    CHECK(slurp(out).starts_with("line 0\nline 1\nline 2\n"));
    CHECK(slurp(out).size() >= 100000);
  }
}

// $display, $fdisplay to the standard output by both kinds of descriptor and to the standard
// error come in the order of their calls, and a zero byte is a byte like others.
TEST(the_transcript_keeps_the_order_and_every_byte) {
  Scratch d;
  const std::string want("a\0b\nmcd\nerror\nfd\nlast\n", 22);
  for (const auto& args : routes(d,
                                 "module t; reg [7:0] c; initial begin c = 0; $display(\"a%cb\", c); $fdisplay(1, "
                                 "\"mcd\"); $fdisplay(32'h8000_0002, \"error\"); "
                                 "$fdisplay(32'h8000_0001, \"fd\"); $display(\"last\"); end endmodule\n")) {
    const fs::path both = d.path / "both";
    const pid_t pid = start(args, both, both);
    int status = -1;
    if (pid > 0) waitpid(pid, &status, 0);
    CHECK_EQ(status, 0);
    CHECK(slurp(both) == want);
  }
}

// An analog run: what follows its last accepted point (here the checks of `//! acdyn`) is printed once.
TEST(the_end_of_an_analog_transcript_is_printed_once) {
  Scratch d;
  std::string first;
  for (const auto& args :
       routes(d,
              "//! analysis dc\n//! bias V(p) = 1\n//! acdyn (p,p) f=1 re=0 im=6.283185307179586\nnature Voltage; "
              "units = \"V\"; access = V; abstol = 1e-6; endnature\n"
              "nature Current; units = \"A\"; access = I; abstol = 1e-12; endnature\ndiscipline electrical; potential "
              "Voltage; flow Current; enddiscipline\n"
              "module t(p); inout p; electrical p; analog begin I(p) <+ V(p) + ddt(V(p)); $strobe(\"at %g\", V(p)); "
              "end endmodule\n",
              "t.va")) {
    const fs::path out = d.path / "out";
    const pid_t pid = start(args, out, d.path / "err");
    int status = -1;
    if (pid > 0) waitpid(pid, &status, 0);
    const std::string text = slurp(out);
    const size_t at = text.find("acdyn");
    CHECK(text.find("at 1\n") != std::string::npos);
    CHECK(at != std::string::npos && text.find("got=", at) != std::string::npos);
    size_t lines = 0;
    for (size_t k = 0; (k = text.find("acdyn", k)) != std::string::npos; ++k) ++lines;
    CHECK_EQ(lines, 2u);  // real and imaginary part
    if (first.empty()) first = text;
    CHECK(text == first);
  }
}

// Beside a VPI application the transcript goes to the standard error, and both in the order of
// the run: at each point the application's lines, then the point's.
TEST(the_transcript_beside_an_application_keeps_the_order) {
  Scratch d;
  if (std::system("cc --version > /dev/null 2>&1") != 0) return;
  const std::string app = (d.path / "app.so").string(), src = "tests/vpi/print_order_analog.va";
  CHECK_EQ(
      std::system(("cc -std=c99 -w -shared -fPIC -I include/vams/vpi -I tests/vpi tests/vpi/print_order_analog.c -o '" +
                   app + "'")
                      .c_str()),
      0);
  const fs::path both = d.path / "both";
  const pid_t pid = start({VAMS_VAMSC, "-w", "--run", "--vpi=" + app, src}, both, both);
  int status = -1;
  if (pid > 0) waitpid(pid, &status, 0);
  CHECK_EQ(status, 0);
  const std::string say = "vpi_printf\n";
  CHECK_EQ(slurp(both), say + "at 0\n" + say + "at 1e-09\n" + say + "at 2e-09\n");
}
