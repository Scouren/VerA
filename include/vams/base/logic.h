// Four-state logic vectors: the value system of IEEE 1364-2005 Verilog.
//
// A vector of N bits is two bit-planes packed into 64-bit words, the encoding VPI calls
// aval/bval:
//
//      a b
//      0 0   0          plane a: the value bit
//      1 0   1          plane b: set when the bit is unknown (x) or high impedance (z)
//      0 1   z
//      1 1   x
//
// There is no object per bit. Vectors of up to 64 bits live inline (two words, no
// allocation); wider ones own one heap block [a words..., b words...]. Bits at and beyond
// the width are always zero in both planes, so word-wise operations need no masking on
// input and whole-word comparisons are exact.
//
// Signedness is a property of an expression's type (1364-2005 5.5), not of a value, so the
// operations that depend on it take it as an argument.
//
// Every operator of clause 5 is here; unittests/test_logic.cpp checks each against the
// standard's truth tables. Operands of a binary operator must already have the same
// width: sizing (5.4) is the caller's job, see src/elab/bind.cpp.
#pragma once
#include <string>
#include <string_view>

#include "vams/base/config.h"

namespace vams {

enum class Bit : uint8_t { Zero = 0, One = 1, Z = 2, X = 3 };  // (b << 1) | a
constexpr char bitChar(Bit b) {
  return "01zx"[static_cast<uint8_t>(b)];
}

class LogicVec {
 public:
  LogicVec() : width_(0) { w_[0] = w_[1] = 0; }
  explicit LogicVec(uint32_t width) : width_(width) { init(); }  // all bits 0
  LogicVec(uint32_t width, uint64_t value) : width_(width) {     // zero-extended, truncated to width
    init();
    if (width) a()[0] = value & mask0();
  }
  LogicVec(uint32_t width, uint64_t planeA, uint64_t planeB) : width_(width), w_{planeA, planeB} {  // at most 64 bits
    VAMS_DASSERT(width <= 64 && !((planeA | planeB) & ~mask0()));
  }
  LogicVec(const LogicVec& o) : width_(o.width_) {
    if (isInline()) {
      w_[0] = o.w_[0];
      w_[1] = o.w_[1];
    } else {
      setHeap(new uint64_t[2 * size_t(words())]);
      std::memcpy(heap(), o.heap(), 16 * size_t(words()));
    }
  }
  LogicVec(LogicVec&& o) noexcept : width_(o.width_) {
    w_[0] = o.w_[0];
    w_[1] = o.w_[1];
    o.width_ = 0;
    o.w_[0] = o.w_[1] = 0;
  }
  LogicVec& operator=(const LogicVec& o) {
    if (this == &o) return *this;
    if (!isInline() && !o.isInline() && words() == o.words()) {  // reuse the block
      width_ = o.width_;
      std::memcpy(heap(), o.heap(), 16 * size_t(words()));
      return *this;
    }
    LogicVec t(o);
    swap(t);
    return *this;
  }
  LogicVec& operator=(LogicVec&& o) noexcept {
    swap(o);
    return *this;
  }
  ~LogicVec() {
    if (!isInline()) delete[] heap();
  }
  void swap(LogicVec& o) noexcept {
    std::swap(width_, o.width_);
    std::swap(w_[0], o.w_[0]);
    std::swap(w_[1], o.w_[1]);
  }

  static LogicVec fromInt(uint32_t width, int64_t v);  // sign-extended into the width
  static LogicVec filled(uint32_t width, Bit b);       // every bit = b
  static LogicVec fromBit(Bit b) { return filled(1, b); }
  // 8 bits per character, first character in the most significant byte (1364-2005 3.6).
  // The empty string is 8 bits of zero (3.6.2: "" is equivalent to "\0").
  static LogicVec fromString(std::string_view s);

  uint32_t width() const { return width_; }
  uint32_t words() const { return (width_ + 63) >> 6; }
  bool isInline() const { return width_ <= 64; }
  uint64_t& inlineA() { return w_[0]; }  // the planes of a vector that is known to be inline
  uint64_t& inlineB() { return w_[1]; }
  uint64_t inlineA() const { return w_[0]; }
  uint64_t inlineB() const { return w_[1]; }
  const uint64_t* a() const { return isInline() ? &w_[0] : heap(); }
  const uint64_t* b() const { return isInline() ? &w_[1] : heap() + words(); }
  uint64_t* a() { return isInline() ? &w_[0] : heap(); }
  uint64_t* b() { return isInline() ? &w_[1] : heap() + words(); }

