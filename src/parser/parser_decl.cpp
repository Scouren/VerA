// Parser: declarations (IEEE 1364-2005 A.2), shared by the three languages.
// Ports, nets, variables, parameters, functions and tasks, with their ranges, strengths,
// delays and attribute instances.
#include "parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

// ---- attribute instances (A.9.1): (* name [= constant] {, name [= constant]} *) -------------------
uint32_t Parser::parseAttributes() {
  if (!at(TK::AttrOpen)) return 0;
  uint32_t first = pos_;
  if (attrDepth_)
    error(DiagId::ParseExpectedExpr, pos_).arg("an attribute instance").label("attribute instances do not nest: an attribute value cannot hold one (IEEE 1364-2005 3.8)");
  size_t m = mark();
  while (at(TK::AttrOpen)) {   // several instances in a row: (* a *) (* b *)
    uint32_t open = advance();
    do {
      if (!at(TK::Identifier) && !(analogLang() && at(TK::KwUnits))) {   // `units` is a keyword of nature declarations and an attribute name (LRM 3.2.1)
        expected("an attribute name");
        break;
      }
      uint32_t name = advance();
      ++attrDepth_;
      uint32_t value = eat(TK::Assign) ? parseExpr() : 0;
      --attrDepth_;
      push(addNode(NodeKind::AttrSpec, name, value));
    } while (eat(TK::Comma));
    if (!eat(TK::AttrClose)) {
      auto b = error(DiagId::ParseExpectedToken, pos_);
      b.arg("`*)`").arg(describe(pos_)).label("the attribute instance is not closed").secondary(DiagSpan::token(open), "it starts here");
      while (!at(TK::Eof) && !at(TK::AttrClose) && !at(TK::Semi) && !kStmtStop.has(peek())) advance();
      eat(TK::AttrClose);
    }
  }
  return addList(NodeKind::Attributes, first, m);
}

void Parser::skipAttributes() {
  if (at(TK::AttrOpen)) (void)parseAttributes();
}

// ---- pieces of a declaration ---------------------------------------------------------------------
uint32_t Parser::parseRange() {
  uint32_t open = advance();   // [
  uint32_t msb = parseExpr();
  expect(TK::Colon);
  uint32_t lsb = parseExpr();
  expect(TK::RBracket, open);
  return addNode(NodeKind::Range, open, msb, lsb);
}

bool Parser::parseDeclarators(bool allowInit) {
  do {
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      // `real endcase;`: a keyword where the name belongs. It is the name that was meant, so
      // it opens or closes nothing, and the next declaration is checked too.
      if (!isKeyword(peek()) || (peek(1) != TK::Semi && peek(1) != TK::Comma)) return false;
      advance();
      continue;
    }
    uint32_t name = advance();
    if (!at(TK::LBracket) && !(allowInit && at(TK::Assign))) {
      push(addNode(NodeKind::Ident, name));
      continue;
    }
    size_t m = mark();
    while (at(TK::LBracket)) push(parseRange());
    if (allowInit && eat(TK::Assign)) push(parseExpr());
    push(addList(NodeKind::Declarator, name, m));
  } while (eat(TK::Comma));
  return true;
}

bool Parser::isStrengthAhead() const { return at(TK::LParen) && kStrengthKw.has(peek(1)); }

// (strength0, strength1) | (strength1, strength0) | (strength) for pull gates and trireg
uint32_t Parser::parseStrength() {
  uint32_t open = advance();
  uint32_t first = advance(), second = first;
  if (eat(TK::Comma)) {
    if (kStrengthKw.has(peek())) second = advance();
    else expected("a drive strength such as `strong1` or `weak0`");
  }
  expect(TK::RParen, open);
  return addNode(NodeKind::Strength, open, first, second);
}

