#pragma once
#include <memory>

#include "ut.h"
#include "vams/driver/session.h"

// Compiles `text` in memory with the given command-line arguments.
inline std::unique_ptr<vams::Compilation> compileText(std::string text, std::vector<std::string> args = {},
                                                      std::string name = "test.vams") {
  args.push_back(std::move(name));
  auto options = vams::parseArgs(args);
  CHECK(options.has_value());
  options->hasSourceText = true;
  options->sourceText = std::move(text);
  auto c = std::make_unique<vams::Compilation>(*options);
  vams::runPipeline(*c, nullptr);
  return c;
}

inline bool hasDiag(const vams::Compilation& c, vams::DiagId id) {
  for (const vams::Diagnostic& d : c.diags.all())
    if (d.id == id) return true;
  return false;
}

// A small analog model used by several tests. `electrical` is declared inline so the
// tests do not depend on include paths.
inline const char* const kPrelude =
    "nature Current; units = \"A\"; access = I; abstol = 1e-12; endnature\n"
    "nature Voltage; units = \"V\"; access = V; abstol = 1e-6; endnature\n"
    "discipline electrical; potential Voltage; flow Current; enddiscipline\n";
