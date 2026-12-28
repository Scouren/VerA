// Parser: a module's header and its items (IEEE 1364-2005 A.1.2 to A.1.4, Verilog-AMS LRM A.1).
// parseModuleItemNoAttrs says which function reads which item.
#include "parser_impl.h"

namespace vams {

using namespace parser_sets;
using TK = TokenKind;

// ---- modules ------------------------------------------------------------------------------------
// module name [#(parameter ...)] [(ports)] ; items endmodule       (IEEE 1364-2005 A.1.2)
uint32_t Parser::parseModule() {
  uint32_t kw = advance();  // module | macromodule | connectmodule
  if (!at(TK::Identifier)) return nameless(kw, TK::KwEndmodule);
  uint32_t name = advance();
  size_t m = mark();
  if (at(TK::Hash)) push(parseParamPortList());
  if (at(TK::LParen)) {
    uint32_t open = advance();
    size_t pm = mark();
    parsePortList(open);
    push(addList(NodeKind::PortList, open, pm));
  }
  if (!expect(TK::Semi)) skipUntil(kModuleItemStart);
  while (!at(TK::KwEndmodule) && !at(TK::Eof) && !kItemStart.has(peek())) push(parseModuleItem());
  expect(TK::KwEndmodule, kw);
  return addList(NodeKind::Module, name, m);
}

// #(parameter ... {, parameter ...})        (module_parameter_port_list, A.1.3)
uint32_t Parser::parseParamPortList() {
  uint32_t hash = advance();
  uint32_t open = pos_;
  expect(TK::LParen);
  size_t m = mark();
  if (lang_ == Language::Verilog && (at(TK::RParen) || at(TK::KwLocalparam)))
    error(DiagId::ParseExpectedToken, pos_)
        .arg("`parameter`")
        .arg(describe(pos_))
        .label(
            at(TK::RParen)
                ? "a module parameter port list declares at least one parameter (IEEE 1364-2005 A.1.3)"
                : "a module parameter port list holds parameter declarations, not localparams (IEEE 1364-2005 A.1.3)");
  if (!at(TK::RParen)) {
    do {
      if (!at(TK::KwParameter) && !at(TK::KwLocalparam)) {
        expected("`parameter`");
        break;
      }
      push(parseParamGroup(true));
    } while (eat(TK::Comma));
  }
  expect(TK::RParen, open);
  return addList(NodeKind::ParamPortList, hash, m);
}

// list_of_ports | list_of_port_declarations, after the `(`. Pushes one node per port (or
// per ANSI declaration) and consumes the `)`.
void Parser::parsePortList(uint32_t open) {
  if (eat(TK::RParen)) return;
  bool names = false, declarations = false, mixed = false;
  do {
    uint32_t attrs = parseAttributes();
    (atDirection() ? declarations : names) = true;
    if (names && declarations && !mixed && lang_ == Language::Verilog) {
      mixed = true;
      error(DiagId::ParseExpectedToken, pos_)
          .arg(atDirection() ? "a port name" : "`input`, `output` or `inout`")
          .arg(describe(pos_))
          .label("a port list is all port names or all port declarations, not both (IEEE 1364-2005 A.1.3)");
    }
    if (atDirection())
      push(sideAttributes(attrs, parsePortDecl(true)));
    else if (uint32_t port = parsePort())
      push(port);
    else
      break;
  } while (eat(TK::Comma));
  expect(TK::RParen, open);
}

// A port of a list_of_ports; 0 after a syntax error.
uint32_t Parser::parsePort() {
  if (at(TK::Comma) || at(TK::RParen)) return addNode(NodeKind::EmptyArg, pos_);  // a position left blank: (a, , b)
  if (at(TK::Identifier) && (peek(1) == TK::Comma || peek(1) == TK::RParen)) return addNode(NodeKind::Ident, advance());
  if (at(TK::Identifier) || at(TK::LBrace)) return parsePrimary();  // a port expression: a[3:0], {a, b}
  if (!eat(TK::Dot) || !at(TK::Identifier)) {
    expect(TK::Identifier);
    return 0;
  }
  uint32_t name = advance();  // .name([expression])
  uint32_t open = pos_;
  expect(TK::LParen);
  uint32_t e = at(TK::RParen) ? 0 : parsePrimary();
  expect(TK::RParen, open);
  return addNode(NodeKind::NamedPort, name, e);
}

uint32_t Parser::parseModuleItem() {
  uint32_t attrs = parseAttributes();
  return withAttributes(attrs, parseModuleItemNoAttrs());
}

// EXTEND(syntax): a new module-level construct gets a `case` here.
uint32_t Parser::parseModuleItemNoAttrs() {
  uint32_t t = pos_;
  TK kind = peek();
  // A keyword of another language mode (e.g. `analog` in a Verilog file) is an
  // identifier here. Report that once, then parse the construct as if the keyword
  // were reserved, so the rest of the file is still checked.
  languageReported_ = false;
  if (kind == TK::Identifier) {
    // ... unless the tokens form an instance: `branch u1 (a, b);` instantiates a module
    // that happens to be called `branch`, which Verilog allows.
    TK next = peek(1);
    bool instance = next == TK::Hash || (next == TK::Identifier && (peek(2) == TK::LParen || peek(2) == TK::LBracket));
    if (!instance && otherLanguageKeyword(t)) {
      kind = keywordOrIdentifier(text(t));
      languageReported_ = true;
    }
  }
  if (kNetTypeKw.has(kind) || kind == TK::KwReg) {
    requireLang(
        NodeKind::WireDecl, t,
        kind == TK::KwWire || kind == TK::KwReg ? "a `wire`/`reg` declaration" : "a net declaration with a net type");
    return parseNetOrRegDecl();
  }
  if (kGateKw.has(kind)) {
    requireLang(NodeKind::GateInst, t, "a gate or switch instance");
    return parseGateInst();
  }
  switch (kind) {
    case TK::KwInput:
    case TK::KwOutput:
    case TK::KwInout: return parsePortDecl(false);
    case TK::KwParameter:
    case TK::KwLocalparam: return parseParamDecl();
    case TK::KwSpecparam: requireLang(NodeKind::SpecifyBlock, t, "a `specparam` declaration"); return parseParamDecl();
    case TK::KwReal:
    case TK::KwInteger:
    case TK::KwTime:
    case TK::KwRealtime:
    case TK::KwString:  // a string variable (LRM 3.3): analog only; its language is the keyword's
      return parseVarDecl();
    case TK::KwEvent: requireLang(NodeKind::EventDecl, t, "an `event` declaration"); return parseEventDecl();
    case TK::KwGenvar: return parseGenvarDecl();
    case TK::KwAliasparam: return parseAliasParam();
    case TK::KwGround:  // ground [discipline] a, b;  (LRM 3.6.4): a NetDecl whose main token is `ground`
      return parseDisciplineNetDecl();
    case TK::KwBranch: return parseBranchDecl();
    case TK::KwAnalog: return parseAnalog();
    case TK::KwAssign:
      requireLang(NodeKind::ContinuousAssign, t, "a continuous `assign`");
      return parseContinuousAssign();
    case TK::KwAlways: {
      advance();
      requireLang(NodeKind::AlwaysBlock, t, "an `always` block");
      // A leading event control is kept on the node itself: `always @(posedge clk) s`.
      uint32_t events = at(TK::At) ? parseEventControl() : 0;
      return addNode(NodeKind::AlwaysBlock, t, events, parseStatement());
    }
    case TK::KwInitial: {
      advance();
      requireLang(NodeKind::InitialBlock, t, "an `initial` block");
      if (lang_ == Language::Verilog && at(TK::Semi))  // 9.9.1: initial statement, not statement_or_null
        error(DiagId::ParseExpectedStatement, pos_)
            .arg(describe(pos_))
            .label("an `initial` construct needs a statement, not a null statement (IEEE 1364-2005 9.9.1)");
      return addNode(NodeKind::InitialBlock, t, parseStatement());
    }
    case TK::KwFunction: return parseFunction();
    case TK::KwTask: requireLang(NodeKind::TaskDecl, t, "a task declaration"); return parseTask();
    case TK::KwGenerate: return parseGenerateRegion();
    case TK::KwIf: return parseGenIf();
    case TK::KwFor: return parseGenFor();
    case TK::KwCase: return parseGenCase();
    case TK::KwBegin:
      warn(DiagId::ParseNotInLrm, t)
          .arg("a `begin` ... `end` that belongs to no generate construct")
          .label("only `if`, `case` and `for` have a generate block (IEEE 1364-2005 A.4.2; 1364-2001 had it alone)");
      return parseGenerateBlock();
    case TK::KwDefparam: return parseDefparam();
    case TK::KwSpecify: requireLang(NodeKind::SpecifyBlock, t, "a `specify` block"); return parseSpecify();
    case TK::Identifier: return parseNamedItem();
    default: return notAModuleItem();
  }
}

// aliasparam name = parameter ;        (LRM 3.4.7)
uint32_t Parser::parseAliasParam() {
  uint32_t kw = advance();
  requireLang(NodeKind::AliasParam, kw, "a parameter alias (`aliasparam`)");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    return errorNodeAndSync(kw);
  }
  uint32_t name = advance();
  if (!expect(TK::Assign)) return errorNodeAndSync(kw);
  uint32_t target = parsePrimary();
  expectSemi();
  return addNode(NodeKind::AliasParam, name, target);
}

