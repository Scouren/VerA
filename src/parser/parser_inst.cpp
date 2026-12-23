// Parser: what a module contains besides declarations and processes (IEEE 1364-2005
// A.3 to A.7, A.1.5): module and UDP instances, gate and switch primitives, continuous
// assignments, defparam, generate constructs, UDP definitions, specify blocks and
// configurations.
#include "parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

// ---- paramsets (Verilog-AMS LRM 6.4, A.1.9) --------------------------------------------------------
//   paramset NAME MODULE_OR_PARAMSET ;  declarations  statements  endparamset
// The `.name = value;` statements are collected into one ParamAssigns child (the
// overrides the paramset gives its module); other statements follow the declarations.
uint32_t Parser::parseParamset() {
  uint32_t kw = advance();
  requireLang(NodeKind::Paramset, kw, "a paramset declaration");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEndparamset, TK::KwModule, TK::KwNature, TK::KwDiscipline});
    eat(TK::KwEndparamset);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  uint32_t target = identNode();
  expectSemi();
  std::vector<uint32_t> assigns, rest;
  while (!at(TK::KwEndparamset) && !at(TK::Eof) && !kItemStart.has(peek())) {
    uint32_t before = pos_;
    if (at(TK::KwEnd) || at(TK::KwEndmodule)) {   // not a paramset item: report and move on
      error(DiagId::ParseExpectedItem, pos_).arg(describe(pos_)).label("not a paramset item");
      advance();
      continue;
    }
    uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
    if (at(TK::Dot) && (peek(1) == TK::Identifier || peek(1) == TK::SystemIdentifier)) {
      advance();
      uint32_t param = advance();
      expect(TK::Assign);
      uint32_t value = parseExpr();
      expectSemi();
      assigns.push_back(withAttributes(attrs, addNode(NodeKind::ParamAssign, param, value)));
      continue;
    }
    switch (peek()) {
      case TK::KwParameter:
      case TK::KwLocalparam: {
        uint32_t g = parseParamGroup(false);
        if (ast_.kind(NodeId(g)) != NodeKind::Error) expectSemi();
        rest.push_back(withAttributes(attrs, g));
        break;
      }
      case TK::KwReal:
      case TK::KwInteger:
        rest.push_back(withAttributes(attrs, parseVarDecl()));
        break;
      case TK::KwAliasparam:   // a paramset's own parameter alias (LRM 6.4.1, 3.4.7)
        rest.push_back(withAttributes(attrs, parseModuleItemNoAttrs()));
        break;
      default:
        inParamset_ = true;
        rest.push_back(withAttributes(attrs, parseStatement()));
        inParamset_ = false;
        break;
    }
    if (pos_ == before) advance();   // always make progress
  }
  expect(TK::KwEndparamset, kw);
  size_t ma = mark();
  for (uint32_t a : assigns) push(a);
  uint32_t list = addList(NodeKind::ParamAssigns, name, ma);
  size_t m = mark();
  push(target);
  push(list);
  for (uint32_t r : rest) push(r);
  return addList(NodeKind::Paramset, name, m);
}

// ---- instances (A.4.1, A.5.4) ----------------------------------------------------------------------
// #(.name(value), ...) | #(value, ...) | #value. What it means (parameter overrides of a
// module, the delay of a UDP) is decided when the instantiated name is known.
uint32_t Parser::parseParamAssigns() {
  uint32_t hash = advance();
  size_t m = mark();
  if (!at(TK::LParen)) {
    push(parseDelayValue());
    return addList(NodeKind::ParamAssigns, hash, m);
  }
  uint32_t open = advance();
  if (lang_ == Language::Verilog && at(TK::RParen))   // A.4.1: # ( list_of_parameter_assignments ), not empty
    error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("a parameter value assignment assigns at least one parameter (IEEE 1364-2005 A.4.1)");
  if (!at(TK::RParen)) {
    do {
      if (at(TK::Dot)) {
        advance();
        if (!at(TK::Identifier) && !at(TK::SystemIdentifier)) {   // `.$mfactor(2)`: a system parameter (LRM 6.3.6)
          expect(TK::Identifier);
          break;
        }
        uint32_t param = advance();
        uint32_t popen = pos_;
        expect(TK::LParen);
        uint32_t value = at(TK::RParen) ? 0 : parseMinTypMax();
        expect(TK::RParen, popen);
        push(addNode(NodeKind::ParamAssign, param, value));
      } else {
        push(parseMinTypMax());
      }
    } while (eat(TK::Comma));
  }
  expect(TK::RParen, open);
  return addList(NodeKind::ParamAssigns, open, m);
}

