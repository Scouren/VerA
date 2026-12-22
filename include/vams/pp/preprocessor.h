// Preprocessor: raw tokens of one or more files -> one TokenStream.
// Handles `define/`undef (object- and function-like macros), `ifdef/`ifndef/`elsif/
// `else/`endif, `include and `begin_keywords/`end_keywords. It is also where the
// language mode takes effect: a keyword that is not reserved in the active language is
// demoted to a plain identifier here, so lexing stays language-independent.
//
// Every token produced by a macro gets an expansion location, so later diagnostics can
// print "in expansion of macro X" with the call site, at any nesting depth.
#pragma once
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/lex/token_stream.h"

namespace vams {

struct PpOptions {
  Language language = Language::VerilogAMS;
  std::vector<std::string> includeDirs;   // -I
  std::unordered_map<std::string, std::vector<std::string>> fileIncludeDirs;   // a source file (absolute path) -> directories searched first for what it includes
  std::vector<std::string> defines;       // -D NAME or NAME=VALUE
  std::string std;                        // --std: "1364-xxxx" sets the default keyword set (19.11) and refuses newer `begin_keywords sets
  // Protected envelopes (IEEE 1364-2005 clause 28): key files (--protect-keys), keys
  // [owner:]name=<hex> (--protect-key) and the CBC IV in hex (--protect-iv).
  std::vector<std::string> protectKeyFiles, protectKeys;
  std::string protectIv;
  std::vector<std::string> licenseLibraries;   // --license-library: the libraries a decrypt_license or runtime_license may name
  bool runs = false;                           // the design is run, not written to a file (28.4.29)
};

// How the preprocessor reaches the outside world. Batch mode lexes and loads directly;
// the incremental session routes both through queries so dependencies are recorded.
struct PpHost {
  std::function<const RawTokens&(FileId)> tokens;
  std::function<FileId(const std::string& path)> openFile;   // invalid FileId when the file does not exist
};

void preprocess(SourceManager& sm, FileId root, const PpOptions& options, const PpHost& host, DiagSink& diags,
                TokenStream& out);

}  // namespace vams
