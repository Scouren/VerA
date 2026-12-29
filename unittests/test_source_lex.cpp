// source/ and lex/: locations, the token tables, the lexer.
#include "helpers.h"

using namespace vams;

TEST(source_locations_decode_lazily) {
  SourceManager sm;
  FileId a = sm.addVirtualFile("a.va", "line one\nline two\n"), b = sm.addVirtualFile("b.va", "x\n");
  SourceLoc loc = sm.loc(a, 14);  // 't' of "two"
  CHECK(sm.fileOf(loc) == a);
  CHECK_EQ(sm.lineCol(loc).line, 2u);
  CHECK_EQ(sm.lineCol(loc).col, 6u);
  CHECK_EQ(sm.lineText(loc), std::string_view("line two"));
  CHECK(sm.fileOf(sm.loc(b, 0)) == b);
  CHECK(sm.loc(a, 0) != sm.loc(b, 0));  // one address space for all files
}

TEST(expansion_locations_keep_macro_provenance) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("m.va", "`define G 1e-12\nx = `G;\n");
  SourceLoc spelling = sm.loc(f, 10), call = sm.loc(f, 20), name = sm.loc(f, 8);
  SourceLoc exp = sm.makeExpansion(spelling, SourceRange{call, sm.loc(f, 22)}, name);
  CHECK(exp.isExpansion());
  CHECK(sm.spelling(exp) == spelling);
  CHECK(sm.expansion(exp)->callBegin == call);
  CHECK_EQ(sm.lineCol(exp).line, 1u);  // decodes to where the text is
}

TEST(replacing_text_keeps_old_locations_decodable) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("f.va", "abc\n");
  SourceLoc old = sm.loc(f, 1);
  uint64_t h = sm.contentHash(f);
  sm.setText(f, "abcdef\nxyz\n");
  CHECK(sm.contentHash(f) != h);
  CHECK(sm.fileOf(old) == f);
  CHECK_EQ(sm.text(f), std::string_view("abcdef\nxyz\n"));
}

// tokens.def -> tables, checked for every row so a new token is covered automatically.
TEST(every_keyword_is_found_by_the_perfect_hash) {
  for (size_t i = 0; i < kNumTokens; ++i) {
    const TokenInfo& ti = kTokenInfo[i];
    if (ti.cls != TokenClass::Keyword) continue;
    CHECK(keywordOrIdentifier(ti.spelling) == static_cast<TokenKind>(i));
    // not "x": casex is a keyword
    CHECK(keywordOrIdentifier(std::string(ti.spelling) + "_q") == TokenKind::Identifier);
  }
}

static std::vector<TokenKind> lexKinds(const std::string& text, uint32_t* errors = nullptr) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("t.va", text);
  DiagSink diags;
  RawTokens toks;
  lex(sm, f, LexOptions{}, diags, toks);
  if (errors) *errors = diags.errorCount();
  std::vector<TokenKind> kinds(toks.toks.col<RawTokens::Kind>(), toks.toks.col<RawTokens::Kind>() + toks.size());
  // Invariant: re-scanning every token from its offset reproduces a token that ends
  // before the next one starts (this is what lets tokens be stored without a length).
  for (uint32_t i = 0; i + 1 < toks.size(); ++i) {
    uint32_t off = toks.toks.at<RawTokens::Offset>(i);
    CHECK(off + tokenLength(kinds[i], text.data() + off) <= toks.toks.at<RawTokens::Offset>(i + 1));
  }
  return kinds;
}

TEST(every_punctuation_lexes_as_itself) {
  for (size_t i = 0; i < kNumTokens; ++i) {
    const TokenInfo& ti = kTokenInfo[i];
    if (ti.cls != TokenClass::Punct) continue;
    std::vector<TokenKind> k = lexKinds(std::string(ti.spelling));
    CHECK_EQ(k.size(), size_t(2));  // the token and Eof: longest match wins
    CHECK(k[0] == static_cast<TokenKind>(i));
  }
}

TEST(lexer_numbers_and_scale_factors) {
  using TK = TokenKind;
  std::vector<TokenKind> k = lexKinds("12 1.5 1e-12 4.7k 10f 1_000");
  std::vector<TokenKind> want = {TK::IntLiteral,  TK::RealLiteral, TK::RealLiteral, TK::RealLiteral,
                                 TK::RealLiteral, TK::IntLiteral,  TK::Eof};
  CHECK(k == want);
  CHECK_EQ(parseNumber("4.7k"), 4700.0);
  CHECK_EQ(parseNumber("1_000"), 1000.0);
  CHECK_EQ(parseNumber("10f"), 10e-15);
  uint32_t errors = 0;
  lexKinds("12ohm", &errors);
  CHECK_EQ(errors, 1u);
}

TEST(lexer_reports_and_recovers) {
  uint32_t errors = 0;
  std::vector<TokenKind> k = lexKinds("a # \x01 \"open\n b /* never closed", &errors);
  CHECK_EQ(errors, 3u);  // control character, unterminated string, unterminated comment
  CHECK(k.back() == TokenKind::Eof);
  CHECK(std::ranges::count(k, TokenKind::Identifier) == 2);  // a and b still lexed
}

TEST(comments_are_trivia_only_when_asked) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("t.va", "a // one\n/* two */ b\n");
  DiagSink diags;
  RawTokens plain, withTrivia;
  lex(sm, f, LexOptions{}, diags, plain);
  lex(sm, f, LexOptions{.keepTrivia = true}, diags, withTrivia);
  CHECK(plain.trivia.empty());
  CHECK_EQ(withTrivia.trivia.size(), size_t(4));  // two [begin, end) pairs
  CHECK_EQ(plain.size(), withTrivia.size());
}
