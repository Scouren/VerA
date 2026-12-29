// Value change dump files (sim/vcd.h).
#include "vams/sim/vcd.h"

#include <array>
#include <bit>
#include <charconv>
#include <cstring>

#include "vams/sim/format.h"

namespace vams::sim {

bool DumpFile::open(const std::string& path) {
  close();
  f_ = std::fopen(path.c_str(), "w");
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

void VcdWriter::scope(std::string_view type, std::string_view name) {
  line("$scope " + std::string(type) + " " + std::string(name) + " $end");
}
void DumpFile::upscope() {
  line("$upscope $end");
}

uint32_t VcdWriter::var(std::string_view type, uint32_t width, std::string_view name, std::string_view range, Kind kind,
                        uint32_t as) {
  if (as == kNew) {
    as = static_cast<uint32_t>(vars_.size());
    Var& v = vars_.emplace_back();
    v.code = codeFor(as);
    v.width = width;
    v.kind = kind;
    if (v.code.size() < sizeof v.tail) {
      v.code.copy(v.tail, v.code.size());
      v.tail[v.code.size()] = '\n', v.tailSize = static_cast<uint8_t>(v.code.size() + 1);
    }
    v.last = LogicVec(width);
  }
  line("$var " + std::string(type) + " " + std::to_string(width) + " " + vars_[as].code + " " + std::string(name) +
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
  char text[24] = "#";
  char* end = std::to_chars(text + 1, text + 22, pendingTime_).ptr;
  *end++ = '\n';
  put({text, static_cast<size_t>(end - text)});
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
// The characters of eight bits, the most significant first: 0 1 z x are (a, b) = 00 10 01 11.
constexpr std::array<uint64_t, 256> kSpread = [] {
  std::array<uint64_t, 256> t{};
  for (uint32_t i = 0; i < 256; ++i)
    for (uint32_t k = 0; k < 8; ++k) t[i] |= uint64_t(i >> (7 - k) & 1) << (8 * k);
  return t;
}();
void eight(char* to, uint64_t a, uint64_t b = 0) {
  constexpr uint64_t kZeros = '0' * 0x0101010101010101u;
  const uint64_t x = kSpread[a & 255], z = kSpread[b & 255],
                 text = b ? kZeros + x + z * ('z' - '0') - (x & z) * ('z' + 1 - 'x') : kZeros + x;
  if constexpr (std::endian::native == std::endian::little)
    std::memcpy(to, &text, 8);
  else
    for (int k = 0; k < 8; ++k) to[k] = static_cast<char>(text >> (8 * k));
}
// How many digits stand: a 0 before 0 or 1 goes, an x before x, a z before z (Table 18-2).
uint32_t digits(const LogicVec& v) {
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

void VcdWriter::changeSlowly(Var& var, uint64_t a, uint64_t b) {
  LogicVec v(var.width);
  v.a()[0] = a, v.b()[0] = b;
  change(var, v);
}
// `change` of a value in one word, straight into the buffer.
void VcdWriter::changeBits(Var& var, uint64_t a, uint64_t b) {
  constexpr size_t kLine = 1 + 64 + 1 + sizeof var.tail + 8;  // (up to 15 characters too many are written on the way)
  const uint32_t w = var.width;
  if (limit_ || stopped_ || !var.tailSize || !f_) return changeSlowly(var, a, b);
  if (timePending_) stamp();
  var.written = true;
  var.last.a()[0] = a, var.last.b()[0] = b;
  if (used_ + kLine > kBuffer) write();
  char *const line = buffer_.get() + used_, *p = line;
  if (w == 1) {
    *p++ = "01zx"[(a & 1) | (b & 1) << 1];
  } else {
    *p++ = 'b';
    uint32_t n;  // Table 18-2, as `digits`; the first digit comes to the top
    if (!b) {
      n = 64 - static_cast<uint32_t>(std::countl_zero(a | 1));
      a <<= 64 - n;
      for (uint32_t k = 0; k < n; k += 16, a <<= 16) eight(p + k, a >> 56), eight(p + k + 8, a >> 48 & 255);
    } else {
      const uint64_t x = a << (64 - w), y = b << (64 - w);
      const uint64_t other = (x ^ static_cast<uint64_t>(static_cast<int64_t>(x) >> 63)) |
                             (y ^ static_cast<uint64_t>(static_cast<int64_t>(y) >> 63));
      n = w;
      if (!(x >> 63) || y >> 63) {
        const uint32_t run = other ? std::min<uint32_t>(static_cast<uint32_t>(std::countl_zero(other)), w) : w;
        n = run == w ? 1 : w - run + (x >> 63 || y >> 63 || y << run >> 63);
      }
      a <<= 64 - n, b <<= 64 - n;
      for (uint32_t k = 0; k < n; k += 8, a <<= 8, b <<= 8) eight(p + k, a >> 56, b >> 56);
    }
    p += n;
    *p++ = ' ';
  }
  std::memcpy(p, var.tail, sizeof var.tail);
  p += var.tailSize;
  used_ += static_cast<size_t>(p - line), size_ += static_cast<size_t>(p - line);
}

std::string VcdWriter::realText(double r) {
  char buf[64];
  std::snprintf(buf, sizeof buf, "%.16g", printable(r));
  return buf;
}

void VcdWriter::change(Var& var, const LogicVec& v) {
  stamp();
  var.written = true;
  var.last = v;
  const uint32_t n = var.width == 1 && var.kind == Kind::Vector ? 1 : digits(v);
  text_.resize(1 + size_t(n) + 8 + var.code.size() + 2);
  char* p = text_.data();
  if (var.width == 1 && var.kind == Kind::Vector) {
    *p++ = bitChar(v.bit(0));
  } else {
    *p++ = 'b';
    uint32_t left = n;
    auto bits = [&](const uint64_t* q, uint32_t lo) {  // eight of them, from bit `lo` on
      const uint64_t low = q[lo / 64] >> lo % 64;
      return lo % 64 > 56 && lo / 64 + 1 < v.words() ? low | q[lo / 64 + 1] << (64 - lo % 64) : low;
    };
    for (; left >= 8; left -= 8, p += 8) eight(p, bits(v.a(), left - 8), bits(v.b(), left - 8));
    if (left) eight(p, v.a()[0] << (8 - left), v.b()[0] << (8 - left)), p += left;
    *p++ = ' ';
  }
  for (char c : var.code) *p++ = c;
  *p++ = '\n';
  put({text_.data(), static_cast<size_t>(p - text_.data())});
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
  var.written = false;  // the next change after $dumpon is written whatever it is
  if (var.kind == Kind::Event) return;
  if (var.kind == Kind::Real) return;  // a real has no x
  if (var.width == 1)
    line("x" + var.code);
  else
    line("bx " + var.code);
}

void VcdWriter::comment(std::string_view text) {
  line("$comment " + std::string(text) + " $end");
}

}  // namespace vams::sim
