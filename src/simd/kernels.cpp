// The SIMD kernels, written once against base/simd.h. This file is compiled once per
// instruction set with different -m flags (see CMakeLists.txt); VAMS_SIMD_VARIANT names
// the variant and is the only exported symbol.
//
// Because the variants are built with different -m flags, nothing here may be an
// out-of-line function shared with the rest of the program: the linker could keep the
// AVX-512 copy and run it on a machine without AVX-512. So this file includes only
// <experimental/simd> (which takes care of that itself) and C headers, every helper is
// in the unnamed namespace, and no std:: algorithm is called.
#include <cstring>
#include <utility>

#include "vams/base/simd.h"
#include "vams/simd/kernels.h"

#ifndef VAMS_SIMD_VARIANT
#define VAMS_SIMD_VARIANT native
#endif
#define VAMS_CAT2(a, b) a##b
#define VAMS_CAT(a, b) VAMS_CAT2(a, b)
#define VAMS_STR2(x) #x
#define VAMS_STR(x) VAMS_STR2(x)

namespace vams::simd {
namespace {

using U8 = Vec<uint8_t>;
constexpr size_t W = U8::size();  // 16, 32 or 64
static_assert(64 % W == 0, "the byte kernels assume the register width divides 64");

constexpr uint8_t u(char c) {
  return static_cast<uint8_t>(c);
}
inline size_t ctz(uint64_t m) {
  return static_cast<size_t>(__builtin_ctzll(m));
}

struct Masks {
  uint64_t ident, space, newline, star, slash;
};

// Classifies 64 bytes: W bytes per step, each comparison yields W mask bits.
[[gnu::always_inline]] inline Masks classify64(const char* p) {
  Masks m{};
  for (size_t i = 0; i < 64; i += W) {
    U8 c = load<U8>(p + i);
    U8 lower = c | U8(u(0x20));
    auto alpha = (lower - U8(u('a'))) < U8(u(26));  // one unsigned compare per range
    auto digit = (c - U8(u('0'))) < U8(u(10));
    auto ident = alpha || digit || c == U8(u('_')) || c == U8(u('$'));
    auto space = c == U8(u(' ')) || ((c - U8(u('\t'))) < U8(u(5)) && c != U8(u('\v')));
    m.ident |= bits(ident) << i;
    m.space |= bits(space) << i;
    m.newline |= bits(c == U8(u('\n'))) << i;
    m.star |= bits(c == U8(u('*'))) << i;
    m.slash |= bits(c == U8(u('/'))) << i;
  }
  return m;
}

void classify(const char* text, size_t n, CharBitmaps out) {
  size_t full = n / 64;
  uint64_t prevStar = 0;
  uint64_t prevIdent = 0;
  auto put = [&](size_t w, const Masks& m, uint64_t valid) {
    // A run of identifier characters starts where the previous byte is not one.
    out.starts[w] = ((m.ident & ~((m.ident << 1) | (prevIdent >> 63))) | ~(m.ident | m.space)) & valid;
    prevIdent = m.ident;
    out.ident[w] = m.ident;
    out.newline[w] = m.newline;
    out.starSlash[w] = m.star & (m.slash >> 1);
    // "*/" across two blocks
    if (w != 0 && (prevStar >> 63) != 0 && (m.slash & 1) != 0) out.starSlash[w - 1] |= 1ull << 63;
    prevStar = m.star;
  };
  for (size_t w = 0; w < full; ++w) put(w, classify64(text + w * 64), ~0ull);
  char tail[64] = {};  // the last, partial block, zero-padded: no read past text[n)
  if (n % 64 != 0) std::memcpy(tail, text + full * 64, n % 64);
  put(full, classify64(tail), (1ull << (n % 64)) - 1);
  out.starts[full + 1] = out.ident[full + 1] = out.newline[full + 1] = out.starSlash[full + 1] = 0;
}

size_t countByte(const char* text, size_t n, char c) {
  size_t i = 0, count = 0;
  U8 needle(u(c));
  for (; i + W <= n; i += W) count += static_cast<size_t>(stdx::popcount(load<U8>(text + i) == needle));
  for (; i < n; ++i) count += text[i] == c;
  return count;
}

size_t lineStarts(const char* text, size_t n, uint32_t* out) {
  size_t i = 0, k = 0;
  U8 nl(u('\n'));
  for (; i + W <= n; i += W)
    for (uint64_t m = bits(load<U8>(text + i) == nl); m != 0; m &= m - 1)
      out[k++] = static_cast<uint32_t>(i + ctz(m) + 1);
  for (; i < n; ++i)
    if (text[i] == '\n') out[k++] = static_cast<uint32_t>(i + 1);
  return k;
}

size_t findEither(const uint8_t* bytes, size_t from, size_t n, uint8_t a, uint8_t b) {
  size_t i = from;
  U8 va(a), vb(b);
  for (; i + W <= n; i += W) {
    U8 c = load<U8>(bytes + i);
    uint64_t m = bits(c == va || c == vb);
    if (m != 0) return i + ctz(m);
  }
  for (; i < n; ++i)
    if (bytes[i] == a || bytes[i] == b) return i;
  return n;
}

void differ(const uint64_t* a, const void* b, size_t n, uint64_t* changed) {
  using U64 = Vec<uint64_t>;
  const char* const p = static_cast<const char*>(b);
  for (size_t at = 0; at <= n; at += 64) {
    uint64_t m = 0;
    const size_t end = n - at < 64 ? n - at : 64;
    size_t i = 0;
    for (; i + U64::size() <= end; i += U64::size())
      m |= bits(load<U64>(a + at + i) != load<U64>(p + 8 * (at + i))) << i;
    for (; i < end; ++i) {
      uint64_t is;
      std::memcpy(&is, p + 8 * (at + i), 8);
      m |= static_cast<uint64_t>(a[at + i] != is) << i;
    }
    changed[at / 64] = m;
  }
}

// ---- lines of a value change dump --------------------------------------------------------------------
using Text = uint8_t [[gnu::vector_size(W)]];

// Digits [at, at + W) of a word, from bit 63 down: a lane for each, all its bits those of the digit. In every eight lanes the byte that has their bits, and
// then one of its bits.
template <size_t at, size_t... lane>
[[gnu::always_inline]] inline Text spread(uint64_t bits, std::index_sequence<lane...>) {
  using Words = uint64_t [[gnu::vector_size(W)]];
  const Text all = reinterpret_cast<Text>(Words{} + bits);
  constexpr Text one = {static_cast<uint8_t>(128 >> lane % 8)...};
  const Text bytes = __builtin_shufflevector(all, all, (lane / 16 * 16 + 7 - (at + lane) / 8 % 8)...);
  return reinterpret_cast<Text>((bytes & one) == one);
}

// The characters of the upper n bits, and more: 0 1 z x are (a, b) = 00 10 01 11. A line in three has over 32 digits, and no order tells which: with
// registers of 32 bytes all 64 are written, which costs less than the wrong guesses of a loop that ends by n.
template <size_t at = 0>
[[gnu::always_inline]] inline void bitText(char* to, uint64_t a, uint64_t b, uint32_t n) {
  if constexpr (at < 64) {
    if (W < 32 && at >= n) return;
    constexpr auto lanes = std::make_index_sequence<W>();
    const Text one = spread<at>(a, lanes);
    Text text = '0' - one;
    if (b) {
      const Text dim = spread<at>(b, lanes);
      constexpr uint8_t kZ = 'z' - '0', kX = 'z' + 1 - 'x';
      text += (dim & kZ) - (dim & one & kX);
    }
    std::memcpy(to + at, &text, W);
    bitText<at + W>(to, a, b, n);
  }
}

char* dumpLines(char* to, DumpLine* lines, const DumpPlace* places, uint64_t which) {
  for (; which; which &= which - 1) {
    const size_t i = ctz(which);
    DumpLine& v = lines[i];
    const uint32_t above = 64 - v.width;
    uint64_t a, b;
    std::memcpy(&a, places[i].a, 8), std::memcpy(&b, places[i].b, 8);
    const uint64_t its = ~uint64_t(0) >> above;
    v.a = a = a >> places[i].shift & its;
    v.b = b = b >> places[i].shift & its;
    const uint32_t digits = b ? dumpDigits(a, b, v.width) : 64 - static_cast<uint32_t>(__builtin_clzll(a | 1));
    const bool vector = v.width != 1;
    *to = 'b', to += vector;
    bitText(to, a << (64 - digits), b << (64 - digits), digits);
    to += digits;
    *to = ' ', to += vector;
    std::memcpy(to, v.tail, sizeof v.tail);
    to += v.tailSize;
  }
  return to;
}

// ---- content hash ------------------------------------------------------------------------------
// Eight independent 64-bit lanes over 64-byte stripes, in the style of XXH3's long-input
// loop: each lane adds a 32x32->64 product of (data ^ key) and the raw word of the next
// lane, and the state is scrambled every 16 stripes. VecN<uint64_t, 8> is two AVX2
// registers, one AVX-512 register or four SSE2 registers, and the same value on all.
// The scalar reference in dispatch.cpp is the specification.
using U64x8 = VecN<uint64_t, 8>;
alignas(64) constexpr uint64_t kKey[8] = {0xbe4ba423396cfeb8ull, 0x1cad21f72c81017cull, 0xdb979083e96dd4deull,
                                          0x1f67b3b7a4a44072ull, 0x78e5c0cc4ee679cbull, 0x2172ffcc7dd05a82ull,
                                          0x8e2443f7744608b8ull, 0x4c263a81e69035e0ull};
alignas(64) constexpr uint64_t kInit[8] = {0x9e3779b185ebca87ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull,
                                           0x85ebca77c2b2ae63ull, 0x27d4eb2f165667c5ull, 0x9e3779b97f4a7c15ull,
                                           0xff51afd7ed558ccdull, 0xc4ceb9fe1a85ec53ull};

[[gnu::always_inline]] inline void hashRound(U64x8& acc, const U64x8& key, const unsigned char* p) {
  U64x8 d = load<U64x8>(p), next = load<U64x8>(p + 8);
  U64x8 x = d ^ key;
  acc += next + (x & U64x8(uint64_t(0xffffffffu))) * (x >> 32);
}
[[gnu::always_inline]] inline void hashScramble(U64x8& acc, const U64x8& key) {
  acc = (acc ^ (acc >> 47) ^ key) * U64x8(uint64_t(0x9e3779b1u));
}

uint64_t hash(const void* data, size_t n, uint64_t seed) {
  const unsigned char* p = static_cast<const unsigned char*>(data);
  U64x8 key = load<U64x8>(kKey), acc = load<U64x8>(kInit) ^ U64x8(seed);
  size_t off = 0, stripe = 0;
  for (; n - off >= 72; off += 64) {  // a stripe and the 8 bytes after it
    hashRound(acc, key, p + off);
    if (++stripe % 16 == 0) hashScramble(acc, key);
  }
  unsigned char tail[144] = {};  // the last 0..71 bytes, zero-padded to two stripes
  std::memcpy(tail, p + off, n - off);
  hashRound(acc, key, tail);
  hashRound(acc, key, tail + 64);
  hashScramble(acc, key);
  uint64_t lanes[8];
  store(acc, lanes);
  uint64_t h = (static_cast<uint64_t>(n) * 0x9e3779b97f4a7c15ull) ^ seed;
  for (int i = 0; i < 8; ++i) {
    h = (h ^ lanes[i]) * 0xbf58476d1ce4e5b9ull;
    h ^= h >> 29;
  }
  h *= 0x94d049bb133111ebull;
  return h ^ (h >> 32);
}

}  // namespace

extern const Kernels VAMS_CAT(kKernels_, VAMS_SIMD_VARIANT);
const Kernels VAMS_CAT(kKernels_, VAMS_SIMD_VARIANT) = {VAMS_STR(VAMS_SIMD_VARIANT),
                                                        static_cast<unsigned>(W),
                                                        classify,
                                                        countByte,
                                                        lineStarts,
                                                        hash,
                                                        findEither,
                                                        differ,
                                                        dumpLines};

}  // namespace vams::simd
