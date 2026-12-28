// Parser core: the cursor's out-of-line helpers, the compilation unit, natures and
// disciplines, the module header and the module-item dispatch. See parser_impl.h for how
// the productions are split over files.
#include <pthread.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "parser_impl.h"
#include "vams/base/thread_pool.h"
#include "vams/sema/sema.h"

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
  error(DiagId::ParseNotInLanguage, tok)
      .arg("`" + std::string(info(kw).spelling) + "`")
      .arg(displayName(lang_))
      .label(std::string("a keyword of Verilog-A/AMS, but this file is being compiled as ") + displayName(lang_))
      .help("compile with `-x verilog-ams` (or `-x verilog-a`), or rename the file to .vams / .va");
  return true;
}

uint32_t Parser::maxDepth() {
  static thread_local uint32_t limit = [] {
    size_t size = 0;
    pthread_attr_t attr;
    if (pthread_getattr_np(pthread_self(), &attr) == 0) {
      pthread_attr_getstacksize(&attr, &size);
      pthread_attr_destroy(&attr);
    }
    return size >= (size_t(256) << 20) ? 16000u : 1000u;
  }();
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
    uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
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
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEndnature, TK::KwModule, TK::KwDiscipline});
    eat(TK::KwEndnature);
    return addNode(NodeKind::Error, kw);
  }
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
  while (!at(TK::KwEndnature) && !at(TK::Eof) && !kItemStart.has(peek())) {
    TK k = peek();
    if (k == TK::Identifier || k == TK::KwUnits || k == TK::KwAccess || k == TK::KwAbstol || k == TK::KwDdtNature ||
        k == TK::KwIdtNature) {
      uint32_t attr = advance();
      expect(TK::Assign);
      uint32_t value = parseExpr();
      expectSemi();
      push(addNode(NodeKind::NatureAttr, attr, value));
    } else {
      error(DiagId::ParseExpectedToken, pos_)
          .arg("a nature attribute such as `units`, `access` or `abstol`")
          .arg(describe(pos_));
      advance();
      syncStatement();
    }
  }
  expect(TK::KwEndnature, kw);
  return addList(NodeKind::NatureDecl, name, m);
}

uint32_t Parser::parseDiscipline() {
  uint32_t kw = advance();
  requireLang(NodeKind::DisciplineDecl, kw, "a discipline declaration");
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEnddiscipline, TK::KwModule, TK::KwNature});
    eat(TK::KwEnddiscipline);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  eat(TK::Semi);
  size_t m = mark();
  while (!at(TK::KwEnddiscipline) && !at(TK::Eof) && !kItemStart.has(peek())) {
    TK k = peek();
    if ((k == TK::KwPotential || k == TK::KwFlow) && peek(1) == TK::Dot) {
      // An attribute override (LRM 3.6.2.5): `potential.abstol = 1u;`. A NatureAttr whose
      // main token is the attribute name; the token two before it says which nature.
      advance();
      advance();
      if (!(at(TK::Identifier) || at(TK::KwUnits) || at(TK::KwAccess) || at(TK::KwAbstol) || at(TK::KwDdtNature) ||
            at(TK::KwIdtNature))) {
        error(DiagId::ParseExpectedToken, pos_).arg("a nature attribute such as `abstol`").arg(describe(pos_));
        syncStatement();
        continue;
      }
      uint32_t attr = advance();
      expect(TK::Assign);
      uint32_t value = parseExpr();
      expectSemi();
      push(addNode(NodeKind::NatureAttr, attr, value));
    } else if (k == TK::Identifier && peek(1) == TK::Assign) {  // a user-defined attribute (LRM 3.6.2.7)
      uint32_t attr = advance();
      advance();
      uint32_t value = parseExpr();
      expectSemi();
      push(addNode(NodeKind::NatureAttr, attr, value));
    } else if (k == TK::KwPotential || k == TK::KwFlow || k == TK::KwDomain) {
      uint32_t item = advance();
      bool ok = k == TK::KwDomain ? (at(TK::KwContinuous) || at(TK::KwDiscrete)) : at(TK::Identifier);
      if (!ok) {
        error(DiagId::ParseExpectedToken, pos_)
            .arg(k == TK::KwDomain ? "`continuous` or `discrete`" : "a nature name")
            .arg(describe(pos_));
        syncStatement();
        continue;
      }
      uint32_t value = advance();
      expectSemi();
      push(addNode(NodeKind::DisciplineItem, item, value));
    } else {
      error(DiagId::ParseExpectedToken, pos_).arg("`potential`, `flow` or `domain`").arg(describe(pos_));
      advance();
      syncStatement();
    }
  }
  expect(TK::KwEnddiscipline, kw);
  return addList(NodeKind::DisciplineDecl, name, m);
}

