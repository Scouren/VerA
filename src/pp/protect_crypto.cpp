// The encodings, digests and the block cipher of protected envelopes (IEEE 1364-2005
// 28.4.9, Tables 28-3 and 28-4): base64 (RFC 4648), uuencode, quoted-printable (RFC 2045),
// MD5 (RFC 1321), SHA-1 (FIPS 180-4), DES (FIPS 46-3) and 3DES in CBC mode with PKCS#7
// padding. Standard library only; unittests/test_protect.cpp checks the published vectors.
#include <cctype>
#include <bit>
#include <cmath>
#include <cstring>

#include "vams/pp/protect.h"

namespace vams::protect {

// ---- base64 -----------------------------------------------------------------------------------
namespace {
constexpr char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
int b64Value(char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}
bool isBlank(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }
}  // namespace

std::string base64Encode(std::string_view in) {
  std::string out;
  size_t i = 0;
  for (; i + 3 <= in.size(); i += 3) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16 | static_cast<uint8_t>(in[i + 1]) << 8 | static_cast<uint8_t>(in[i + 2]);
    for (int s = 18; s >= 0; s -= 6) out += kB64[(v >> s) & 63];
  }
  if (size_t rest = in.size() - i) {
    uint32_t v = static_cast<uint8_t>(in[i]) << 16 | (rest == 2 ? static_cast<uint8_t>(in[i + 1]) << 8 : 0);
    out += kB64[(v >> 18) & 63];
    out += kB64[(v >> 12) & 63];
    out += rest == 2 ? kB64[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::optional<std::string> base64Decode(std::string_view text) {
  std::string out;
  uint32_t acc = 0;
  int bits = 0, pad = 0, chars = 0;
  for (char c : text) {
    if (isBlank(c)) continue;
    if (c == '=') {
      ++pad;
      ++chars;
      continue;
    }
    int v = b64Value(c);
    if (v < 0 || pad) return std::nullopt;   // a character outside the alphabet, or data after the padding
    acc = acc << 6 | static_cast<uint32_t>(v);
    bits += 6;
    ++chars;
    if (bits >= 8) {
      bits -= 8;
      out += static_cast<char>((acc >> bits) & 0xFF);
    }
  }
  if (chars % 4 != 0 || pad > 2) return std::nullopt;
  if ((acc & ((1u << bits) - 1)) != 0) return std::nullopt;   // non-canonical: bits left over
  return out;
}

// ---- uuencode -----------------------------------------------------------------------------------
std::string uuencode(std::string_view in) {
  auto ch = [](uint32_t v) { return v == 0 ? '`' : static_cast<char>(v + 32); };
  std::string out;
  for (size_t at = 0; at < in.size(); at += 45) {
    size_t n = std::min<size_t>(45, in.size() - at);
    out += ch(static_cast<uint32_t>(n));
    for (size_t i = 0; i < n; i += 3) {
      uint32_t v = 0;
      for (size_t k = 0; k < 3; ++k) v = v << 8 | (i + k < n ? static_cast<uint8_t>(in[at + i + k]) : 0u);
      for (int s = 18; s >= 0; s -= 6) out += ch((v >> s) & 63);
    }
    out += '\n';
  }
  out += "`\n";
  return out;
}

std::optional<std::string> uudecode(std::string_view text) {
  // The utility's own frame, `begin <mode> <name>` ... `end`, may be there or not.
  if (text.starts_with("begin ") && text.size() > 9 && std::isdigit(static_cast<unsigned char>(text[6]))) {
    size_t nl = text.find('\n');
    if (nl == std::string_view::npos) return std::nullopt;
    text.remove_prefix(nl + 1);
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back()))) text.remove_suffix(1);
    if (!text.ends_with("\nend")) return std::nullopt;
    text.remove_suffix(3);
  }
  std::string out;
  bool ended = false;
  for (size_t at = 0; at < text.size();) {
    size_t nl = text.find('\n', at);
    std::string_view line = text.substr(at, nl == std::string_view::npos ? std::string_view::npos : nl - at);
    at = nl == std::string_view::npos ? text.size() : nl + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) continue;
    if (ended) return std::nullopt;   // data after the zero-length line
    for (char c : line)
      if (static_cast<uint8_t>(c) < 0x20 || static_cast<uint8_t>(c) > 0x60) return std::nullopt;
    auto val = [&](size_t i) -> uint32_t { return i < line.size() ? (static_cast<uint8_t>(line[i]) - 32u) & 63u : 0u; };
    uint32_t n = val(0);
    if (n == 0) {
      ended = true;
      continue;
    }
    // Trailing blanks may have been stripped from a line: missing characters count as 0.
    if ((line.size() - 1) > (n + 2) / 3 * 4 + 1) return std::nullopt;
    std::string bytes;
    for (size_t i = 1; bytes.size() < n; i += 4) {
      uint32_t v = val(i) << 18 | val(i + 1) << 12 | val(i + 2) << 6 | val(i + 3);
      bytes += static_cast<char>(v >> 16);
      bytes += static_cast<char>(v >> 8);
      bytes += static_cast<char>(v);
    }
    bytes.resize(n);
    out += bytes;
  }
  return out;
}

