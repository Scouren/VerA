// The last step: objects in memory -> a file on disk. A static library is an `ar` archive,
// written here; programs and shared libraries are linked by lld alone where all is there that
// it needs, as in a release (withoutDriver), else by the system C compiler driver, which knows
// the platform's start-up files and library paths, with lld when it is installed (about half
// the time of GNU ld) and the driver's own linker when not. Executables also link libvamsrt.a,
// the runtime that provides `main` (runtime/vams_main.c); OSDI libraries link libvamsosdi.a,
// the OSDI callbacks (runtime/vams_osdi.c).
//
// Link-time optimisation: an object that is ThinLTO bitcode (llvm_compile.cpp: a module that
// calls the run-time library) is linked by lld with the bitcode build of the run-time
// libraries (<runtime dir>/lto), so that vams_op_*, vams_sys_* and the digital kernel's
// helpers inline into the kernels. If that link fails, the bitcode is compiled here and
// linked with the ordinary libraries: LTO never is the reason a build fails.
//
// The object cache also keeps linked outputs: the key is every object, every library and
// the tools (Linker::resultKey).
#include <elf.h>
#include <fcntl.h>
#include <link.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <thread>

#include "digital_gen.h"
#include "llvm_unit.h"
#include "object_cache.h"
#include "vams/backend/codegen.h"

extern char** environ;

