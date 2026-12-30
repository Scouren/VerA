// SIMD kernels: the bulk loops of the compiler, written once against base/simd.h and
// compiled once per instruction set (src/simd/kernels.cpp is built as sse2, avx2 and
// avx512 on x86-64, and as one native variant elsewhere). kernels() returns the best set
// the running CPU supports; nothing is decided at build time, so one binary uses AVX-512
// where it exists and still runs on a plain x86-64.
//
// Every kernel has a scalar reference (scalarKernels()) that defines its result. All
// variants must agree with it bit for bit: unittests/test_simd.cpp checks that on random
// inputs of every length and alignment, and vamsc-fuzz-smoke cross-checks the lexer.
//
// EXTEND(simd): a new kernel = a field here, the generic implementation in
// src/simd/kernels.cpp, the scalar reference in src/simd/dispatch.cpp, and a comparison
// in unittests/test_simd.cpp.
#pragma once
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace vams::simd {

// One bit per source byte; bit i of the text is bit (i % 64) of word i / 64. Each array
// needs bitmapWords(n) words. Bits at and beyond n are zero.
struct CharBitmaps {
  uint64_t* starts;     // where a token can start: the first byte of every run of
                        // identifier characters, and every byte that is neither an
                        // identifier character nor white space (' ' \t \n \f \r)
  uint64_t* ident;      // [A-Za-z0-9_$]
  uint64_t* newline;    // \n
  uint64_t* starSlash;  // the '*' of every "*/"
};
constexpr size_t bitmapWords(size_t n) {
  return n / 64 + 2;
}

// A variable of a value change dump (IEEE 1364-2005 18.2.1), of 1 to 64 bits.
struct DumpLine {
  uint64_t a = 0, b = 0;  // its last value: two bit-planes (base/logic.h)
  char tail[8] = {};      // what stands behind the value: its code and the end of the line
  uint32_t width = 1;
  uint8_t tailSize = 0;
};
// Where its value is now: in the eight bytes at `a` and at `b`, from bit `shift` on, all of it.
struct DumpPlace {
  const uint8_t *a = nullptr, *b = nullptr;
  uint32_t shift = 0;
};
constexpr size_t kDumpLine = 80;  // room for a line, and what is written too many on the way

// How many digits of a value with unknown bits stand (Table 18-2): a 0 before 0 or 1 goes, an x before x, a z before z.
inline uint32_t dumpDigits(uint64_t a, uint64_t b, uint32_t width) {
  const uint64_t x = a << (64 - width), z = b << (64 - width);
  const uint64_t top = x >> 63, dim = z >> 63;
  if (top && !dim) return width;
  const uint64_t other = (x ^ (0 - top)) | (z ^ (0 - dim));  // bits that differ from the first
  const uint32_t run = other ? static_cast<uint32_t>(__builtin_clzll(other)) : width;
  if (run >= width) return 1;
  return width - run + static_cast<uint32_t>(top | dim | (z << run >> 63));
}

struct Kernels {
  const char* name;  // "scalar", "sse2", "avx2", "avx512", "native"
  unsigned bytes;    // register width in bytes (1 for scalar)

  // Stage 1 of the lexer: the structural index of text[0, n). Token boundaries become
  // bits, so stage 2 visits tokens by iterating set bits and never looks at white space.
  void (*classify)(const char* text, size_t n, CharBitmaps out);
  // Number of bytes equal to `c`.
  size_t (*countByte)(const char* text, size_t n, char c);
  // Writes i + 1 for every text[i] == '\n', in order; returns how many (out must hold
  // countByte(text, n, '\n') entries).
  size_t (*lineStarts)(const char* text, size_t n, uint32_t* out);
  // 64-bit content hash. Eight 64-bit lanes on every target, so the value is the same on
  // every machine and may be stored in caches.
  uint64_t (*hash)(const void* data, size_t n, uint64_t seed);
  // First index i in [from, n) with bytes[i] == a or bytes[i] == b, else n. Used on the
  // token-kind column to find the next token that needs individual attention.
  size_t (*findEither)(const uint8_t* bytes, size_t from, size_t n, uint8_t a, uint8_t b);
  // Bit i of `changed` (n / 64 + 1 words): whether the i-th of n words of eight bytes differs.
  void (*differ)(const uint64_t* a, const void* b, size_t n, uint64_t* changed);
  // The lines of the variables i with a bit in `which`, with their values at places[i], which lines[i] then has too: from
  // `to` on, which has room for kDumpLine characters each. Returns their end.
  char* (*dumpLines)(char* to, DumpLine* lines, const DumpPlace* places, uint64_t which);
};

const Kernels& kernels();  // best for this CPU; $VAMSC_SIMD=scalar|sse2|avx2|avx512 overrides
const Kernels& scalarKernels();
std::span<const Kernels* const> usableKernels();  // every variant in this build that this CPU can run
// Selects by name; returns false if that variant is not usable here. For tests and --simd.
bool selectKernels(std::string_view name);

// ---- bitmap scanning (inline: one or two instructions per token) -----------------------------
// First position >= pos whose bit is 0. The caller guarantees one exists (bit n is 0).
inline size_t nextZero(const uint64_t* bitmap, size_t pos) {
  size_t w = pos >> 6;
  uint64_t m = ~bitmap[w] >> (pos & 63);
  if (m != 0) [[likely]]
    return pos + static_cast<size_t>(__builtin_ctzll(m));
  do ++w;
  while (bitmap[w] == ~0ull);
  return (w << 6) + static_cast<size_t>(__builtin_ctzll(~bitmap[w]));
}
// First position >= pos whose bit is 1, or `n` if there is none.
inline size_t nextOne(const uint64_t* bitmap, size_t pos, size_t n) {
  size_t w = pos >> 6, last = n >> 6;
  uint64_t m = bitmap[w] >> (pos & 63);
  if (m != 0) return pos + static_cast<size_t>(__builtin_ctzll(m));
  while (++w <= last)
    if (bitmap[w] != 0) return (w << 6) + static_cast<size_t>(__builtin_ctzll(bitmap[w]));
  return n;
}

}  // namespace vams::simd
