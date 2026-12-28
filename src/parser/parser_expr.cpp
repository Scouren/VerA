// Parser: expressions (IEEE 1364-2005 A.8), shared by the three languages. Binary
// operators come from the precedence table in defs/operators.def.
#include "parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

uint32_t Parser::parseExpr() {
  uint32_t t = pos_;
  if (!enter(t)) return addNode(NodeKind::Error, t);
  uint32_t cond = parseBinary(1);
  if (at(TK::Question)) {
    uint32_t q = advance();
    uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
    uint32_t a = parseExpr();
    uint32_t b = expect(TK::Colon) ? parseExpr() : addNode(NodeKind::Error, pos_);
    cond = sideAttributes(attrs, addNode(NodeKind::Ternary, q, cond, addPair(a, b)));
  }
  leave();
  return cond;
}

// expression [: expression : expression]        (min:typ:max, A.8.3)
uint32_t Parser::parseMinTypMax() {
  uint32_t e = parseExpr();
  if (!at(TK::Colon)) return e;
  uint32_t colon = advance();
  uint32_t typ = parseExpr();
  expect(TK::Colon);
  uint32_t max = parseExpr();
  return addNode(NodeKind::MinTypMax, colon, e, addPair(typ, max));
}

uint32_t Parser::parseCondition() {
  uint32_t open = pos_;
  const bool opened = expect(TK::LParen);
  uint32_t e = parseExpr();
  if (opened)
    expect(TK::RParen, open);
  else
    eat(TK::RParen);  // one error for one mistake
  return e;
}

uint32_t Parser::parseBinary(uint8_t minPrec) {
  return parseBinaryFrom(0, minPrec);
}

// Precedence climbing; the table comes from operators.def. `lhs` is the operand already
// parsed, or 0 to parse one.
uint32_t Parser::parseBinaryFrom(uint32_t lhs, uint8_t minPrec) {
  if (!enter(pos_)) return addNode(NodeKind::Error, pos_);
  uint32_t entered = 1;
  if (lhs == 0) lhs = parseUnary();
  for (;;) {
    TK k = peek();
    BinaryOpInfo op = kBinaryOps[idx(k)];
    if (op.precedence == 0 || op.precedence < minPrec) break;
    if (k == TK::AndAndAnd && inTimingCheck_) break;  // there it ends the event and starts its condition
    if (!enter(pos_)) break;                          // a chain a+b+c+... is a left-deep tree: each link counts
    ++entered;
    uint32_t opTok = advance();
    uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
    uint8_t next = static_cast<uint8_t>(op.rightAssoc ? op.precedence : op.precedence + 1);
    uint32_t rhs;
    if (k == TK::AndAndAnd) {
      // `a &&& b` in an expression is `a && (&b)`: the third `&` is a reduction operator on
      // the next operand. Both nodes keep the `&&&` token as their operator.
      uint32_t operand = parseUnary();
      rhs = parseBinaryFrom(addNode(NodeKind::Unary, opTok, operand), next);
    } else {
      rhs = parseBinary(next);
    }
    lhs = withAttributes(attrs, addNode(NodeKind::Binary, opTok, lhs, rhs));
  }
  depth_ -= entered;
  return lhs;
}

uint32_t Parser::parseUnary() {
  if (!kPrefixOps[idx(peek())]) return parsePrimary();
  uint32_t op = advance();
  if (!enter(op)) return addNode(NodeKind::Error, op);
  uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
  // 1364 A.8.3: a unary operator's operand is a primary, so `~ &a` and `- -a` need parentheses.
  if (kPrefixOps[idx(peek())]) {  // also Verilog-A/AMS A.8.3: unary_operator analog_primary
    // A sign on a signed number (`-`NOT_GIVEN` of a macro `-1.0e21`): every tool takes it.
    auto sign = [](TK k) {
      return k == TK::Minus || k == TK::Plus;
    };
    if (lang_ != Language::Verilog && sign(k_[op]) && sign(peek()))
      warn(DiagId::ParseNotInLrm, pos_)
          .arg("a sign on an operand with a sign")
          .label("the operand of a unary operator is a primary: parenthesize it (Verilog-AMS A.8.3)");
    else
      error(DiagId::ParseExpectedExpr, pos_)
          .arg(describe(pos_))
          .label(
              "the operand of a unary operator is a primary: parenthesize it (IEEE 1364-2005 A.8.3, Verilog-AMS "
              "A.8.3)");
  }
  uint32_t operand = parseUnary();
  leave();
  return sideAttributes(attrs, k_[op] == TK::Plus ? operand : addNode(NodeKind::Unary, op, operand));
}