namespace vams {
namespace {

namespace fs = std::filesystem;
using be::Hash256;
using be::Hasher;
using be::ObjectCache;

// Runs a program in `dir` and waits for it; its output goes to `log`. Returns the exit
// status, 128 + the signal that ended it, or -1 if it could not be started.
// `program`: its file, where that is not args[0].
int run(const std::vector<std::string>& args, const fs::path& dir, const fs::path& log, std::string program = {}) {
  if (program.empty()) program = args[0];
  std::vector<char*> argv;
  for (const std::string& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 1, log.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  posix_spawn_file_actions_adddup2(&actions, 1, 2);
  posix_spawn_file_actions_addchdir_np(&actions, dir.c_str());
  pid_t pid = 0;
  int rc = posix_spawnp(&pid, program.c_str(), &actions, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  if (rc != 0) return -1;
  int status = 0;
  while (waitpid(pid, &status, 0) < 0)
    if (errno != EINTR) return -1;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

std::string slurp(const fs::path& p) {
  std::ifstream in(p, std::ios::binary | std::ios::ate);
  std::string text;
  if (const std::streamoff size = in ? std::streamoff(in.tellg()) : -1;
      size > 0) {  // in one read: run-time libraries are megabytes
    text.resize(static_cast<size_t>(size));
    in.seekg(0).read(text.data(), size);
    text.resize(static_cast<size_t>(in.gcount()));
  }
  return text;
}

// A program as the shell finds it; empty if there is none.
std::string findProgram(const std::string& name) {
  if (name.find('/') != std::string::npos) return ::access(name.c_str(), X_OK) == 0 ? name : std::string();
  const char* path = std::getenv("PATH");
  for (std::string_view rest = path ? path : ""; !rest.empty();) {
    size_t colon = rest.find(':');
    fs::path p = fs::path(rest.substr(0, colon)) / name;
    if (std::error_code ec; fs::is_regular_file(p, ec) && ::access(p.c_str(), X_OK) == 0) return p.string();
    rest = colon == std::string_view::npos ? std::string_view() : rest.substr(colon + 1);
  }
  return {};
}

struct TempDir {
  fs::path path;
  std::string error;
  TempDir() {
    const char* named = nullptr;  // (std::filesystem looks at the same four, and throws where the folder is not there)
    for (const char* name : {"TMPDIR", "TMP", "TEMP", "TEMPDIR"})
      if (const char* value = named ? nullptr : std::getenv(name); value && *value) named = value;
    std::error_code ec;
    const fs::path in = fs::absolute(named ? named : "/tmp", ec);
    std::string pattern = (in / "vera-XXXXXX").string();
    if (mkdtemp(pattern.data()))
      path = pattern;
    else
      error = std::format("cannot make a temporary folder in `{}` ($TMPDIR names another): {}", in.string(),
                          std::strerror(errno));
  }
  ~TempDir() {
    std::error_code ignored;
    if (!path.empty()) fs::remove_all(path, ignored);
  }
  TempDir(const TempDir&) = delete;
};

// Whether a link of `size` bytes that ended so wanted room in `folder`. lld writes its output through memory, and where the disk is full
// the system ends it (SIGBUS): what it says then is where it stood, or nothing.
bool lackedRoom(int status, const std::string& log, const fs::path& folder, size_t size) {
  std::error_code ec;
  return status == 128 + SIGBUS ||
         (!log.contains("error: ") && fs::space(folder, ec).available < size + (size_t(1) << 20));
}

bool isBitcode(std::string_view object) {
  return object.starts_with("BC\xC0\xDE");
}

fs::path runtimeDir(const CodegenOptions& options) {
  std::string runtime = options.runtimeDir;
  if (const char* env = std::getenv("VERA_RUNTIME_DIR")) runtime = env;
  std::error_code none;
  // An installation works where it lies: bin/vera, lib/vera.
  const fs::path own = fs::read_symlink("/proc/self/exe", none).parent_path().parent_path() / "lib" / "vera";
  if (runtime.empty() && fs::exists(own / "libvamsrt.a", none)) runtime = own.string();
#ifdef VAMS_RUNTIME_DIR
  if (runtime.empty()) runtime = VAMS_RUNTIME_DIR;
#endif
  std::error_code ec;
  fs::path p = fs::absolute(runtime, ec);
  return ec ? fs::path(runtime) : p;
}

// ---- a static library -------------------------------------------------------------------------
// The bytes `ar rcsD` writes: a symbol table, then the objects as unit<k>.o. Empty if an
// object is not what the table can be read from (then `ar` does it).
std::string archiveOf(std::span<const std::string> objects) {
  std::vector<std::pair<size_t, std::string_view>> symbols;  // object, global symbol it defines
  for (size_t k = 0; k < objects.size(); ++k) {
    std::string_view o = objects[k];
    Elf64_Ehdr eh;
    if (o.size() < sizeof eh || std::memcmp(o.data(), ELFMAG, SELFMAG) != 0 || o[EI_CLASS] != ELFCLASS64 ||
        o[EI_DATA] != ELFDATA2LSB)
      return {};
    std::memcpy(&eh, o.data(), sizeof eh);
    auto section = [&](size_t i) {
      Elf64_Shdr sh{};
      if (eh.e_shoff + (i + 1) * sizeof sh <= o.size())
        std::memcpy(&sh, o.data() + eh.e_shoff + i * sizeof sh, sizeof sh);
      return sh;
    };
    for (size_t i = 0; i < eh.e_shnum; ++i) {
      Elf64_Shdr sh = section(i);
      if (sh.sh_type != SHT_SYMTAB) continue;
      Elf64_Shdr names = section(sh.sh_link);
      if (sh.sh_offset + sh.sh_size > o.size() || names.sh_offset + names.sh_size > o.size()) return {};
      for (size_t s = sh.sh_info; s < sh.sh_size / sizeof(Elf64_Sym); ++s) {  // sh_info: the first global one
        Elf64_Sym sym;
        std::memcpy(&sym, o.data() + sh.sh_offset + s * sizeof sym, sizeof sym);
        if (sym.st_shndx == SHN_UNDEF || sym.st_name >= names.sh_size) continue;
        symbols.emplace_back(k, std::string_view(o.data() + names.sh_offset + sym.st_name));
      }
    }
  }
  auto header = [](const std::string& name, size_t size, const char* mode) {
    return std::format("{:<16}{:<12}{:<6}{:<6}{:<8}{:<10}`\n", name, 0, 0, 0, mode, size);
  };
  size_t table = 4 + 4 * symbols.size();
  for (auto& [k, s] : symbols) table += s.size() + 1;
  table += table % 2;
  std::vector<size_t> at;
  size_t offset = 8 + (symbols.empty() ? 0 : 60 + table);
  for (const std::string& o : objects) {
    at.push_back(offset);
    offset += 60 + o.size() + o.size() % 2;
  }
  if (offset > 0xffffffffu) return {};
  std::string out = "!<arch>\n";
  out.reserve(offset);
  if (!symbols.empty()) {
    auto be32 = [&](size_t v) {
      for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>(v >> shift));
    };
    out += header("/", table, "0");
    size_t begin = out.size();
    be32(symbols.size());
    for (auto& [k, s] : symbols) be32(at[k]);
    for (auto& [k, s] : symbols) out.append(s).push_back('\0');
    out.resize(begin + table, '\0');
  }
  for (size_t k = 0; k < objects.size(); ++k) {
    out += header(std::format("unit{}.o/", k), objects[k].size(), "644");
    out += objects[k];
    if (objects[k].size() % 2) out.push_back('\n');
  }
  return out;
}

// ---- the link ------------------------------------------------------------------------------------
struct LinkPlan {
  bool driver = true;                  // linked by the C compiler; false: by lld itself, whose flags these then are
  std::vector<std::string> before;     // -shared
  std::vector<std::string> libraries;  // run-time libraries, by file name
  std::vector<std::string> after;      // system libraries and flags
};

// The objects as files in `dir`, and their names to `args`: relative ones, so that nothing of the directory gets into
// the output.
std::expected<void, std::string> writeObjects(std::span<const std::string> objects, const fs::path& dir,
                                              std::vector<std::string>& args) {
  for (size_t i = 0; i < objects.size(); ++i) {
    args.push_back(std::format("unit{}.o", i));
    if (auto ok = writeOutput((dir / args.back()).string(), objects[i], false); !ok) return ok;
  }
  return {};
}

// The system's libraries whose names begin with one of `names`, as this process has them loaded.
std::vector<std::string> loadedLibraries(std::vector<std::string_view> names) {
  struct Search {
    std::vector<std::string_view> names;
    std::vector<std::string> found;
  } search{std::move(names), {}};
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t, void* data) {
        Search& s = *static_cast<Search*>(data);
        std::string_view path = info->dlpi_name ? info->dlpi_name : "";
        std::string_view name = path.substr(path.rfind('/') + 1);
        if (std::ranges::any_of(s.names, [&](std::string_view n) { return name.starts_with(n); }))
          s.found.emplace_back(path);
        return 0;
      },
      &search);
  std::ranges::sort(search.found);
  return search.found;
}

// What the link reads besides the objects and the run-time libraries: the driver, the
// linkers, the C and C++ libraries (this process has the same ones loaded), the environment.
std::string toolIdentity(const CodegenOptions& options, const std::string& lld) {
  std::string s = "cc " + be::fileIdentity(findProgram(options.linker)) + "|ld " + be::fileIdentity(findProgram("ld")) +
                  "|lld " + (lld.empty() ? std::string("-") : be::fileIdentity(lld));
  for (const std::string& l : loadedLibraries({"libc.so", "libm.so", "libstdc++.so", "ld-linux"}))
    s += "|" + be::fileIdentity(fs::path(l));
  for (const char* name : {"LIBRARY_PATH", "COMPILER_PATH", "GCC_EXEC_PREFIX", "LD_RUN_PATH", "LDEMULATION",
                           "SOURCE_DATE_EPOCH", "CCC_OVERRIDE_OPTIONS"})
    if (const char* v = std::getenv(name)) s += std::format("|{}={}", name, v);
  return s;
}

unsigned lldMajor(const std::string& path, ObjectCache* cache);

// Whether machine code has a vpternlog that keeps lanes by a mask, the instruction LLVM before 23 gets wrong
// for a masked merge of bits (llvm_compile.cpp avoidMaskedMerge). A module's own code is rewritten
// before it can; what the link optimiser makes by inlining across modules is not, so its result is
// looked at. Any instruction of the kind counts, and so may, once in millions of bytes, other bytes that
// look like one: the price is a link without LTO, whose code goes through the rewrite.
bool maskedTernlog(std::string_view elf) {
  Elf64_Ehdr eh;
  if (elf.size() < sizeof eh) return false;
  std::memcpy(&eh, elf.data(), sizeof eh);
  if (std::memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0 || eh.e_machine != EM_X86_64) return false;
  for (unsigned i = 0; i < eh.e_shnum; ++i) {
    Elf64_Shdr sh;
    if (eh.e_shoff + (i + 1) * sizeof sh > elf.size()) return false;
    std::memcpy(&sh, elf.data() + eh.e_shoff + i * sizeof sh, sizeof sh);
    if (sh.sh_type != SHT_PROGBITS || !(sh.sh_flags & SHF_EXECINSTR) || sh.sh_offset + sh.sh_size > elf.size())
      continue;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(elf.data()) + sh.sh_offset;
    for (uint64_t k = 0; k + 6 < sh.sh_size; ++k)  // EVEX.66.0F3A 25 with a mask register, merging
      if (p[k] == 0x62 && (p[k + 1] & 0x0f) == 0x03 && (p[k + 2] & 0x07) == 0x05 && (p[k + 3] & 0x07) != 0 &&
          !(p[k + 3] & 0x80) && p[k + 4] == 0x25)
        return true;
  }
  return false;
}

// The C++ library that the run-time libraries were compiled with, if a release brings it along: the system's may be older.
std::string ownCxx(const CodegenOptions& options) {
  const fs::path archive = runtimeDir(options) / "libstdc++.a";
  std::error_code ec;
  return fs::exists(archive, ec) ? archive.string() : std::string();
}
// ... for a library: ours and nobody sees it, so that a C compiler without a C++ one can link; else the system's.
std::vector<std::string> libraryCxx(const CodegenOptions& options) {
  if (const std::string own = ownCxx(options); !own.empty())
    return {own, "-Wl,--exclude-libs,libstdc++.a", "-Wl,--gc-sections"};
  return {"-Wl,--push-state,--as-needed", "-lstdc++", "-Wl,--pop-state"};
}

// Makes `plan` one for lld alone, if all is there that the C compiler would add: an lld, and beside the run-time libraries
// libvamsstart.a and GCC's own, of the version that compiled them, as a release has them (tools/release/stage.sh).
// The C library is the system's, which this process has loaded: the output names it, and the loader for thread-local
// storage, as far as it uses them. A driver that the user names (--linker) is taken at their word.
bool withoutDriver(LinkPlan& plan, bool shared, const CodegenOptions& options, const TargetInfo& target) {
  if (options.linker != CodegenOptions().linker || !options.services || options.services->lld.empty()) return false;
  const fs::path own = runtimeDir(options);
  std::error_code ec;
  for (const char* file : {"libvamsstart.a", "libstdc++.a", "libgcc.a", "libgcc_eh.a"})
    if (!fs::exists(own / file, ec)) return false;
  const std::vector<std::string> c = loadedLibraries({"libc.so", "libm.so"}), loader = loadedLibraries({"ld-linux"});
  if (c.size() != 2 || loader.size() != 1) return false;
  plan.driver = false;
  plan.before = {"--eh-frame-hdr", "--gc-sections", "-z", "defs"};
  if (shared)
    plan.before.insert(plan.before.end(), {"-shared", "--entry=0"});  // no _start, or it would stay and want main
  else
    plan.before.insert(plan.before.end(), {"-pie", "--dynamic-linker", loader[0]});
  if (target.triple.starts_with("aarch64")) plan.before.push_back("--fix-cortex-a53-843419");  // as Ubuntu's GCC does
  plan.before.insert(plan.before.end(), {"--whole-archive", (own / "libvamsstart.a").string(), "--no-whole-archive"});
  for (const char* library : {"libstdc++.a", "libgcc.a", "libgcc_eh.a"}) plan.after.push_back((own / library).string());
  plan.after.insert(plan.after.end(),
                    {"--exclude-libs=libstdc++.a:libgcc.a:libgcc_eh.a", "--as-needed", c[0], c[1], loader[0]});
  return true;
}

// The C++ library of a program: libstdc++.a where the driver has it (half of a short run
// was the dynamic linker's work for the shared one), of which only the parts in use stay.
// GCC's Runtime Library Exception 3.1 allows it, with libgcc's unwinder, in any program;
// libc stays shared.
void programCxx(LinkPlan& plan, const CodegenOptions& options) {
#ifndef VAMS_SANITIZE_LINK
  ObjectCache* cache = options.services ? options.services->cache : nullptr;
  const std::string at = findProgram(options.linker);
  const Hash256 key =
      Hasher().field("vera-libstdc++-1").field(at.empty() ? options.linker : be::fileIdentity(at)).finish();
  std::vector<std::string> known;
  std::string archive = ownCxx(options);
  if (!archive.empty()) {
  } else if (cache && cache->get(ObjectCache::Kind::Probe, key, known) && known.size() == 1) {
    archive = known[0];
  } else if (TempDir dir; dir.error.empty() &&
                          run({options.linker, "-print-file-name=libstdc++.a"}, dir.path, dir.path / "log") == 0) {
    archive = slurp(dir.path / "log");
    while (!archive.empty() && std::isspace(static_cast<unsigned char>(archive.back()))) archive.pop_back();
    if (cache) cache->put(ObjectCache::Kind::Probe, key, archive);
  }
  std::error_code ec;
  if (archive.starts_with('/') && fs::exists(archive, ec)) {  // a driver without it prints the bare name
    plan.after.insert(plan.after.end(), {archive, "-static-libgcc", "-Wl,--gc-sections"});
    return;
  }
#else
  (void)options;
#endif
  plan.after.insert(plan.after.end(), {"-Wl,--push-state,--as-needed", "-lstdc++", "-Wl,--pop-state"});
}

// The rest of `plan`, beside its run-time libraries: what every program or library of C++ is linked with, and `flags`, as
// the linker takes them.
void addSystem(LinkPlan& plan, bool shared, const std::vector<std::string>& flags, const CodegenOptions& options,
               const TargetInfo& target) {
  if (!withoutDriver(plan, shared, options, target)) {
    if (shared) {
      plan.before.push_back("-shared");
      plan.after = libraryCxx(options);
    } else {
      programCxx(plan, options);
      plan.after.insert(plan.after.end(), {"-Wl,--push-state,--as-needed", "-ldl", "-Wl,--pop-state"});  // dlopen
    }
#ifdef VAMS_SANITIZE_LINK
    plan.after.push_back(
        "-fsanitize=address,undefined");  // the runtime's C++ was built with them (./check.sh --sanitize)
#endif
    plan.after.push_back("-lm");
  }
  for (const std::string& flag : flags) plan.before.push_back(plan.driver ? "-Wl," + flag : flag);
}

namespace {

// One link: with LTO if objects are bitcode, else or when that fails with machine code; with lld if there is one.
class Linker {
 public:
  using Result = std::expected<void, std::string>;
  Linker(const LinkPlan& p, std::span<const std::string> objects, const std::string& to, const CodegenOptions& o,
         const TargetInfo& t)
      : plan(p),
        given(objects),
        output(to),
        options(o),
        target(t),
        services(o.services ? *o.services : kNone),
        cache(services.cache),
        jobs(services.threads ? services.threads->size() : 1),
        lld(services.lld),
        linked(objects),
        lto(std::ranges::any_of(objects, isBitcode)) {
    absolute = fs::absolute(output, ec).string();
    driver = options.linker;  // the link runs in its own directory
    if (driver.find('/') != std::string::npos) driver = fs::absolute(driver, ec).string();
  }

