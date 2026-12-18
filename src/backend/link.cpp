// The last step: objects in memory -> a file on disk. A static library is an `ar`
// archive; shared libraries and executables are linked by the system C compiler driver,
// which knows the platform's start-up files and library paths (the same division of
// labour as rustc and clang). Executables also link libvamsrt.a, the runtime that
// provides `main` (runtime/vams_main.c); OSDI libraries link libvamsosdi.a, the OSDI
// callbacks (runtime/vams_osdi.c).
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>

#include "vams/backend/codegen.h"

extern char** environ;

namespace vams {
namespace {

namespace fs = std::filesystem;

// Runs a program and waits for it; its output goes to `log`. Returns the exit status,
// or -1 if it could not be started.
int run(const std::vector<std::string>& args, const fs::path& log) {
  std::vector<char*> argv;
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_adddup2(&actions, 1, 2);
  pid_t pid = 0;
  int rc = posix_spawnp(&pid, argv[0], &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) return -1;
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

std::string slurp(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

std::string defaultOutputName(EmitKind kind, const std::string& firstInput) {
  std::string stem = fs::path(firstInput).stem().string();
  if (stem.empty()) stem = "out";
  switch (kind) {
    case EmitKind::StaticLib: return "lib" + stem + ".a";
    case EmitKind::SharedLib: return "lib" + stem + ".so";
    case EmitKind::Osdi: return stem + ".osdi";
    case EmitKind::Rtlil: return stem + ".il";
    case EmitKind::Executable:
    case EmitKind::None: break;
  }
  return stem;
}

std::expected<void, std::string> linkOutput(EmitKind kind, std::span<const std::string> objects, const std::string& output,
                                            const CodegenOptions& options, const TargetInfo& target) {
  std::string pattern = (fs::temp_directory_path() / "vamsc-XXXXXX").string();
  if (!mkdtemp(pattern.data())) return std::unexpected("cannot create a temporary directory in " + fs::temp_directory_path().string());
  fs::path dir = pattern;
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};

  std::vector<std::string> args;
  if (kind == EmitKind::StaticLib) {
    std::error_code ignored;
    if (fs::is_regular_file(output, ignored)) fs::remove(output, ignored);   // `ar` would add to an existing archive
    args = {options.archiver, "rcs", output};
  } else {
    args = {options.linker};
    if (kind == EmitKind::SharedLib || kind == EmitKind::Osdi) args.push_back("-shared");
    args.insert(args.end(), {"-o", output});
  }
  for (size_t i = 0; i < objects.size(); ++i) {
    fs::path file = dir / std::format("unit{}.o", i);
    std::ofstream out(file, std::ios::binary);
    out.write(objects[i].data(), static_cast<std::streamsize>(objects[i].size()));
    if (!out) return std::unexpected("cannot write " + file.string());
    args.push_back(file.string());
  }
  // An executable links the runtime that provides main; an OSDI library links the OSDI
  // callbacks (runtime/vams_osdi.c). Both are static libraries next to the compiler.
  // Executables and shared libraries also link libvamssim.a, the run-time library that
  // analog operators and system tasks call (runtime/vams_sim.h; C++, hence libstdc++);
  // only the members the kernels refer to are taken.
  std::string runtime = options.runtimeDir;
  if (const char* env = std::getenv("VAMSC_RUNTIME_DIR")) runtime = env;
#ifdef VAMS_RUNTIME_DIR
  if (runtime.empty()) runtime = VAMS_RUNTIME_DIR;
#endif
  auto library = [&](const char* name) -> std::expected<void, std::string> {
    fs::path lib = fs::path(runtime) / name;
    if (!fs::exists(lib)) return std::unexpected("cannot find the runtime library `" + lib.string() + "` (set --runtime-dir or $VAMSC_RUNTIME_DIR)");
    args.push_back(lib.string());
    return {};
  };
  if (kind == EmitKind::Executable || kind == EmitKind::Osdi)
    if (auto ok = library(kind == EmitKind::Osdi ? "libvamsosdi.a" : "libvamsrt.a"); !ok) return std::unexpected(ok.error());
  if (kind == EmitKind::Executable)   // the testbench runner (runtime/vams_tb.cpp), taken only by a program that embeds a testbench
    if (auto ok = library("libvamstb.a"); !ok) return std::unexpected(ok.error());
  // The device contract (runtime/vams_device.c): every descriptor points at its functions.
  if (kind != EmitKind::StaticLib)
    if (auto ok = library("libvamsdev.a"); !ok) return std::unexpected(ok.error());
  if (kind == EmitKind::Osdi) args.push_back("-Wl,--exclude-libs,libvamssim.a:libvamsdev.a");   // the run-time libraries stay hidden: OSDI's symbols only
  // The run time of compiled digital Verilog: the digital half of a mixed-signal testbench.
  if (kind == EmitKind::Executable || kind == EmitKind::SharedLib)
    if (auto ok = library("libvamsdig.a"); !ok) return std::unexpected(ok.error());
  if (kind == EmitKind::Executable || kind == EmitKind::SharedLib || kind == EmitKind::Osdi) {
    if (auto ok = library("libvamssim.a"); !ok) return std::unexpected(ok.error());
    args.insert(args.end(), {"-Wl,--push-state,--as-needed", "-lstdc++", "-Wl,--pop-state"});
  }
  if (kind == EmitKind::Executable) args.insert(args.end(), {"-Wl,--push-state,--as-needed", "-ldl", "-Wl,--pop-state"});   // --device=lib|osdi: dlopen
#ifdef VAMS_SANITIZE_LINK
  if (kind != EmitKind::StaticLib) args.push_back("-fsanitize=address,undefined");   // the runtime's C++ was built with them (./check.sh --sanitize)
#endif
  if (kind != EmitKind::StaticLib) {
    if (target.libmvec) args.push_back("-lmvec");   // the vector math the kernels call
    args.push_back("-lm");
  }
  fs::path log = dir / "link.log";
  int status = run(args, log);
  if (status == 0) return {};
  std::string command;
  for (const std::string& a : args) command += (command.empty() ? "" : " ") + a;
  if (status < 0) return std::unexpected("cannot run `" + args[0] + "` (needed to produce `" + output + "`)");
  return std::unexpected(std::format("`{}` failed with status {}:\n{}\ncommand: {}", args[0], status, slurp(log), command));
}

}  // namespace vams

#include "digital_gen.h"

namespace vams::be {
// A compiled digital design: its object, the run time of compiled digital Verilog
// (libvamsdig.a, which provides `vams_dig_main`; the object has `main`), vamssim, C++.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output, const CodegenOptions& options,
                                                    const TargetInfo&) {
  std::string pattern = (fs::temp_directory_path() / "vamsc-XXXXXX").string();
  if (!mkdtemp(pattern.data())) return std::unexpected("cannot create a temporary directory in " + fs::temp_directory_path().string());
  fs::path dir = pattern;
  struct Cleanup {
    fs::path dir;
    ~Cleanup() {
      std::error_code ignored;
      fs::remove_all(dir, ignored);
    }
  } cleanup{dir};
  std::vector<std::string> args{options.linker, "-o", output};
  for (size_t i = 0; i < objects.size(); ++i) {
    fs::path file = dir / std::format("unit{}.o", i);
    std::ofstream out(file, std::ios::binary);
    out.write(objects[i].data(), static_cast<std::streamsize>(objects[i].size()));
    if (!out) return std::unexpected("cannot write " + file.string());
    args.push_back(file.string());
  }
  std::string runtime = options.runtimeDir;
  if (const char* env = std::getenv("VAMSC_RUNTIME_DIR")) runtime = env;
#ifdef VAMS_RUNTIME_DIR
  if (runtime.empty()) runtime = VAMS_RUNTIME_DIR;
#endif
  for (const char* name : {"libvamsdig.a", "libvamssim.a"}) {
    fs::path lib = fs::path(runtime) / name;
    if (!fs::exists(lib)) return std::unexpected("cannot find the runtime library `" + lib.string() + "` (set --runtime-dir or $VAMSC_RUNTIME_DIR)");
    args.push_back(lib.string());
  }
  args.insert(args.end(), {"-lstdc++", "-lm"});
#ifdef VAMS_SANITIZE_LINK
  args.push_back("-fsanitize=address,undefined");   // the runtime's C++ was built with them (./check.sh --sanitize)
#endif
  fs::path log = dir / "link.log";
  int status = run(args, log);
  if (status == 0) return {};
  std::string command;
  for (const std::string& a : args) command += (command.empty() ? "" : " ") + a;
  if (status < 0) return std::unexpected("cannot run `" + args[0] + "` (needed to produce `" + output + "`)");
  return std::unexpected(std::format("`{}` failed with status {}:\n{}\ncommand: {}", args[0], status, slurp(log), command));
}
}  // namespace vams::be
