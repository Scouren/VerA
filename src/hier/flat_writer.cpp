// The token stream of a flat module (flat_writer.h).
#include "flat_writer.h"

#include <cmath>

namespace vams::hier {

void FlatWriter::append(const TokenStream& tokens, const std::vector<TokenPatch>& patches) {
  const uint32_t at = out_->toks.grow(tokens.size());
  std::copy_n(tokens.toks.col<TokenStream::Kind>(), tokens.size(), out_->toks.col<TokenStream::Kind>() + at);
  std::copy_n(tokens.toks.col<TokenStream::Loc>(), tokens.size(), out_->toks.col<TokenStream::Loc>() + at);
  for (const TokenPatch& p : patches) patches_->push_back(TokenPatch{at + p.tok, p.value});
}

void FlatWriter::net(NetRef n, uint32_t locTok) {
  name(n.net, locTok);
  if (n.index == kWhole) return;
  push(TK::LBracket, locTok);
  intLit(n.index, locTok);
  push(TK::RBracket, locTok);
}

void FlatWriter::emit(const Emit& e, uint32_t locTok) {
  switch (e.kind) {
    case Emit::None: break;
    case Emit::Name: name(e.name, locTok); break;
    case Emit::NetBit: net(NetRef{e.name, e.value}, locTok); break;
    case Emit::Int: intLit(e.value, locTok); break;
  }
}

void FlatWriter::intLit(int64_t v, uint32_t locTok) {
  if (v < 0) {
    push(TK::LParen, locTok);
    push(TK::Minus, locTok);
  }
  uint32_t t = push(TK::IntLiteral, locTok);
  patches_->push_back(TokenPatch{t, c.pool.getInt(v < 0 ? -v : v).v});
  if (v < 0) push(TK::RParen, locTok);
}

void FlatWriter::realLit(double v, uint32_t locTok) {
  if (v < 0 || std::signbit(v)) {
    push(TK::LParen, locTok);
    push(TK::Minus, locTok);
  }
  uint32_t t = push(TK::RealLiteral, locTok);
  patches_->push_back(TokenPatch{t, c.pool.getReal(std::fabs(v)).v});
  if (v < 0 || std::signbit(v)) push(TK::RParen, locTok);
}

void FlatWriter::stringLit(const std::string& v, uint32_t locTok) {
  uint32_t t = push(TK::StringLiteral, locTok);
  patches_->push_back(TokenPatch{t, c.pool.getString(c.strings.intern(v)).v});
}

// Copies tokens [a, b], applying the replacements (skipping the first `skip` at a).
void FlatWriter::emitRange(uint32_t a, uint32_t b, size_t skip) {
  size_t i = repl_.from(a);
  for (uint32_t t = a; t <= b;) {
    while (i < repl_.size() && repl_[i].tok < t) ++i;
    const size_t k = i + (t == a ? skip : 0);
    if (k < repl_.size() && repl_[k].tok == t) {
      const Repl& r = repl_[k];
      const uint32_t end = r.end;
      if (r.call)
        r.call(k - i);
      else
        emit(r.what, r.loc);
      t = end + 1;
      continue;
    }
    while (i < repl_.size() && repl_[i].tok == t) ++i;
    const uint32_t next = i < repl_.size() ? std::min(repl_[i].tok, b + 1) : b + 1;
    copy(t, next);
    t = next;
  }
}

}  // namespace vams::hier
