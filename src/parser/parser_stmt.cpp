// Parser: statements and timing controls (IEEE 1364-2005 A.6), shared by the three
// languages. A statement that only the digital languages have checks its node's language
// mask where it starts.
#include "parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

uint32_t Parser::parseStatement() {
  uint32_t t = pos_;
  if (!enter(t)) return addNode(NodeKind::Error, t);
  uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
  uint32_t result = withAttributes(attrs, parseStatementNoAttrs());
  leave();
  return result;
}

// EXTEND(syntax): a new statement gets a `case` here.
uint32_t Parser::parseStatementNoAttrs() {
  uint32_t t = pos_;
  switch (peek()) {
    case TK::KwBegin:
      return parseBlock(false);
    case TK::KwFork:
      requireLang(NodeKind::ParBlock, t, "a `fork` ... `join` block");
      return parseBlock(true);
    case TK::KwIf: {
      advance();
      uint32_t open = pos_;
      expect(TK::LParen);
      uint32_t cond = parseExpr();
      expect(TK::RParen, open);
      uint32_t thenS = parseStatement();
      if (eat(TK::KwElse)) {
        uint32_t elseS = parseStatement();
        return addNode(NodeKind::IfElse, t, cond, addPair(thenS, elseS));
      }
      return addNode(NodeKind::If, t, cond, thenS);
    }
    case TK::KwCase:
    case TK::KwCasex:
    case TK::KwCasez:
      return parseCase();
    case TK::KwFor:
      return parseFor();
    case TK::KwWhile:
    case TK::KwRepeat: {
      bool isWhile = at(TK::KwWhile);
      advance();
      uint32_t open = pos_;
      expect(TK::LParen);
      uint32_t cond = parseExpr();
      expect(TK::RParen, open);
      return addNode(isWhile ? NodeKind::While : NodeKind::Repeat, t, cond, parseLoopBody());
    }
    case TK::KwForever:
      advance();
      requireLang(NodeKind::Forever, t, "a `forever` loop");
      return addNode(NodeKind::Forever, t, parseLoopBody());
    case TK::Hash: {   // #delay statement
      advance();
      requireLang(NodeKind::DelayStmt, t, "a delay control (`#`)");
      uint32_t delay = parseDelayValue();
      return addNode(NodeKind::DelayStmt, t, delay, parseStatement());
    }
    case TK::At: {   // @(...) statement
      uint32_t events = parseEventControl();
      return addNode(NodeKind::EventStmt, t, events, parseStatement());
    }
    case TK::KwWait: {
      advance();
      requireLang(NodeKind::Wait, t, "a `wait` statement");
      uint32_t open = pos_;
      expect(TK::LParen);
      uint32_t cond = parseExpr();
      expect(TK::RParen, open);
      return addNode(NodeKind::Wait, t, cond, parseStatement());
    }
    case TK::Arrow: {   // -> event ;
      advance();
      requireLang(NodeKind::EventTrigger, t, "an event trigger (`->`)");
      uint32_t target = parseLvalue();
      expectSemi();
      return addNode(NodeKind::EventTrigger, t, target);
    }
    case TK::KwDisable: {
      advance();
      requireLang(NodeKind::Disable, t, "a `disable` statement");
      uint32_t target = parseLvalue();
      expectSemi();
      return addNode(NodeKind::Disable, t, target);
    }
    case TK::KwAssign:
    case TK::KwForce: {   // procedural continuous assignments (9.3)
      bool force = at(TK::KwForce);
      advance();
      requireLang(force ? NodeKind::Force : NodeKind::ProcAssign, t, force ? "a `force` statement" : "a procedural `assign`");
      uint32_t target = parseLvalue();
      expect(TK::Assign);
      uint32_t value = parseExpr();
      expectSemi();
      return addNode(force ? NodeKind::Force : NodeKind::ProcAssign, t, target, value);
    }
    case TK::KwDeassign:
    case TK::KwRelease: {
      bool release = at(TK::KwRelease);
      advance();
      requireLang(release ? NodeKind::Release : NodeKind::Deassign, t, release ? "a `release` statement" : "a `deassign` statement");
      uint32_t target = parseLvalue();
      expectSemi();
      return addNode(release ? NodeKind::Release : NodeKind::Deassign, t, target);
    }
    case TK::Semi:   // the null statement
      advance();
      return emptyBlock(t);
    case TK::SystemIdentifier: {   // $display(...);  $finish;
      uint32_t call = parsePrimary();
      expectSemi();
      return addNode(NodeKind::TaskEnable, t, call);
    }
    case TK::Identifier: {
      // LRM 5.11 jump statements: `break`, `continue` and `return` are reserved (Annex B) but
      // lexed as names (they are not keywords of IEEE 1364).
      const TK next = peek(1);
      const bool assigned = next == TK::Assign || next == TK::Le || next == TK::Contrib || next == TK::LBracket || next == TK::Dot;
      if (!assigned && (info(NodeKind::Jump).langs & langBit(lang_))) {
        std::string_view w = text(t);
        if ((w == "break" || w == "continue") && next == TK::Semi) {
          advance();
          advance();
          return addNode(NodeKind::Jump, t);
        }
        if (w == "return") {
          advance();
          uint32_t value = at(TK::Semi) ? 0 : parseExpr();
          expectSemi();
          return addNode(NodeKind::Jump, t, value);
        }
      }
      // A keyword of another language mode is an ordinary name here (`branch = 1;` is fine
      // in Verilog). Only when what follows cannot continue a statement that starts with a
      // name is it reported as that keyword.
      if (!assigned && next != TK::LParen && next != TK::Semi && otherLanguageKeyword(t)) {
        advance();
        return errorNodeAndSync(t);
      }
      return parseAssignOrCall();
    }
    case TK::LBrace:
      return parseAssignOrCall();
    case TK::KwPotential:
    case TK::KwFlow:   // `potential(b) <+ ...` (LRM 5.4.1)
      if (analogLang() && peek(1) == TK::LParen) return parseAssignOrCall();
      [[fallthrough]];
    default: {
      if (peek() == TK::KwGenerate)   // Verilog-A 1.0's analog `generate i (a, b) stmt` (LRM Annex G.2.3): obsolete
        error(DiagId::ParseExpectedStatement, t).arg(describe(t)).label("the analog `generate` statement of Verilog-A 1.0 is obsolete (LRM G.1, G.2.3)")
            .help("write a genvar loop: `for (i = 0; i <= 3; i = i + 1) ...` with `genvar i;`");
      else if (peek() == TK::KwBranch)
        error(DiagId::ParseExpectedStatement, t).arg(describe(t)).label("a branch is declared at module level (LRM 3.12, A.2.1.3), not in a block");
      else if (isKeyword(peek()) && !kStmtStop.has(peek()))
        // Every statement of the three languages is handled above, so another keyword starts none.
        error(DiagId::ParseExpectedStatement, t).arg(describe(t))
            .label(kNetTypeKw.has(peek()) ? "a net declaration is a module item (A.2.1.3), not a block item (A.2.8)" : "this keyword starts neither a statement nor a block item (A.2.8, A.6.4)");
      else
        error(DiagId::ParseExpectedStatement, t).arg(describe(t)).label("a statement was expected here");
      if (!at(TK::Eof) && !kBlockClosers.has(peek())) {   // never consume a closer: the caller needs it
        advance();
        syncStatement();
      }
      return addNode(NodeKind::Error, t);
    }
  }
}