// [name] [range] ( connections ). Returns 0 after reporting when the name is missing.
uint32_t Parser::parseInstanceBody(bool nameOptional) {
  uint32_t nameTok;
  if (at(TK::Identifier)) nameTok = advance();
  else if (nameOptional && at(TK::LParen)) nameTok = pos_;
  else {
    expect(TK::Identifier);
    return 0;
  }
  size_t m = mark();
  if (at(TK::LBracket)) push(parseRange());   // an array of instances
  uint32_t open = pos_;
  expect(TK::LParen);
  if (!at(TK::RParen)) {
    do {
      uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
      if (at(TK::Dot)) {   // .port([expression])
        advance();
        if (!at(TK::Identifier)) {
          expect(TK::Identifier);
          break;
        }
        uint32_t port = advance();
        uint32_t popen = pos_;
        expect(TK::LParen);
        uint32_t e = at(TK::RParen) ? 0 : parseExpr();
        expect(TK::RParen, popen);
        push(sideAttributes(attrs, addNode(NodeKind::PortConn, port, e)));
      } else if (at(TK::Comma) || at(TK::RParen)) {
        push(addNode(NodeKind::EmptyArg, pos_));
      } else {
        push(sideAttributes(attrs, parseExpr()));
      }
    } while (eat(TK::Comma));
  }
  expect(TK::RParen, open);
  return addList(NodeKind::InstanceBody, nameTok, m);
}

uint32_t Parser::parseInstance() {
  uint32_t moduleTok = advance();
  uint32_t overrides = 0;
  if (isStrengthAhead()) {   // a UDP instance with a drive strength: its delay, if any, follows
    uint32_t strengthTok = pos_;
    size_t m = mark();
    push(parseStrength());
    if (eat(TK::Hash)) {
      if (at(TK::LParen)) {
        uint32_t open = advance();
        do push(parseMinTypMax());
        while (eat(TK::Comma));
        expect(TK::RParen, open);
      } else {
        push(parseDelayValue());
      }
    }
    overrides = addList(NodeKind::ParamAssigns, strengthTok, m);
  } else if (at(TK::Hash)) {
    overrides = parseParamAssigns();
  }
  uint32_t first = parseInstanceBody(true);
  if (first == 0) return errorNodeAndSync(moduleTok);
  if (!at(TK::Comma)) {
    expectSemi();
    return addNode(NodeKind::Instance, moduleTok, overrides, first);
  }
  size_t m = mark();
  push(first);
  while (eat(TK::Comma)) {
    uint32_t b = parseInstanceBody(true);
    if (b == 0) {
      syncStatement();
      return addNode(NodeKind::Instance, moduleTok, overrides, addList(NodeKind::InstanceBodies, moduleTok, m));
    }
    push(b);
  }
  expectSemi();
  return addNode(NodeKind::Instance, moduleTok, overrides, addList(NodeKind::InstanceBodies, moduleTok, m));
}

// gate [strength] [delay] [name] [range] (terminals) {, ...} ;        (A.3.1)
uint32_t Parser::parseGateInst() {
  uint32_t kw = advance();
  size_t m = mark();
  if (isStrengthAhead()) push(parseStrength());
  if (at(TK::Hash)) push(parseDelay());
  do {
    uint32_t b = parseInstanceBody(true);
    if (b == 0) {
      syncStatement();
      return addList(NodeKind::GateInst, kw, m);
    }
    push(b);
  } while (eat(TK::Comma));
  expectSemi();
  return addList(NodeKind::GateInst, kw, m);
}