  Result run() {
    if (lto && lld.empty())
      if (Result ok = withoutLto(); !ok) return ok;
    if (Result ok = findLibraries(); !ok) return ok;
    Hash256 key;
    std::vector<std::string> known;
    if (cache) {
      key = resultKey();
      if (cache->get(ObjectCache::Kind::Link, key, known) && known.size() == 1 && !cache->verifying())
        return writeOutput(output, known[0], true);
    }
    dir.emplace();
    if (!dir->error.empty()) return std::unexpected(dir->error);

    Result ok = attempt(!lld.empty());
    if (ok && lto && target.avx512 && be::wrongMaskedMerge(lldMajor(lld, cache)) && maskedTernlog(slurp(output)))
      ok = std::unexpected("the code of the link has a masked vpternlog");
    bool fellBack = false;
    if (!ok && lto) {
      if (Result done = withoutLto(); !done) return done;
      if (Result found = findLibraries(); !found) return found;
      fellBack = true;
      ok = attempt(!lld.empty());
    }
    if (!ok && plan.driver && !lld.empty()) {  // a driver that does not know -fuse-ld=lld
      fellBack = true;
      ok = attempt(false);
    }
    if (!ok) return ok;
    if (cache && !fellBack) {
      const std::string bytes = slurp(output);
      if (!known.empty() && known[0] != bytes) cache->mismatch("link " + key.hex());
      if (!bytes.empty()) cache->put(ObjectCache::Kind::Link, key, bytes);
    }
    return {};
  }