// begin [: name] [declarations] statements end      fork ... join
uint32_t Parser::parseBlock(bool parallel) {
  uint32_t t = advance();
  size_t m = mark();
  if (eat(TK::Colon)) {
    if (at(TK::Identifier)) push(addNode(NodeKind::Label, advance()));
    else expect(TK::Identifier);
  }
  while (atBlockItemDecl()) push(parseBlockItemDecl());
  TK closer = parallel ? TK::KwJoin : TK::KwEnd;
  while (!at(closer) && !at(TK::Eof) && !kBlockClosers.has(peek())) push(parseStatement());
  expect(closer, t);
  return addList(parallel ? NodeKind::ParBlock : NodeKind::Block, t, m);
}

// (selector) item... endcase, whose items hold what `body` reads
uint32_t Parser::parseCaseItems(NodeKind kind, uint32_t kw, uint32_t (Parser::*body)(), const char* none) {
  size_t m = mark();
  uint32_t open = pos_;
  expect(TK::LParen);
  push(parseExpr());
  expect(TK::RParen, open);
  while (!at(TK::KwEndcase) && !at(TK::Eof) && !kBlockClosers.has(peek())) {
    uint32_t t = pos_;
    if (eat(TK::KwDefault)) {
      eat(TK::Colon);
      push(addNode(NodeKind::CaseDefault, t, (this->*body)()));
      continue;
    }
    size_t im = mark();
    do push(parseExpr());
    while (eat(TK::Comma));
    expect(TK::Colon);
    push((this->*body)());
    push(addList(NodeKind::CaseItem, t, im));
  }
  if (mark() == m + 1 && at(TK::KwEndcase)) error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label(none);
  expect(TK::KwEndcase, kw);
  return addList(kind, kw, m);
}

