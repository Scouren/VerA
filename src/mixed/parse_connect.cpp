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
  uint32_t kw = advance();
  requireLang(NodeKind::ConnectRules, kw, "a connectrules declaration");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEndconnectrules, TK::KwModule, TK::KwNature, TK::KwDiscipline});
    eat(TK::KwEndconnectrules);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  size_t m = mark();
  expectSemi();
  auto direction = [&](TK k) -> uint32_t {
    return k == TK::KwInput ? 1 : k == TK::KwOutput ? 2 : k == TK::KwInout ? 3 : 0;
  };
  while (!at(TK::KwEndconnectrules) && !at(TK::Eof) && !kItemStart.has(peek())) {
    uint32_t item = pos_;
    if (!at(TK::KwConnect)) {
      expected("`connect` (a connectrules item is a connect statement, LRM 7.7)");
      advance();
      while (!at(TK::Eof) && !at(TK::Semi) && !at(TK::KwEndconnectrules) && !kItemStart.has(peek())) advance();
      eat(TK::Semi);
      continue;
    }
    advance();
    if (!at(TK::Identifier)) {
      expected("a connect module or a discipline name");
      while (!at(TK::Eof) && !at(TK::Semi) && !at(TK::KwEndconnectrules) && !kItemStart.has(peek())) advance();
      eat(TK::Semi);
      continue;
    }
    size_t im = mark();
    uint32_t first = identNode();
    if (at(TK::Comma) || at(TK::KwResolveto)) {  // connect_resolution (7.7.2)
      push(first);
      while (eat(TK::Comma)) {
        if (!at(TK::Identifier)) {
          expected("a discipline name");
          break;
        }
        push(identNode());
      }
      uint32_t result = pos_;
      if (!expect(TK::KwResolveto)) {
        syncStatement();
        scratch_.resize(im);
        continue;
      }
      result = pos_;
      if (at(TK::KwExclude) || at(TK::Identifier))
        advance();
      else
        expected("a discipline name or `exclude`");
      expectSemi();
      push(addList(NodeKind::ConnectResolve, result, im));
      // addList consumed the children pushed since `im`; put the node back into the outer list.
      continue;
    }
    // connect_insertion (7.7.1), mode (7.7.4) and parameters (7.7.3) in their slots.
    push(first);
    if (at(TK::KwMerged) || at(TK::KwSplit)) push(modifier());
    if (at(TK::Hash)) {
      const uint32_t hash = pos_, assigns = parseParamAssigns();
      if (ast_.list(NodeId(assigns)).empty())
        error(DiagId::ParseExpectedToken, hash)
            .arg("a parameter value in `#(...)`")
            .arg(describe(hash));  // A.4.1 parameter_value_assignment
      push(assigns);
    }
    if (!at(TK::Semi)) {
      uint32_t aDir = direction(peek());
      if (aDir) advance();
      if (!at(TK::Identifier)) {
        expected("a discipline name");
        syncStatement();
        scratch_.resize(im);
        continue;
      }
      uint32_t a = advance();
      if (!aDir && at(TK::Semi)) {  // a lone word where the mode goes (7.8.3: merged or split)
        error(DiagId::ParseExpectedToken, a).arg("a connect_mode: `merged` or `split`").arg(describe(a));
        advance();
        scratch_.resize(im);
        continue;
      }
      push(addNode(NodeKind::ConnectPort, a, aDir));
      if (!expect(TK::Comma)) {
        syncStatement();
        scratch_.resize(im);
        continue;
      }
      uint32_t bDir = direction(peek());
      // A.1.8 connect_port_overrides: none/none, input/output, output/input, inout/inout.
      uint32_t want = aDir == 1 ? 2 : aDir == 2 ? 1 : aDir;
      if (bDir != want) {
        const char* what =
            want == 0   ? "a discipline name (the first discipline has no direction, so the second has none either)"
            : want == 1 ? "`input` (after `output`, LRM A.1.8)"
            : want == 2 ? "`output` (after `input`, LRM A.1.8)"
                        : "`inout` (after `inout`, LRM A.1.8)";
        expected(what);
        syncStatement();
        scratch_.resize(im);
        continue;
      }
      if (bDir) advance();
      if (!at(TK::Identifier)) {
        expected("a discipline name");
        syncStatement();
        scratch_.resize(im);
        continue;
      }
      uint32_t b = advance();
      push(addNode(NodeKind::ConnectPort, b, bDir));
    }
    expectSemi();
    push(addList(NodeKind::ConnectInsert, item, im));
  }
  expect(TK::KwEndconnectrules, kw);
  return addList(NodeKind::ConnectRules, name, m);
}

}  // namespace vams
