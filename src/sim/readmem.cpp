// $readmemb / $readmemh data files (sim/readmem.h). On an error the items read before it
// stay in `items`: the load up to there stands (17.2.9: the load is terminated).
#include "vams/sim/readmem.h"

namespace vams::sim {

std::string parseReadmem(std::string_view t, bool hex, uint32_t width, std::vector<ReadmemItem>& items) {
  uint32_t line = 1;
  size_t i = 0, n = t.size();
  auto isWordChar = [](char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  };
  while (i < n) {
    char c = t[i];
    if (c == '\n') {
      ++line, ++i;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
      ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && t[i + 1] == '/') {
      while (i < n && t[i] != '\n') ++i;
      continue;
    }
    if (c == '/' && i + 1 < n && t[i + 1] == '*') {
      i += 2;
      while (i + 1 < n && !(t[i] == '*' && t[i + 1] == '/')) line += t[i++] == '\n';
      if (i + 1 >= n) return "line " + std::to_string(line) + ": a comment is not closed";
      i += 2;
      continue;
    }
    ReadmemItem it;
    it.line = line;
    if (c == '@') {
      size_t s = ++i;
      while (i < n && isWordChar(t[i])) ++i;
      std::string digits;
      for (size_t k = s; k < i; ++k)
        if (t[k] != '_') digits += t[k];
      LogicVec v;
      char bad = 0;
      uint64_t a = 0;
      if (digits.empty() || !lv::parseDigits(digits, 16, v, bad) || v.hasUnknown() || !lv::toUint64(v, a))
        return "line " + std::to_string(line) + ": `@" + std::string(t.substr(s, i - s)) +
               "` is not an address (hexadecimal digits)";
      it.isAddress = true;
      it.address = a;
      items.push_back(std::move(it));
      continue;
    }
    size_t s = i;
    while (i < n && (isWordChar(t[i]) || t[i] == '?')) ++i;
    if (i == s) return "line " + std::to_string(line) + ": unexpected character `" + std::string(1, c) + "`";
    if (t[s] == '_')
      return "line " + std::to_string(line) + ": `" + std::string(t.substr(s, i - s)) +
             "`: a number cannot start with `_` (IEEE 1364-2005 3.5.1)";
    std::string digits;
    for (size_t k = s; k < i; ++k)
      if (t[k] != '_') digits += t[k] == '?' ? 'z' : t[k];  // `?` is z, as in a literal (3.5.1)
    LogicVec v;
    char bad = 0;
    if (digits.empty() || !lv::parseDigits(digits, hex ? 16 : 2, v, bad))
      return "line " + std::to_string(line) + ": `" + std::string(t.substr(s, i - s)) + "` is not a " +
             (hex ? "hexadecimal" : "binary") + " number";
    // Fewer digits than the word: zero-extended, or x / z extended when that is the leftmost digit.
    Bit top = v.msb();
    it.value = lv::resize(v, width, width > v.width() && (top == Bit::X || top == Bit::Z));
    items.push_back(std::move(it));
  }
  return "";
}

}  // namespace vams::sim
