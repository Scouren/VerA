// Parser core: the cursor's out-of-line helpers, the compilation unit, natures and
// disciplines. See parser_impl.h for how the productions are split over files.
#include "parser_impl.h"
#include "vams/base/stack_limit.h"
#include "vams/lex/token_tables.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

// ---- cursor and diagnostics -----------------------------------------------------------------
void Parser::syncStatement() {
  while (!at(TK::Eof) && !kStmtStop.has(peek())) {
    if (advance(), k_[pos_ - 1] == TK::Semi) return;
  }
}

void Parser::skipForHeader() {
  uint32_t depth = 0;
  for (uint32_t i = pos_; k_[i] != TK::Eof && k_[i] != TK::KwBegin && !kStmtStop.has(k_[i]); ++i) {
    if (k_[i] == TK::LParen) ++depth;
    if (k_[i] == TK::RParen && depth-- == 0) {
      pos_ = i + 1;
      return;
    }
  }
}

uint32_t Parser::behind(uint32_t open) const {
  uint32_t depth = 0;
  for (uint32_t i = open; i < n_; ++i) {
    TK k = k_[i];
    if (k == TK::LParen || k == TK::LBracket || k == TK::LBrace || k == TK::AttrOpen)
      ++depth;
    else if (k == TK::RParen || k == TK::RBracket || k == TK::RBrace || k == TK::AttrClose) {
      if (--depth == 0) return i + 1;
    } else if (k == TK::Semi || k == TK::Eof) {
      break;
    }
  }
  return n_ - 1;
}

std::string Parser::describe(uint32_t tok) const {
  TK k = k_[tok];
  std::string t(text(tok));
  switch (k) {
    case TK::Eof: return "end of file";
    case TK::Invalid: return "an invalid token";
    case TK::Identifier: return "identifier `" + t + "`";
    case TK::IntLiteral:
    case TK::RealLiteral:
    case TK::BasedLiteral: return "number `" + t + "`";
    case TK::StringLiteral: return "string " + t;
    case TK::SystemIdentifier: return "system identifier `" + t + "`";
    default: return (isKeyword(k) ? "keyword `" : "`") + t + "`";
  }
}

bool Parser::missing(TK k, uint32_t opener) {
  if (reported(pos_)) return false;
  errorTok_ = pos_;
  bool afterPrev = (k == TK::Semi || k == TK::RParen || k == TK::RBracket || k == TK::RBrace) && pos_ > 0;
  DiagSpan where = afterPrev ? DiagSpan::afterToken(pos_ - 1) : DiagSpan::token(pos_);
  auto b = diags_.report(DiagId::ParseExpectedToken, where);
  b.arg(describeKind(k)).arg(describe(pos_)).label("expected " + describeKind(k) + " here");
  if (opener != kNone32) b.secondary(DiagSpan::token(opener), "to match this " + describe(opener));
  if (afterPrev) b.fixit(where, std::string(info(k).spelling));
  return false;
}

void Parser::expectSemi() {
  if (expect(TK::Semi)) return;
  bool newLine = pos_ == 0 || sm_.fileOf(ts_.loc(pos_ - 1)) != sm_.fileOf(ts_.loc(pos_)) ||
                 sm_.lineCol(ts_.loc(pos_ - 1)).line != sm_.lineCol(ts_.loc(pos_)).line;
  if (!newLine) syncStatement();
}

void Parser::requireLang(NodeKind nk, uint32_t tok, const char* what) {
  uint8_t langs = info(nk).langs;
  if ((langs & langBit(lang_)) || languageReported_) return;
  std::string where;
  for (size_t i = 0; i < static_cast<size_t>(Language::Count_); ++i)
    if (langs & langBit(static_cast<Language>(i)))
      where += (where.empty() ? "`-x " : " or `-x ") + std::string(kLanguages[i].cliName) + "`";
  error(DiagId::ParseNotInLanguage, tok)
      .arg(what)
      .arg(displayName(lang_))
      .label(std::string("this file is being compiled as ") + displayName(lang_))
      .help("compile with " + where + ", or give the file the matching extension (.v, .va, .vams)");
}