// analog [initial] statement, analog function ...        (LRM 5.2, 5.2.1, 4.7.1)
uint32_t Parser::parseAnalog() {
  uint32_t kw = advance();
  requireLang(NodeKind::AnalogBlock, kw, "an `analog` block");
  if (at(TK::KwFunction)) return parseFunction(kw);
  eat(TK::KwInitial);  // (the token after the main token says so)
  if (at(TK::Semi))    // A.6.2: analog_statement, not analog_statement_or_null
    error(DiagId::ParseExpectedStatement, pos_)
        .arg(describe(pos_))
        .label("an `analog` construct needs a statement, not a null statement (LRM A.6.2)");
  return addNode(NodeKind::AnalogBlock, kw, parseStatement());
}

// An item that starts with a name: `mod #(...) inst (...)`, `mod inst (...)`, `mod inst [3:0] (...)`
// and `udp (...)` are instances; `disc a, b;` declares nets with a discipline.
uint32_t Parser::parseNamedItem() {
  const TK next = peek(1);
  if (next == TK::Hash) return parseInstance();
  if (next == TK::Identifier) {
    const TK after = peek(2) == TK::LBracket ? k_[behind(pos_ + 2)] : peek(2);
    return after == TK::LParen ? parseInstance() : parseDisciplineNetDecl();
  }
  // An instance without a name (a UDP), unless what follows the `)` shows a statement that was
  // written outside any block.
  const TK after = next == TK::LParen ? k_[behind(pos_ + 1)] : next;
  const bool statement = after == TK::Assign || after == TK::Contrib || (next == TK::LParen && after == TK::Le);
  if (!statement) return next == TK::LParen ? parseInstance() : parseDisciplineNetDecl();
  uint32_t t = pos_;
  error(DiagId::ParseExpectedModuleItem, t)
      .arg(describe(t))
      .label("a statement cannot appear directly in a module")
      .help("put it inside `analog begin ... end` (or an `always` / `initial` block for digital code)");
  advance();
  return errorNodeAndSync(t);
}

