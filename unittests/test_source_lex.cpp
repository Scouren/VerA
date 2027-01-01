// source/ and lex/: locations, the token tables, the lexer.
#include "helpers.h"
#include "vams/lex/token_tables.h"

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

TEST(line_directives_belong_to_a_text) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("f.v", "a\nb\nc\nd\n");
  sm.addLineDirective(f, 1, 10, "x.v");
  sm.addLineDirective(f, 3, 70, "y.v");
  CHECK(sm.presumed(f, 1) == std::pair(std::string_view("f.v"), uint64_t(1)));
  CHECK(sm.presumed(f, 3) == std::pair(std::string_view("x.v"), uint64_t(11)));
  sm.addLineDirective(f, 2, 50, "z.v");  // the file is read again: the later ones are gone
  CHECK(sm.presumed(f, 4) == std::pair(std::string_view("z.v"), uint64_t(51)));
  sm.setText(f, "e\n");
  CHECK(sm.presumed(f, 4) == std::pair(std::string_view("f.v"), uint64_t(4)));
}

TEST(line_text_is_found_from_any_place) {
  SourceManager sm;
  FileId f = sm.addVirtualFile("f.v", "ab\r\n\ncd");
  CHECK_EQ(sm.lineText(sm.loc(f, 0)), std::string_view("ab"));
  CHECK_EQ(sm.lineText(sm.loc(f, 3)), std::string_view("ab"));
  CHECK_EQ(sm.lineText(sm.loc(f, 4)), std::string_view(""));
  CHECK_EQ(sm.lineText(sm.loc(f, 7)), std::string_view("cd"));  // the end of the file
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
  lex(sm, f, diags, toks);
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

TEST(number_base_and_digits) {
  using TK = TokenKind;
  // The digits belong to the base only beside it; else the preprocessor joins them (19.3.1, 3.5.1).
  CHECK((lexKinds("8'hF_f 'b 01 'sd?") ==
         std::vector<TK>{TK::IntLiteral, TK::BasedLiteral, TK::BasedLiteral, TK::BasedLiteral, TK::Eof}));
  CHECK((lexKinds("8'h\nff 'sb /**/ 1") ==
         std::vector<TK>{TK::IntLiteral, TK::NumberBase, TK::Identifier, TK::NumberBase, TK::IntLiteral, TK::Eof}));
}

TEST(timescale_operand_is_no_token) {
  using TK = TokenKind;
  CHECK((lexKinds("`timescale 1ns/100ps module /**/") == std::vector<TK>{TK::TickIdentifier, TK::KwModule, TK::Eof}));
  CHECK((lexKinds("`timescale 10 /* x\n */ us // y\n / 1\nfs module") ==
         std::vector<TK>{TK::TickIdentifier, TK::KwModule, TK::Eof}));
  CHECK((lexKinds("`timescale 2ns/1ps module\nendmodule") ==
         std::vector<TK>{TK::TickIdentifier, TK::KwEndmodule, TK::Eof}));  // malformed: the line
  const TimescaleScan scan = scanTimescale(" 100us / 1 fs;");
  CHECK(scan.ok && scan.unit == -4 && scan.precision == -15 && *scan.end == ';');
  CHECK(!scanTimescale(" 1000us/1fs").ok && !scanTimescale("1ns").ok && !scanTimescale("1 /* open").ok);
}

TEST(lexer_reports_and_recovers) {
  uint32_t errors = 0;
  std::vector<TokenKind> k = lexKinds("a # \x01 \"open\n b /* never closed", &errors);
  CHECK_EQ(errors, 3u);  // control character, unterminated string, unterminated comment
  CHECK(k.back() == TokenKind::Eof);
  CHECK(std::ranges::count(k, TokenKind::Identifier) == 2);  // a and b still lexed
}

// scanString against a loop over the characters: every length, and what can stand in a string at every place.
TEST(strings_end_where_a_loop_over_them_ends) {
  auto plain = [](const char* p) {
    const char* continued = nullptr;
    for (++p; *p != '\0' && *p != '"' && *p != '\n'; ++p) {
      if (*p != '\\') continue;
      if (p[1] == '\n' || (p[1] == '\r' && p[2] == '\n')) {
        if (!continued) continued = p;
        p += p[1] == '\n' ? 1 : 2;
      } else if (p[1] != '\0') {
        ++p;
      }
    }
    return StringScan{*p == '"' ? p + 1 : p, *p == '"', continued};
  };
  for (const std::string_view what : {"", "\"", "\\\"", "\\", "\n", "\\\n", "\\\r\n", "\r", "\\\\", "\\\\\""})
    for (const std::string_view end : {"\" x", "", "\n\"", "\\"})
      for (size_t length = 0; length <= 97; ++length)
        for (size_t at = 0; at <= length; at += 1 + length / 12) {
          std::string text = "\"" + std::string(at, 'a');
          text.append(what).append(length - at, 'b').append(end).append(kSourcePadding, '\0');
          const StringScan got = scanString(text.data()), want = plain(text.data());
          CHECK(got.end == want.end && got.terminated == want.terminated && got.continued == want.continued);
        }
}