 private:
  // The bitcode compiled, and the libraries' machine code.
  Result withoutLto() {
    compiled.assign(given.begin(), given.end());
    std::vector<std::string> errors(compiled.size());
    WorkQueue queue;
    for (size_t i = 0; i < compiled.size(); ++i)
      if (isBitcode(compiled[i]))
        queue.add(compiled[i].size(),
                  [&, i] { compiled[i] = be::compileThinBitcode(given[i], target, options, cache, errors[i]); });
    queue.run(services.threads);
    for (const std::string& e : errors)
      if (!e.empty()) return std::unexpected(e);
    linked = compiled;
    lto = false;
    return {};
  }
  Result findLibraries() {
    const fs::path runtime = runtimeDir(options);
    libraries.clear();
    for (const std::string& name : plan.libraries) {
      fs::path lib = runtime / name;
      if (fs::path thin = runtime / "lto" / name; lto && fs::exists(thin, ec)) lib = thin;
      if (!fs::exists(lib, ec))
        return std::unexpected("cannot find the runtime library `" + lib.string() +
                               "` (set --runtime-dir or $VERA_RUNTIME_DIR)");
      libraries.push_back(lib);
    }
    return {};
  }
  Hash256 resultKey() const {
    Hasher h;
    h.field("vera-link-1")
        .field(toolIdentity(options, lld))
        .field(lto ? std::format("thinlto O{}", options.optLevel) : "objects");
    for (const auto* list : {&plan.before, &plan.after})
      for (const std::string& a : *list) h.field(a.starts_with('/') ? be::fileIdentity(a) : a);
    for (size_t i = 0; i < libraries.size(); ++i)
      h.field(plan.libraries[i]).field(be::hashOf(slurp(libraries[i])).view());
    for (const std::string& o : linked) h.field(be::hashOf(o).view());
    return h.finish();
  }