// ---- quoted-printable ---------------------------------------------------------------------------
std::optional<std::string> quotedPrintableDecode(std::string_view text) {
  auto hex = [](char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
  };
  std::string out;
  for (size_t at = 0; at < text.size();) {
    size_t nl = text.find('\n', at);
    bool lastLine = nl == std::string_view::npos;
    std::string_view line = text.substr(at, lastLine ? std::string_view::npos : nl - at);
    at = lastLine ? text.size() : nl + 1;
    // Trailing white space is not data (RFC 2045 6.7 (3)); a final `=` is a soft line break.
    while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.remove_suffix(1);
    bool soft = !line.empty() && line.back() == '=';
    if (soft) line.remove_suffix(1);
    for (size_t i = 0; i < line.size(); ++i) {
      if (line[i] != '=') {
        out += line[i];
        continue;
      }
      if (i + 2 >= line.size()) return std::nullopt;
      int h = hex(line[i + 1]), l = hex(line[i + 2]);
      if (h < 0 || l < 0) return std::nullopt;
      out += static_cast<char>(h * 16 + l);
      i += 2;
    }
    if (!soft && !lastLine) out += '\n';
  }
  return out;
}

std::optional<std::string> hexDecode(std::string_view text) {
  std::string out;
  int hi = -1;
  for (char c : text) {
    if (c == ' ' || c == ':' || c == '_') continue;
    int v = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    if (v < 0) return std::nullopt;
    if (hi < 0) {
      hi = v;
    } else {
      out += static_cast<char>(hi << 4 | v);
      hi = -1;
    }
  }
  if (hi >= 0) return std::nullopt;
  return out;
}

std::string hexEncode(std::string_view bytes) {
  static constexpr char d[] = "0123456789abcdef";
  std::string out;
  for (char c : bytes) {
    out += d[static_cast<uint8_t>(c) >> 4];
    out += d[static_cast<uint8_t>(c) & 15];
  }
  return out;
}

// ---- MD5 (RFC 1321) ---------------------------------------------------------------------------
std::array<uint8_t, 16> md5(std::string_view in) {
  static const auto K = [] {
    std::array<uint32_t, 64> k{};
    for (int i = 0; i < 64; ++i) k[i] = static_cast<uint32_t>(std::floor(std::fabs(std::sin(static_cast<double>(i + 1))) * 4294967296.0));
    return k;
  }();
  static constexpr uint8_t R[64] = {7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
                                    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21};
  uint32_t h[4] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476};
  std::string msg(in);
  uint64_t bits = static_cast<uint64_t>(in.size()) * 8;
  msg += static_cast<char>(0x80);
  while (msg.size() % 64 != 56) msg += '\0';
  for (int i = 0; i < 8; ++i) msg += static_cast<char>(bits >> (8 * i));
  for (size_t blk = 0; blk < msg.size(); blk += 64) {
    uint32_t M[16];
    for (int i = 0; i < 16; ++i) {
      const auto* p = reinterpret_cast<const uint8_t*>(msg.data() + blk + 4 * i);
      M[i] = p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24;
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
    for (int i = 0; i < 64; ++i) {
      uint32_t f;
      int g;
      if (i < 16) f = (b & c) | (~b & d), g = i;
      else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) % 16;
      else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) % 16;
      else f = c ^ (b | ~d), g = (7 * i) % 16;
      uint32_t t = d;
      d = c;
      c = b;
      b = b + std::rotl(a + f + K[i] + M[g], R[i]);
      a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d;
  }
  std::array<uint8_t, 16> out{};
  for (int i = 0; i < 16; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (8 * (i % 4)));
  return out;
}