bool Parser::otherLanguageKeyword(uint32_t tok) {
  if (k_[tok] != TK::Identifier) return false;
  TK kw = keywordOrIdentifier(text(tok));
  if (kw == TK::Identifier) return false;
  if (info(kw).langs & langBit(lang_)) {  // of this language, but not of the version in force
    error(DiagId::ParseNotInLanguage, tok)
        .arg("`" + std::string(info(kw).spelling) + "`")
        .arg("the keyword set in force")
        .label("a keyword of a later version of the standard")
        .help("read the source as that version: `--std=1364-2005`, or `begin_keywords \"1364-2005\" before it");
    return true;
  }
  error(DiagId::ParseNotInLanguage, tok)
      .arg("`" + std::string(info(kw).spelling) + "`")
      .arg(displayName(lang_))
      .label(std::string("a keyword of Verilog-A/AMS, but this file is being compiled as ") + displayName(lang_))
      .help("compile with `-x verilog-ams` (or `-x verilog-a`), or rename the file to .vams / .va");
  return true;
}

uint32_t Parser::maxDepth() {
  static thread_local const uint32_t limit = threadStack().size >= (size_t(256) << 20) ? 16000 : 1000;
  return limit;
}

bool Parser::tooDeep(uint32_t tok) {
  if (!muted_) {
    error(DiagId::ParseTooDeep, tok).arg(static_cast<long long>(maxDepth())).label("nesting limit reached here");
    muted_ = true;  // everything after this point would be noise
    pos_ = n_ - 1;
  }
  return false;
}

void Parser::skipItem(TK closer) {
  while (!at(TK::Eof) && !at(closer) && !at(TK::KwEndmodule) && !kItemStart.has(peek())) advance();
}

uint32_t Parser::nameless(uint32_t kw, TK closer) {
  expect(TK::Identifier);
  skipItem(closer);
  eat(closer);
  return addNode(NodeKind::Error, kw);
}

uint32_t Parser::identNode() {
  if (at(TK::Identifier)) return addNode(NodeKind::Ident, advance());
  expect(TK::Identifier);
  return addNode(NodeKind::Error, pos_);
}

// ---- compilation unit -----------------------------------------------------------------------
void Parser::run() {
  runItems(0, n_);
  auto r = commit(0);
  ast_.nodes.at<Ast::Lhs>(0) = r.first;
  ast_.nodes.at<Ast::Rhs>(0) = r.second;
}

bool Parser::runPart(uint32_t begin, uint32_t end, std::vector<uint32_t>& items) {
  runItems(begin, end);
  items = std::move(scratch_);
  return pos_ == end || (end == n_ && at(TK::Eof));
}

// The items that start in [begin, end): their nodes behind a Root of their own, the items
// themselves left on the scratch stack.
void Parser::runItems(uint32_t begin, uint32_t end) {
  ast_.nodes.clear();
  ast_.extra.clear();
  ast_.sideAttributes.clear();
  ast_.nodes.reserve((end - begin) / 4 * 3 + 8);  // compact models have 0.65 to 0.72 nodes per token
  ast_.extra.reserve((end - begin) / 4 + 8);
  ast_.nodes.push(NodeKind::Root, 0u, 0u, 0u);
  pos_ = begin;
  while (pos_ < end && !at(TK::Eof)) {
    uint32_t attrs = parseAttributes();
    switch (peek()) {
      case TK::KwNature: push(withAttributes(attrs, parseNature())); break;
      case TK::KwDiscipline: push(withAttributes(attrs, parseDiscipline())); break;
      case TK::KwModule:
      case TK::KwMacromodule: push(withAttributes(attrs, parseModule())); break;
      case TK::KwPrimitive: push(withAttributes(attrs, parsePrimitive())); break;
      case TK::KwConfig: push(withAttributes(attrs, parseConfig())); break;
      case TK::KwParamset: push(withAttributes(attrs, parseParamset())); break;
      case TK::KwConnectmodule: push(withAttributes(attrs, parseModule())); break;  // LRM 7.6: a module_declaration
      case TK::KwConnectrules: push(withAttributes(attrs, parseConnectRules())); break;  // src/mixed/parse_connect.cpp
      default: {
        uint32_t t = pos_;
        if (!otherLanguageKeyword(t))
          error(DiagId::ParseExpectedItem, t).arg(describe(t)).label("not the start of a declaration");
        advance();
        push(addNode(NodeKind::Error, t));
        skipUntil(kItemStart);
      }
    }
  }
}