// A number: 12, 1.5e3, 'hFF, 8'sd3 (a size is the integer literal before the based one).
uint32_t Parser::parseNumber() {
  uint32_t t = advance();
  auto checkBased = [&](uint32_t tok) {
    std::string_view s = text(tok);  // ' [s] base digits
    size_t baseEnd = (s.size() > 1 && (s[1] == 's' || s[1] == 'S')) ? 3 : 2;
    if (s.size() <= baseEnd)
      error(DiagId::LexBadNumber, tok)
          .arg(s)
          .label("the base is not followed by digits")
          .help("write the digits after the base, e.g. `4'b1010` or `'hFF`");
  };
  switch (k_[t]) {
    case TK::BasedLiteral: checkBased(t); return addNode(NodeKind::BasedLit, t);
    case TK::RealLiteral: {
      if (lang_ != Language::Verilog) return addNode(NodeKind::RealLit, t);
      std::string_view s = text(t);
      char last = s.empty() ? '0' : s.back();
      if (!(last >= '0' && last <= '9') && last != '.')
        error(DiagId::ParseNotInLanguage, t)
            .arg("a scale factor (`" + std::string(1, last) + "`) on a number")
            .arg(displayName(lang_))
            .label("scale factors belong to Verilog-A and Verilog-AMS")
            .help("write the value out, e.g. `1e3` for `1k`");
      return addNode(NodeKind::RealLit, t);
    }
    default:
      if (at(TK::BasedLiteral)) {
        uint32_t based = advance();
        checkBased(based);
        if (std::string_view size = text(t);
            size.find_first_not_of("0_") == std::string_view::npos)  // size ::= non_zero_unsigned_number (1364 A.8.7)
          error(DiagId::LexBadNumber, t)
              .arg(std::string(size) + std::string(text(based)))
              .label("the size of a sized number is not zero (IEEE 1364-2005 3.5.1, A.8.7)");
        else if (std::string_view size = text(t);
                 size.size() > 1 && size[0] == '0')  // size ::= non_zero_unsigned_number (1364 A.8.7)
          error(DiagId::LexBadNumber, t)
              .arg(std::string(size) + std::string(text(based)))
              .label("the size of a sized number starts with a non-zero digit")
              .help("write `" +
                    std::string(size.substr(size.find_first_not_of("0_") == std::string_view::npos
                                                ? size.size() - 1
                                                : size.find_first_not_of("0_"))) +
                    std::string(text(based)) + "`");
        return addNode(NodeKind::SizedLit, based, t);
      }
      return addNode(NodeKind::IntLit, t);
  }
}

// {a, b, ...} or {count{a, b, ...}}
uint32_t Parser::parseConcat() {
  uint32_t open = advance();
  if (at(TK::RBrace)) {
    error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("a concatenation needs at least one expression");
    advance();
    return addNode(NodeKind::Error, open);
  }
  uint32_t first = parseExpr();
  if (at(TK::LBrace)) {  // replication: the first expression is the count
    uint32_t inner = parseConcat();
    expect(TK::RBrace, open);
    return addNode(NodeKind::Replicate, open, first, inner);
  }
  size_t m = mark();
  push(first);
  while (eat(TK::Comma)) push(parseExpr());
  expect(TK::RBrace, open);
  return addList(NodeKind::Concat, open, m);
}

