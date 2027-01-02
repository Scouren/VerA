// Value change dump files (dig/vcd.h).
#include "vams/dig/vcd.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <ctime>

#include "vams/base/digits.h"
#include "vams/sim/format.h"

namespace vams::dig {

bool DumpFile::open(const std::string& path) {
  close();
  f_ = std::fopen((path_ = path).c_str(), "w");
  size_ = used_ = 0;
  if (f_ && !buffer_) buffer_ = std::make_unique_for_overwrite<char[]>(kBuffer);
  stopped_ = timePending_ = inSection_ = anyTime_ = false;
  return f_ != nullptr;
}

void DumpFile::close() {
  if (!f_) return;
  write();
  std::fclose(f_);
  f_ = nullptr;
}

DumpFile::Saved DumpFile::save() {
  flush();
  return {.isOpen = f_ != nullptr,
          .file = f_ ? sim::FileState::of(path_, false) : sim::FileState(),
          .size = size_,
          .limit = limit_,
          .pendingTime = pendingTime_,
          .lastTime = lastTime_,
          .timePending = timePending_,
          .stopped = stopped_,
          .anyTime = anyTime_};
}

bool DumpFile::restore(const Saved& s) {
  close();
  path_ = s.file.path, size_ = s.size, used_ = 0, limit_ = s.limit, pendingTime_ = s.pendingTime,
  lastTime_ = s.lastTime;
  timePending_ = s.timePending, stopped_ = s.stopped, anyTime_ = s.anyTime, inSection_ = false;
  if (!s.isOpen) return true;
  if (!buffer_) buffer_ = std::make_unique_for_overwrite<char[]>(kBuffer);
  return (f_ = std::fopen(path_.c_str(), "a")) != nullptr;
}

void DumpFile::write() {
  std::fwrite(buffer_.get(), 1, used_, f_);
  used_ = 0;
}

void DumpFile::flush() {
  if (!f_) return;
  write();
  std::fflush(f_);
}

void DumpFile::put(std::string_view s) {
  if (!f_ || stopped_) return;
  if (limit_ && size_ + s.size() > limit_) {
    stopped_ = true;
    s = "$comment Dump file limit reached; dumping stopped $end\n";
  }
  size_ += s.size();
  if (used_ + s.size() > kBuffer) write();
  if (s.size() > kBuffer) return void(std::fwrite(s.data(), 1, s.size(), f_));
  std::memcpy(buffer_.get() + used_, s.data(), s.size());
  used_ += s.size();
}

void DumpFile::line(const std::string& s) {
  put(s + "\n");
}

bool VcdWriter::open(const std::string& path) {
  lines_.clear(), kinds_.clear(), wide_.clear();
  return DumpFile::open(path);
}

bool VcdWriter::has(size_t vars) const {
  return lines_.size() == vars && kinds_.size() == vars && std::ranges::all_of(lines_, [&](const simd::DumpLine& l) {
           return l.width && l.tailSize && l.tailSize <= sizeof l.tail &&
                  (l.width <= 64 || (l.a < wide_.size() && wide_[l.a].width() == l.width));
         });
}

std::string VcdWriter::codeFor(uint32_t n) {
  // Printable ASCII from `!` (33) to `~` (126): base 94, least significant first.
  std::string s;
  do {
    s += static_cast<char>(33 + n % 94);
    n /= 94;
  } while (n);
  return s;
}

void DumpFile::header(std::string_view version, std::string_view timescale) {
  const std::time_t now = std::time(nullptr);
  char date[64];
  std::strftime(date, sizeof date, "%a %b %d %H:%M:%S %Y", std::localtime(&now));
  line("$date " + std::string(date) + " $end");
  line("$version " + std::string(version) + " $end");
  line("$timescale " + std::string(timescale) + " $end");
}

void VcdWriter::scope(std::string_view type, std::string_view name) {
  line("$scope " + std::string(type) + " " + std::string(name) + " $end");
}
void DumpFile::upscope() {
  line("$upscope $end");
}

uint32_t VcdWriter::var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind,
                        uint32_t as) {
  if (as == kNew) {
    as = static_cast<uint32_t>(lines_.size());
    simd::DumpLine& v = lines_.emplace_back();
    const std::string tail = codeFor(as) + "\n";  // (at most five characters of 94, and one more)
    tail.copy(v.tail, sizeof v.tail);
    v.tailSize = static_cast<uint8_t>(tail.size());
    v.width = width;
    kinds_.push_back(kind);
    if (width > 64) v.a = wide_.size(), wide_.emplace_back(width);
  }
  line("$var " + std::string(type) + " " + std::to_string(width) + " " + code(as) + " " + std::string(name) +
       (range.empty() ? "" : " " + std::string(range)) + " $end");
  return as;
}

