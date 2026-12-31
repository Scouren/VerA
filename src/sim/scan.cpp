// $fscanf and $sscanf (vams/sim/scan.h). `scan` walks the format; a Field reads what one conversion asks for.
#include "vams/sim/scan.h"

#include <algorithm>
#include <cstdlib>

namespace vams::sim {
namespace {

bool isSpace(int c) {
  return c == ' ' || (c >= '\t' && c <= '\r');
}
bool isDecimal(int c) {
  return c >= '0' && c <= '9';
}
bool isUnknown(int c) {
  return c == 'x' || c == 'X' || c == 'z' || c == 'Z' || c == '?';
}
bool isDigit(int c, unsigned base) {
  if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0') < base;
  return base == 16 && ((c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'));
}
// The next character behind white space.
int skipSpace(CharSource& src) {
  int c;
  do c = src.get();
  while (c >= 0 && isSpace(c));
  return c;
}
unsigned baseOf(char conversion) {
  switch (conversion) {
    case 'b': return 2;
    case 'o': return 8;
    case 'd': return 10;
    case 'h':
    case 'x': return 16;
    default: return 0;
  }
}

// The field of one conversion: at most `limit` characters from `c`, the first of them, on. Every function leaves the
// first character that is not the field's in the source and returns false if the field is none for the conversion.
struct Field {
  CharSource& src;
  int c;
  size_t limit;
  size_t used = 0;
  std::string text = {};

  void take() {
    text += static_cast<char>(c);
    c = src.get();
    ++used;
  }
  template <class Pred>
  size_t takeWhile(Pred pred) {
    const size_t from = used;
    while (c >= 0 && used < limit && pred(c)) take();
    return used - from;
  }
  void done() {
    if (c >= 0) src.unget(c);
  }
  void takeSign() {
    if (used < limit && (c == '+' || c == '-')) take();
  }

  bool characters(ScanItem& it) {
    takeWhile([](int ch) { return !isSpace(ch); });
    done();
    it.value = LogicVec::fromString(text);
    return true;
  }
  bool real(ScanItem& it) {
    takeSign();
    size_t digits = takeWhile(isDecimal);
    if (used < limit && c == '.') {
      take();
      digits += takeWhile(isDecimal);
    }
    if (digits > 0 && used < limit && (c == 'e' || c == 'E')) {
      take();
      takeSign();
      if (takeWhile(isDecimal) == 0) digits = 0;  // `2.e` is the beginning of a number and none, as in C
    }
    done();
    it.isReal = true;
    it.real = std::strtod(text.c_str(), nullptr);
    return digits > 0;
  }
  // Three characters, as %v writes them: the value they stand for.
  bool strength(ScanItem& it) {
    limit = std::min<size_t>(limit, 3);
    takeWhile([](int ch) { return !isSpace(ch); });
    done();
    if (text.size() != 3) return false;
    it.value = LogicVec::fromBit(text[2] == '0'   ? Bit::Zero
                                 : text[2] == '1' ? Bit::One
                                 : text[2] == 'Z' ? Bit::Z
                                                  : Bit::X);
    return true;
  }
  // A sign and `_` are characters of the field, too, but no number begins with a `_` (3.5.1). In a decimal one: digits, or a single
  // x or z.
  bool number(ScanItem& it, unsigned base, uint32_t width) {
    if (base == 10) takeSign();
    const bool negative = text == "-";
    text.clear();
    std::string digits;
    for (; c >= 0 && used < limit; c = src.get(), ++used) {
      if (c == '_' && !digits.empty()) continue;
      if (!isDigit(c, base) && !isUnknown(c)) break;
      if (base == 10 && !digits.empty() && (isUnknown(c) || isUnknown(digits[0]))) break;
      digits += static_cast<char>(c);
    }
    done();
    char bad = 0;
    if (digits.empty()) return false;
    if (base == 10)
      it.value = signedDecimal(digits, negative, width);
    else
      lv::parseDigits(digits, base, it.value, bad);
    return true;
  }
};

// %u, %z: raw binary, two-state or four-state, in 32-bit words, the lowest and its low byte first. False: not one word.
bool rawData(CharSource& src, bool fourState, uint32_t width, LogicVec& v) {
  auto word = [&](uint32_t& bits) {
    bits = 0;
    for (int byte = 0; byte < 4; ++byte) {
      const int c = src.get();
      if (c < 0) return false;
      bits |= static_cast<uint32_t>(c) << (8 * byte);
    }
    return true;
  };
  v = LogicVec(width);
  for (uint32_t k = 0; k < (width + 31) / 32; ++k) {
    uint32_t a = 0, b = 0;
    if (!word(a) || (fourState && !word(b))) return k > 0;
    v.a()[k / 2] |= static_cast<uint64_t>(a) << (k % 2 * 32);
    v.b()[k / 2] |= static_cast<uint64_t>(b) << (k % 2 * 32);
    v.normalize();
  }
  return true;
}

}  // namespace

LogicVec signedDecimal(std::string_view digits, bool negative, uint32_t width) {
  LogicVec v;
  char bad = 0;
  if (!lv::parseDigits(digits, 10, v, bad)) return LogicVec::filled(std::max<uint32_t>(width, 32), Bit::X);
  if (v.hasUnknown())
    return LogicVec::filled(std::max<uint32_t>(width, 1), v.bit(0));  // a decimal x or z is every bit (3.5.1)
  v = lv::resize(v, std::max({v.width() + 1, width, 32u}), false);    // as wide as the target, and with a sign bit
  return negative ? lv::neg(v) : v;
}

int scan(CharSource& src, std::string_view fmt, const std::vector<uint32_t>& widths, std::vector<ScanItem>& items) {
  int converted = 0;
  bool anyInput = false;
  auto ended = [&] {
    return anyInput || converted ? converted : kScanEof;
  };  // the input has
  // A character of the format that the input must have next.
  auto matches = [&](int c, char want) {
    anyInput = true;
    if (c == static_cast<unsigned char>(want)) return true;
    src.unget(c);
    return false;
  };
  for (size_t i = 0; i < fmt.size(); ++i) {
    if (isSpace(static_cast<unsigned char>(fmt[i]))) {
      if (const int c = skipSpace(src); c >= 0) src.unget(c);
      continue;
    }
    if (fmt[i] != '%') {
      const int c = src.get();
      if (c < 0) return ended();
      if (!matches(c, fmt[i])) return converted;
      continue;
    }
    ++i;
    const bool suppress = i < fmt.size() && fmt[i] == '*';
    if (suppress) ++i;
    size_t maxWidth = 0;
    for (; i < fmt.size() && isDecimal(fmt[i]); ++i)
      maxWidth = std::min<size_t>(maxWidth * 10 + static_cast<size_t>(fmt[i] - '0'), UINT32_MAX);
    if (i >= fmt.size()) break;

    ScanItem it;
    it.conv = static_cast<char>(fmt[i] >= 'A' && fmt[i] <= 'Z' ? fmt[i] - 'A' + 'a' : fmt[i]);
    const uint32_t width = items.size() < widths.size() ? std::max<uint32_t>(widths[items.size()], 1) : 32;
    if (it.conv == 'u' || it.conv == 'z') {
      if (!rawData(src, it.conv == 'z', width, it.value)) return ended();
    } else if (it.conv != 'm') {  // (the hierarchical name consumes nothing; the caller fills it in)
      const int c = it.conv == 'c' ? src.get() : skipSpace(src);
      if (c < 0) return ended();
      Field field{src, c, maxWidth ? maxWidth : SIZE_MAX};
      if (it.conv == '%') {
        if (!matches(c, '%')) return converted;
        continue;
      }
      bool good = false;
      if (it.conv == 'c') {
        it.value = LogicVec(8, static_cast<uint64_t>(c));
        good = true;
      } else if (it.conv == 's') {
        good = field.characters(it);
      } else if (it.conv == 'e' || it.conv == 'f' || it.conv == 'g' || it.conv == 't') {
        good = field.real(it);
      } else if (it.conv == 'v') {
        good = field.strength(it);
      } else if (const unsigned base = baseOf(it.conv)) {
        good = field.number(it, base, width);
      } else {
        src.unget(c);  // an unknown conversion: the scan stops
      }
      if (!good) {
        anyInput = true;
        return converted;
      }
    }
    anyInput = anyInput || it.conv != 'm';
    if (!suppress) items.push_back(std::move(it)), ++converted;
  }
  return converted;
}

}  // namespace vams::sim
