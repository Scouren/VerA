// Language modes. See defs/languages.def for the reasoning; in short: one front end, and
// a per-keyword / per-construct bit mask decides what each language accepts.
#pragma once
#include <string_view>

#include "vams/base/config.h"

namespace vams {

enum class Language : uint8_t {
#define LANGUAGE(name, cli, exts, version) name,
#include "vams/defs/languages.def"
  Count_
};

namespace lang {
constexpr uint8_t V = 1, A = 2, AMS = 4;
constexpr uint8_t All = V | A | AMS;
constexpr uint8_t Analog = A | AMS;    // constructs of the analog subset
constexpr uint8_t Digital = V | AMS;   // constructs of the digital subset
}  // namespace lang

constexpr uint8_t langBit(Language l) { return static_cast<uint8_t>(1u << static_cast<unsigned>(l)); }
static_assert(langBit(Language::Verilog) == lang::V && langBit(Language::VerilogA) == lang::A &&
              langBit(Language::VerilogAMS) == lang::AMS,
              "lang:: masks must match the order of languages.def");

struct LanguageInfo {
  std::string_view name, cliName, extensions, keywordsVersion, display;
};
inline constexpr LanguageInfo kLanguages[] = {
#define LANGUAGE(name, cli, exts, version) {#name, cli, exts, version, ""},
#include "vams/defs/languages.def"
};
constexpr const LanguageInfo& info(Language l) { return kLanguages[idx(l)]; }
constexpr const char* displayName(Language l) {
  return l == Language::Verilog ? "Verilog" : l == Language::VerilogA ? "Verilog-A" : "Verilog-AMS";
}

// -x <name>
inline bool languageFromName(std::string_view s, Language& out) {
  for (size_t i = 0; i < static_cast<size_t>(Language::Count_); ++i)
    if (kLanguages[i].cliName == s) {
      out = static_cast<Language>(i);
      return true;
    }
  return false;
}

// Default language from the file extension (like gcc: .c vs .cpp).
inline bool languageFromPath(std::string_view path, Language& out) {
  size_t dot = path.rfind('.');
  if (dot == std::string_view::npos) return false;
  std::string_view ext = path.substr(dot);
  for (size_t i = 0; i < static_cast<size_t>(Language::Count_); ++i) {
    std::string_view list = kLanguages[i].extensions;
    while (!list.empty()) {
      size_t sp = list.find(' ');
      std::string_view one = list.substr(0, sp);
      if (one == ext) {
        out = static_cast<Language>(i);
        return true;
      }
      if (sp == std::string_view::npos) break;
      list.remove_prefix(sp + 1);
    }
  }
  return false;
}

// `begin_keywords "<version>" -> the language whose reserved words apply.
inline bool languageFromKeywordsVersion(std::string_view v, Language& out) {
  for (size_t i = 0; i < static_cast<size_t>(Language::Count_); ++i)
    if (kLanguages[i].keywordsVersion == v) {
      out = static_cast<Language>(i);
      return true;
    }
  if (v == "1364-1995" || v == "1364-2001" || v == "1364-2001-noconfig") {
    out = Language::Verilog;
    return true;
  }
  if (v == "VAMS-2.3" || v == "VAMS-2023") {
    out = Language::VerilogAMS;
    return true;
  }
  return false;
}

}  // namespace vams