// ---- SHA-1 (FIPS 180-4) ---------------------------------------------------------------------------
std::array<uint8_t, 20> sha1(std::string_view in) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  std::string msg(in);
  uint64_t bits = static_cast<uint64_t>(in.size()) * 8;
  msg += static_cast<char>(0x80);
  while (msg.size() % 64 != 56) msg += '\0';
  for (int i = 7; i >= 0; --i) msg += static_cast<char>(bits >> (8 * i));
  for (size_t blk = 0; blk < msg.size(); blk += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i) {
      const auto* p = reinterpret_cast<const uint8_t*>(msg.data() + blk + 4 * i);
      w[i] = static_cast<uint32_t>(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3];
    }
    for (int i = 16; i < 80; ++i) w[i] = std::rotl(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999;
      else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1;
      else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDC;
      else f = b ^ c ^ d, k = 0xCA62C1D6;
      uint32_t t = std::rotl(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = std::rotl(b, 30);
      b = a;
      a = t;
    }
    h[0] += a, h[1] += b, h[2] += c, h[3] += d, h[4] += e;
  }
  std::array<uint8_t, 20> out{};
  for (int i = 0; i < 20; ++i) out[i] = static_cast<uint8_t>(h[i / 4] >> (24 - 8 * (i % 4)));
  return out;
}