// assign [strength] [delay] lvalue = expression {, lvalue = expression} ;        (A.6.1)
uint32_t Parser::parseContinuousAssign() {
  uint32_t kw = advance();
  size_t m = mark();
  bool qualified = false;
  if (isStrengthAhead()) {
    push(parseStrength());
    qualified = true;
  }
  if (at(TK::Hash)) {
    push(parseDelay());
    qualified = true;
  }
  uint32_t count = 0;
  do {
    inDefparamTarget_ = analogLang();
    uint32_t target = parseLvalue();
    inDefparamTarget_ = false;
    uint32_t eq = pos_;
    expect(TK::Assign);
    uint32_t value = parseExpr();
    push(addNode(NodeKind::ContinuousAssign, count == 0 ? kw : eq, target, value));
    ++count;
  } while (eat(TK::Comma));
  expectSemi();
  if (!qualified && count == 1) {   // the plain form is the node itself
    uint32_t only = scratch_.back();
    scratch_.resize(m);
    return only;
  }
  return addList(NodeKind::AssignGroup, kw, m);
}

// defparam hierarchical_name = value {, ...} ;        (A.2.4)
uint32_t Parser::parseDefparam() {
  uint32_t kw = advance();
  size_t m = mark();
  do {
    inDefparamTarget_ = analogLang();
    uint32_t target = parseLvalue();
    inDefparamTarget_ = false;
    uint32_t eq = pos_;
    expect(TK::Assign);
    uint32_t value = parseMinTypMax();
    push(addNode(NodeKind::DefparamAssign, eq, target, value));
  } while (eat(TK::Comma));
  expectSemi();
  return addList(NodeKind::Defparam, kw, m);
}

// ---- generate constructs (A.4.2) -------------------------------------------------------------------
uint32_t Parser::parseGenerateRegion() {
  uint32_t kw = advance();
  size_t m = mark();
  while (!at(TK::KwEndgenerate) && !at(TK::KwEndmodule) && !at(TK::Eof) && !kItemStart.has(peek())) {
    if (at(TK::KwSpecify) || at(TK::KwSpecparam) || at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout))   // A.1.4, A.4.2
      error(DiagId::ParseExpectedToken, pos_).arg("a module_or_generate_item").arg(describe(pos_)).label("a generate region holds no such item (A.1.4: it is a non_port_module_item)");
    push(parseModuleItem());
  }
  expect(TK::KwEndgenerate, kw);
  return addList(NodeKind::GenerateRegion, kw, m);
}

// generate_block_or_null: one item, begin [: name] items end, or `;`
uint32_t Parser::parseGenerateBlock() {
  uint32_t t = pos_;
  if (at(TK::Semi)) {
    advance();
    return addList(NodeKind::GenBlock, t, mark());
  }
  if (!at(TK::KwBegin)) return parseModuleItem();
  if (!enter(t)) return addNode(NodeKind::Error, t);
  advance();
  size_t m = mark();
  if (eat(TK::Colon)) {
    if (at(TK::Identifier)) push(addNode(NodeKind::Label, advance()));
    else expect(TK::Identifier);
  }
  while (!at(TK::KwEnd) && !at(TK::KwEndgenerate) && !at(TK::KwEndmodule) && !at(TK::Eof) && !kItemStart.has(peek())) push(parseModuleItem());
  expect(TK::KwEnd, t);
  leave();
  return addList(NodeKind::GenBlock, t, m);
}

uint32_t Parser::parseGenIf() {
  uint32_t kw = advance();
  if (!enter(kw)) return addNode(NodeKind::Error, kw);
  uint32_t open = pos_;
  expect(TK::LParen);
  uint32_t cond = parseExpr();
  expect(TK::RParen, open);
  uint32_t thenB = parseGenerateBlock();
  uint32_t elseB = eat(TK::KwElse) ? parseGenerateBlock() : 0;
  leave();
  return addNode(NodeKind::GenIf, kw, cond, addPair(thenB, elseB));
}

uint32_t Parser::parseGenFor() {
  uint32_t kw = advance();
  if (!enter(kw)) return addNode(NodeKind::Error, kw);
  size_t m = mark();
  uint32_t open = pos_;
  expect(TK::LParen);
  push(parseVariableAssignment());
  bool ok = expect(TK::Semi);
  push(ok ? parseExpr() : addNode(NodeKind::Error, pos_));
  ok = ok && expect(TK::Semi);
  push(ok ? parseVariableAssignment() : addNode(NodeKind::Error, pos_));
  if (ok) expect(TK::RParen, open);
  else skipForHeader();
  push(parseGenerateBlock());
  leave();
  return addList(NodeKind::GenFor, kw, m);
}