// delay_value (A.2.2.3): a number, a name, or a parenthesised min:typ:max expression.
uint32_t Parser::parseDelayValue() {
  switch (peek()) {
    // A delay is an unsigned or a real number: in `#1 'h3` the `'h3` is not part of it
    // (a size and a base are separate tokens, and here the integer is the whole delay).
    case TK::IntLiteral: {
      // `#64'd5 x = 1;`: a sized number as the delay (IEEE 1364 A.2.2.3). A statement cannot
      // start with `'d5`, but the value after an intra-assignment delay can: `x = #1 'h3;`.
      if (TK after = peek(1) == TK::BasedLiteral ? peek(2) : TK::Eof; after == TK::Identifier || after == TK::SystemIdentifier || isKeyword(after)) {
        uint32_t size = pos_;
        error(DiagId::ParseExpectedToken, size).arg("an unsigned number, a real number, a name or `(` after `#`").arg("the sized number `" + std::string(text(size)) + std::string(text(size + 1)) + "`")
            .label("write a sized delay in parentheses: `#(...)` (IEEE 1364-2005 A.2.2.3)");
        advance();
        return addNode(NodeKind::IntLit, advance());
      }
      return addNode(NodeKind::IntLit, advance());
    }
    case TK::RealLiteral: return parseNumber();
    case TK::Identifier: {
      uint32_t n = addNode(NodeKind::Ident, advance());
      while (at(TK::Dot) && peek(1) == TK::Identifier) {
        advance();
        n = addNode(NodeKind::Member, advance(), n);
      }
      return n;
    }
    case TK::LParen: {
      uint32_t open = advance();
      uint32_t e = parseMinTypMax();
      expect(TK::RParen, open);
      return e;
    }
    default:
      expected("a delay: a number, a name or a parenthesised expression");
      return addNode(NodeKind::Error, pos_);
  }
}

// #value | #(v1 [, v2 [, v3]])
uint32_t Parser::parseDelay() {
  uint32_t hash = advance();
  size_t m = mark();
  if (at(TK::LParen)) {
    uint32_t open = advance();
    do push(parseMinTypMax());
    while (eat(TK::Comma));
    expect(TK::RParen, open);
  } else {
    push(parseDelayValue());
  }
  return addList(NodeKind::Delay, hash, m);
}

// ---- ports ---------------------------------------------------------------------------------------
// input|output|inout [net type | reg | integer | time | real | realtime] [signed] [range] names
// In a header (a list_of_port_declarations, or the port list of a function or task) the
// names run up to the next direction keyword and there is no `;`.
uint32_t Parser::parsePortDecl(bool inHeader) {
  uint32_t dir = advance();
  size_t m = mark();
  // A.2.1.2: [discipline] [net type | wreal | reg]; `wreal` is an identifier to the parser.
  const TK next = peek(1);
  if (analogLang() && at(TK::Identifier) && (next == TK::Identifier || next == TK::LBracket || next == TK::KwSigned || next == TK::KwReg || kNetTypeKw.has(next))) push(modifier());
  if (lang_ == Language::VerilogA && (kNetTypeKw.has(peek()) || at(TK::KwReg))) requireLang(NodeKind::WireDecl, pos_, "a net type or `reg` in a port declaration");
  if (kNetTypeKw.has(peek()) || at(TK::KwReg) || at(TK::KwInteger) || at(TK::KwTime) || at(TK::KwReal) || at(TK::KwRealtime)) push(modifier());
  else if (analogLang() && at(TK::Identifier) && text(pos_) == "wreal" && (peek(1) == TK::Identifier || peek(1) == TK::LBracket)) push(modifier());   // `input logic wreal x`
  if (at(TK::KwSigned) || at(TK::KwUnsigned)) push(modifier());
  if (at(TK::LBracket)) push(parseRange());
  if (!inHeader) {
    if (parseDeclarators(true)) expectSemi();
    else syncStatement();   // one error for one mistake
    return addList(NodeKind::PortDecl, dir, m);
  }
  for (;;) {
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      break;
    }
    uint32_t name = advance();
    if (eat(TK::Assign)) {
      size_t dm = mark();
      push(parseExpr());
      push(addList(NodeKind::Declarator, name, dm));
    } else {
      push(addNode(NodeKind::Ident, name));
    }
    if (!(at(TK::Comma) && peek(1) == TK::Identifier)) break;   // the next entry starts a new declaration
    advance();
  }
  return addList(NodeKind::PortDecl, dir, m);
}