  Bit bit(uint32_t i) const {
    if (i >= width_) return Bit::X;
    return static_cast<Bit>(((a()[i >> 6] >> (i & 63)) & 1) | (((b()[i >> 6] >> (i & 63)) & 1) << 1));
  }
  void setBit(uint32_t i, Bit v) {
    if (i >= width_) return;
    uint64_t m = uint64_t(1) << (i & 63);
    uint64_t& wa = a()[i >> 6];
    uint64_t& wb = b()[i >> 6];
    wa = (wa & ~m) | ((static_cast<uint8_t>(v) & 1) ? m : 0);
    wb = (wb & ~m) | ((static_cast<uint8_t>(v) & 2) ? m : 0);
  }
  Bit msb() const { return width_ ? bit(width_ - 1) : Bit::Zero; }

  bool hasUnknown() const {  // any x or z
    const uint64_t* p = b();
    for (uint32_t i = 0, n = words(); i < n; ++i)
      if (p[i]) return true;
    return false;
  }
  bool isZero() const {  // every bit is a known 0
    const uint64_t *pa = a(), *pb = b();
    for (uint32_t i = 0, n = words(); i < n; ++i)
      if (pa[i] | pb[i]) return false;
    return true;
  }
  bool operator==(const LogicVec& o) const {  // identical width and bits (x == x, z == z)
    if (width_ != o.width_) return false;
    if (isInline()) return w_[0] == o.w_[0] && w_[1] == o.w_[1];  // the bits beyond the width are kept 0
    return std::memcmp(a(), o.a(), 8 * size_t(words())) == 0 && std::memcmp(b(), o.b(), 8 * size_t(words())) == 0;
  }
  // Clears the bits beyond the width in the top word (restores the invariant after a
  // word-wise operation).
  void normalize() {
    uint32_t n = words();
    if (n == 0) {
      w_[0] = w_[1] = 0;
      return;
    }
    uint64_t m = topMask();
    a()[n - 1] &= m;
    b()[n - 1] &= m;
  }
  uint64_t topMask() const { return (width_ & 63) ? (uint64_t(1) << (width_ & 63)) - 1 : ~uint64_t(0); }

 private:
  uint64_t mask0() const { return width_ >= 64 ? ~uint64_t(0) : (uint64_t(1) << width_) - 1; }
  uint64_t* heap() const { return reinterpret_cast<uint64_t*>(static_cast<uintptr_t>(w_[0])); }
  void setHeap(uint64_t* p) {
    w_[0] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(p));
    w_[1] = 0;
  }
  void init() {
    if (isInline())
      w_[0] = w_[1] = 0;
    else
      setHeap(new uint64_t[2 * size_t(words())]());
  }
  uint32_t width_;
  uint64_t w_[2];  // inline: plane a, plane b. Wider than 64 bits: w_[0] is the heap block.
};

