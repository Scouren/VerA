// decrypt_license and runtime_license (IEEE 1364-2005 28.4.28, 28.4.29): a shared library
// answers whether a model may be decrypted or run. A source file must not choose the code
// vamsc loads, so only a library the command line names (--license-library) is loaded; the
// pragma's `library` selects among those by its name.
#include <dlfcn.h>

#include <algorithm>
#include <cstdlib>
#include <filesystem>

#include "vams/pp/protect.h"

namespace vams::protect {

LicenseCheck licenseLibraries(std::vector<std::string> libraries, bool runs) {
  if (libraries.empty()) return {};
  return [libraries = std::move(libraries), runs](const License& l) -> std::expected<long long, std::string> {
    namespace fs = std::filesystem;
    auto lib = std::ranges::find_if(libraries, [&](const std::string& p) {
      return p == l.library || fs::path(p).filename() == fs::path(l.library).filename();
    });
    if (lib == libraries.end())
      return std::unexpected("its library `" + l.library + "` is not one --license-library names, so it is not loaded");
    if (l.runtime && !runs)
      return std::unexpected(
          "a runtime license is checked where the model runs: an output file cannot carry it, use --run");
    std::error_code ec;
    void* h = dlopen(fs::absolute(*lib, ec).c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!h) return std::unexpected(std::string("the license library cannot be loaded: ") + dlerror());
    auto entry = reinterpret_cast<int (*)(const char*)>(dlsym(h, l.entry.c_str()));
    if (!entry) return std::unexpected("the license library has no function `" + l.entry + "`");
    if (!l.exit.empty()) {
      static std::vector<void (*)()> exits;
      auto done = reinterpret_cast<void (*)()>(dlsym(h, l.exit.c_str()));
      if (!done) return std::unexpected("the license library has no function `" + l.exit + "`");
      if (exits.empty())
        std::atexit([] {
          for (void (*f)() : exits) f();
        });
      if (!std::ranges::contains(exits, done)) exits.push_back(done);
    }
    return entry(l.feature.c_str());
  };
}

}  // namespace vams::protect