uint32_t Parser::parseGenCase() {
  uint32_t kw = advance();
  if (!enter(kw)) return addNode(NodeKind::Error, kw);
  size_t m = mark();
  uint32_t open = pos_;
  expect(TK::LParen);
  push(parseExpr());
  expect(TK::RParen, open);
  while (!at(TK::KwEndcase) && !at(TK::Eof) && !kBlockClosers.has(peek())) {
    uint32_t t = pos_;
    if (eat(TK::KwDefault)) {
      eat(TK::Colon);
      push(addNode(NodeKind::CaseDefault, t, parseGenerateBlock()));
      continue;
    }
    size_t im = mark();
    do push(parseExpr());
    while (eat(TK::Comma));
    expect(TK::Colon);
    push(parseGenerateBlock());
    push(addList(NodeKind::CaseItem, t, im));
  }
  if (mark() == m + 1 && at(TK::KwEndcase))   // A.4.2: case_generate_item { case_generate_item }
    error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("a case generate construct needs at least one item (A.4.2)");
  expect(TK::KwEndcase, kw);
  leave();
  return addList(NodeKind::GenCase, kw, m);
}

// ---- user-defined primitives (A.5) -----------------------------------------------------------------
// primitive name (ports) ; declarations [initial out = value ;] table rows endtable endprimitive
// The lexer delivers the rows of the table as UdpSymbol tokens (one per character).
uint32_t Parser::parsePrimitive() {
  uint32_t kw = advance();
  requireLang(NodeKind::Primitive, kw, "a user-defined primitive");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    while (!at(TK::Eof) && !at(TK::KwEndprimitive) && !kItemStart.has(peek())) advance();
    eat(TK::KwEndprimitive);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  size_t m = mark();
  if (at(TK::LParen)) {
    uint32_t open = advance();
    size_t pm = mark();
    parsePortList(open);
    push(addList(NodeKind::PortList, open, pm));
  } else {
    expect(TK::LParen);
  }
  expectSemi();
  for (;;) {
    if (at(TK::AttrOpen)) skipAttributes();
    if (at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout)) push(parsePortDecl(false));
    else if (at(TK::KwReg)) push(parseNetOrRegDecl());
    else break;
  }
  if (at(TK::KwInitial)) {
    uint32_t init = advance();
    uint32_t target = identNode();
    expect(TK::Assign);
    uint32_t value = parseExpr();
    expectSemi();
    push(addNode(NodeKind::UdpInitial, init, target, value));
  }
  if (at(TK::KwTable)) {
    uint32_t table = advance();
    size_t tm = mark();
    while (!at(TK::KwEndtable) && !at(TK::Eof) && !kBlockClosers.has(peek())) {
      uint32_t first = pos_;
      if (at(TK::Semi)) {
        expected("a row of the state table");
        advance();
        continue;
      }
      while (!at(TK::Semi) && !at(TK::Eof) && !kBlockClosers.has(peek())) advance();
      push(addNode(NodeKind::UdpEntry, first, first, pos_ - 1));
      expect(TK::Semi);
    }
    expect(TK::KwEndtable, table);
    push(addList(NodeKind::UdpTable, table, tm));
  } else {
    expected("`table`");
    while (!at(TK::Eof) && !at(TK::KwEndprimitive) && !kItemStart.has(peek())) advance();
  }
  expect(TK::KwEndprimitive, kw);
  return addList(NodeKind::Primitive, name, m);
}

// ---- specify blocks (A.7) ---------------------------------------------------------------------------
uint32_t Parser::parseSpecify() {
  uint32_t kw = advance();
  size_t m = mark();
  while (!at(TK::KwEndspecify) && !at(TK::Eof) && !kBlockClosers.has(peek())) push(parseSpecifyItem());
  expect(TK::KwEndspecify, kw);
  return addList(NodeKind::SpecifyBlock, kw, m);
}