namespace lv {

// ---- size and sign (5.4.1, 5.5.2) ------------------------------------------------------
// Truncates, or extends with the sign bit (`sgn`) or zero. A sign bit of x or z extends
// as x or z (5.5.2... 3.5.1 for literals).
LogicVec resize(const LogicVec& v, uint32_t width, bool sgn);

// ---- bit-wise operators (5.1.10, Tables 5-11 to 5-15) --------------------------------------
LogicVec bitNot(const LogicVec& v);
LogicVec bitAnd(const LogicVec& x, const LogicVec& y);
LogicVec bitOr(const LogicVec& x, const LogicVec& y);
LogicVec bitXor(const LogicVec& x, const LogicVec& y);
LogicVec bitXnor(const LogicVec& x, const LogicVec& y);

// ---- reduction operators (5.1.11, Table 5-16): the result is one bit -------------------------
Bit redAnd(const LogicVec& v);
Bit redOr(const LogicVec& v);
Bit redXor(const LogicVec& v);
constexpr Bit invert(Bit b) {
  return b == Bit::Zero ? Bit::One : b == Bit::One ? Bit::Zero : Bit::X;
}

// ---- logical operators (5.1.9) ------------------------------------------------------------------
// The truth value of an operand: 1 if any bit is a known 1, 0 if all bits are known 0,
// otherwise x.
Bit truth(const LogicVec& v);
constexpr Bit logAnd(Bit x, Bit y) {
  if (x == Bit::Zero || y == Bit::Zero) return Bit::Zero;
  return (x == Bit::One && y == Bit::One) ? Bit::One : Bit::X;
}
constexpr Bit logOr(Bit x, Bit y) {
  if (x == Bit::One || y == Bit::One) return Bit::One;
  return (x == Bit::Zero && y == Bit::Zero) ? Bit::Zero : Bit::X;
}

// ---- arithmetic (5.1.5): any x or z bit in an operand makes the whole result x ------------------
LogicVec add(const LogicVec& x, const LogicVec& y);
LogicVec sub(const LogicVec& x, const LogicVec& y);
LogicVec neg(const LogicVec& x);
LogicVec mul(const LogicVec& x, const LogicVec& y);
// Division truncates toward zero; the modulus takes the sign of the first operand;
// a zero divisor gives x.
LogicVec div(const LogicVec& x, const LogicVec& y, bool sgn);
LogicVec mod(const LogicVec& x, const LogicVec& y, bool sgn);
// x ** y with Table 5-6. The result has the width of x; x and y are self-contained
// values with their own signedness (the exponent is self-determined, 5.4.1).
LogicVec pow(const LogicVec& x, bool xSigned, const LogicVec& y, bool ySigned);

// ---- relational and equality operators (5.1.7, 5.1.8) ---------------------------------------------
// Three-way comparison of two fully known vectors of equal width: -1, 0, 1.
int compare(const LogicVec& x, const LogicVec& y, bool sgn);
Bit lt(const LogicVec& x, const LogicVec& y, bool sgn);  // x if any operand bit is x or z
Bit le(const LogicVec& x, const LogicVec& y, bool sgn);
// Logical equality: 0 when two known bits differ, otherwise x if any bit is unknown,
// otherwise 1.
Bit eq(const LogicVec& x, const LogicVec& y);
// Case equality: bit-for-bit, x and z included. Never x.
bool caseEq(const LogicVec& x, const LogicVec& y);
// Case-item matching (9.5.1): with `zDontCare`, z bits of either side match anything
// (casez); with `xDontCare` too, x bits as well (casex).
bool caseMatch(const LogicVec& x, const LogicVec& y, bool zDontCare, bool xDontCare);

// ---- shifts (5.1.12): the result has the width of x; the vacated bits are 0, or the sign bit
// for `ashr` -----------------------------------------------------------------------------------
LogicVec shl(const LogicVec& x, uint64_t n);
LogicVec shr(const LogicVec& x, uint64_t n);
LogicVec ashr(const LogicVec& x, uint64_t n);

// ---- concatenation and selects (5.1.14, 5.2) -----------------------------------------------------
// parts[0] becomes the most significant part.
LogicVec concat(std::span<const LogicVec> parts);
LogicVec replicate(const LogicVec& v, uint32_t count);
// Bits [lo, lo + width) of v, where lo may be negative; bits outside v read as x (5.2.1).
LogicVec select(const LogicVec& v, int64_t lo, uint32_t width);
// Writes src into dst[lo +: src.width()]; bits that fall outside dst are dropped.
void assignPart(LogicVec& dst, int64_t lo, const LogicVec& src);

// ---- the conditional operator with an ambiguous condition (5.1.13, Table 5-21) --------------------
// Bit by bit: equal known bits are kept, everything else becomes x.
LogicVec merge(const LogicVec& x, const LogicVec& y);

// ---- conversions -------------------------------------------------------------------------------
// The value as an unsigned integer; false if any bit is x or z, or the value needs
// more than 64 bits.
bool toUint64(const LogicVec& v, uint64_t& out);
// As a signed integer (sign bit = the msb when `sgn`); false on x/z or overflow of 64 bits.
bool toInt64(const LogicVec& v, bool sgn, int64_t& out);
// To real (4.8.2): x and z bits count as 0.
double toReal(const LogicVec& v, bool sgn);
// From real (4.8.2): rounded to the nearest integer, ties away from zero; then truncated
// to the width as a two's complement number.
LogicVec fromReal(double r, uint32_t width);

// ---- text ----------------------------------------------------------------------------------------
// One character per bit, digit or character; no size, no base, no padding. The display
// rules for digits that mix known and unknown bits are those of 17.1.1.5:
// all bits x -> x, all bits z -> z, some x -> X, some z and no x -> Z.
std::string toBinary(const LogicVec& v);
std::string toOctal(const LogicVec& v);
std::string toHex(const LogicVec& v);
// Decimal without padding: "x", "z", "X" or "Z" under the same rules applied to the
// whole vector; a minus sign for a negative signed value.
std::string toDecimal(const LogicVec& v, bool sgn);
// 8 bits per character, leading NUL characters dropped (17.1.1.7); `keepNul` keeps them
// as they are stored.
std::string toChars(const LogicVec& v);

// Parses the digits of a based literal (after the base letter; `_` allowed, `?` is z).
// base is 2, 8, 10 or 16. Returns false and sets `bad` to the offending character when a
// digit is not valid for the base. The result is as wide as the digits need (at least
// one bit); a decimal literal is a single x or z digit, or a decimal number.
bool parseDigits(std::string_view digits, unsigned base, LogicVec& out, char& bad);

}  // namespace lv
}  // namespace vams
