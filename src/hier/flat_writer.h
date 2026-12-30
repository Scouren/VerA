// The token stream of a flat module as it is written: tokens copied from the source, with the ranges that
// mean something else replaced, and new ones. A new token keeps the location of the source token it stands
// for; a token whose meaning changed gets its value through a TokenPatch (hier/flatten.h).
#pragma once
#include <algorithm>
#include <functional>
#include <span>
#include <string>
#include <vector>

#include "vams/driver/compilation.h"
#include "vams/hier/flatten.h"

namespace vams::hier {

using TK = TokenKind;

class FlatWriter {
 public:
  FlatWriter(Compilation& comp, const TokenStream& tokens) : c(comp), ts(tokens) {}

  static constexpr int64_t kWhole = INT64_MIN;  // no element of a vector net (a declared index may be negative)
  struct NetRef {                               // a flat net, or an element of one
    Symbol net;
    int64_t index = kWhole;
  };

 protected:
  Compilation& c;
  const TokenStream& ts;
  TokenStream* out_ = nullptr;
  std::vector<TokenPatch>* patches_ = nullptr;

  // Replacements of token ranges while one item is copied (outermost first per token).
  // Most are a name, a bit of a net or a number: plain data. `call` does the others.
  struct Emit {
    enum Kind : uint8_t { None, Name, NetBit, Int } kind = None;
    Symbol name;
    int64_t value = 0;
  };
  struct Repl {
    uint32_t tok, end;  // the tokens [tok, end] ...
    uint32_t loc = 0;   // ... become `what`, located at `loc`
    Emit what;
    std::function<void(size_t level)> call;
  };
  // The replacements of the item being copied, by first token, in the order they were made.
  class ReplList {
   public:
    void add(Repl r) {
      sorted_ = sorted_ && (list_.empty() || list_.back().tok <= r.tok);
      list_.push_back(std::move(r));
    }
    void addFirst(Repl r) { list_.insert(list_.begin() + static_cast<ptrdiff_t>(from(r.tok)), std::move(r)); }
    size_t from(uint32_t tok) {  // the first one at or after `tok`
      if (!sorted_) {
        std::ranges::stable_sort(list_, {}, &Repl::tok);
        sorted_ = true;
      }
      return static_cast<size_t>(std::ranges::lower_bound(list_, tok, {}, &Repl::tok) - list_.begin());
    }
    size_t size() const { return list_.size(); }
    const Repl& operator[](size_t i) const { return list_[i]; }
    void clear() {
      list_.clear();
      sorted_ = true;
    }

   private:
    std::vector<Repl> list_;
    bool sorted_ = true;
  };
  ReplList repl_;
  void replace(uint32_t tok, uint32_t end, std::function<void(size_t)> call) {
    repl_.add(Repl{tok, end, tok, {}, std::move(call)});
  }
  void replace(uint32_t tok, uint32_t end, uint32_t loc, Emit what) {
    if (what.kind != Emit::None) repl_.add(Repl{tok, end, loc, what, nullptr});
  }
  void replaceToken(uint32_t tok, Emit what) { replace(tok, tok, tok, what); }
  static Emit nameUnless(Symbol orig, Symbol s) { return s == orig ? Emit{} : Emit{Emit::Name, s, 0}; }

  // ---- tokens out ----
  uint32_t push(TK k, uint32_t locTok) {
    out_->toks.push(k, ts.loc(std::min(locTok, ts.size() - 1)).raw);
    return out_->size() - 1;
  }
  void copy(uint32_t t) { out_->toks.push(ts.kind(t), ts.loc(t).raw); }
  void copy(uint32_t first, uint32_t end) {  // [first, end)
    if (end - first < 8) {                   // between two replacements stand one or two tokens
      for (uint32_t t = first; t < end; ++t) copy(t);
      return;
    }
    const uint32_t at = out_->toks.grow(end - first);
    std::copy_n(ts.toks.col<TokenStream::Kind>() + first, end - first, out_->toks.col<TokenStream::Kind>() + at);
    std::copy_n(ts.toks.col<TokenStream::Loc>() + first, end - first, out_->toks.col<TokenStream::Loc>() + at);
  }
  void append(const TokenStream& tokens, const std::vector<TokenPatch>& patches);  // what was written elsewhere
  void name(Symbol s, uint32_t locTok) {
    uint32_t t = push(TK::Identifier, locTok);
    patches_->push_back(TokenPatch{t, s.v});
  }
  void name(std::string_view s, uint32_t locTok) { name(c.strings.intern(s), locTok); }
  void net(NetRef n, uint32_t locTok);
  void emit(const Emit& e, uint32_t locTok);
  void intLit(int64_t v, uint32_t locTok);
  void realLit(double v, uint32_t locTok);
  void stringLit(const std::string& v, uint32_t locTok);
  void emitRange(uint32_t a, uint32_t b, size_t skip = 0);
};

}  // namespace vams::hier
