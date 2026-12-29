// Extended value change dump files (sim/evcd.h).
#include "vams/sim/evcd.h"

namespace vams::sim {

bool EvcdWriter::open(const std::string& path) {
  ports_.clear();
  return DumpFile::open(path);
}

void EvcdWriter::scope(std::string_view path) {
  put("$scope module " + std::string(path) + " $end\n");
}

uint32_t EvcdWriter::port(std::string_view name, std::string_view sizeText) {
  uint32_t id = static_cast<uint32_t>(ports_.size());
  ports_.emplace_back();
  put("$var port " + std::string(sizeText) + " <" + std::to_string(id) + " " + std::string(name) + " $end\n");
  return id;
}

void EvcdWriter::value(uint32_t port, const std::string& states, const std::string& s0, const std::string& s1) {
  if (port >= ports_.size()) return;
  std::string text = "p" + states + " " + s0 + " " + s1 + " <" + std::to_string(port);
  Port& p = ports_[port];
  if (!inSection_ && p.written && p.last == text) return;
  stamp();
  put(text + "\n");
  p.last = std::move(text);
  p.written = true;
}

void EvcdWriter::closeAt(uint64_t t) {
  if (!f_) return;
  bool was = stopped_;
  stopped_ = false;
  limit_ = 0;
  put("$vcdclose #" + std::to_string(t) + " $end\n");
  stopped_ = was;
  close();
}

}  // namespace vams::sim
