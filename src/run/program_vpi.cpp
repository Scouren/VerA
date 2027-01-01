#include "program_vpi.h"

#include <cstdio>
#include <cstring>
#include <new>

#include "../vpi/vpi.h"
#include "vams/run/digital_run.h"
#include "vams/driver/compilation.h"
#include "vams/sim/transcript.h"

namespace vams {
namespace {
void put(std::string& to, uint64_t n) {
  to.append(reinterpret_cast<const char*>(&n), sizeof n);
}
void put(std::string& to, std::string_view text) {
  put(to, text.size());
  to += text;
}
uint64_t number(const char*& at) {
  uint64_t n;
  std::memcpy(&n, at, sizeof n);
  at += sizeof n;
  return n;
}
std::string text(const char*& at) {
  const uint64_t n = number(at);
  at += n;
  return std::string(at - n, n);
}
}  // namespace

std::string VpiProgram::write(const FileTable& files) const {
  std::string blob;
  for (const auto* list : {&args, &applications}) {
    put(blob, list->size());
    for (const std::string& a : *list) put(blob, a);
  }
  put(blob, hash);
  put(blob, files.dir);
  put(blob, files.files.size());
  for (const auto& [name, file] : files.files) {
    put(blob, name);
    put(blob, file.has_value());
    if (file) put(blob, *file);
  }
  return blob;
}

void VpiProgram::read(const char* at, FileTable& files) {
  for (auto* list : {&args, &applications}) {
    list->resize(number(at));
    for (std::string& a : *list) a = text(at);
  }
  hash = number(at);
  files.dir = text(at);
  for (uint64_t n = number(at); n; --n) {
    std::optional<std::string>& file = files.files[text(at)];
    if (number(at)) file = text(at);
  }
}

int runVpiProgram(const char* blob, int argc, char** argv,
                  const std::function<int(const Options&, const VpiProgram&, std::string&, std::string&, bool)>& run) {
  std::set_new_handler(outOfMemory);
  static FileTable files;
  VpiProgram program;
  program.read(blob, files);
  files.only = true;
  fileTable = &files;
  auto usage = [&](const std::string& why) {
    std::fprintf(stderr, "%s: %s\n", argv[0], why.c_str());
    return 2;
  };
  std::vector<std::string> args = program.args;
  args.insert(args.begin(), "--run");
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (!a.starts_with("+") && !a.starts_with("--vpi=") && !a.starts_with("--protect-") && !a.starts_with("--param=") &&
        !a.starts_with("--tolerance="))
      return usage("unknown argument `" + std::string(a) +
                   "` (expected --vpi=<lib.so>, --param=<name>=<value>, --tolerance=<operands>, --protect-key=<key> or "
                   "a +plusarg)");
    args.emplace_back(a);
  }
  auto options = parseArgs(args);
  if (!options) return usage(options.error());
  if (options->vpi.empty()) options->vpi = program.applications;
  vpi::Vpi::get().argv = {argv[0]};
  return runCommand(
      [&](std::string& out, std::string& err, bool terminal) { return run(*options, program, out, err, terminal); });
}

}  // namespace vams

extern "C" int vams_vpi_main(const vams::dig::vd_program* code, const char* blob, int argc, char** argv) {
  return vams::runVpiProgram(blob, argc, argv,
                             [&](const vams::Options& o, const vams::VpiProgram& p, std::string& out, std::string& err,
                                 bool terminal) { return vams::runDigital(o, out, err, terminal, code, p.hash); });
}