// ---- modules ------------------------------------------------------------------------------------
// module name [#(parameter ...)] [(ports)] ; items endmodule       (IEEE 1364-2005 A.1.2)
uint32_t Parser::parseModule() {
  uint32_t kw = advance();  // module | macromodule | connectmodule
  if (!at(TK::Identifier)) {
    expect(TK::Identifier);
    skipUntil(TokenSet{TK::KwEndmodule, TK::KwNature, TK::KwDiscipline});
    eat(TK::KwEndmodule);
    return addNode(NodeKind::Error, kw);
  }
  uint32_t name = advance();
  size_t m = mark();
  if (at(TK::Hash)) {  // module_parameter_port_list
    uint32_t hash = advance();
    uint32_t open = pos_;
    expect(TK::LParen);
    size_t pm = mark();
    if (lang_ == Language::Verilog && at(TK::RParen))  // A.1.3: # ( parameter_declaration { , parameter_declaration } )
      error(DiagId::ParseExpectedToken, pos_)
          .arg("`parameter`")
          .arg(describe(pos_))
          .label("a module parameter port list declares at least one parameter (IEEE 1364-2005 A.1.3)");
    if (lang_ == Language::Verilog && at(TK::KwLocalparam))
      error(DiagId::ParseExpectedToken, pos_)
          .arg("`parameter`")
          .arg(describe(pos_))
          .label("a module parameter port list holds parameter declarations, not localparams (IEEE 1364-2005 A.1.3)");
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
    push(addList(NodeKind::ParamPortList, hash, pm));
  }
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

// list_of_ports | list_of_port_declarations, after the `(`. Pushes one node per port (or
// per ANSI declaration) and consumes the `)`.
void Parser::parsePortList(uint32_t open) {
  if (eat(TK::RParen)) return;
  bool decls = false, plain = false, mixed = false;
  for (;;) {
    uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
    if (at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout)) {
      if (plain && !mixed && lang_ == Language::Verilog) {
        mixed = true;
        error(DiagId::ParseExpectedToken, pos_)
            .arg("a port name")
            .arg(describe(pos_))
            .label("a port list is all port names or all port declarations, not both (IEEE 1364-2005 A.1.3)");
      }
      decls = true;
      push(sideAttributes(attrs, parsePortDecl(true)));
      if (!eat(TK::Comma)) break;
      continue;
    }
    plain = true;
    if (decls && !mixed && lang_ == Language::Verilog) {
      mixed = true;
      error(DiagId::ParseExpectedToken, pos_)
          .arg("`input`, `output` or `inout`")
          .arg(describe(pos_))
          .label("a port list is all port names or all port declarations, not both (IEEE 1364-2005 A.1.3)");
    }
    if (at(TK::Dot)) {  // .name([expression])
      advance();
      if (!at(TK::Identifier)) {
        expect(TK::Identifier);
        break;
      }
      uint32_t name = advance();
      uint32_t popen = pos_;
      expect(TK::LParen);
      uint32_t e = at(TK::RParen) ? 0 : parsePrimary();
      expect(TK::RParen, popen);
      push(addNode(NodeKind::NamedPort, name, e));
    } else if (at(TK::Comma) || at(TK::RParen)) {
      push(addNode(NodeKind::EmptyArg, pos_));  // a port position left blank: (a, , b)
    } else if (at(TK::Identifier) && (peek(1) == TK::Comma || peek(1) == TK::RParen)) {
      push(addNode(NodeKind::Ident, advance()));
    } else if (at(TK::Identifier) || at(TK::LBrace)) {
      push(parsePrimary());  // a port expression: a[3:0], {a, b}
    } else {
      expect(TK::Identifier);
      break;
    }
    if (!eat(TK::Comma)) break;
  }
  expect(TK::RParen, open);
}