// case|casex|casez (selector) item... endcase;   item: e {, e} : statement | default [:] statement
uint32_t Parser::parseCase() {
  uint32_t kw = advance();
  return parseCaseItems(NodeKind::Case, kw, &Parser::parseStatement, "a case statement needs at least one case item (A.6.7)");
}

// for (lvalue = e; condition; lvalue = e) statement
// A.6.8: a loop's body is a statement, not statement_or_null.
uint32_t Parser::parseLoopBody() {
  if (at(TK::Semi)) error(DiagId::ParseExpectedStatement, pos_).arg(describe(pos_)).label("a loop needs a statement, not a null statement (A.6.8)").help("write `begin end`");
  return parseStatement();
}

// (lvalue = e; condition; lvalue = e)
bool Parser::parseForHeader() {
  uint32_t open = pos_;
  expect(TK::LParen);
  push(parseVariableAssignment());
  bool ok = expect(TK::Semi);
  push(ok ? parseExpr() : addNode(NodeKind::Error, pos_));   // after a missing `;`: one error, not three
  ok = ok && expect(TK::Semi);
  push(ok ? parseVariableAssignment() : addNode(NodeKind::Error, pos_));
  if (ok) expect(TK::RParen, open);
  else skipForHeader();
  return ok;
}

uint32_t Parser::parseFor() {
  uint32_t kw = advance();
  size_t m = mark();
  const bool ok = parseForHeader();
  push(ok ? parseLoopBody() : parseStatement());
  return addList(NodeKind::For, kw, m);
}

uint32_t Parser::parseVariableAssignment() {
  uint32_t target = parseLvalue();
  uint32_t eq = pos_;
  expect(TK::Assign);
  uint32_t value = parseExpr();
  return addNode(NodeKind::Assign, eq, target, value);
}

// @name | @(event {or|, event}) | @* | @(*)        (A.6.5)
// An event is [posedge|negedge] expression; an empty list stands for the implicit list.
uint32_t Parser::parseEventControl() {
  uint32_t atTok = advance();
  size_t m = mark();
  if (eat(TK::Star)) return addList(NodeKind::EventControl, atTok, m);
  if (at(TK::AttrOpen) && peek(1) == TK::RParen) {   // `(*)` lexes as `(*` `)`
    advance();
    advance();
    return addList(NodeKind::EventControl, atTok, m);
  }
  if (at(TK::Identifier)) {   // @event_name, possibly hierarchical or indexed
    uint32_t first = pos_;
    uint32_t e = parseLvalue();
    if (lang_ == Language::Verilog)   // A.6.5: `@ hierarchical_event_identifier` has no select
      for (uint32_t i = first; i < pos_; ++i)
        if (k_[i] == TK::LBracket) {
          error(DiagId::ParseExpectedToken, i).arg("`(` around an event expression with a select").arg(describe(i)).label("`@name` takes a plain event name: write `@(name[i])` (IEEE 1364-2005 A.6.5)");
          break;
        }
    push(addNode(NodeKind::EventExpr, first, e));
    return addList(NodeKind::EventControl, atTok, m);
  }
  uint32_t open = pos_;
  expect(TK::LParen);
  if (at(TK::Star) && peek(1) == TK::RParen) {
    advance();
  } else if (at(TK::AttrClose)) {   // `( *)` lexes as `(` `*)`
    advance();
    return addList(NodeKind::EventControl, atTok, m);
  } else {
    do {
      uint32_t first = pos_;
      if (at(TK::KwPosedge) || at(TK::KwNegedge) || at(TK::KwDriverUpdate)) advance();
      uint32_t e = parseExpr();
      push(addNode(NodeKind::EventExpr, first, e));
    } while (eat(TK::KwOr) || eat(TK::Comma));
  }
  expect(TK::RParen, open);
  return addList(NodeKind::EventControl, atTok, m);
}

