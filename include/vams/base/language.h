// Language modes. See defs/languages.def for the reasoning; in short: one front end, and
// a per-keyword / per-construct bit mask decides what each language accepts.
#pragma once
#include <algorithm>
#include <iterator>
#include <string_view>

#include "vams/base/config.h"

namespace vams {

enum class Language : uint8_t {
#define LANGUAGE(name, cli, display, exts, versions) name,
#include "vams/defs/languages.def"
  Count_
};

namespace lang {
constexpr uint8_t V = 1, A = 2, AMS = 4;
constexpr uint8_t All = V | A | AMS;
constexpr uint8_t Analog = A | AMS;   // constructs of the analog subset
constexpr uint8_t Digital = V | AMS;  // constructs of the digital subset
}  // namespace lang

constexpr uint8_t langBit(Language l) {
  return static_cast<uint8_t>(1u << static_cast<unsigned>(l));
}
static_assert(langBit(Language::Verilog) == lang::V && langBit(Language::VerilogA) == lang::A &&
                  langBit(Language::VerilogAMS) == lang::AMS,
              "lang:: masks must match the order of languages.def");

struct LanguageInfo {
  std::string_view cliName;
  const char* display;
  std::string_view extensions, keywordVersions;  // lists, separated by blanks
};
inline constexpr LanguageInfo kLanguages[] = {
#define LANGUAGE(name, cli, display, exts, versions) {cli, display, exts, versions},
#include "vams/defs/languages.def"
};
constexpr const char* displayName(Language l) {
  return kLanguages[idx(l)].display;
}

namespace detail {
constexpr bool listed(std::string_view list, std::string_view word) {
  for (size_t at = 0; at <= list.size();) {
    const size_t end = std::min(list.find(' ', at), list.size());
    if (list.substr(at, end - at) == word) return !word.empty();
    at = end + 1;
  }
  return false;
}
// The language whose row `matches`; false if there is none.
template <class Matches>
bool findLanguage(Matches matches, Language& out) {
  for (size_t i = 0; i < std::size(kLanguages); ++i)
    if (matches(kLanguages[i])) {
      out = static_cast<Language>(i);
      return true;
    }
  return false;
}
}  // namespace detail

// -x <name>
inline bool languageFromName(std::string_view name, Language& out) {
  return detail::findLanguage([&](const LanguageInfo& l) { return l.cliName == name; }, out);
}
// Default language from the file extension (like gcc: .c vs .cpp).
inline bool languageFromPath(std::string_view path, Language& out) {
  const size_t dot = path.rfind('.');
  return dot != std::string_view::npos &&
         detail::findLanguage([&](const LanguageInfo& l) { return detail::listed(l.extensions, path.substr(dot)); },
                              out);
}
// `begin_keywords "<version>" -> the language whose reserved words apply.
inline bool languageFromKeywordsVersion(std::string_view version, Language& out) {
  return detail::findLanguage([&](const LanguageInfo& l) { return detail::listed(l.keywordVersions, version); }, out);
}

// The keyword sets that reserve Verilog-AMS words (LRM 10.6, Annex B), as numbers: 0 an IEEE
// 1364 set (none of them), 1 "VAMS-2023", 2 "VAMS-2.4", 3 "VAMS-2.3".
inline int keywordSetNumber(std::string_view version) {
  return version == "VAMS-2.4" ? 2 : version == "VAMS-2.3" ? 3 : version.starts_with("1364-") ? 0 : 1;
}
// Whether set `set` reserves `name`; `reserved`: Table B.1 has it. Annex G says what changed:
// 2023 added the jump statements, expm1 and ln1p and removed net_resolution (Table G.7),
// 2.4 added absdelta and noise_table_log (Table G.6).
inline bool inKeywordSet(std::string_view name, bool reserved, int set) {
  if (set == 0) return false;
  if (set > 1 && name == "net_resolution") return true;
  if (set > 1 && (name == "break" || name == "continue" || name == "return" || name == "expm1" || name == "ln1p"))
    return false;
  if (set > 2 && (name == "absdelta" || name == "noise_table_log")) return false;
  return reserved;
}

}  // namespace vams