// ---- nets and variables ----------------------------------------------------------------------------
// net_type [strength] [vectored|scalared] [signed] [range] [delay] names-or-assignments ;
// reg [signed] [range] names ;
uint32_t Parser::parseNetOrRegDecl() {
  uint32_t kw = advance();
  size_t m = mark();
  // `reg logic [3:0] r;`, `wire electrical w;` (A.2.1.3): a discipline identifier after the
  // keyword: a Modifier, as in a port declaration (`input electrical p`).
  if (analogLang() && at(TK::Identifier)) {
    uint32_t i = pos_ + 1;
    if (k_[i] == TK::LParen && i + 1 < n_) i = matching(i) + 1;   // a strength
    if (k_[i] == TK::KwVectored || k_[i] == TK::KwScalared) ++i;
    if (k_[i] == TK::KwSigned || k_[i] == TK::KwUnsigned || k_[i] == TK::KwVectored || k_[i] == TK::KwScalared) ++i;
    while (k_[i] == TK::LBracket && i + 1 < n_) i = matching(i) + 1;
    if (k_[i] == TK::Identifier || k_[i] == TK::Hash) push(addNode(NodeKind::Modifier, advance()));
  }
  if (isStrengthAhead()) push(parseStrength());
  if (at(TK::KwVectored) || at(TK::KwScalared)) push(modifier());
  if (at(TK::KwSigned) || at(TK::KwUnsigned)) push(modifier());
  if (at(TK::LBracket)) push(parseRange());
  if (at(TK::Hash)) push(parseDelay());
  if (parseDeclarators(true)) expectSemi();
  else syncStatement();
  return addList(NodeKind::WireDecl, kw, m);
}

// integer | real | time | realtime names ;
uint32_t Parser::parseVarDecl() {
  uint32_t kw = advance();
  size_t m = mark();
  if (parseDeclarators(true)) expectSemi();
  else syncStatement();
  return addList(NodeKind::VarDecl, kw, m);
}

uint32_t Parser::parseEventDecl() {
  uint32_t kw = advance();
  size_t m = mark();
  if (parseDeclarators(false)) expectSemi();
  else syncStatement();
  return addList(NodeKind::EventDecl, kw, m);
}

uint32_t Parser::parseGenvarDecl() {
  uint32_t kw = advance();
  size_t m = mark();
  bool ok = true;
  do {
    if (!at(TK::Identifier)) {
      ok = expect(TK::Identifier);
      break;
    }
    push(addNode(NodeKind::Ident, advance()));
  } while (eat(TK::Comma));
  if (ok) expectSemi();
  else syncStatement();
  return addList(NodeKind::GenvarDecl, kw, m);
}

// ---- parameters ----------------------------------------------------------------------------------
// parameter | localparam | specparam  [type | [signed] [range]]  name = value {, name = value}
// The caller consumes the `;` (a module_parameter_port_list has none).
uint32_t Parser::parseParamGroup(bool inPortList) {
  uint32_t kw = advance();
  bool specparam = k_[kw] == TK::KwSpecparam;
  size_t m = mark();
  if (at(TK::KwInteger) || at(TK::KwReal) || at(TK::KwRealtime) || at(TK::KwTime) || at(TK::KwString)) {
    push(modifier());
  } else {
    if (at(TK::KwSigned) || at(TK::KwUnsigned)) push(modifier());
    if (at(TK::LBracket)) push(parseRange());
  }
  for (;;) {
    uint32_t p = parseParamAssignment(specparam);
    if (p == 0) {
      scratch_.resize(m);
      if (!inPortList) syncStatement();
      return addNode(NodeKind::Error, kw);
    }
    push(p);
    if (!at(TK::Comma)) break;
    if (inPortList && (peek(1) == TK::KwParameter || peek(1) == TK::KwLocalparam)) break;   // the next declaration of the list
    advance();
  }
  return addList(NodeKind::ParamGroup, kw, m);
}

