// Value change dump files (sim/vcd.h).
#include "vams/sim/vcd.h"

namespace vams::sim {

bool VcdWriter::open(const std::string& path) {
  close();
  f_ = std::fopen(path.c_str(), "w");
  vars_.clear();
  size_ = 0;
  stopped_ = timePending_ = inSection_ = anyTime_ = false;
  return f_ != nullptr;
}

void VcdWriter::close() {
  if (f_) std::fclose(f_);
  f_ = nullptr;
}

void VcdWriter::flush() {
  if (f_) std::fflush(f_);
}

void VcdWriter::put(std::string_view s) {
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

void VcdWriter::line(const std::string& s) { put(s + "\n"); }

std::string VcdWriter::codeFor(uint32_t n) const {
  // Printable ASCII from `!` (33) to `~` (126): base 94, least significant first.
  std::string s;
  do {
    s += static_cast<char>(33 + n % 94);
    n /= 94;
  } while (n);
  return s;
}

void VcdWriter::header(std::string_view date, std::string_view version, std::string_view timescale) {
  line("$date " + std::string(date) + " $end");
  line("$version " + std::string(version) + " $end");
  line("$timescale " + std::string(timescale) + " $end");
}

void VcdWriter::scope(std::string_view type, std::string_view name) { line("$scope " + std::string(type) + " " + std::string(name) + " $end"); }
void VcdWriter::upscope() { line("$upscope $end"); }

uint32_t VcdWriter::var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind) {
  Var v;
  v.code = codeFor(static_cast<uint32_t>(vars_.size()));
  v.width = width;
  v.kind = kind;
  line("$var " + std::string(type) + " " + std::to_string(width) + " " + v.code + " " + std::string(name) + (range.empty() ? "" : " " + std::string(range)) + " $end");
  vars_.push_back(std::move(v));
  return static_cast<uint32_t>(vars_.size() - 1);
}

void VcdWriter::endDefinitions() { line("$enddefinitions $end"); }

void VcdWriter::time(uint64_t t) {
  if (anyTime_ && t == lastTime_) return;
  pendingTime_ = t;
  timePending_ = true;
}

void VcdWriter::beginSection(std::string_view keyword) {
  if (timePending_) {
    line("#" + std::to_string(pendingTime_));
    lastTime_ = pendingTime_, anyTime_ = true, timePending_ = false;
  }
  line(std::string(keyword));
  inSection_ = true;
}

void VcdWriter::endSection() {
  line("$end");
  inSection_ = false;
}

std::string VcdWriter::vectorText(const LogicVec& v) {
  std::string s;
  for (uint32_t i = v.width(); i-- > 0;) s += bitChar(v.bit(i));
  size_t k = 0;
  while (k + 1 < s.size()) {
    char c = s[k], n = s[k + 1];
    if ((c == '0' && (n == '0' || n == '1')) || (c == 'x' && n == 'x') || (c == 'z' && n == 'z')) ++k;
    else break;
  }
  return "b" + s.substr(k);
}

std::string VcdWriter::realText(double r) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.16g", r);
  return buf;
}

void VcdWriter::value(uint32_t id, const LogicVec& v) {
  Var& var = vars_[id];
  if (!inSection_ && var.written && var.last == v) return;
  if (timePending_) {
    line("#" + std::to_string(pendingTime_));
    lastTime_ = pendingTime_, anyTime_ = true, timePending_ = false;
  }
  var.written = true;
  var.last = v;
  if (var.width == 1 && var.kind == Kind::Vector) line(std::string(1, bitChar(v.bit(0))) + var.code);
  else line(vectorText(v) + " " + var.code);
}

void VcdWriter::real(uint32_t id, double r) {
  Var& var = vars_[id];
  if (!inSection_ && var.written && var.lastReal == r) return;
  if (timePending_) {
    line("#" + std::to_string(pendingTime_));
    lastTime_ = pendingTime_, anyTime_ = true, timePending_ = false;
  }
  var.written = true;
  var.lastReal = r;
  line("r" + realText(r) + " " + var.code);
}

void VcdWriter::event(uint32_t id) {
  if (timePending_) {
    line("#" + std::to_string(pendingTime_));
    lastTime_ = pendingTime_, anyTime_ = true, timePending_ = false;
  }
  line("1" + vars_[id].code);
}

void VcdWriter::unknown(uint32_t id) {
  Var& var = vars_[id];
  var.written = false;   // the next change after $dumpon is written whatever it is
  if (var.kind == Kind::Event) return;
  if (var.kind == Kind::Real) return;   // a real has no x
  if (var.width == 1) line("x" + var.code);
  else line("bx " + var.code);
}

void VcdWriter::comment(std::string_view text) { line("$comment " + std::string(text) + " $end"); }

}  // namespace vams::sim