// Every module item of the three languages is handled above, so this token starts none.
uint32_t Parser::notAModuleItem() {
  static constexpr TokenSet kConfigurationKw{TK::KwCell,    TK::KwConfig,  TK::KwDesign,   TK::KwEndconfig,
                                             TK::KwIncdir,  TK::KwInclude, TK::KwInstance, TK::KwLiblist,
                                             TK::KwLibrary, TK::KwUse};
  uint32_t t = pos_;
  const char* why = kConfigurationKw.has(peek())
                        ? "a configuration keyword (Annex B): not a module item, and not a module name"
                    : isKeyword(peek()) && !kStmtStop.has(peek()) ? "this keyword does not start a module item (A.1.4)"
                                                                  : "not the start of a module item";
  if (!languageReported_) error(DiagId::ParseExpectedModuleItem, t).arg(describe(t)).label(why);
  if (!at(TK::KwEndmodule) && !kItemStart.has(peek())) {  // (else the module ends here)
    const bool closer =
        kBlockClosers.has(peek());  // a stray `end`, `endcase`, ...: drop it alone, what follows may be fine
    advance();
    if (!closer) syncStatement();
  }
  return addNode(NodeKind::Error, t);
}

// branch (p [, n]) name ;
uint32_t Parser::parseBranchDecl() {
  uint32_t t = advance();
  uint32_t open = pos_;
  expect(TK::LParen);
  auto terminal = [&]() -> uint32_t {  // a net, an element of a vector net, or a port branch `<p>`
    if (at(TK::Lt) && peek(1) == TK::Identifier && peek(2) == TK::Gt) {
      advance();
      uint32_t name = advance();
      advance();
      return addNode(NodeKind::PortBranch, name);
    }
    if (at(TK::Identifier) && (peek(1) == TK::LBracket || peek(1) == TK::Dot))
      return parsePostfix(addNode(NodeKind::Ident, advance()));  // `u1.n`: a net of an instance (A.2.1.3)
    return identNode();
  };
  uint32_t first = pos_;
  uint32_t p = terminal(), n = 0;
  if (eat(TK::Comma)) n = terminal();
  expect(TK::RParen, open);
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    return errorNodeAndSync(t);
  }
  // `branch (p, n) a, b;` (LRM 3.12, A.2.1.3: list_of_branch_identifiers): one BranchDecl per
  // name over the same terminals; all but the last are pushed into the enclosing item list
  // here, the last is returned (the caller pushes it), so they keep their order.
  uint32_t name = advance();
  // `name [l:r]` (A.2.3 list_of_branch_identifiers): a branch array wraps the declaration.
  auto decl = [&](uint32_t nm) {
    uint32_t d = addNode(NodeKind::BranchDecl, nm, p, n);
    if (!at(TK::LBracket)) return d;
    uint32_t range = parseRange();
    return addNode(NodeKind::BranchArray, nm, d, range);
  };
  while (true) {
    uint32_t d = decl(name);
    if (!(at(TK::Comma) && peek(1) == TK::Identifier)) {
      expectSemi();
      return d;
    }
    push(d);
    advance();
    name = advance();
    uint32_t resume = pos_;  // the next name's terminals: the same tokens, nodes of its own
    pos_ = first;
    p = terminal(), n = 0;
    if (eat(TK::Comma)) n = terminal();
    pos_ = resume;
  }
}