uint32_t Parser::parseSpecifyItem() {
  uint32_t t = pos_;
  switch (peek()) {
    case TK::KwSpecparam: {
      uint32_t g = parseParamGroup(false);
      if (ast_.kind(NodeId(g)) != NodeKind::Error) expectSemi();
      return g;
    }
    case TK::KwPulsestyleOnevent:
    case TK::KwPulsestyleOndetect:
    case TK::KwShowcancelled:
    case TK::KwNoshowcancelled: {
      advance();
      size_t m = mark();
      do push(parseSpecifyTerminal());
      while (eat(TK::Comma));
      expectSemi();
      return addList(NodeKind::PulseControl, t, m);
    }
    case TK::KwIf: {
      advance();
      uint32_t open = pos_;
      expect(TK::LParen);
      uint32_t cond = parseExpr();
      expect(TK::RParen, open);
      uint32_t path = at(TK::LParen) ? parsePathDecl() : (expected("a path declaration: `(`"), addNode(NodeKind::Error, pos_));
      expectSemi();
      return addNode(NodeKind::PathCond, t, cond, path);
    }
    case TK::KwIfnone: {
      advance();
      uint32_t path = at(TK::LParen) ? parsePathDecl() : (expected("a path declaration: `(`"), addNode(NodeKind::Error, pos_));
      expectSemi();
      return addNode(NodeKind::PathCond, t, 0, path);
    }
    case TK::LParen: {
      uint32_t path = parsePathDecl();
      expectSemi();
      return path;
    }
    case TK::SystemIdentifier:
      return parseTimingCheck();
    default:
      error(DiagId::ParseExpectedToken, t).arg("a specify item: a path, a timing check, `specparam`, `pulsestyle_...` or `showcancelled`").arg(describe(t));
      advance();
      syncStatement();
      return addNode(NodeKind::Error, t);
  }
}

// A specify terminal: a port name with an optional bit or part select.
uint32_t Parser::parseSpecifyTerminal() {
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    return addNode(NodeKind::Error, pos_);
  }
  return parsePostfix(addNode(NodeKind::Ident, advance()));
}

uint32_t Parser::parsePathTerms(TK stop1, TK stop2) {
  uint32_t first = pos_;
  size_t m = mark();
  do {
    if (at(stop1) || at(stop2)) break;
    push(parseSpecifyTerminal());
  } while (eat(TK::Comma));
  return addList(NodeKind::PathTerms, first, m);
}

// ( [edge] inputs [polarity] =>|*> outputs ) = delays
// ( [edge] inputs =>|*> ( outputs [polarity] : data_source ) ) = delays
uint32_t Parser::parsePathDecl() {
  uint32_t open = advance();
  size_t m = mark();
  if (at(TK::KwPosedge) || at(TK::KwNegedge)) push(modifier());
  push(parsePathTerms(TK::EqGt, TK::StarGt));
  if ((at(TK::Plus) || at(TK::Minus)) && (peek(1) == TK::EqGt || peek(1) == TK::StarGt)) push(modifier());   // polarity
  uint32_t op = pos_;
  if (!eat(TK::EqGt) && !eat(TK::StarGt)) expected("`=>` or `*>`");
  if (at(TK::LParen)) {   // edge-sensitive: the output with its data source
    uint32_t inner = advance();
    push(parsePathTerms(TK::Colon, TK::PlusColon));
    if (at(TK::PlusColon) || at(TK::MinusColon)) {
      push(modifier());   // the polarity, lexed together with the colon
    } else {
      if (at(TK::Plus) || at(TK::Minus)) push(modifier());
      expect(TK::Colon);
    }
    push(parseExpr());
    expect(TK::RParen, inner);
  } else {
    push(parsePathTerms(TK::RParen, TK::RParen));
  }
  expect(TK::RParen, open);
  uint32_t eq = pos_;
  expect(TK::Assign);
  // path_delay_value: 1, 2, 3, 6 or 12 expressions, with or without parentheses around the list.
  size_t dm = mark();
  bool parens = at(TK::LParen) && (k_[std::min(matching(pos_) + 1, n_ - 1)] == TK::Semi);
  uint32_t dopen = pos_;
  if (parens) advance();
  do push(parseMinTypMax());
  while (eat(TK::Comma));
  if (parens) expect(TK::RParen, dopen);
  push(addList(NodeKind::Delay, eq, dm));
  return addList(NodeKind::PathDecl, op, m);
}

