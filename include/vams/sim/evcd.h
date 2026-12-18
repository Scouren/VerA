// Extended value change dump files (IEEE 1364-2005 18.3, 18.4): the ports of module
// instances with their direction-aware state characters and drive strengths.
//
// The writer knows nothing about the design: the client declares each instance's ports
// (in port order), ends the definitions, and reports each port's state as a string of
// state characters (18.4.3.1, one per bit, most significant first) with the strengths of
// the 0 and 1 components of each bit (18.4.3.2, digits 0 to 7). A port is written only
// when what it reports changed, or always inside a section.
#pragma once
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace vams::sim {

class EvcdWriter {
 public:
  ~EvcdWriter() { close(); }
  bool open(const std::string& path);
  bool isOpen() const { return f_ != nullptr; }
  void close();
  void flush();

  void header(std::string_view date, std::string_view version, std::string_view timescale);
  void scope(std::string_view path);                                // $scope module <path> $end
  uint32_t port(std::string_view name, std::string_view sizeText);  // $var port <size> <n <name> $end
  void upscope();
  void endDefinitions();

  void time(uint64_t t);
  void beginSection(std::string_view keyword);   // $dumpports $dumpportsoff $dumpportson $dumpportsall
  void endSection();
  void value(uint32_t port, const std::string& states, const std::string& s0, const std::string& s1);
  void closeAt(uint64_t t);                      // $vcdclose #t $end (18.3.6.1)

  // $dumpportslimit: the file stops growing at `bytes`; a comment says so (18.3.4).
  void limit(uint64_t bytes) { limit_ = bytes; }
  bool stopped() const { return stopped_; }

 private:
  struct Port {
    std::string last;
    bool written = false;
  };
  void put(std::string_view s);
  std::FILE* f_ = nullptr;
  std::vector<Port> ports_;
  uint64_t size_ = 0, limit_ = 0, pendingTime_ = 0, lastTime_ = 0;
  bool timePending_ = false, inSection_ = false, stopped_ = false, anyTime_ = false;
};

}  // namespace vams::sim