  Result attempt(bool withLld) {
    std::vector<std::string> args{plan.driver ? driver : "ld.lld"};  // the name decides which linker lld is
    auto ld = [&](const std::string& flag) {
      args.push_back(plan.driver ? "-Wl," + flag : flag);
    };
    args.insert(args.end(), plan.before.begin(), plan.before.end());
    args.insert(args.end(), {"-o", absolute});
    if (withLld) {
      if (plan.driver) {  // that one, whatever ld.lld the driver would find: LTO and maskedTernlog go by its version
        fs::create_symlink(fs::absolute(lld, ec), dir->path / "ld.lld", ec);
        args.insert(args.end(), {"-B./", "-fuse-ld=lld"});
      }
      ld("--threads=1");  // with more lld may wait for ever where the disk is full; --thinlto-jobs has the work
    }
    if (lto) {
      ld(std::format("--lto-O{}", std::min(options.optLevel, 3)));
      ld(std::format("--thinlto-jobs={}", jobs));
      if (cache) {  // lld keeps the machine code of every module, its own and the run-time library's
        ld("--thinlto-cache-dir=" + cache->ltoDir().string());
        ld(std::format("--thinlto-cache-policy=prune_after=336h:cache_size_bytes={}",
                       std::max<uint64_t>(cache->limitBytes() / 4, 1)));
      }
    }
    if (Result ok = writeObjects(linked, dir->path, args); !ok) return ok;
    for (const fs::path& lib : libraries) args.push_back(lib.string());
    args.insert(args.end(), plan.after.begin(), plan.after.end());

    const fs::path log = dir->path / "link.log";
    const int status = vams::run(args, dir->path, log, plan.driver ? args[0] : lld);
    if (status == 0) return {};
    if (status < 0)
      return std::unexpected(
          "cannot run `" + args[0] + "` (needed to produce `" + output + "`)" +
          (args[0] == "cc" ? ": install a C compiler, the package `gcc` or `clang` of your system" : ""));
    const std::string said = slurp(log);
    if (const fs::path folder = fs::path(absolute).parent_path(); withLld && lackedRoom(status, said, folder, 0))
      return std::unexpected("cannot write `" + output + "`: " + std::strerror(ENOSPC));
    std::string command;
    for (const std::string& a : args) command += (command.empty() ? "" : " ") + a;
    return std::unexpected(std::format("`{}` failed with status {}:\n{}\ncommand: {}", args[0], status, said, command));
  }