void DumpFile::endDefinitions() {
  line("$enddefinitions $end");
}

void DumpFile::time(uint64_t t) {
  if (anyTime_ && t == lastTime_) return;
  pendingTime_ = t;
  timePending_ = true;
}

// `#t` before the first line of a new time.
void DumpFile::stamp() {
  if (!timePending_) return;
  char text[digits::kDecimal + 2];
  char* const end = text + sizeof text;
  end[-1] = '\n';
  char* const at = digits::decimal(end - 1, pendingTime_) - 1;
  *at = '#';
  put({at, end});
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
// How many digits stand: a 0 before 0 or 1 goes, an x before x, a z before z (Table 18-2).
uint32_t digitsOf(const LogicVec& v) {
  const uint64_t *a = v.a(), *b = v.b();
  auto at = [](const uint64_t* p, uint32_t i) {
    return static_cast<uint32_t>(p[i / 64] >> i % 64 & 1);
  };
  const uint32_t w = v.width(), top = at(a, w - 1), dim = at(b, w - 1);
  uint32_t n = w - 1;  // the digits below the run at the top, which differs from the one above it
  while (n) {
    const uint32_t word = (n - 1) / 64, bits = (n - 1) % 64 + 1;
    const uint64_t other = ((a[word] ^ (top ? ~uint64_t(0) : 0)) | (b[word] ^ (dim ? ~uint64_t(0) : 0))) << (64 - bits);
    if (other) {
      n -= static_cast<uint32_t>(std::countl_zero(other));
      break;
    }
    n -= bits;
  }
  if (top && !dim) return w;  // a 1: all of them
  if (n == 0) return 1;
  return !top && !dim && !at(b, n - 1) ? n : n + 1;  // a run of 0 goes before a 1, and keeps one before x or z
}
}  // namespace

void VcdWriter::changes(uint32_t block, const Place* places, uint64_t which) {
  write(lines_.data() + 64 * size_t(block), places, which);
}
void VcdWriter::write(simd::DumpLine* lines, const Place* places, uint64_t which) {
  if (!which || !f_ || stopped_) return;
  stamp();
  const auto dumpLines = simd::kernels().dumpLines;
  if (!limit_) return wrote(dumpLines(room(64 * simd::kDumpLine), lines, places, which));
  char text[simd::kDumpLine];  // each may be the one that is too many
  for (; which; which &= which - 1)
    put({text, static_cast<size_t>(dumpLines(text, lines, places, which & (0 - which)) - text)});
}

void VcdWriter::value(uint32_t id, const LogicVec& v) {
  simd::DumpLine& line = lines_[id];
  if (line.width > 64) {
    LogicVec& last = wide_[line.a];
    if (!inSection_ && last == v) return;
    last = v;
    return writeWide(line, v);
  }
  if (!inSection_ && line.a == v.a()[0] && line.b == v.b()[0]) return;
  const Place at{reinterpret_cast<const uint8_t*>(v.a()), reinterpret_cast<const uint8_t*>(v.b()), 0};
  write(&line, &at, 1);
}

void VcdWriter::writeWide(const simd::DumpLine& line, const LogicVec& v) {
  stamp();
  const uint32_t n = digitsOf(v);
  text_.resize(1 + size_t(n) + 1 + sizeof line.tail + digits::kSlack);
  text_[0] = 'b';
  digits::power2(text_.data() + 1, v.a(), v.b(), v.width(), 1, n);
  text_[1 + size_t(n)] = ' ';
  std::memcpy(text_.data() + 2 + n, line.tail, sizeof line.tail);
  put({text_.data(), size_t(2) + n + line.tailSize});
}

std::string VcdWriter::realText(double r) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.16g", printable(r));
  return buf;
}

void VcdWriter::real(uint32_t id, double r) {
  const uint64_t bits = std::bit_cast<uint64_t>(r);
  if (!inSection_ && std::bit_cast<double>(lines_[id].a) == r) return;
  stamp();
  lines_[id].a = bits;
  line("r" + realText(r) + " " + code(id));
}

void VcdWriter::event(uint32_t id) {
  stamp();
  line("1" + code(id));
}

void VcdWriter::unknown(uint32_t id) {
  if (kinds_[id] != Kind::Vector) return;  // a real has no x, an event no value
  line((lines_[id].width == 1 ? "x" : "bx ") + code(id));
}

}  // namespace vams::dig