// '{a, b, ...} or '{count{a, b, ...}}: an assignment pattern (Verilog-AMS 4.2.14, A.8.1).
uint32_t Parser::parseAssignPattern() {
  uint32_t open = advance();
  requireLang(NodeKind::AssignPattern, open, "an assignment pattern (`'{...}`)");
  if (at(TK::RBrace)) {
    error(DiagId::ParseExpectedExpr, pos_)
        .arg(describe(pos_))
        .label("an assignment pattern needs at least one expression");
    advance();
    return addNode(NodeKind::Error, open);
  }
  uint32_t first = parseExpr();
  if (at(TK::LBrace)) {  // replication: the first expression is the count
    uint32_t inner = advance();
    size_t m = mark();
    do push(parseExpr());
    while (eat(TK::Comma));
    expect(TK::RBrace, inner);
    uint32_t list = addList(NodeKind::AssignPattern, inner, m);
    expect(TK::RBrace, open);
    return addNode(NodeKind::PatternRepeat, open, first, list);
  }
  size_t m = mark();
  push(first);
  // A blank element (`'{2.75, , 0}`) is an EmptyArg: a nodeset of a bus leaves that net
  // alone (LRM 3.6.3.2); sema refuses it anywhere else.
  while (eat(TK::Comma)) push(at(TK::Comma) || at(TK::RBrace) ? addNode(NodeKind::EmptyArg, pos_) : parseExpr());
  expect(TK::RBrace, open);
  return addList(NodeKind::AssignPattern, open, m);
}

// Pushes the arguments of a call and consumes the `)`. A position left blank
// (`$display(a, , b)`) becomes an EmptyArg; `f()` has no arguments.
void Parser::parseCallArgs(uint32_t open) {
  if (eat(TK::RParen)) return;
  do {
    if (at(TK::Comma) || at(TK::RParen))
      push(addNode(NodeKind::EmptyArg, pos_));
    else
      push(parseExpr());
  } while (eat(TK::Comma));
  expect(TK::RParen, open);
}

// What may follow a name: .member, [index], [msb:lsb], [base+:width], [base-:width], (arguments).
uint32_t Parser::parsePostfix(uint32_t base) {
  while (kPostfixStart.has(k_[pos_])) {
    if (at(TK::Dot)) {
      const TK name = peek(1), then = peek(2);
      const bool member = name == TK::Identifier ||
                          // A hierarchical system parameter in a defparam (LRM 6.3.6): `defparam u.$angle = 90;`.
                          (inDefparamTarget_ && name == TK::SystemIdentifier && then == TK::Assign) ||
                          // A nature attribute of a net (LRM 3.6.1.3): net.potential.abstol, net.flow.units.
                          (analogLang() && (name == TK::KwPotential || name == TK::KwFlow) && then == TK::Dot) ||
                          (analogLang() &&
                           (name == TK::KwAbstol || name == TK::KwUnits || name == TK::KwAccess ||
                            name == TK::KwDdtNature || name == TK::KwIdtNature) &&
                           ast_.kind(NodeId(base)) == NodeKind::Member) ||
                          // A hierarchical unnamed branch reference (LRM 5.5.5): inst.branch(a [, b]) or
                          // inst.branch(<p>); the Member's main token is the keyword `branch`, and the call
                          // that follows is a HierCall like any other.
                          (analogLang() && name == TK::KwBranch && then == TK::LParen);
      if (!member) return base;
      advance();
      base = addNode(NodeKind::Member, advance(), base);
      continue;
    }
    if (at(TK::LBracket)) {
      uint32_t open = advance();
      uint32_t a = parseExpr();
      if (at(TK::Colon) || at(TK::PlusColon) || at(TK::MinusColon)) {
        uint32_t op = advance();
        uint32_t b = parseExpr();
        expect(TK::RBracket, open);
        base = addNode(NodeKind::RangeSelect, op, base, addPair(a, b));
      } else {
        expect(TK::RBracket, open);
        base = addNode(NodeKind::Index, open, base, a);
      }
      continue;
    }
    NodeKind bk = ast_.kind(NodeId(base));
    bool callable = bk == NodeKind::Ident || bk == NodeKind::Member;
    uint32_t attrs = 0;
    if (callable && at(TK::AttrOpen) && k_[behind(pos_)] == TK::LParen) attrs = parseAttributes();  // f (* a *) (x)
    if (callable && at(TK::LParen)) {
      uint32_t open = advance();
      size_t m = mark();
      if (bk == NodeKind::Member) push(base);
      parseCallArgs(open);
      return sideAttributes(attrs, bk == NodeKind::Ident ? addList(NodeKind::Call, ast_.mainToken(NodeId(base)), m)
                                                         : addList(NodeKind::HierCall, open, m));
    }
    return base;
  }
  return base;
}

