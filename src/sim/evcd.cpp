// Extended value change dump files (sim/evcd.h).
#include "vams/sim/evcd.h"

namespace vams::sim {

bool EvcdWriter::open(const std::string& path) {
  close();
  f_ = std::fopen(path.c_str(), "w");
  size_ = 0;
  ports_.clear();
  stopped_ = timePending_ = inSection_ = anyTime_ = false;
  return f_ != nullptr;
}

void EvcdWriter::close() {
  if (f_) std::fclose(f_);
  f_ = nullptr;
}

void EvcdWriter::flush() {
  if (f_) std::fflush(f_);
}

void EvcdWriter::put(std::string_view s) {
  if (!f_ || stopped_) return;
  if (limit_ && size_ + s.size() > limit_) {
    stopped_ = true;
    std::string c = "$comment Dump file limit reached; dumping stopped $end\n";
    std::fwrite(c.data(), 1, c.size(), f_);
    size_ += c.size();
    return;
  }
  std::fwrite(s.data(), 1, s.size(), f_);
  size_ += s.size();
}

void EvcdWriter::header(std::string_view date, std::string_view version, std::string_view timescale) {
  put("$date " + std::string(date) + " $end\n");
  put("$version " + std::string(version) + " $end\n");
  put("$timescale " + std::string(timescale) + " $end\n");
}

void EvcdWriter::scope(std::string_view path) { put("$scope module " + std::string(path) + " $end\n"); }

uint32_t EvcdWriter::port(std::string_view name, std::string_view sizeText) {
  uint32_t id = static_cast<uint32_t>(ports_.size());
  ports_.emplace_back();
  put("$var port " + std::string(sizeText) + " <" + std::to_string(id) + " " + std::string(name) + " $end\n");
  return id;
}

void EvcdWriter::upscope() { put("$upscope $end\n"); }
void EvcdWriter::endDefinitions() { put("$enddefinitions $end\n"); }

void EvcdWriter::time(uint64_t t) {
  if (anyTime_ && t == lastTime_) return;
  pendingTime_ = t;
  timePending_ = true;
}

void EvcdWriter::beginSection(std::string_view keyword) {
  if (timePending_) {
    put("#" + std::to_string(pendingTime_) + "\n");
    timePending_ = false;
    anyTime_ = true;
    lastTime_ = pendingTime_;
  }
  put(std::string(keyword) + "\n");
  inSection_ = true;
}

void EvcdWriter::endSection() {
  put("$end\n");
  inSection_ = false;
}

void EvcdWriter::value(uint32_t port, const std::string& states, const std::string& s0, const std::string& s1) {
  if (port >= ports_.size()) return;
  std::string text = "p" + states + " " + s0 + " " + s1 + " <" + std::to_string(port);
  Port& p = ports_[port];
  if (!inSection_ && p.written && p.last == text) return;
  if (timePending_) {
    put("#" + std::to_string(pendingTime_) + "\n");
    timePending_ = false;
    anyTime_ = true;
    lastTime_ = pendingTime_;
  }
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