// ---- DES (FIPS 46-3) --------------------------------------------------------------------------------
namespace {
// Tables in the standard's numbering: bit 1 is the most significant bit of the input.
constexpr uint8_t kIP[64] = {58, 50, 42, 34, 26, 18, 10, 2, 60, 52, 44, 36, 28, 20, 12, 4, 62, 54, 46, 38, 30, 22, 14, 6, 64, 56, 48, 40, 32, 24, 16, 8,
                             57, 49, 41, 33, 25, 17, 9, 1, 59, 51, 43, 35, 27, 19, 11, 3, 61, 53, 45, 37, 29, 21, 13, 5, 63, 55, 47, 39, 31, 23, 15, 7};
constexpr uint8_t kFP[64] = {40, 8, 48, 16, 56, 24, 64, 32, 39, 7, 47, 15, 55, 23, 63, 31, 38, 6, 46, 14, 54, 22, 62, 30, 37, 5, 45, 13, 53, 21, 61, 29,
                             36, 4, 44, 12, 52, 20, 60, 28, 35, 3, 43, 11, 51, 19, 59, 27, 34, 2, 42, 10, 50, 18, 58, 26, 33, 1, 41, 9, 49, 17, 57, 25};
constexpr uint8_t kE[48] = {32, 1, 2, 3, 4, 5, 4, 5, 6, 7, 8, 9, 8, 9, 10, 11, 12, 13, 12, 13, 14, 15, 16, 17,
                            16, 17, 18, 19, 20, 21, 20, 21, 22, 23, 24, 25, 24, 25, 26, 27, 28, 29, 28, 29, 30, 31, 32, 1};
constexpr uint8_t kP[32] = {16, 7, 20, 21, 29, 12, 28, 17, 1, 15, 23, 26, 5, 18, 31, 10, 2, 8, 24, 14, 32, 27, 3, 9, 19, 13, 30, 6, 22, 11, 4, 25};
constexpr uint8_t kPC1[56] = {57, 49, 41, 33, 25, 17, 9, 1, 58, 50, 42, 34, 26, 18, 10, 2, 59, 51, 43, 35, 27, 19, 11, 3, 60, 52, 44, 36,
                              63, 55, 47, 39, 31, 23, 15, 7, 62, 54, 46, 38, 30, 22, 14, 6, 61, 53, 45, 37, 29, 21, 13, 5, 28, 20, 12, 4};
constexpr uint8_t kPC2[48] = {14, 17, 11, 24, 1, 5, 3, 28, 15, 6, 21, 10, 23, 19, 12, 4, 26, 8, 16, 7, 27, 20, 13, 2,
                              41, 52, 31, 37, 47, 55, 30, 40, 51, 45, 33, 48, 44, 49, 39, 56, 34, 53, 46, 42, 50, 36, 29, 32};
constexpr uint8_t kShift[16] = {1, 1, 2, 2, 2, 2, 2, 2, 1, 2, 2, 2, 2, 2, 2, 1};
constexpr uint8_t kS[8][64] = {
    {14, 4, 13, 1, 2, 15, 11, 8, 3, 10, 6, 12, 5, 9, 0, 7, 0, 15, 7, 4, 14, 2, 13, 1, 10, 6, 12, 11, 9, 5, 3, 8,
     4, 1, 14, 8, 13, 6, 2, 11, 15, 12, 9, 7, 3, 10, 5, 0, 15, 12, 8, 2, 4, 9, 1, 7, 5, 11, 3, 14, 10, 0, 6, 13},
    {15, 1, 8, 14, 6, 11, 3, 4, 9, 7, 2, 13, 12, 0, 5, 10, 3, 13, 4, 7, 15, 2, 8, 14, 12, 0, 1, 10, 6, 9, 11, 5,
     0, 14, 7, 11, 10, 4, 13, 1, 5, 8, 12, 6, 9, 3, 2, 15, 13, 8, 10, 1, 3, 15, 4, 2, 11, 6, 7, 12, 0, 5, 14, 9},
    {10, 0, 9, 14, 6, 3, 15, 5, 1, 13, 12, 7, 11, 4, 2, 8, 13, 7, 0, 9, 3, 4, 6, 10, 2, 8, 5, 14, 12, 11, 15, 1,
     13, 6, 4, 9, 8, 15, 3, 0, 11, 1, 2, 12, 5, 10, 14, 7, 1, 10, 13, 0, 6, 9, 8, 7, 4, 15, 14, 3, 11, 5, 2, 12},
    {7, 13, 14, 3, 0, 6, 9, 10, 1, 2, 8, 5, 11, 12, 4, 15, 13, 8, 11, 5, 6, 15, 0, 3, 4, 7, 2, 12, 1, 10, 14, 9,
     10, 6, 9, 0, 12, 11, 7, 13, 15, 1, 3, 14, 5, 2, 8, 4, 3, 15, 0, 6, 10, 1, 13, 8, 9, 4, 5, 11, 12, 7, 2, 14},
    {2, 12, 4, 1, 7, 10, 11, 6, 8, 5, 3, 15, 13, 0, 14, 9, 14, 11, 2, 12, 4, 7, 13, 1, 5, 0, 15, 10, 3, 9, 8, 6,
     4, 2, 1, 11, 10, 13, 7, 8, 15, 9, 12, 5, 6, 3, 0, 14, 11, 8, 12, 7, 1, 14, 2, 13, 6, 15, 0, 9, 10, 4, 5, 3},
    {12, 1, 10, 15, 9, 2, 6, 8, 0, 13, 3, 4, 14, 7, 5, 11, 10, 15, 4, 2, 7, 12, 9, 5, 6, 1, 13, 14, 0, 11, 3, 8,
     9, 14, 15, 5, 2, 8, 12, 3, 7, 0, 4, 10, 1, 13, 11, 6, 4, 3, 2, 12, 9, 5, 15, 10, 11, 14, 1, 7, 6, 0, 8, 13},
    {4, 11, 2, 14, 15, 0, 8, 13, 3, 12, 9, 7, 5, 10, 6, 1, 13, 0, 11, 7, 4, 9, 1, 10, 14, 3, 5, 12, 2, 15, 8, 6,
     1, 4, 11, 13, 12, 3, 7, 14, 10, 15, 6, 8, 0, 5, 9, 2, 6, 11, 13, 8, 1, 4, 10, 7, 9, 5, 0, 15, 14, 2, 3, 12},
    {13, 2, 8, 4, 6, 15, 11, 1, 10, 9, 3, 14, 5, 0, 12, 7, 1, 15, 13, 8, 10, 3, 7, 4, 12, 5, 6, 11, 0, 14, 9, 2,
     7, 11, 4, 1, 9, 12, 14, 2, 0, 6, 10, 13, 15, 3, 5, 8, 2, 1, 14, 7, 4, 10, 8, 13, 15, 12, 9, 0, 3, 5, 6, 11}};

// Output bit i (from the most significant) is input bit table[i] of an `inBits`-bit word.
template <size_t N>
uint64_t permute(uint64_t in, const uint8_t (&table)[N], unsigned inBits) {
  uint64_t out = 0;
  for (size_t i = 0; i < N; ++i) out = out << 1 | ((in >> (inBits - table[i])) & 1);
  return out;
}
uint64_t feistel(uint32_t r, uint64_t sub) {
  uint64_t x = permute(r, kE, 32) ^ sub;
  uint32_t s = 0;
  for (int b = 0; b < 8; ++b) {
    unsigned six = static_cast<unsigned>(x >> (42 - 6 * b)) & 63;
    unsigned row = (six >> 4 & 2) | (six & 1), col = six >> 1 & 15;
    s = s << 4 | kS[b][row * 16 + col];
  }
  return permute(s, kP, 32);
}
uint64_t load64(const char* p) {
  uint64_t v = 0;
  for (int i = 0; i < 8; ++i) v = v << 8 | static_cast<uint8_t>(p[i]);
  return v;
}
void store64(uint64_t v, char* p) {
  for (int i = 7; i >= 0; --i, v >>= 8) p[i] = static_cast<char>(v & 0xFF);
}
}  // namespace