  static inline BackendServices kNone;
  const LinkPlan& plan;
  const std::span<const std::string> given;
  const std::string& output;
  const CodegenOptions& options;
  const TargetInfo& target;
  BackendServices& services;
  ObjectCache* const cache;
  const unsigned jobs;
  const std::string& lld;
  std::string absolute, driver;
  std::vector<std::string> compiled;
  std::span<const std::string> linked;  // `given`, or `compiled`
  bool lto;
  std::vector<fs::path> libraries;
  std::optional<TempDir> dir;
  std::error_code ec;
};

}  // namespace

std::expected<void, std::string> link(const LinkPlan& plan, std::span<const std::string> given,
                                      const std::string& output, const CodegenOptions& options,
                                      const TargetInfo& target) {
  return Linker(plan, given, output, options, target).run();
}

// The major version of the lld in `path`: from its directory (/usr/lib/llvm-18/bin/lld), or
// from the program itself, asked once per installed file (the cache remembers).
unsigned lldMajor(const std::string& path, ObjectCache* cache) {
  std::error_code ec;
  std::string real = fs::canonical(path, ec).string();
  if (size_t at = real.find("/llvm-"); at != std::string::npos)
    if (unsigned v = static_cast<unsigned>(std::strtoul(real.c_str() + at + 6, nullptr, 10))) return v;
  Hash256 key = Hasher().field("vera-lld-version-1").field(be::fileIdentity(path)).finish();
  std::vector<std::string> known;
  if (cache && cache->get(ObjectCache::Kind::Probe, key, known) && known.size() == 1)
    return static_cast<unsigned>(std::strtoul(known[0].c_str(), nullptr, 10));
  const int said =
      ::memfd_create("vera", MFD_CLOEXEC);  // no file: without a temporary folder lld is there all the same
  const std::string log = std::format("/proc/self/fd/{}", said);
  const std::string text = said >= 0 && run({path, "--version"}, "/", log) == 0 ? slurp(log) : std::string();
  if (said >= 0) ::close(said);
  size_t at = text.find("LLD ");  // LLD 18.1.3 (compatible with GNU linkers)
  unsigned v = at == std::string::npos ? 0 : static_cast<unsigned>(std::strtoul(text.c_str() + at + 4, nullptr, 10));
  if (cache && v != 0) cache->put(ObjectCache::Kind::Probe, key, std::to_string(v));
  return v;
}

}  // namespace

std::expected<void, std::string> writeOutput(const std::string& output, std::string_view bytes, bool executable) {
  std::error_code ec;
  // Of a link to a program or a library the file behind it is replaced: it may be running, and then nobody can write to it.
  const fs::path place = executable && fs::is_regular_file(output, ec) ? fs::canonical(output, ec) : fs::path(output);
  const fs::file_type now = fs::symlink_status(place, ec).type();
  const bool replaces = now == fs::file_type::not_found || now == fs::file_type::regular;  // not /dev/null, /dev/stdout
  const int mode = executable ? 0777 : 0666;
  std::string file = place.string();
  int fd = -1;
  if (replaces)  // another `vera` may have this number, in another container
    for (int k = 0; fd < 0 && (k == 0 || (errno == EEXIST && k < 1000)); ++k) {
      file = (place.parent_path() / std::format(".vera-{}-{}", ::getpid(), k)).string();
      fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, mode);
    }
  else
    fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, mode);
  const bool opened = fd >= 0;
  bool ok = opened;
  for (size_t at = 0; ok && at < bytes.size();) {
    const ssize_t n = ::write(fd, bytes.data() + at, bytes.size() - at);
    if (n > 0) at += static_cast<size_t>(n);
    ok = n > 0 || (n < 0 && errno == EINTR);
  }
  int why = ok ? 0 : errno;
  if (opened && ::close(fd) != 0 && ok) ok = false, why = errno;  // a full disk shows here at the latest
  if (ok && replaces && ::rename(file.c_str(), place.c_str()) != 0) ok = false, why = errno;
  if (ok) return {};
  if (opened && replaces) ::unlink(file.c_str());
  return std::unexpected("cannot write `" + output + "`: " + std::strerror(why));
}

