// Digits of numbers in two bit-planes (base/digits.h).
#include "vams/base/digits.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>

namespace vams::digits {
namespace {

using u128 = unsigned __int128;

constexpr uint64_t kBytes = 0x0101010101010101u;  // one in every byte

// Eight characters, the first in the lowest byte.
void put8(char* to, uint64_t text) {
  if constexpr (std::endian::native == std::endian::big) text = std::byteswap(text);
  std::memcpy(to, &text, 8);
}

// The 64 bits below bit `top` of a number, which must have one there or above; 0 below its lowest.
uint64_t below(const uint64_t* p, uint32_t words, uint32_t top) {
  if (top < 64) return p[0] << (64 - top);
  const uint32_t at = (top - 64) / 64, shift = (top - 64) % 64;
  if (!shift) return p[at];
  return p[at] >> shift | (at + 1 < words ? p[at + 1] << (64 - shift) : 0);
}

// The upper eight bits, one to a byte, the highest in the lowest byte.
uint64_t spreadBits(uint64_t v) {
  const uint64_t each = (v >> 56) * kBytes & 0x0102040810204080u;
  return (each + 0x7f * kBytes) >> 7 & kBytes;
}
// The upper n of up to 64 bits: 0 1 z x are (a, b) = 00 10 01 11.
void bits(char* to, uint64_t a, uint64_t b, uint32_t n) {
  if (!b) {
    for (uint32_t k = 0; k < n; k += 8, a <<= 8) put8(to + k, '0' * kBytes + spreadBits(a));
    return;
  }
  for (uint32_t k = 0; k < n; k += 8, a <<= 8, b <<= 8) {
    const uint64_t one = spreadBits(a), dim = spreadBits(b);
    put8(to + k, '0' * kBytes + one + dim * ('z' - '0') - (one & dim) * ('z' + 1 - 'x'));
  }
}

// The upper eight digits of four bits.
void hex8(char* to, uint64_t v) {
  v = std::byteswap(v) & 0xffffffffu;  // the first two digits in the lowest byte
  v = (v | v << 16) & 0x0000ffff0000ffffu;
  v = (v | v << 8) & 0x00ff00ff00ff00ffu;
  v = (v >> 4 | v << 8) & 0x0f * kBytes;
  const uint64_t letter = (v + 6 * kBytes) >> 4 & kBytes;
  put8(to, v + '0' * kBytes + letter * ('a' - '0' - 10));
}

// The character of a digit of `each` bits, by a | b << each.
template <uint32_t each>
constexpr auto kDigit = [] {
  std::array<char, size_t(1) << 2 * each> t{};
  const uint32_t all = (1u << each) - 1;
  for (uint32_t i = 0; i < t.size(); ++i) {
    const uint32_t a = i & all, b = i >> each;
    t[i] = !b ? "0123456789abcdef"[a] : (a & b) == all ? 'x' : b == all && !a ? 'z' : a & b ? 'X' : 'Z';
  }
  return t;
}();
template <uint32_t each>
void digitsOf(char* to, uint64_t a, uint64_t b) {
  constexpr uint32_t down = 64 - each;
  for (uint32_t k = 0; k < 64 / each; ++k, a <<= each, b <<= each) to[k] = kDigit<each>[a >> down | b >> down << each];
}

// Two digits of each number below 100.
constexpr auto kPairs = [] {
  std::array<char, 200> t{};
  for (uint32_t i = 0; i < 100; ++i)
    t[2 * i] = static_cast<char>('0' + i / 10), t[2 * i + 1] = static_cast<char>('0' + i % 10);
  return t;
}();

constexpr uint64_t kChunk = 10'000'000'000'000'000'000u;  // the largest power of ten in 64 bits
constexpr uint32_t kChunkDigits = 19;

// Divides (high, low) by kChunk, high < kChunk: Moeller and Granlund, "Improved division by invariant integers", 2011,
// algorithm 4. kChunk has its top bit set, which that needs.
constexpr uint64_t kInverse = static_cast<uint64_t>(~u128(0) / kChunk - (u128(1) << 64));
uint64_t divideChunk(uint64_t& high, uint64_t low) {
  const u128 q = u128(kInverse) * high + (u128(high) << 64 | low);
  uint64_t quotient = static_cast<uint64_t>(q >> 64) + 1, rest = low - quotient * kChunk;
  if (rest > static_cast<uint64_t>(q)) --quotient, rest += kChunk;
  if (rest >= kChunk) [[unlikely]]
    ++quotient, rest -= kChunk;
  high = rest;
  return quotient;
}

}  // namespace

char unknown(const uint64_t* a, const uint64_t* b, uint32_t width) {
  uint64_t x = 0, z = 0, notX = 0, notZ = 0;
  for (uint32_t i = 0; i * 64 < width; ++i) {
    const uint64_t in = width - i * 64 < 64 ? (uint64_t(1) << (width - i * 64)) - 1 : ~uint64_t(0);
    x |= a[i] & b[i], z |= ~a[i] & b[i];
    notX |= ~(a[i] & b[i]) & in, notZ |= ~(~a[i] & b[i]) & in;
  }
  if (!(x | z)) return 0;
  return !notX ? 'x' : !notZ ? 'z' : x ? 'X' : 'Z';
}

uint32_t significant(const uint64_t* a, const uint64_t* b, uint32_t words) {
  while (words > 1 && !(a[words - 1] | b[words - 1])) --words;
  return 64 * words - static_cast<uint32_t>(std::countl_zero(a[words - 1] | b[words - 1]));
}

void power2(char* to, const uint64_t* a, const uint64_t* b, uint32_t width, uint32_t each, uint32_t n) {
  const uint32_t words = (width + 63) / 64, step = 64 / each;
  const uint32_t fewer = n * each > width ? width % each : 0;  // so many bits has the digit at the top, 0: all
  char* const first = to;
  for (uint32_t left = n; left; to += step) {
    const uint64_t p = below(a, words, left * each), q = below(b, words, left * each);
    if (each == 1)
      bits(to, p, q, std::min(left, step));
    else if (each == 3)
      digitsOf<3>(to, p, q);
    else if (q)
      digitsOf<4>(to, p, q);
    else
      hex8(to, p), left > 8 ? hex8(to + 8, p << 32) : void();
    if (left == n && fewer && q) {
      const uint64_t a1 = p >> (64 - each), b1 = q >> (64 - each);
      if (const char c = unknown(&a1, &b1, fewer)) *first = c;
    }
    left -= std::min(left, step);
  }
}

char* decimal(char* end, uint64_t v) {
  for (; v >= 100; v /= 100) end -= 2, std::memcpy(end, &kPairs[2 * (v % 100)], 2);
  if (v < 10) return *--end = static_cast<char>('0' + v), end;
  end -= 2, std::memcpy(end, &kPairs[2 * v], 2);
  return end;
}

char* decimal(char* end, uint64_t* words, uint32_t n) {
  while (n > 1 && !words[n - 1]) --n;
  while (n > 1) {
    uint64_t rest = 0;
    for (uint32_t i = n; i-- > 0;) words[i] = divideChunk(rest, words[i]);
    char* const from = end - kChunkDigits;
    char* const at = decimal(end, rest);
    std::memset(from, '0', static_cast<size_t>(at - from));
    end = from;
    while (n > 1 && !words[n - 1]) --n;
  }
  return decimal(end, words[0]);
}

}  // namespace vams::digits
