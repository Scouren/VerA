// Scalar reference kernels (the specification every SIMD variant must match) and the
// start-up choice between the variants this build contains.
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "vams/simd/kernels.h"

namespace vams::simd {
namespace {

// ---- scalar reference ----------------------------------------------------------------------
bool isIdent(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
}
bool isSpace(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\f' || c == '\r';
}

void classifyScalar(const char* text, size_t n, CharBitmaps out) {
  size_t words = bitmapWords(n);
  for (size_t w = 0; w < words; ++w) out.starts[w] = out.ident[w] = out.newline[w] = out.starSlash[w] = 0;
  for (size_t i = 0; i < n; ++i) {
    unsigned char c = static_cast<unsigned char>(text[i]);
    uint64_t bit = 1ull << (i & 63);
    if (isIdent(c)) out.ident[i >> 6] |= bit;
    bool runStart = isIdent(c) && (i == 0 || !isIdent(static_cast<unsigned char>(text[i - 1])));
    if (runStart || (!isIdent(c) && !isSpace(c))) out.starts[i >> 6] |= bit;
    if (c == '\n') out.newline[i >> 6] |= bit;
    if (c == '*' && i + 1 < n && text[i + 1] == '/') out.starSlash[i >> 6] |= bit;
  }
}

size_t countByteScalar(const char* text, size_t n, char c) {
  size_t count = 0;
  for (size_t i = 0; i < n; ++i) count += text[i] == c;
  return count;
}

size_t lineStartsScalar(const char* text, size_t n, uint32_t* out) {
  size_t k = 0;
  for (size_t i = 0; i < n; ++i)
    if (text[i] == '\n') out[k++] = static_cast<uint32_t>(i + 1);
  return k;
}

size_t findEitherScalar(const uint8_t* bytes, size_t from, size_t n, uint8_t a, uint8_t b) {
  for (size_t i = from; i < n; ++i)
    if (bytes[i] == a || bytes[i] == b) return i;
  return n;
}

constexpr uint64_t kKey[8] = {0xbe4ba423396cfeb8ull, 0x1cad21f72c81017cull, 0xdb979083e96dd4deull,
                              0x1f67b3b7a4a44072ull, 0x78e5c0cc4ee679cbull, 0x2172ffcc7dd05a82ull,
                              0x8e2443f7744608b8ull, 0x4c263a81e69035e0ull};
constexpr uint64_t kInit[8] = {0x9e3779b185ebca87ull, 0xc2b2ae3d27d4eb4full, 0x165667b19e3779f9ull,
                               0x85ebca77c2b2ae63ull, 0x27d4eb2f165667c5ull, 0x9e3779b97f4a7c15ull,
                               0xff51afd7ed558ccdull, 0xc4ceb9fe1a85ec53ull};

uint64_t word(const unsigned char* p) {
  uint64_t w;
  std::memcpy(&w, p, 8);
  return w;
}
void roundScalar(uint64_t acc[8], const unsigned char* p) {
  for (int i = 0; i < 8; ++i) {
    uint64_t x = word(p + 8 * i) ^ kKey[i];
    acc[i] += word(p + 8 * i + 8) + (x & 0xffffffffu) * (x >> 32);
  }
}
void scrambleScalar(uint64_t acc[8]) {
  for (int i = 0; i < 8; ++i) acc[i] = (acc[i] ^ (acc[i] >> 47) ^ kKey[i]) * 0x9e3779b1u;
}
uint64_t hashScalar(const void* data, size_t n, uint64_t seed) {
  const unsigned char* p = static_cast<const unsigned char*>(data);
  uint64_t acc[8];
  for (int i = 0; i < 8; ++i) acc[i] = kInit[i] ^ seed;
  size_t off = 0, stripe = 0;
  for (; n - off >= 72; off += 64) {
    roundScalar(acc, p + off);
    if (++stripe % 16 == 0) scrambleScalar(acc);
  }
  unsigned char tail[144] = {};
  std::memcpy(tail, p + off, n - off);
  roundScalar(acc, tail);
  roundScalar(acc, tail + 64);
  scrambleScalar(acc);
  uint64_t h = (static_cast<uint64_t>(n) * 0x9e3779b97f4a7c15ull) ^ seed;
  for (int i = 0; i < 8; ++i) {
    h = (h ^ acc[i]) * 0xbf58476d1ce4e5b9ull;
    h ^= h >> 29;
  }
  h *= 0x94d049bb133111ebull;
  return h ^ (h >> 32);
}

void differScalar(const uint64_t* a, const void* b, size_t n, uint64_t* changed) {
  for (size_t w = 0; w <= n / 64; ++w) changed[w] = 0;
  for (size_t i = 0; i < n; ++i)
    changed[i / 64] |= uint64_t(a[i] != word(static_cast<const unsigned char*>(b) + 8 * i)) << i % 64;
}

char* dumpLinesScalar(char* to, DumpLine* lines, const DumpPlace* places, uint64_t which) {
  for (size_t i = 0; i < 64; ++i) {
    if (!(which >> i & 1)) continue;
    DumpLine& v = lines[i];
    const uint64_t mask = ~uint64_t(0) >> (64 - v.width);
    v.a = word(places[i].a) >> places[i].shift & mask;
    v.b = word(places[i].b) >> places[i].shift & mask;
    uint32_t digits = v.b ? dumpDigits(v.a, v.b, v.width) : 1;
    if (!v.b)
      while (digits < 64 && v.a >> digits) ++digits;
    if (v.width != 1) *to++ = 'b';
    while (digits-- > 0) *to++ = "01zx"[(v.a >> digits & 1) | (v.b >> digits & 1) << 1];
    if (v.width != 1) *to++ = ' ';
    for (uint32_t k = 0; k < v.tailSize; ++k) *to++ = v.tail[k];
  }
  return to;
}

const Kernels kScalar = {"scalar",         1,          classifyScalar,   countByteScalar,
                         lineStartsScalar, hashScalar, findEitherScalar, differScalar,
                         dumpLinesScalar};

}  // namespace

// The variants CMake compiled from kernels.cpp.
#ifdef VAMS_SIMD_HAVE_SSE2
extern const Kernels kKernels_sse2;
#endif
#ifdef VAMS_SIMD_HAVE_AVX2
extern const Kernels kKernels_avx2;
#endif
#ifdef VAMS_SIMD_HAVE_AVX512
extern const Kernels kKernels_avx512;
#endif
#ifdef VAMS_SIMD_HAVE_NATIVE
extern const Kernels kKernels_native;
#endif

namespace {

// Slowest first, so the last usable entry is the best one.
const std::vector<const Kernels*>& usable() {
  static const std::vector<const Kernels*> list = [] {
    std::vector<const Kernels*> v{&kScalar};
#ifdef VAMS_SIMD_HAVE_NATIVE
    v.push_back(&kKernels_native);  // built for the baseline of this architecture
#endif
#if defined(__x86_64__) || defined(__i386__)
    __builtin_cpu_init();
#ifdef VAMS_SIMD_HAVE_SSE2
    if (__builtin_cpu_supports("sse2")) v.push_back(&kKernels_sse2);
#endif
#ifdef VAMS_SIMD_HAVE_AVX2
    if (__builtin_cpu_supports("avx2") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
        __builtin_cpu_supports("lzcnt") && __builtin_cpu_supports("popcnt"))
      v.push_back(&kKernels_avx2);
#endif
#ifdef VAMS_SIMD_HAVE_AVX512
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") && __builtin_cpu_supports("avx512vl") &&
        __builtin_cpu_supports("avx512dq") && __builtin_cpu_supports("bmi2") && __builtin_cpu_supports("lzcnt"))
      v.push_back(&kKernels_avx512);
#endif
#endif
    return v;
  }();
  return list;
}

std::atomic<const Kernels*> gActive{nullptr};

const Kernels* byName(std::string_view name) {
  for (const Kernels* k : usable())
    if (name == k->name) return k;
  return nullptr;
}

}  // namespace

const Kernels& scalarKernels() {
  return kScalar;
}
std::span<const Kernels* const> usableKernels() {
  return usable();
}

const Kernels& kernels() {
  const Kernels* k = gActive.load(std::memory_order_relaxed);
  if (k == nullptr) [[unlikely]] {
    const char* env = std::getenv("VAMSC_SIMD");
    k = env ? byName(env) : nullptr;
    if (k == nullptr) k = usable().back();
    gActive.store(k, std::memory_order_relaxed);
  }
  return *k;
}

bool selectKernels(std::string_view name) {
  const Kernels* k = byName(name);
  if (k == nullptr) return false;
  gActive.store(k, std::memory_order_relaxed);
  return true;
}

}  // namespace vams::simd