// The target of an assignment or a name: an identifier with selects, or a concatenation.
uint32_t Parser::parseLvalue() {
  if (at(TK::LBrace)) return parseConcat();
  if (analogLang() && at(TK::SystemIdentifier) && peek(1) == TK::Dot && peek(2) == TK::Identifier &&
      text(pos_) == "$root")
    return parsePostfix(addNode(NodeKind::Ident, advance()));  // `defparam $root.top.u.p = v;`
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    return addNode(NodeKind::Error, pos_);
  }
  return parsePostfix(addNode(NodeKind::Ident, advance()));
}

uint32_t Parser::parsePrimary() {
  switch (peek()) {
    case TK::IntLiteral:
    case TK::RealLiteral:
    case TK::BasedLiteral: return parseNumber();
    case TK::StringLiteral: return addNode(NodeKind::StringLit, advance());
    case TK::KwInf:
      if (!inValueRange_)  // A.2.5: `inf` is a value_range_expression, no constant_primary
        error(DiagId::ParseExpectedExpr, pos_)
            .arg(describe(pos_))
            .label("`inf` is written in the range of a parameter only (LRM 3.4.2, A.2.5)");
      return addNode(NodeKind::InfLit, advance());
    case TK::Identifier: return parsePostfix(addNode(NodeKind::Ident, advance()));
    case TK::
        Dot:  // `.gm` in a paramset statement: an output variable of the module (LRM 6.4.1); the Ident's token follows the dot
      if (inParamset_ && peek(1) == TK::Identifier) {
        advance();
        return addNode(NodeKind::Ident, advance());
      }
      error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("an expression was expected here");
      return addNode(NodeKind::Error, pos_);
    case TK::KwPotential:
    case TK::KwFlow:  // generic access functions, potential(b) and flow(a, b) (LRM 5.4.1)
      if (analogLang() && peek(1) == TK::LParen) return parsePostfix(addNode(NodeKind::Ident, advance()));
      error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("an expression was expected here");
      return addNode(NodeKind::Error, pos_);
    case TK::SystemIdentifier: {
      // `$root.top.x` (Verilog-AMS 6.7, A.9.3 hierarchical_identifier): a name from the root
      if (analogLang() && peek(1) == TK::Dot && peek(2) == TK::Identifier && text(pos_) == "$root")
        return parsePostfix(addNode(NodeKind::Ident, advance()));
      uint32_t name = advance();
      size_t m = mark();
      if (at(TK::LParen)) parseCallArgs(advance());
      return addList(NodeKind::Call, name, m);  // without parentheses: $time, $temperature
    }
    case TK::LBrace: return parseConcat();
    case TK::AposBrace: return parseAssignPattern();
    case TK::Lt:  // a port branch, `<p>` (LRM 5.4.3): only as an access function's argument
      if (analogLang() && peek(1) == TK::Identifier && peek(2) == TK::Gt) {
        advance();
        uint32_t name = advance();
        advance();
        return addNode(NodeKind::PortBranch, name);
      }
      if (analogLang() && peek(1) == TK::Identifier && peek(2) == TK::LBracket) {  // `<p[i]>`: a bit of a vector port
        advance();
        uint32_t name = advance();
        advance();
        uint32_t index = parseExpr();
        expect(TK::RBracket, name);
        expect(TK::Gt, name);
        return addNode(NodeKind::PortBranch, name, index);
      }
      error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("an expression was expected here");
      return addNode(NodeKind::Error, pos_);
    case TK::LParen: {
      uint32_t open = advance();
      uint32_t e = parseMinTypMax();
      expect(TK::RParen, open);
      return e;
    }
    default:
      error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("an expression was expected here");
      return addNode(NodeKind::Error, pos_);
  }
}

}  // namespace vams
