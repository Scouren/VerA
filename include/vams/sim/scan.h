// The scanning engine of $fscanf, $sscanf and $value$plusargs for four-state targets (IEEE 1364-2005 17.2.4.3).
// (An analog block's scans, whose items are integers, reals and strings: scanFormat of vams/sim/format.h.)
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "vams/base/logic.h"

namespace vams::sim {

inline constexpr int kScanEof = -1;

// A source of characters for scanning: a file or a string.
struct CharSource {
  virtual ~CharSource() = default;
  virtual int get() = 0;  // a byte, or kScanEof
  virtual void unget(int c) = 0;
};
struct StringSource final : CharSource {
  std::string_view s;
  size_t pos = 0;
  explicit StringSource(std::string_view t) : s(t) {}
  int get() override { return pos < s.size() ? static_cast<unsigned char>(s[pos++]) : -1; }
  void unget(int c) override {
    if (c >= 0 && pos > 0) --pos;
  }
};

// One converted item of a scan (17.2.4.3).
struct ScanItem {
  char conv = 'd';    // the conversion: b o d h x c s e f g t v m u z
  LogicVec value;     // integer conversions, %c, %s (characters), %u / %z (raw bits)
  double real = 0.0;  // %e %f %g %t
  bool isReal = false;
};
// The number a decimal text denotes, with a sign bit and at least `width` bits: a signed target or a real gets
// its value (17.2.4.3 %d, 17.10.2). A single x or z is that in every bit; other text that is no number is x.
LogicVec signedDecimal(std::string_view digits, bool negative, uint32_t width);

// Scans `src` by `format`. Each conversion that is not suppressed (`%*d`) appends an item;
// `widths[i]`, when given, is the width of the i-th destination (for %u, %z and %s).
// Returns the number of items converted, or kScanEof when the input ended before
// the first conversion.
int scan(CharSource& src, std::string_view format, const std::vector<uint32_t>& widths, std::vector<ScanItem>& items);

}  // namespace vams::sim