// name [dimensions] = value {from range | exclude range | exclude value | from '{...} | exclude '{...}}
// (Verilog-AMS A.2.4/A.2.5). Returns 0 after reporting when there is no name. A single
// `from` interval keeps the plain shape (rhs = ParamRange); anything more is a ParamSpec.
uint32_t Parser::parseParamAssignment(bool specparam) {
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    return 0;
  }
  uint32_t name = advance();
  size_t m = mark();
  bool spec = false;
  while (at(TK::LBracket)) {   // a parameter array: parameter real p[0:3] = '{...}
    requireLang(NodeKind::ParamSpec, pos_, "a parameter array");
    push(parseRange());
    spec = true;
  }
  expect(TK::Assign);
  uint32_t init;
  if (specparam && at(TK::LParen) && text(name).starts_with("PATHPULSE$")) {
    // PATHPULSE$in$out = (reject_limit [, error_limit])      (A.2.4)
    uint32_t open = advance();
    size_t lm = mark();
    do push(parseMinTypMax());
    while (eat(TK::Comma));
    expect(TK::RParen, open);
    init = addList(NodeKind::Delay, open, lm);
  } else {
    init = parseMinTypMax();
  }
  const bool outer = std::exchange(inValueRange_, true);
  while (at(TK::KwFrom) || at(TK::KwExclude)) {
    uint32_t kw = advance();
    bool exclude = k_[kw] == TK::KwExclude;
    requireLang(NodeKind::ParamRange, kw, exclude ? "a parameter range (`exclude`)" : "a parameter range (`from`)");
    if (at(TK::AposBrace)) {   // from '{"a", "b"}
      push(addNode(NodeKind::ParamValueSet, kw, parseAssignPattern()));
      spec = true;
      continue;
    }
    if (at(TK::LBracket) || at(TK::LParen)) {
      uint32_t open = pos_;
      uint32_t flags = exclude ? 4 : 0;
      if (eat(TK::LBracket)) flags |= 1;
      else advance();
      uint32_t lo = parseExpr();
      if (exclude && k_[open] == TK::LParen && at(TK::RParen)) {   // exclude (value): a parenthesised value
        advance();
        push(addNode(NodeKind::ParamValueSet, kw, lo));
        spec = true;
        continue;
      }
      expect(TK::Colon);
      uint32_t hi = parseExpr();
      if (eat(TK::RBracket)) flags |= 2;
      else expect(TK::RParen);
      push(addNode(NodeKind::ParamRange, kw, addPair(lo, hi), flags));
      if (exclude || scratch_.size() - m > 1) spec = true;
      continue;
    }
    if (exclude) {   // exclude value
      push(addNode(NodeKind::ParamValueSet, kw, parseExpr()));
      spec = true;
      continue;
    }
    expect(TK::LBracket);   // `from` needs an interval or a list
    break;
  }
  inValueRange_ = outer;
  uint32_t range = 0;
  if (spec) range = addList(NodeKind::ParamSpec, name, m);
  else if (scratch_.size() > m) range = scratch_.back();
  if (!spec) scratch_.resize(m);
  return addNode(NodeKind::ParamDecl, name, init, range);
}

// ---- functions and tasks (A.2.6, A.2.7) --------------------------------------------------------------
bool Parser::startsBlockItemDecl(TK k) {
  switch (k) {
    case TK::KwReg:
    case TK::KwInteger:
    case TK::KwReal:
    case TK::KwTime:
    case TK::KwRealtime:
    case TK::KwString:
    case TK::KwEvent:
    case TK::KwParameter:
    case TK::KwLocalparam: return true;
    default: return false;
  }
}

