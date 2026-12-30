// Digits of numbers in two bit-planes (base/logic.h), written straight into a text: the display tasks, the value change
// dumps and lv::toHex and its kin.
//
// `to` needs room for kSlack characters more than asked for: digits are made many at a time, from the most significant
// on, and what a step makes too many is garbage behind the end. The bits of a and b beyond the width are 0, and there
// is at least one word of each.
#pragma once
#include <cstdint>

namespace vams::digits {

inline constexpr uint32_t kSlack = 24;

// How the number `width` bits wide looks as one digit (IEEE 1364-2005 17.1.1.5): x or z if all of its bits are, X if some
// are x, Z if some are z, else 0.
char unknown(const uint64_t* a, const uint64_t* b, uint32_t width);

// Without the bits that are 0 at the top: the width it needs, 0 for 0.
uint32_t significant(const uint64_t* a, const uint64_t* b, uint32_t words);

// The lowest n digits of `each` = 1, 3 or 4 bits. A digit at the top that has fewer bits is unknown as those are.
void power2(char* to, const uint64_t* a, const uint64_t* b, uint32_t width, uint32_t each, uint32_t n);

// Decimal digits of a number without unknown bits. They end at `end`; the first is returned. kDecimal: of 64 bits.
inline constexpr uint32_t kDecimal = 20;
char* decimal(char* end, uint64_t v);
// ... of n words, which are used up.
char* decimal(char* end, uint64_t* words, uint32_t n);
// Room enough for those of so many bits.
constexpr uint32_t decimalRoom(uint32_t width) {
  return width / 3 + kDecimal;
}

}  // namespace vams::digits
