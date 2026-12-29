// A token stream made from another one: what the split (split.cpp) and connect module insertion (connect.cpp)
// write their programs with.
#pragma once
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "../hier/token_extent.h"
#include "vams/lex/token_stream.h"
#include "vams/source/source_manager.h"

namespace vams::mixed {

using TK = TokenKind;

// Builds a token stream from another one: ranges replaced or dropped, tokens inserted.
// New tokens get real text in a source file of their own (`<mixed>`), so every later
// stage reads them like any other token. Rewriters that share `synth` share new tokens.
class Rewriter {
 public:
  struct Tok {
    TK kind;
    bool synth;
    uint32_t v;  // the input token, or the offset of the text in the synthesized file
  };
  Rewriter(const TokenStream& in, SourceManager& sm, std::string& synth) : in_(in), sm_(sm), synth_(synth) {}

  Tok orig(uint32_t t) const { return Tok{in_.kind(t), false, t}; }
  Tok tok(TK kind, std::string_view text) {
    uint32_t off = static_cast<uint32_t>(synth_.size());
    synth_ += text;
    synth_ += '\n';
    return Tok{kind, true, off};
  }
  Tok ident(std::string_view name);  // escaped if it has to be (`a+b$mxa`)
  Tok punct(TK kind) { return tok(kind, info(kind).spelling); }
  Tok kw(TK kind) { return tok(kind, info(kind).spelling); }
  Tok intLit(int64_t v) { return tok(TK::IntLiteral, std::to_string(v)); }

  // Tokens a..b (inclusive) become `with`. A range that starts inside one replaced
  // already is ignored.
  void replace(uint32_t a, uint32_t b, std::vector<Tok> with) {
    if (covered(a)) return;
    repl_[a] = Repl{b, std::move(with)};
  }
  void drop(uint32_t a, uint32_t b) { replace(a, b, {}); }
  // Of a declaration, tokens [first, last], with list items that begin at `starts`: drops those that are `gone`, with
  // their commas; the whole of it if all are.
  void dropListItems(std::span<const uint32_t> starts, const std::vector<bool>& gone, uint32_t first, uint32_t last,
                     const hier::TokenExtents& extents);
  void insertBefore(uint32_t t, const std::vector<Tok>& with) {
    auto& v = ins_[t];
    v.insert(v.end(), with.begin(), with.end());
  }
  bool covered(uint32_t t) const {
    auto it = repl_.upper_bound(t);
    if (it == repl_.begin()) return false;
    --it;
    return t >= it->first && t <= it->second.end;
  }
  // `origin`, if given, gets for each output token the input token it copies (kNone32: new).
  TokenStream build(const std::string& name, std::vector<uint32_t>* origin = nullptr);

 private:
  struct Repl {
    uint32_t end;
    std::vector<Tok> with;
  };
  const TokenStream& in_;
  SourceManager& sm_;
  std::string& synth_;  // shared by the rewriters of one split
  std::map<uint32_t, Repl> repl_;
  std::map<uint32_t, std::vector<Tok>> ins_;
};

}  // namespace vams::mixed
