// Value change dump files (sim/vcd.h).
#include "vams/sim/vcd.h"

namespace vams::sim {

bool DumpFile::open(const std::string& path) {
  close();
  f_ = std::fopen(path.c_str(), "w");
  size_ = 0;
  stopped_ = timePending_ = inSection_ = anyTime_ = false;
  return f_ != nullptr;
}

void DumpFile::close() {
  if (f_) std::fclose(f_);
  f_ = nullptr;
}

void DumpFile::flush() {
  if (f_) std::fflush(f_);
}

void DumpFile::put(std::string_view s) {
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

void DumpFile::line(const std::string& s) { put(s + "\n"); }

bool VcdWriter::open(const std::string& path) {
  vars_.clear();
  return DumpFile::open(path);
}

std::string VcdWriter::codeFor(uint32_t n) const {
  // Printable ASCII from `!` (33) to `~` (126): base 94, least significant first.
  std::string s;
  do {
    s += static_cast<char>(33 + n % 94);
    n /= 94;
  } while (n);
  return s;
}

void DumpFile::header(std::string_view date, std::string_view version, std::string_view timescale) {
  line("$date " + std::string(date) + " $end");
  line("$version " + std::string(version) + " $end");
  line("$timescale " + std::string(timescale) + " $end");
}

void VcdWriter::scope(std::string_view type, std::string_view name) { line("$scope " + std::string(type) + " " + std::string(name) + " $end"); }
void DumpFile::upscope() { line("$upscope $end"); }

uint32_t VcdWriter::var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind) {
  Var v;
  v.code = codeFor(static_cast<uint32_t>(vars_.size()));
  v.width = width;
  v.kind = kind;
  line("$var " + std::string(type) + " " + std::to_string(width) + " " + v.code + " " + std::string(name) + (range.empty() ? "" : " " + std::string(range)) + " $end");
  vars_.push_back(std::move(v));
  return static_cast<uint32_t>(vars_.size() - 1);
}

void DumpFile::endDefinitions() { line("$enddefinitions $end"); }

void DumpFile::time(uint64_t t) {
  if (anyTime_ && t == lastTime_) return;
  pendingTime_ = t;
  timePending_ = true;
}

// `#t` before the first line of a new time.
void DumpFile::stamp() {
  if (!timePending_) return;
  line("#" + std::to_string(pendingTime_));
  lastTime_ = pendingTime_, anyTime_ = true, timePending_ = false;
}

void DumpFile::beginSection(std::string_view keyword) {
  stamp();
  line(std::string(keyword));
  inSection_ = true;
}

void DumpFile::endSection() {
  line("$end");
  inSection_ = false;
}

namespace {
// Appends the bits of `v` as characters, the most significant first: eight at a step, a
// byte of each plane spread over the bytes of a word (0 1 z x are (a, b) = 00 10 01 11).
void appendBits(std::string& to, const LogicVec& v) {
  const uint64_t *a = v.a(), *b = v.b();
  auto spread = [](uint64_t byte) { return ((((byte & 0xFF) * 0x0101010101010101u) & 0x0102040810204080u) + 0x7F7F7F7F7F7F7F7Fu) >> 7 & 0x0101010101010101u; };
  uint32_t i = v.width();
  for (; i & 7; --i) to += bitChar(v.bit(i - 1));
  while (i) {
    i -= 8;
    const uint64_t x = spread(a[i / 64] >> (i % 64)), z = spread(b[i / 64] >> (i % 64));
    const uint64_t eight = '0' * 0x0101010101010101u + x * ('1' - '0') + z * ('z' - '0') - (x & z) * ('z' + 1 - 'x');
    char text[8];
    for (int k = 0; k < 8; ++k) text[k] = static_cast<char>(eight >> (8 * k));
    to.append(text, 8);
  }
}
void appendVector(std::string& to, const LogicVec& v) {
  const size_t first = to.size();
  to += 'b';
  appendBits(to, v);
  size_t k = first + 1;
  while (k + 1 < to.size()) {
    const char c = to[k], n = to[k + 1];
    if (!((c == '0' && (n == '0' || n == '1')) || (c == 'x' && n == 'x') || (c == 'z' && n == 'z'))) break;
    ++k;
  }
  to.erase(first + 1, k - first - 1);
}
}  // namespace

std::string VcdWriter::vectorText(const LogicVec& v) {
  std::string s;
  appendVector(s, v);
  return s;
}

std::string VcdWriter::realText(double r) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.16g", r);
  return buf;
}

void VcdWriter::value(uint32_t id, const LogicVec& v) {
  Var& var = vars_[id];
  if (!inSection_ && var.written && var.last == v) return;
  stamp();
  var.written = true;
  var.last = v;
  text_.clear();
  if (var.width == 1 && var.kind == Kind::Vector) text_ += bitChar(v.bit(0));
  else appendVector(text_, v), text_ += ' ';
  text_ += var.code;
  text_ += '\n';
  put(text_);
}

void VcdWriter::real(uint32_t id, double r) {
  Var& var = vars_[id];
  if (!inSection_ && var.written && var.lastReal == r) return;
  stamp();
  var.written = true;
  var.lastReal = r;
  line("r" + realText(r) + " " + var.code);
}

void VcdWriter::event(uint32_t id) {
  stamp();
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