// discipline a, b ;
uint32_t Parser::parseDisciplineNetDecl() {
  uint32_t t = advance();
  requireLang(NodeKind::NetDecl, t, "a net declaration with a discipline");
  size_t m = mark();
  bool ok = true;
  if (k_[t] == TK::KwGround && at(TK::Identifier) &&
      (peek(1) == TK::Identifier || (peek(1) == TK::LBracket && k_[behind(pos_ + 1)] == TK::Identifier)))
    push(addNode(NodeKind::Modifier, advance()));  // ground electrical gnd;
  if (at(TK::LBracket)) push(parseRange());        // a vector net: electrical [3:0] b;
  do {
    // `electrical $root.top.inst.net;`: an out-of-context name anchored at the root (A.9.3).
    if (!atRootName() && !at(TK::Identifier)) {
      ok = expect(TK::Identifier);
      break;
    }
    uint32_t nameTok = advance();
    uint32_t name = addNode(NodeKind::Ident, nameTok);
    // An out-of-context declaration (LRM 3.10, Annex F): `electrical inst.net;`, a Member chain.
    while (analogLang() && at(TK::Dot) && peek(1) == TK::Identifier) {
      advance();
      name = addNode(NodeKind::Member, advance(), name);
    }
    // A nodeset (LRM 3.6.3.2): `electrical n = 1.5;`, `electrical [0:2] b = '{1, , 0};`: a
    // Declarator whose child is the value; of `inst.net = value`: the name and the value.
    if (analogLang() && eat(TK::Assign)) {
      size_t dm = mark();
      if (ast_.kind(NodeId(name)) == NodeKind::Member) push(name);
      push(parseExpr());
      name = addList(NodeKind::Declarator, nameTok, dm);
    }
    push(name);
  } while (eat(TK::Comma));
  if (ok)
    expectSemi();
  else
    syncStatement();  // one error for one mistake
  return addList(NodeKind::NetDecl, t, m);
}

}  // namespace vams