// ---- natures and disciplines ------------------------------------------------------------------
uint32_t Parser::parseNature() {
  uint32_t kw = advance();
  requireLang(NodeKind::NatureDecl, kw, "a nature declaration");
  if (!at(TK::Identifier)) return nameless(kw, TK::KwEndnature);
  uint32_t name = advance();
  size_t m = mark();
  // A derived nature (LRM 3.6.1.2): `nature N : parent;` with parent a nature or
  // `discipline.potential` / `discipline.flow`. Kept as a NatureAttr whose main token is
  // the `:` and whose value is an Ident or a Member.
  if (at(TK::Colon)) {
    uint32_t colon = advance();
    uint32_t parent = 0;
    if (at(TK::Identifier)) {
      parent = addNode(NodeKind::Ident, advance());
      if (at(TK::Dot) && (peek(1) == TK::KwPotential || peek(1) == TK::KwFlow || peek(1) == TK::Identifier)) {
        advance();
        parent = addNode(NodeKind::Member, advance(), parent);
      }
    } else {
      expect(TK::Identifier);
    }
    if (parent) push(addNode(NodeKind::NatureAttr, colon, parent));
  }
  eat(TK::Semi);
  while (!at(TK::KwEndnature) && !at(TK::Eof) && !kItemStart.has(peek()))
    parseNatureAttr("a nature attribute such as `units`, `access` or `abstol`");
  expect(TK::KwEndnature, kw);
  return addList(NodeKind::NatureDecl, name, m);
}

// name = expression ;
void Parser::parseNatureAttr(const char* what) {
  if (!at(TK::Identifier) && !kNatureAttrKw.has(peek())) {
    expected(what);
    advance();
    syncStatement();
    return;
  }
  uint32_t attr = advance();
  expect(TK::Assign);
  uint32_t value = parseExpr();
  expectSemi();
  push(addNode(NodeKind::NatureAttr, attr, value));
}

uint32_t Parser::parseDiscipline() {
  uint32_t kw = advance();
  requireLang(NodeKind::DisciplineDecl, kw, "a discipline declaration");
  if (!at(TK::Identifier)) return nameless(kw, TK::KwEnddiscipline);
  uint32_t name = advance();
  eat(TK::Semi);
  size_t m = mark();
  while (!at(TK::KwEnddiscipline) && !at(TK::Eof) && !kItemStart.has(peek())) parseDisciplineItem();
  expect(TK::KwEnddiscipline, kw);
  return addList(NodeKind::DisciplineDecl, name, m);
}

// potential nature; flow nature; domain continuous | discrete; or an attribute
void Parser::parseDisciplineItem() {
  TK k = peek();
  if ((k == TK::KwPotential || k == TK::KwFlow) && peek(1) == TK::Dot) {
    // An attribute override (LRM 3.6.2.5): `potential.abstol = 1u;`. A NatureAttr whose
    // main token is the attribute name; the token two before it says which nature.
    advance();
    advance();
    return parseNatureAttr("a nature attribute such as `abstol`");
  }
  if (k == TK::Identifier && peek(1) == TK::Assign)
    return parseNatureAttr("");  // a user-defined attribute (LRM 3.6.2.7)
  uint32_t item = pos_;
  const char* what = "`potential`, `flow` or `domain`";
  if (k == TK::KwPotential || k == TK::KwFlow || k == TK::KwDomain) {
    advance();
    if (k == TK::KwDomain ? at(TK::KwContinuous) || at(TK::KwDiscrete) : at(TK::Identifier)) {
      uint32_t value = advance();
      expectSemi();
      push(addNode(NodeKind::DisciplineItem, item, value));
      return;
    }
    what = k == TK::KwDomain ? "`continuous` or `discrete`" : "a nature name";
  }
  expected(what);
  if (pos_ == item) advance();
  syncStatement();
}

}  // namespace vams
