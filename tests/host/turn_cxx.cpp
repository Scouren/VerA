/* A host in C++ of a digital file (docs/core-mixed.md), with a C++ library of its own beside the one that is in libvamscore.a: streams,
 * shared_ptr, regular expressions and exceptions work in both. The library's exception is the end of the memory, which `open` answers
 * with null.
 *
 *     vera --emit=core --digital --name=big -o big.ll big.v      (a design with a memory of some megabytes)
 *     c++ turn_cxx.cpp big.o -lvamscore -lm                   (with -static also -Wl,--eh-frame-hdr) */
#include <sys/resource.h>

#include <iostream>
#include <memory>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <vector>

extern "C" {
#include "vams_core.h"
vams_core_open VAMS_CORE_DIGITAL_SYMBOL(big, open);
vams_core_close VAMS_CORE_DIGITAL_SYMBOL(big, close);
}

static std::string own() {
  std::ostringstream s;
  s << *std::make_shared<double>(2.5) << ' ' << std::regex_match("a1", std::regex("[a-z]\\d"));
  try {
    throw std::runtime_error("an exception of the host");
  } catch (const std::exception& e) {
    s << ' ' << e.what();
  }
  return s.str();
}

int main() {
  const std::string before = own();
  rlimit was{}, little{};
  getrlimit(RLIMIT_AS, &was);
  little = was, little.rlim_cur = rlim_t(400) << 20;
  std::vector<void*> instances(1000);
  size_t n = 0;
  setrlimit(RLIMIT_AS, &little);
  while (n < instances.size() && (instances[n] = VAMS_CORE_DIGITAL_SYMBOL(big, open)(nullptr))) ++n;
  setrlimit(RLIMIT_AS, &was);
  const bool ended = n > 0 && n < instances.size();
  while (n) VAMS_CORE_DIGITAL_SYMBOL(big, close)(instances[--n]);
  void* const again = VAMS_CORE_DIGITAL_SYMBOL(big, open)(nullptr);
  if (again) VAMS_CORE_DIGITAL_SYMBOL(big, close)(again);
  std::cout << before << (ended && again && own() == before ? ": and the library's, beside it" : ": WRONG")
            << std::endl;
}