Des::Des(const uint8_t key[8]) {
  uint64_t k = 0;
  for (int i = 0; i < 8; ++i) k = k << 8 | key[i];
  uint64_t cd = permute(k, kPC1, 64);
  uint32_t c = static_cast<uint32_t>(cd >> 28) & 0xFFFFFFF, d = static_cast<uint32_t>(cd) & 0xFFFFFFF;
  for (int r = 0; r < 16; ++r) {
    for (int s = 0; s < kShift[r]; ++s) {
      c = ((c << 1) | (c >> 27)) & 0xFFFFFFF;
      d = ((d << 1) | (d >> 27)) & 0xFFFFFFF;
    }
    sub_[r] = permute(static_cast<uint64_t>(c) << 28 | d, kPC2, 56);
  }
}

uint64_t Des::crypt(uint64_t block, bool decrypt) const {
  uint64_t x = permute(block, kIP, 64);
  uint32_t l = static_cast<uint32_t>(x >> 32), r = static_cast<uint32_t>(x);
  for (int i = 0; i < 16; ++i) {
    uint32_t t = r;
    r = l ^ static_cast<uint32_t>(feistel(r, sub_[decrypt ? 15 - i : i]));
    l = t;
  }
  return permute(static_cast<uint64_t>(r) << 32 | l, kFP, 64);
}

namespace {
// des-cbc: one key; 3des-cbc: E(k1) D(k2) E(k3) (16 bytes: k3 = k1).
struct BlockCipher {
  std::vector<Des> keys;
  explicit BlockCipher(std::string_view key) {
    for (size_t at = 0; at + 8 <= key.size(); at += 8) keys.emplace_back(reinterpret_cast<const uint8_t*>(key.data() + at));
    if (keys.size() == 2) keys.push_back(keys[0]);
  }
  uint64_t enc(uint64_t b) const { return keys.size() == 1 ? keys[0].encrypt(b) : keys[2].encrypt(keys[1].decrypt(keys[0].encrypt(b))); }
  uint64_t dec(uint64_t b) const { return keys.size() == 1 ? keys[0].decrypt(b) : keys[0].decrypt(keys[1].encrypt(keys[2].decrypt(b))); }
};
}  // namespace

std::string cbcEncrypt(std::string_view key, std::string_view iv, std::string_view plain) {
  BlockCipher bc(key);
  std::string data(plain);
  size_t pad = 8 - data.size() % 8;
  data.append(pad, static_cast<char>(pad));
  std::string out;
  uint64_t chain = iv.size() == 8 ? load64(iv.data()) : 0;
  if (iv.size() != 8) {   // no IV given: a zero IV block goes first (the reader takes the first block as the IV)
    out.append(8, '\0');
  }
  for (size_t at = 0; at < data.size(); at += 8) {
    chain = bc.enc(load64(data.data() + at) ^ chain);
    char b[8];
    store64(chain, b);
    out.append(b, 8);
  }
  return out;
}

std::optional<std::string> cbcDecrypt(std::string_view key, std::string_view iv, std::string_view cipher) {
  if (key.empty() || key.size() % 8 != 0 || key.size() > 24) return std::nullopt;
  BlockCipher bc(key);
  if (iv.size() != 8) {   // the first block is the IV
    if (cipher.size() < 8) return std::nullopt;
    iv = cipher.substr(0, 8);
    cipher.remove_prefix(8);
  }
  if (cipher.empty() || cipher.size() % 8 != 0) return std::nullopt;
  std::string out(cipher.size(), '\0');
  uint64_t chain = load64(iv.data());
  for (size_t at = 0; at < cipher.size(); at += 8) {
    uint64_t c = load64(cipher.data() + at);
    store64(bc.dec(c) ^ chain, out.data() + at);
    chain = c;
  }
  uint8_t pad = static_cast<uint8_t>(out.back());
  if (pad == 0 || pad > 8) return std::nullopt;
  for (size_t i = out.size() - pad; i < out.size(); ++i)
    if (static_cast<uint8_t>(out[i]) != pad) return std::nullopt;
  out.resize(out.size() - pad);
  return out;
}

}  // namespace vams::protect
