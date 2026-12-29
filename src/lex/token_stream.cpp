// What later stages and the dumps ask of a token table: texts, marks, fingerprints, listings.
#include "vams/lex/token_stream.h"

#include <string>

namespace vams {

std::string_view tokenText(const TokenStream& ts, const SourceManager& sm, uint32_t tok) {
  const char* p = sm.ptr(ts.loc(tok));
  return std::string_view(p, tokenLength(ts.kind(tok), p));
}

// ---- marks ---------------------------------------------------------------------------------------
TokenKind TokenStream::defaultNettype(uint32_t tok) const {
  TokenKind type = TokenKind::KwWire;
  for (const Mark& m : marks) {
    if (m.token > tok) break;
    if (m.kind == Mark::Resetall) type = TokenKind::KwWire;
    if (m.kind == Mark::DefaultNettype) type = static_cast<TokenKind>(m.a);
  }
  return type;
}

int TokenStream::keywordSetAt(uint32_t tok) const {
  int set = 1;
  for (const Mark& m : marks) {
    if (m.token > tok) break;
    if (m.kind == Mark::KeywordSet) set = m.a;
  }
  return set;
}

std::string defaultDisciplineAt(const TokenStream& ts, uint32_t tok, std::string_view netType) {
  using Mark = TokenStream::Mark;
  const std::string_view type = netType.empty() ? "wire" : netType;
  int32_t unqualified = -1, qualified = -1;  // indexes into markTexts
  for (const Mark& m : ts.marks) {
    if (m.token > tok) break;
    if (m.kind == Mark::Resetall || (m.kind == Mark::DefaultDiscipline && m.a < 0))
      unqualified = qualified = -1;
    else if (m.kind == Mark::DefaultDiscipline && m.b < 0)
      unqualified = m.a;
    else if (m.kind == Mark::DefaultDiscipline && ts.markTexts[static_cast<size_t>(m.b)] == type)
      qualified = m.a;
  }
  const int32_t first = netType.empty() ? unqualified : qualified, second = netType.empty() ? qualified : unqualified;
  const int32_t chosen = first >= 0 ? first : second;
  return chosen < 0 ? std::string() : ts.markTexts[static_cast<size_t>(chosen)];
}
// ---- fingerprints (incremental sessions) -------------------------------------------------------
uint64_t fingerprint(const RawTokens& toks, std::string_view text) {
  uint64_t h = toks.toks.hash(toks.file.v);
  const TokenKind* kinds = toks.toks.col<RawTokens::Kind>();
  const uint32_t* offs = toks.toks.col<RawTokens::Offset>();
  for (uint32_t i = 0; i < toks.size(); ++i)  // spelling of variable tokens is part of the identity
    if (info(kinds[i]).spelling.empty())
      h = hashBytes(text.data() + offs[i], tokenLength(kinds[i], text.data() + offs[i]), h);
  return h;
}

uint64_t fingerprint(const TokenStream& ts, const SourceManager& sm, std::vector<uint32_t>* content) {
  if (content) content->resize(ts.size());
  uint64_t h = hashBytes(ts.toks.col<TokenStream::Kind>(), ts.size(), ts.size());
  for (const TokenStream::Mark& m : ts.marks)  // directives are part of what later stages see
    h = hashCombine(hashCombine(h, (uint64_t(m.kind) << 32) | m.token),
                    (uint64_t(static_cast<uint32_t>(m.a)) << 32) | static_cast<uint32_t>(m.b));
  for (uint32_t i = 0; i < ts.size(); ++i) {
    // Positions are hashed relative to their file so that the fingerprint survives a
    // file being moved to a new address range; text is hashed for variable tokens.
    SourceLoc sp = sm.spelling(ts.loc(i));
    h = hashCombine(h, (uint64_t(sm.fileOf(sp).v) << 32) | sm.offsetOf(sp));
    h = hashCombine(h, ts.loc(i).isExpansion());
    uint64_t text = static_cast<uint64_t>(ts.kind(i));
    if (info(ts.kind(i)).spelling.empty()) {
      text = hashString(tokenText(ts, sm, i), text);
      h = hashCombine(h, text);
    }
    if (content) (*content)[i] = static_cast<uint32_t>(text ^ (text >> 32));
  }
  return h;
}

// ---- --dump=tokens, --dump=pp ------------------------------------------------------------------
static void appendEscaped(std::string& out, std::string_view s) {
  for (char c : s) {
    if (c == '\n')
      out += "\\n";
    else if (c == '\t')
      out += "\\t";
    else
      out += c;
  }
}

void dumpRawTokens(const RawTokens& toks, const SourceManager& sm, std::string& out) {
  std::string_view text = sm.text(toks.file);
  for (uint32_t i = 0; i < toks.size(); ++i) {
    TokenKind k = toks.toks.at<RawTokens::Kind>(i);
    uint32_t off = toks.toks.at<RawTokens::Offset>(i);
    LineCol lc = sm.lineCol(sm.loc(toks.file, off));
    out += std::to_string(lc.line) + ":" + std::to_string(lc.col) + " " + std::string(info(k).name);
    uint32_t len = tokenLength(k, text.data() + off);
    if (len) {
      out += " `";
      appendEscaped(out, text.substr(off, len));
      out += "`";
    }
    out += "\n";
  }
}

void dumpTokenStream(const TokenStream& ts, const SourceManager& sm, std::string& out) {
  for (uint32_t i = 0; i < ts.size(); ++i) {
    out += std::string(info(ts.kind(i)).name);
    std::string_view text = tokenText(ts, sm, i);
    if (!text.empty()) {
      out += " `";
      appendEscaped(out, text);
      out += "`";
    }
    // Macro provenance, innermost first.
    SourceLoc loc = ts.loc(i);
    for (int depth = 0; depth < 8; ++depth) {
      const ExpansionInfo* e = sm.expansion(loc);
      if (!e) break;
      const char* name = sm.ptr(e->macroName);
      out += depth == 0 ? "  <- " : " <- ";
      out += std::string(name, static_cast<size_t>(scanIdent(name) - name));
      loc = e->callBegin;
    }
    out += "\n";
  }
}

}  // namespace vams