// The right-hand side of a procedural assignment: [#delay | @events | repeat (n) @events] expression
uint32_t Parser::parseAssignRhs() {
  uint32_t t = pos_;
  uint32_t timing = 0;
  if (at(TK::Hash)) {
    advance();
    size_t m = mark();
    push(parseDelayValue());
    timing = addList(NodeKind::Delay, t, m);
  } else if (at(TK::At)) {
    timing = parseEventControl();
  } else if (at(TK::KwRepeat)) {
    advance();
    uint32_t open = pos_;
    expect(TK::LParen);
    uint32_t count = parseExpr();
    expect(TK::RParen, open);
    uint32_t events = at(TK::At) ? parseEventControl() : (expected("an event control: `@`"), addNode(NodeKind::Error, pos_));
    timing = addNode(NodeKind::RepeatEvent, t, count, events);
  }
  uint32_t value = parseExpr();
  if (timing == 0) return value;
  requireLang(NodeKind::IntraAssign, t, "an intra-assignment timing control");
  return addNode(NodeKind::IntraAssign, t, timing, value);
}

// A statement that starts with a name or a concatenation: an assignment (`=`, `<=`), a
// contribution (`<+`), or a task enable.
uint32_t Parser::parseAssignOrCall() {
  uint32_t t = pos_;
  uint32_t target = at(TK::LBrace) ? parseConcat() : parsePostfix(addNode(NodeKind::Ident, advance()));
  uint32_t op = pos_;
  NodeKind kind;
  if (at(TK::Contrib)) kind = NodeKind::Contribution;
  // An indirect branch assignment (LRM 5.6.7): `V(out) : V(in) == 0;` is a Contribution
  // whose main token is the `:` and whose value is the `==` expression.
  else if (analogLang() && at(TK::Colon) && (ast_.kind(NodeId(target)) == NodeKind::Call || ast_.kind(NodeId(target)) == NodeKind::HierCall)) kind = NodeKind::Contribution;
  else if (at(TK::Assign)) kind = NodeKind::Assign;
  else if (at(TK::Le)) kind = NodeKind::NonBlockingAssign;
  else if (at(TK::Semi) && ast_.kind(NodeId(target)) != NodeKind::Concat) {   // task_name; or task_name(arguments);
    NodeKind tk = ast_.kind(NodeId(target));
    uint32_t call = target;
    if (tk == NodeKind::Ident) {
      call = addList(NodeKind::Call, ast_.mainToken(NodeId(target)), mark());
    } else if (tk == NodeKind::Member) {
      size_t m = mark();
      push(target);
      call = addList(NodeKind::HierCall, ast_.mainToken(NodeId(target)), m);
    } else if (tk != NodeKind::Call && tk != NodeKind::HierCall) {
      error(DiagId::ParseExpectedToken, op).arg("`<+`, `=` or `<=`").arg(describe(op)).label("a statement needs an operator here")
          .secondary(tokenSpan(ast_, NodeId(target)), "this is the target");
      return errorNodeAndSync(t);
    }
    advance();
    return addNode(NodeKind::TaskEnable, t, call);
  } else {
    error(DiagId::ParseExpectedToken, op).arg("`<+`, `=` or `<=`").arg(describe(op)).label("a statement needs an operator here")
        .secondary(tokenSpan(ast_, NodeId(target)), "this is the target");
    return errorNodeAndSync(t);
  }
  advance();
  if (kind == NodeKind::Contribution) requireLang(kind, op, "a contribution statement (`<+`)");
  if (kind == NodeKind::NonBlockingAssign) requireLang(kind, op, "a non-blocking assignment (`<=`)");
  uint32_t value = kind == NodeKind::Contribution ? parseExpr() : parseAssignRhs();
  expectSemi();
  return addNode(kind, op, target, value);
}

}  // namespace vams
