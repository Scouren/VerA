// Parser: connect rules (Verilog-AMS LRM 7.7, A.1.8). A member of the parser class
// (src/parser/parser_impl.h), kept with the mixed-signal track's files.
//
//   connectrules NAME ;  { connect_insertion | connect_resolution }  endconnectrules
//   connect_insertion  ::= connect MODULE [merged|split] [#(...)] [[dir] DISC , [dir] DISC] ;
//   connect_resolution ::= connect DISC { , DISC } resolveto (DISC | exclude) ;
//
// Names are not resolved here: a connect module and the disciplines may be declared after
// the block. src/mixed/connect.cpp checks them.
#include "../parser/parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

uint32_t Parser::parseConnectRules() {
  const uint32_t kw = advance();
  requireLang(NodeKind::ConnectRules, kw, "a connectrules declaration");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEndconnectrules, TK::KwModule, TK::KwNature, TK::KwDiscipline});
    eat(TK::KwEndconnectrules);
    return addNode(NodeKind::Error, kw);
  }
  const uint32_t name = advance();
  const size_t m = mark();
  expectSemi();
  while (!at(TK::KwEndconnectrules) && !at(TK::Eof) && !kItemStart.has(peek())) {
    const size_t itemMark = mark();
    if (const uint32_t item = parseConnectItem())
      push(item);
    else
      scratch_.resize(itemMark);
  }
  expect(TK::KwEndconnectrules, kw);
  return addList(NodeKind::ConnectRules, name, m);
}

// One connect statement; 0 after an error, past what could not be read.
uint32_t Parser::parseConnectItem() {
  const auto skipItem = [&](const char* wanted, bool alsoThis) -> uint32_t {
    expected(wanted);
    if (alsoThis) advance();
    while (!at(TK::Eof) && !at(TK::Semi) && !at(TK::KwEndconnectrules) && !kItemStart.has(peek())) advance();
    eat(TK::Semi);
    return 0;
  };
  const uint32_t item = pos_;
  if (!at(TK::KwConnect)) return skipItem("`connect` (a connectrules item is a connect statement, LRM 7.7)", true);
  advance();
  if (!at(TK::Identifier)) return skipItem("a connect module or a discipline name", false);
  const size_t m = mark();
  push(identNode());
  if (at(TK::Comma) || at(TK::KwResolveto)) return parseConnectResolution(m);
  return parseConnectInsertion(item, m);
}

// LRM 7.7.2; the first discipline has been read.
uint32_t Parser::parseConnectResolution(size_t m) {
  while (eat(TK::Comma)) {
    if (!at(TK::Identifier)) {
      expected("a discipline name");
      break;
    }
    push(identNode());
  }
  if (!expect(TK::KwResolveto)) {
    syncStatement();
    return 0;
  }
  const uint32_t result = pos_;
  if (at(TK::KwExclude) || at(TK::Identifier))
    advance();
  else
    expected("a discipline name or `exclude`");
  expectSemi();
  return addList(NodeKind::ConnectResolve, result, m);
}

// LRM 7.7.1, with the mode (7.7.4) and the parameters (7.7.3); the connect module has been read.
uint32_t Parser::parseConnectInsertion(uint32_t item, size_t m) {
  if (at(TK::KwMerged) || at(TK::KwSplit)) push(modifier());
  if (at(TK::Hash)) {
    const uint32_t hash = pos_, assigns = parseParamAssigns();
    if (ast_.list(NodeId(assigns)).empty())  // A.4.1 parameter_value_assignment
      error(DiagId::ParseExpectedToken, hash).arg("a parameter value in `#(...)`").arg(describe(hash));
    push(assigns);
  }
  if (!at(TK::Semi) && !parseConnectPorts()) return 0;
  expectSemi();
  return addList(NodeKind::ConnectInsert, item, m);
}

// A.1.8 connect_port_overrides: `[dir] DISC , [dir] DISC`, the directions none and none, input and output, output
// and input, or inout and inout.
bool Parser::parseConnectPorts() {
  enum Direction : uint32_t { kNone, kInput, kOutput, kInout };
  const auto direction = [&]() -> uint32_t {
    const TK k = peek();
    return k == TK::KwInput ? kInput : k == TK::KwOutput ? kOutput : k == TK::KwInout ? kInout : kNone;
  };
  const auto fail = [&](const char* wanted) {
    expected(wanted);
    syncStatement();
    return false;
  };
  const uint32_t aDir = direction();
  if (aDir != kNone) advance();
  if (!at(TK::Identifier)) return fail("a discipline name");
  const uint32_t a = advance();
  if (aDir == kNone && at(TK::Semi)) {  // a lone word where the mode goes (7.8.3: merged or split)
    error(DiagId::ParseExpectedToken, a).arg("a connect_mode: `merged` or `split`").arg(describe(a));
    advance();
    return false;
  }
  push(addNode(NodeKind::ConnectPort, a, aDir));
  if (!expect(TK::Comma)) {
    syncStatement();
    return false;
  }
  const uint32_t bDir = direction();
  constexpr uint32_t kOpposite[] = {kNone, kOutput, kInput, kInout};
  constexpr const char* kWanted[] = {
      "a discipline name (the first discipline has no direction, so the second has none either)",
      "`input` (after `output`, LRM A.1.8)", "`output` (after `input`, LRM A.1.8)",
      "`inout` (after `inout`, LRM A.1.8)"};
  if (bDir != kOpposite[aDir]) return fail(kWanted[kOpposite[aDir]]);
  if (bDir != kNone) advance();
  if (!at(TK::Identifier)) return fail("a discipline name");
  const uint32_t b = advance();
  push(addNode(NodeKind::ConnectPort, b, bDir));
  return true;
}

}  // namespace vams