// $setup(data_event, reference_event, limit [, notifier]) ; and the other checks of clause 15.
uint32_t Parser::parseTimingCheck() {
  uint32_t name = advance();
  size_t m = mark();
  uint32_t open = pos_;
  if (!expect(TK::LParen)) return errorNodeAndSync(name);
  inTimingCheck_ = true;
  do {
    if (at(TK::Comma) || at(TK::RParen)) {
      push(addNode(NodeKind::EmptyArg, pos_));
      continue;
    }
    uint32_t first = pos_;
    size_t am = mark();
    bool event = false;
    if (at(TK::KwPosedge) || at(TK::KwNegedge)) {
      push(modifier());
      event = true;
    } else if (at(TK::KwEdge)) {
      push(modifier());
      event = true;
      if (at(TK::LBracket)) {   // edge [01, x1, ...]: the descriptors arrive as UdpSymbol tokens
        uint32_t lb = advance();
        uint32_t from = pos_;
        while (!at(TK::RBracket) && !at(TK::Eof) && !at(TK::Semi) && !kBlockClosers.has(peek())) advance();
        if (pos_ > from) push(addNode(NodeKind::EdgeList, lb, from, pos_ - 1));
        else expected("an edge descriptor such as `01`");
        expect(TK::RBracket, lb);
      }
    }
    uint32_t e = parseMinTypMax();
    push(e);
    if (eat(TK::AndAndAnd)) {
      push(parseExpr());
      event = true;
    }
    if (event) {
      push(addList(NodeKind::TimingEvent, first, am));
    } else {
      scratch_.resize(am);
      push(e);
    }
  } while (eat(TK::Comma));
  inTimingCheck_ = false;
  expect(TK::RParen, open);
  expectSemi();
  return addList(NodeKind::TimingCheck, name, m);
}

// ---- configurations (A.1.5) --------------------------------------------------------------------------
// config name ; design [lib.]cell ... ; rules endconfig
uint32_t Parser::parseConfig() {
  uint32_t kw = advance();
  requireLang(NodeKind::Config, kw, "a configuration");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    while (!at(TK::Eof) && !at(TK::KwEndconfig) && !kItemStart.has(peek())) advance();
    eat(TK::KwEndconfig);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  expectSemi();
  size_t m = mark();
  auto cellName = [&]() -> uint32_t {   // [library.]cell, or a hierarchical instance name
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      return addNode(NodeKind::Error, pos_);
    }
    uint32_t n = addNode(NodeKind::Ident, advance());
    while (at(TK::Dot) && peek(1) == TK::Identifier) {
      advance();
      n = addNode(NodeKind::Member, advance(), n);
    }
    return n;
  };
  if (at(TK::KwDesign)) {
    uint32_t d = advance();
    size_t dm = mark();
    while (at(TK::Identifier)) push(cellName());
    expectSemi();
    push(addList(NodeKind::ConfigDesign, d, dm));
  } else {
    expected("`design`");
  }
  while (!at(TK::KwEndconfig) && !at(TK::Eof) && !kBlockClosers.has(peek())) {
    uint32_t t = pos_;
    if (!(at(TK::KwDefault) || at(TK::KwInstance) || at(TK::KwCell))) {
      error(DiagId::ParseExpectedToken, t).arg("a configuration rule: `default`, `instance` or `cell`").arg(describe(t));
      advance();
      syncStatement();
      continue;
    }
    TK rule = peek();
    advance();
    size_t rm = mark();
    if (rule != TK::KwDefault) push(cellName());
    if (at(TK::KwLiblist)) {
      uint32_t l = advance();
      size_t lm = mark();
      while (at(TK::Identifier)) push(addNode(NodeKind::Ident, advance()));
      push(addList(NodeKind::ConfigLiblist, l, lm));
    } else if (at(TK::KwUse)) {
      uint32_t u = advance();
      uint32_t cell = cellName();
      uint32_t isConfig = 0;
      if (at(TK::Colon) && peek(1) == TK::KwConfig) {
        advance();
        advance();
        isConfig = 1;
      }
      push(addNode(NodeKind::ConfigUse, u, cell, isConfig));
    } else {
      expected("`liblist` or `use`");
    }
    expectSemi();
    push(addList(NodeKind::ConfigRule, t, rm));
  }
  expect(TK::KwEndconfig, kw);
  return addList(NodeKind::Config, name, m);
}

}  // namespace vams