// lld, the one of our own LLVM first: older ones cannot read our bitcode. $VERA_LD_LLD, then
// ld.lld in the directories an installation of libLLVM has beside it, ld.lld-<major>, ld.lld.
std::string findLld() {
  static const std::string found = [] {
    if (const char* env = std::getenv("VERA_LD_LLD")) return findProgram(env);
    unsigned major = 0, minor = 0, patch = 0;
    LLVMGetVersion(&major, &minor, &patch);
    const std::string number = std::to_string(major);
    if (Dl_info info{}; dladdr(reinterpret_cast<const void*>(&LLVMGetVersion), &info) && info.dli_fname) {
      const fs::path lib = fs::path(info.dli_fname).parent_path();  // .../lib or .../lib/x86_64-linux-gnu
      for (const fs::path& dir :
           {lib / "../bin", lib / ("../llvm-" + number + "/bin"), lib / ("llvm-" + number + "/bin")})
        if (std::string at = findProgram((dir / "ld.lld").string()); !at.empty() && lldMajor(at, nullptr) == major)
          return at;
    }
    std::string own = findProgram("ld.lld-" + number);
    return own.empty() ? findProgram("ld.lld") : own;
  }();
  return found;
}

std::expected<std::string, std::string> linkWithLld(std::span<const std::string> objects,
                                                    const std::vector<std::string>& flags) {
  const std::string lld = findLld();
  if (lld.empty())
    return std::unexpected("the linker `ld.lld` (LLVM's lld) is not on the PATH ($VERA_LD_LLD names another place)");
  TempDir dir;
  if (!dir.error.empty()) return std::unexpected(dir.error);
  // The name decides which linker lld is. One thread: a few objects need no more, and with more lld waits for ever where the disk is
  // full.
  std::vector<std::string> args{"ld.lld", "--threads=1", "-o", "linked"};
  if (auto ok = writeObjects(objects, dir.path, args); !ok) return std::unexpected(ok.error());
  args.insert(args.end(), flags.begin(), flags.end());
  const int status = run(args, dir.path, dir.path / "link.log", lld);
  std::string bytes = status == 0 ? slurp(dir.path / "linked") : std::string();
  if (!bytes.empty()) return bytes;
  const std::string said = slurp(dir.path / "link.log");
  size_t size = 0;
  for (const std::string& object : objects) size += object.size();
  if (lackedRoom(status, said, dir.path, size))
    return std::unexpected(
        std::format("there is no room for the link in the temporary folder `{}` ($TMPDIR names another)",
                    dir.path.parent_path().string()));
  std::string command = lld;
  for (size_t i = 1; i < args.size(); ++i) command += " " + args[i];
  return std::unexpected(std::format("`{}` failed with status {}:\n{}\ncommand: {}", lld, status, said, command));
}

// Which linker, and whether LTO can be used: it needs the run-time libraries as bitcode
// (built when clang was there, CMakeLists.txt) and an lld that reads that bitcode and ours.
void resolveTools(const CodegenOptions& options, EmitKind emit, BackendServices& services) {
  services.lld = findLld();
  services.lto = LtoMode::Off;
  if (options.lto == LtoMode::Off || options.optLevel < 2 || services.lld.empty()) return;
  if (emit != EmitKind::Executable && emit != EmitKind::SharedLib && emit != EmitKind::Osdi) return;
  unsigned runtime =
      static_cast<unsigned>(std::strtoul(slurp(runtimeDir(options) / "lto" / "llvm-version").c_str(), nullptr, 10));
  if (runtime == 0) return;
  unsigned ours = 0, minor = 0, patch = 0, lld = lldMajor(services.lld, services.cache);
  LLVMGetVersion(&ours, &minor, &patch);
  if (lld < runtime || lld < ours) return;
  std::ifstream names(runtimeDir(options) / "lto" / "symbols");
  for (std::string name; std::getline(names, name);)
    if (!name.empty()) services.ltoSymbols.insert(name);
  services.lto = options.lto;
}