// [attributes] reg | integer | real | time | realtime | event | parameter | localparam ...
uint32_t Parser::parseBlockItemDecl() {
  uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
  uint32_t t = pos_;
  switch (peek()) {
    case TK::KwReg:
      requireLang(NodeKind::WireDecl, t, "a `reg` declaration");
      return withAttributes(attrs, parseNetOrRegDecl());
    case TK::KwEvent:
      requireLang(NodeKind::EventDecl, t, "an `event` declaration");
      return withAttributes(attrs, parseEventDecl());
    case TK::KwParameter:
    case TK::KwLocalparam: {
      uint32_t g = parseParamGroup(false);
      if (ast_.kind(NodeId(g)) != NodeKind::Error) expectSemi();
      return withAttributes(attrs, g);
    }
    default: return withAttributes(attrs, parseVarDecl());
  }
}

// function [automatic] [[signed] [range] | type] name [(ports)] ; declarations statement endfunction
// `analogTok` is the `analog` keyword of an analog function (LRM 4.7.1), recorded as a qualifier.
uint32_t Parser::parseFunction(uint32_t analogTok) {
  uint32_t kw = advance();
  size_t m = mark();
  if (analogTok != kNone32) push(addNode(NodeKind::Modifier, analogTok));
  else if (lang_ == Language::VerilogA) requireLang(NodeKind::TaskDecl, kw, "a function declared without `analog`");
  if (at(TK::KwAutomatic)) push(modifier());
  if (at(TK::KwSigned) || at(TK::KwUnsigned)) push(modifier());
  if (at(TK::LBracket)) push(parseRange());
  else if (at(TK::KwInteger) || at(TK::KwReal) || at(TK::KwRealtime) || at(TK::KwTime) || (analogTok != kNone32 && at(TK::KwString))) push(modifier());
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    scratch_.resize(m);
    while (!at(TK::Eof) && !at(TK::KwEndfunction) && !at(TK::KwEndmodule) && !kItemStart.has(peek())) advance();
    eat(TK::KwEndfunction);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  if (at(TK::LParen)) {
    uint32_t open = advance();
    if (!at(TK::RParen)) {
      do {
        uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
        if (!(at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout))) {
          expected("`input`");
          break;
        }
        push(sideAttributes(attrs, parsePortDecl(true)));
      } while (eat(TK::Comma));
    }
    expect(TK::RParen, open);
  }
  expectSemi();
  for (;;) {
    TK k = peekPastAttributes();
    if (k == TK::KwInput || k == TK::KwOutput || k == TK::KwInout) {
      uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
      push(withAttributes(attrs, parsePortDecl(false)));
    } else if (startsBlockItemDecl(k)) {
      push(parseBlockItemDecl());
    } else {
      break;
    }
  }
  push(parseStatement());
  expect(TK::KwEndfunction, kw);
  return addList(NodeKind::FunctionDecl, name, m);
}

// task [automatic] name [(ports)] ; declarations statement-or-null endtask
uint32_t Parser::parseTask() {
  uint32_t kw = advance();
  size_t m = mark();
  if (at(TK::KwAutomatic)) push(modifier());
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    scratch_.resize(m);
    while (!at(TK::Eof) && !at(TK::KwEndtask) && !at(TK::KwEndmodule) && !kItemStart.has(peek())) advance();
    eat(TK::KwEndtask);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  if (at(TK::LParen)) {
    uint32_t open = advance();
    if (!at(TK::RParen)) {
      do {
        uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
        if (!(at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout))) {
          expected("`input`, `output` or `inout`");
          break;
        }
        push(sideAttributes(attrs, parsePortDecl(true)));
      } while (eat(TK::Comma));
    }
    expect(TK::RParen, open);
  }
  expectSemi();
  for (;;) {
    TK k = peekPastAttributes();
    if (k == TK::KwInput || k == TK::KwOutput || k == TK::KwInout) {
      uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
      push(withAttributes(attrs, parsePortDecl(false)));
    } else if (startsBlockItemDecl(k)) {
      push(parseBlockItemDecl());
    } else {
      break;
    }
  }
  if (at(TK::KwEndtask)) push(emptyBlock(pos_));   // a task may have no statement at all... see statement_or_null
  else push(parseStatement());
  expect(TK::KwEndtask, kw);
  return addList(NodeKind::TaskDecl, name, m);
}

}  // namespace vams