uint32_t Parser::parseModuleItem() {
  uint32_t attrs = at(TK::AttrOpen) ? parseAttributes() : 0;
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
    case TK::KwInout: {
      uint32_t d = parsePortDecl(false);
      return d;
    }
    case TK::KwParameter:
    case TK::KwLocalparam: {
      uint32_t g = parseParamGroup(false);
      if (ast_.kind(NodeId(g)) != NodeKind::Error) expectSemi();
      return g;
    }
    case TK::KwSpecparam: {
      requireLang(NodeKind::SpecifyBlock, t, "a `specparam` declaration");
      uint32_t g = parseParamGroup(false);
      if (ast_.kind(NodeId(g)) != NodeKind::Error) expectSemi();
      return g;
    }
    case TK::KwReal:
    case TK::KwInteger:
    case TK::KwTime:
    case TK::KwRealtime:
    case TK::KwString:  // a string variable (LRM 3.3): analog only; its language is the keyword's
      return parseVarDecl();
    case TK::KwEvent: requireLang(NodeKind::EventDecl, t, "an `event` declaration"); return parseEventDecl();
    case TK::KwGenvar: return parseGenvarDecl();
    case TK::KwAliasparam: {  // aliasparam name = parameter;  (LRM 3.4.7)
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
    case TK::KwGround:  // ground [discipline] a, b;  (LRM 3.6.4): a NetDecl whose main token is `ground`
      return parseDisciplineNetDecl();
    case TK::KwBranch: return parseBranchDecl();
    case TK::KwAnalog: {
      advance();
      requireLang(NodeKind::AnalogBlock, t, "an `analog` block");
      if (at(TK::KwFunction)) return parseFunction(t);  // analog function (LRM 4.7.1)
      if (at(TK::KwInitial)) advance();  // `analog initial` (LRM 5.2.1): the token after the main token says so
      if (at(TK::Semi))                  // A.6.2: analog_statement, not analog_statement_or_null
        error(DiagId::ParseExpectedStatement, pos_)
            .arg(describe(pos_))
            .label("an `analog` construct needs a statement, not a null statement (LRM A.6.2)");
      return addNode(NodeKind::AnalogBlock, t, parseStatement());
    }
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
    case TK::Identifier: {
      // `mod #(...) inst (...)`, `mod inst (...)`, `mod inst [3:0] (...)` and `udp (...)` are
      // instances; `disc a, b;` declares nets with a discipline.
      TK next = peek(1);
      if (next == TK::Hash) return parseInstance();
      if (next == TK::Identifier) {
        TK after = peek(2);
        if (after == TK::LParen) return parseInstance();
        if (after == TK::LBracket && k_[behind(pos_ + 2)] == TK::LParen) return parseInstance();
      }
      if (next == TK::LParen) {
        // An instance without a name (a UDP), unless what follows the `)` shows a statement
        // that was written outside any block.
        TK after = k_[behind(pos_ + 1)];
        if (after != TK::Assign && after != TK::Contrib && after != TK::Le) return parseInstance();
      }
      if (next == TK::Assign || next == TK::Contrib || next == TK::LParen) {  // a statement outside any block
        error(DiagId::ParseExpectedModuleItem, t)
            .arg(describe(t))
            .label("a statement cannot appear directly in a module")
            .help("put it inside `analog begin ... end` (or an `always` / `initial` block for digital code)");
        advance();
        return errorNodeAndSync(t);
      }
      return parseDisciplineNetDecl();
    }
    default:
      if (languageReported_) {
        // already diagnosed as belonging to another language mode
      } else if (at(TK::KwCell) || at(TK::KwConfig) || at(TK::KwDesign) || at(TK::KwEndconfig) || at(TK::KwIncdir) ||
                 at(TK::KwInclude) || at(TK::KwInstance) || at(TK::KwLiblist) || at(TK::KwLibrary) || at(TK::KwUse)) {
        // A configuration keyword (IEEE 1364 13, LRM Annex B) is no module item, and as a
        // keyword it names no module to instantiate.
        error(DiagId::ParseExpectedModuleItem, t)
            .arg(describe(t))
            .label("a configuration keyword (Annex B): not a module item, and not a module name");
      } else if (isKeyword(peek()) && !kStmtStop.has(peek()))
        // Every module item of the three languages is handled above, so another keyword starts none.
        error(DiagId::ParseExpectedModuleItem, t)
            .arg(describe(t))
            .label("this keyword does not start a module item (A.1.4)");
      else
        error(DiagId::ParseExpectedModuleItem, t).arg(describe(t)).label("not the start of a module item");
      if (at(TK::KwEndmodule) || kItemStart.has(peek())) return addNode(NodeKind::Error, t);  // the module ends here
      if (kBlockClosers.has(peek())) {  // a stray `end`, `endcase`, ...: drop it alone, what follows may be fine
        advance();
        return addNode(NodeKind::Error, t);
      }
      advance();
      syncStatement();
      return addNode(NodeKind::Error, t);
  }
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
    bool rooted = analogLang() && at(TK::SystemIdentifier) && text(pos_) == "$root" && peek(1) == TK::Dot &&
                  peek(2) == TK::Identifier;
    if (!rooted && !at(TK::Identifier)) {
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
    // A nodeset (LRM 3.6.3.2): `electrical n = 1.5;`, `electrical [0:2] b = '{1, , 0};`:
    // a Declarator whose child is the value.
    if (analogLang() && at(TK::Assign) && ast_.kind(NodeId(name)) == NodeKind::Ident) {
      advance();
      size_t dm = mark();
      push(parseExpr());
      name = addList(NodeKind::Declarator, nameTok, dm);
    } else if (analogLang() && at(TK::Assign)) {  // inst.net = value
      advance();
      size_t dm = mark();
      push(name);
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

// ---- parallel parsing -------------------------------------------------------------------------
//
// The top level of a source is a list of items, and at the start of an item the parser
// has no memory of the ones before it (if they had no errors). So the token stream is cut
// between modules, every part is parsed into a tree of its own, and the trees are put
// behind one another: the node ids and list positions of a part move by what the parts
// before it hold, which is exactly what they would have been in one parse.
//
// A part that reports anything, or does not end where the next one starts, makes the
// result worthless: then the whole stream is parsed again in one go. The tree and the
// diagnostics are therefore the same for any number of threads and parts.
namespace {
struct ParsePart {
  uint32_t begin = 0, end = 0;
  Ast ast;
  std::vector<uint32_t> items;
  bool ok = false;
  uint32_t firstNode = 0, firstExtra = 0;  // where the part's own nodes and lists go
};

// How the two operand columns of a node move with its part: 0xFFFFFFFF where the column
// is a node id, or an index into `extra`.
struct Relocation {
  uint32_t lhsNode, rhsNode, lhsExtra, rhsExtra;
};
constexpr auto kRelocation = [] {
  std::array<Relocation, kNumNodeKinds> t{};
  auto node = [](Slot s) {
    return s == Slot::N ? ~0u : 0u;
  };
  auto extra = [](Slot s) {
    return s == Slot::P || s == Slot::RB || s == Slot::RE ? ~0u : 0u;
  };
  for (size_t i = 0; i < kNumNodeKinds; ++i)
    t[i] = {node(kNodeInfo[i].lhs), node(kNodeInfo[i].rhs), extra(kNodeInfo[i].lhs), extra(kNodeInfo[i].rhs)};
  return t;
}();
// A node id of the part: 0 stays "none".
uint32_t moved(uint32_t node, uint32_t by) {
  return node + (by & (0u - static_cast<uint32_t>(node != 0)));
}

void place(const ParsePart& p, Ast& out) {
  const uint32_t n = p.ast.size() - 1;  // without the part's Root
  const uint32_t byNode = p.firstNode - 1, byExtra = p.firstExtra;
  std::memcpy(out.nodes.col<Ast::Kind>() + p.firstNode, p.ast.nodes.col<Ast::Kind>() + 1, n * sizeof(NodeKind));
  std::memcpy(out.nodes.col<Ast::MainToken>() + p.firstNode, p.ast.nodes.col<Ast::MainToken>() + 1,
              n * sizeof(uint32_t));
  const NodeKind* kind = p.ast.nodes.col<Ast::Kind>() + 1;
  const uint32_t *lhs = p.ast.nodes.col<Ast::Lhs>() + 1, *rhs = p.ast.nodes.col<Ast::Rhs>() + 1;
  uint32_t *toLhs = out.nodes.col<Ast::Lhs>() + p.firstNode, *toRhs = out.nodes.col<Ast::Rhs>() + p.firstNode;
  for (uint32_t i = 0; i < n; ++i) {
    const Relocation& r = kRelocation[idx(kind[i])];
    toLhs[i] = moved(lhs[i], byNode & r.lhsNode) + (byExtra & r.lhsExtra);
    toRhs[i] = moved(rhs[i], byNode & r.rhsNode) + (byExtra & r.rhsExtra);
  }
  uint32_t* extra = out.extra.data() + p.firstExtra;
  for (size_t i = 0; i < p.ast.extra.size(); ++i) extra[i] = moved(p.ast.extra[i], byNode);
}

// Cuts [0, n) at `module` keywords that follow an `endmodule`, into parts of at least
// `target` tokens.
std::vector<ParsePart> cut(const TokenStream& ts, uint32_t target) {
  const TokenKind* k = ts.toks.col<TokenStream::Kind>();
  const uint32_t n = ts.size();
  std::vector<ParsePart> parts;
  uint32_t begin = 0;
  while (begin < n) {
    uint32_t at = n;
    if (n - begin > target + target / 2)
      for (const TokenKind *p = k + begin + target, *last = k + n - 1;;) {
        p = static_cast<const TokenKind*>(
            std::memchr(p, static_cast<int>(TokenKind::KwEndmodule), static_cast<size_t>(last - p)));
        if (p == nullptr) break;
        ++p;
        if (*p == TokenKind::KwModule) {
          at = static_cast<uint32_t>(p - k);
          break;
        }
      }
    ParsePart part;
    part.begin = begin;
    part.end = at;
    parts.push_back(std::move(part));
    begin = at;
  }
  return parts;
}

bool parseInParts(const TokenStream& ts, const SourceManager& sm, Language language, ThreadPool& threads, Ast& out) {
  constexpr uint32_t kMinPart = 4096;  // tokens: some 100 us of work
  if (ts.size() < 2 * kMinPart) return false;
  std::vector<ParsePart> parts = cut(ts, std::max(kMinPart, ts.size() / (threads.size() * 4)));
  if (parts.size() < 2) return false;
  threads.parallelFor(
      parts.size(),
      [&](size_t i) {
        DiagSink sink;
        ParsePart& p = parts[i];
        p.ok = Parser(ts, sm, language, sink, p.ast).runPart(p.begin, p.end, p.items) && sink.all().empty();
      },
      1);
  uint32_t nodes = 1, extra = 0;
  size_t items = 0;
  for (ParsePart& p : parts) {
    if (!p.ok) return false;
    p.firstNode = nodes;
    p.firstExtra = extra;
    nodes += p.ast.size() - 1;
    extra += static_cast<uint32_t>(p.ast.extra.size());
    items += p.items.size();
  }
  out.nodes.clear();
  out.sideAttributes.clear();
  out.nodes.grow(nodes);
  out.extra.resize(extra + items);
  threads.parallelFor(parts.size(), [&](size_t i) { place(parts[i], out); }, 1);
  uint32_t at = extra;
  for (const ParsePart& p : parts) {
    for (uint32_t item : p.items) out.extra[at++] = moved(item, p.firstNode - 1);
    for (auto [node, attrs] : p.ast.sideAttributes)
      out.sideAttributes.emplace_back(moved(node, p.firstNode - 1), moved(attrs, p.firstNode - 1));
  }
  out.nodes.at<Ast::Kind>(0) = NodeKind::Root;
  out.nodes.at<Ast::MainToken>(0) = 0;
  out.nodes.at<Ast::Lhs>(0) = extra;
  out.nodes.at<Ast::Rhs>(0) = at;
  return true;
}
}  // namespace

bool Parser::runPart(uint32_t begin, uint32_t end, std::vector<uint32_t>& items) {
  runItems(begin, end);
  items = std::move(scratch_);
  return pos_ == end || (end == n_ && at(TK::Eof));
}

// `real cos;`: the analog operators and the math functions are reserved (LRM Annex B), but
// they are identifiers to the parser, and sema refuses such a declaration (VA0635). Sema does
// not run after a syntax error, so the variables it would refuse are reported here: a source
// with several reserved names gets all of its errors in one run.
static void reservedVariables(const TokenStream& ts, const SourceManager& sm, DiagSink& diags, const Ast& ast) {
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::VarDecl) continue;
    for (uint32_t c : ast.list(NodeId(i))) {
      if (ast.kind(NodeId(c)) != NodeKind::Ident && ast.kind(NodeId(c)) != NodeKind::Declarator) continue;
      uint32_t tok = ast.mainToken(NodeId(c));
      std::string_view name = tokenText(ts, sm, tok);
      if (ts.kind(tok) != TK::Identifier || name.starts_with('\\') ||
          (!TokenValues::nameInfo(name).reserved && name != "net_resolution"))
        continue;
      int keywordSet = 1;  // the Verilog-AMS words are names in a `begin_keywords region of an IEEE 1364 set (LRM 10.6)
      for (const TokenStream::Mark& mk : ts.marks)
        if (mk.kind == TokenStream::Mark::KeywordSet && mk.token <= tok) keywordSet = mk.a;
      if (inKeywordSet(name, TokenValues::nameInfo(name).reserved, keywordSet))
        diags.report(DiagId::SemaReservedName, DiagSpan::token(tok)).arg(name).label("a reserved word");
    }
  }
}

void parse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out,
           ThreadPool* threads) {
  // The parser reads the token at its cursor without a bound check: the cursor starts inside the
  // stream and advance() stops at an Eof, so all it needs is that the stream ends with one.
  check(ts.size() != 0 && ts.kind(ts.size() - 1) == TK::Eof, "parse: the token stream does not end with Eof");
  const uint32_t before = diags.errorCount();
  if (threads == nullptr || !parseInParts(ts, sm, language, *threads, out)) Parser(ts, sm, language, diags, out).run();
  if (language != Language::Verilog && diags.errorCount() != before) reservedVariables(ts, sm, diags, out);
  out.noteKinds();
}

}  // namespace vams