std::string defaultOutputName(EmitKind kind, const std::string& firstInput) {
  std::string stem = fs::path(firstInput).stem().string();
  if (stem.empty()) stem = "out";
  switch (kind) {
    case EmitKind::StaticLib: return "lib" + stem + ".a";
    case EmitKind::SharedLib: return "lib" + stem + ".so";
    case EmitKind::Osdi: return stem + ".osdi";
    case EmitKind::Rtlil: return stem + ".il";
    case EmitKind::Core: return stem + ".ll";
    case EmitKind::Executable:
    case EmitKind::None: break;
  }
  return stem;
}

std::expected<void, std::string> linkOutput(EmitKind kind, std::span<const std::string> objects,
                                            const std::string& output, const CodegenOptions& options,
                                            const TargetInfo& target) {
  if (kind == EmitKind::StaticLib) {
    if (options.archiver == "ar")
      if (std::string bytes = archiveOf(objects); !bytes.empty()) return writeOutput(output, bytes, false);
    TempDir dir;
    if (!dir.error.empty()) return std::unexpected(dir.error);
    std::error_code ec;
    if (fs::is_regular_file(output, ec)) fs::remove(output, ec);  // `ar` would add to an existing archive
    std::string archiver = options.archiver;
    if (archiver.find('/') != std::string::npos) archiver = fs::absolute(archiver, ec).string();
    std::vector<std::string> args{archiver, "rcs", fs::absolute(output, ec).string()};
    if (auto ok = writeObjects(objects, dir.path, args); !ok) return ok;
    int status = run(args, dir.path, dir.path / "link.log");
    if (status == 0) return {};
    if (status < 0) return std::unexpected("cannot run `" + args[0] + "` (needed to produce `" + output + "`)");
    return std::unexpected(
        std::format("`{}` failed with status {}:\n{}", args[0], status, slurp(dir.path / "link.log")));
  }
  LinkPlan plan;
  // An executable links the runtime that provides main; an OSDI library links the OSDI
  // callbacks (runtime/vams_osdi.c). Both are static libraries next to the compiler.
  // Executables and shared libraries also link libvamssim.a, the run-time library that
  // analog operators and system tasks call (runtime/vams_sim.h; C++, hence libstdc++);
  // only the members the kernels refer to are taken.
  if (kind == EmitKind::Osdi) plan.libraries.push_back("libvamsosdi.a");
  if (kind == EmitKind::Executable)
    plan.libraries.insert(
        plan.libraries.end(),
        {"libvamsrt.a",
         "libvamstb.a"});  // the testbench runner (runtime/vams_tb.cpp) is taken only by a program that embeds a testbench
  // The device contract (runtime/vams_device.c): every descriptor points at its functions.
  plan.libraries.push_back("libvamsdev.a");
  // The run time of compiled digital Verilog, for what has a digital half: its code names vd_* and vams_dig_*. Not
  // beside others: the linker takes the first member with a copy of a C++ library function that something wants, and
  // one of the digital kernel's brings the whole kernel (0.9 MB in a small analog program).
  const bool digital = std::ranges::any_of(
      objects, [](const std::string& object) { return object.contains("vd_") || object.contains("vams_dig"); });
  if (kind != EmitKind::Osdi && digital) plan.libraries.push_back("libvamsdig.a");
  plan.libraries.push_back("libvamssim.a");
  std::vector<std::string> flags;  // the run-time libraries stay hidden in an OSDI library: OSDI's symbols only
  if (kind == EmitKind::Osdi) flags.push_back("--exclude-libs=libvamssim.a:libvamsdev.a");
  addSystem(plan, kind != EmitKind::Executable, flags, options, target);
  return link(plan, objects, output, options, target);
}

namespace be {
// A compiled digital design: its objects, the run time of compiled digital Verilog
// (libvamsdig.a, which provides `vams_dig_main`; an object has `main`), vamssim, C++.
std::expected<void, std::string> linkDigitalProgram(std::span<const std::string> objects, const std::string& output,
                                                    const CodegenOptions& options, const TargetInfo& target, bool vpi) {
  LinkPlan plan;
  plan.libraries = {"libvamsdig.a", "libvamssim.a"};
  if (vpi) plan.libraries.insert(plan.libraries.begin(), "libvamsvpi.a");
  addSystem(plan, false, vpi ? std::vector<std::string>{"--export-dynamic-symbol=vpi_*"} : std::vector<std::string>{},
            options, target);
  return link(plan, objects, output, options, target);
}
}  // namespace be

}  // namespace vams
