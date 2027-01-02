// Extended value change dump files (IEEE 1364-2005 18.3, 18.4): the ports of module
// instances with their direction-aware state characters and drive strengths.
//
// The writer knows nothing about the design: the client declares each instance's ports
// (in port order), ends the definitions, and reports each port's state as a string of
// state characters (18.4.3.1, one per bit, most significant first) with the strengths of
// the 0 and 1 components of each bit (18.4.3.2, digits 0 to 7). A port is written only
// when what it reports changed, or always inside a section.
#pragma once
#include "vams/dig/vcd.h"

namespace vams::dig {

class EvcdWriter : public DumpFile {
 public:
  bool open(const std::string& path);
  void scope(std::string_view path);                                // $scope module <path> $end
  uint32_t port(std::string_view name, std::string_view sizeText);  // $var port <size> <n <name> $end

  void value(uint32_t port, const std::string& states, const std::string& s0, const std::string& s1);
  void closeAt(uint64_t t);  // $vcdclose #t $end (18.3.6.1)
  template <class Fn>
  void state(Fn&& f) {
    f(ports_);
  }

 private:
  struct Port {
    std::string last;
    bool written = false;
    template <class Fn>
    void state(Fn&& f) {
      f(last, written);
    }
  };
  std::vector<Port> ports_;
};

}  // namespace vams::dig
