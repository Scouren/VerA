// The parser class. One hand-written recursive-descent parser serves Verilog, Verilog-A
// and Verilog-AMS; a construct that only some of them have checks the language mask of
// its node kind with requireLang() where it starts (VA0207).
//
// The productions are split by area:
//   parser.cpp        the cursor, error recovery, the compilation unit, natures and disciplines
//   parser_module.cpp module header, ports, the module items (parseModuleItemNoAttrs), branches,
//                     nets with a discipline
//   parser_decl.cpp   declarations: ports, nets, variables, parameters, functions and tasks,
//                     ranges, strengths, delays, attributes
//   parser_inst.cpp   instances, gates, continuous assignments, generate, defparam,
//                     UDPs, specify blocks, configurations
//   parser_stmt.cpp   statements and timing controls
//   parser_expr.cpp   expressions
//   parse.cpp         parse(): runs parsers, in parts when that pays
// This header is private to src/parser/. It holds the token cursor, tree building and
// error recovery, which every production uses.
#pragma once
#include <string>
#include <vector>

#include "vams/parser/parser.h"

namespace vams {

class Parser {
 public:
  using TK = TokenKind;
  // Bounds parser recursion *and* tree depth (operator chains count), so that every later
  // recursive walk over the tree is stack-safe.
  // The LRM states no nesting depth; every stage recurses on it, so the limit follows the
  // stack of the thread that parses: 16000 levels on a stack of 256 MiB or more (vamsc
  // runs on 512 MiB, tools/vamsc/main.cpp), else 1000.
  static uint32_t maxDepth();

  Parser(const TokenStream& ts, const SourceManager& sm, Language lang, DiagSink& diags, Ast& ast)
      : ts_(ts), sm_(sm), lang_(lang), diags_(diags), ast_(ast), k_(ts.toks.col<TokenStream::Kind>()), n_(ts.size()) {}

  void run();
  // Parses the items that start in [begin, end) and moves their nodes to `items`. False if
  // the last one does not end at `end`.
  bool runPart(uint32_t begin, uint32_t end, std::vector<uint32_t>& items);

 private:
  void runItems(uint32_t begin, uint32_t end);
  // ---- token cursor -------------------------------------------------------------------
  // The last token is an Eof (checked by parse()), and no function below moves the cursor past one.
  TK peek() const { return k_[pos_]; }
  TK peek(uint32_t ahead) const { return pos_ + ahead < n_ ? k_[pos_ + ahead] : TK::Eof; }
  bool at(TK k) const { return k_[pos_] == k; }
  uint32_t advance() {
    uint32_t t = pos_;
    if (k_[pos_] != TK::Eof) ++pos_;
    return t;
  }
  bool eat(TK k) {
    if (!at(k)) return false;
    if (k != TK::Eof) ++pos_;
    return true;
  }
  bool atDirection() const { return at(TK::KwInput) || at(TK::KwOutput) || at(TK::KwInout); }
  bool atRootName() const {  // `$root.top.x` (Verilog-AMS 6.7, A.9.3): a name from the root
    return analogLang() && at(TK::SystemIdentifier) && peek(1) == TK::Dot && peek(2) == TK::Identifier &&
           text(pos_) == "$root";
  }
  void skipUntil(const TokenSet& stop) {
    while (!at(TK::Eof) && !stop.has(peek())) advance();
  }
  char firstChar(uint32_t tok) const { return *sm_.ptr(ts_.loc(tok)); }
  std::string_view text(uint32_t tok) const { return tokenText(ts_, sm_, tok); }
  // Skip to `closer`, or to the end of the module or the start of another item if that comes first.
  void skipItem(TK closer);
  // Skip the rest of a broken statement: through the next `;`, or up to a block closer.
  void syncStatement();
  // After a syntax error inside `for ( ... )`: resume behind the `)` that closes the header, if there is one.
  void skipForHeader();
  // Index of the token after the bracket ((), [], {} or (* *)) opened at `open` and closed before
  // the next `;`; else that of the final Eof.
  uint32_t behind(uint32_t open) const;
  // The first token after the attribute instances at the cursor, if there are any.
  TK peekPastAttributes() const {
    uint32_t i = pos_;
    while (k_[i] == TK::AttrOpen) i = behind(i);
    return k_[i];
  }

  // ---- tree building --------------------------------------------------------------------
  uint32_t addNode(NodeKind k, uint32_t mainTok, uint32_t lhs = 0, uint32_t rhs = 0) {
    return ast_.nodes.push(k, mainTok, lhs, rhs);
  }
  size_t mark() const { return scratch_.size(); }
  void push(uint32_t node) { scratch_.push_back(node); }
  std::pair<uint32_t, uint32_t> commit(size_t m) {  // moves scratch_[m..] into ast.extra
    uint32_t b = static_cast<uint32_t>(ast_.extra.size());
    ast_.extra.insert(ast_.extra.end(), scratch_.begin() + static_cast<std::ptrdiff_t>(m), scratch_.end());
    scratch_.erase(scratch_.begin() + static_cast<std::ptrdiff_t>(m), scratch_.end());
    return {b, static_cast<uint32_t>(ast_.extra.size())};
  }
  uint32_t addList(NodeKind k, uint32_t mainTok, size_t m) {
    auto r = commit(m);
    return addNode(k, mainTok, r.first, r.second);
  }
  uint32_t addPair(uint32_t a, uint32_t b) {
    uint32_t i = static_cast<uint32_t>(ast_.extra.size());
    ast_.extra.push_back(a);
    ast_.extra.push_back(b);
    return i;
  }
  uint32_t emptyBlock(uint32_t tok) { return addList(NodeKind::Block, tok, mark()); }
  uint32_t modifier() { return addNode(NodeKind::Modifier, advance()); }  // the current keyword as a qualifier node

  // ---- diagnostics ------------------------------------------------------------------------
  std::string describe(uint32_t tok) const;
  static std::string describeKind(TK k) {
    const TokenInfo& ti = info(k);
    return ti.spelling.empty() ? "an " + std::string(ti.description) : "`" + std::string(ti.spelling) + "`";
  }
  // One error for one mistake: where a token is reported already, by the parser or (an Invalid
  // one) by the lexer, nothing more is said about it. (Not so the end of the file: every block
  // that is still open is reported there.)
  bool reported(uint32_t tok) const {
    return muted_ || k_[tok] == TK::Invalid || (errorTok_ == tok && k_[tok] != TK::Eof);
  }
  DiagSink::Builder error(DiagId id, uint32_t tok) {
    DiagSink& sink = reported(tok) ? mutedSink_ : diags_;
    errorTok_ = tok;
    return sink.report(id, DiagSpan::token(tok));
  }
  DiagSink::Builder warn(DiagId id, uint32_t tok) {
    return (muted_ ? mutedSink_ : diags_).report(id, DiagSpan::token(tok));
  }
  // "expected <what>, found <the current token>" (VA0201).
  void expected(const char* what) { error(DiagId::ParseExpectedToken, pos_).arg(what).arg(describe(pos_)); }
  // Consumes `k` or reports. A missing `;` is reported just after the previous token
  // (where it belongs), with a fix-it; `opener` adds a "to match this" label.
  bool expect(TK k, uint32_t opener = kNone32) { return eat(k) || missing(k, opener); }
  bool missing(TK k, uint32_t opener);  // the report; false
  // `;` at the end of a declaration or statement. If it is missing and the next token
  // starts a new line, the `;` was simply forgotten: carry on from that token so the next
  // line is still checked. Otherwise skip the rest of the broken statement.
  void expectSemi();
  // The construct `nk` starts at `tok`: check that the active language has it.
  void requireLang(NodeKind nk, uint32_t tok, const char* what);
  // An identifier that is a keyword in another language mode gets a targeted error.
  bool otherLanguageKeyword(uint32_t tok);
  bool enter(uint32_t tok) { return ++depth_ <= depthLimit_ ? true : tooDeep(tok); }  // recursion guard
  bool tooDeep(uint32_t tok);
  void leave() { --depth_; }
  bool analogLang() const { return lang_ != Language::Verilog; }

  // ---- shared pieces ------------------------------------------------------------------------
  uint32_t identNode();
  // The name after the keyword `kw` is missing: skips the item, which `closer` ends.
  uint32_t nameless(uint32_t kw, TK closer);
  uint32_t errorNodeAndSync(uint32_t tok) {
    syncStatement();
    return addNode(NodeKind::Error, tok);
  }

  // ---- parser.cpp ----------------------------------------------------------------------------
  uint32_t parseNature();
  void parseNatureAttr(const char* what);
  uint32_t parseDiscipline();
  void parseDisciplineItem();

  // ---- parser_module.cpp -----------------------------------------------------------------------
  uint32_t parseModule();
  uint32_t parseParamPortList();  // at `#`
  void parsePortList(uint32_t open);
  uint32_t parsePort();
  uint32_t parseModuleItem();  // EXTEND(syntax): a new module-level construct gets a `case` there
  uint32_t parseModuleItemNoAttrs();
  uint32_t parseAliasParam();
  uint32_t parseAnalog();
  uint32_t parseNamedItem();
  uint32_t notAModuleItem();
  uint32_t parseBranchDecl();
  uint32_t parseDisciplineNetDecl();

  // ---- parser_decl.cpp ----------------------------------------------------------------------
  uint32_t parseAttributes() { return at(TK::AttrOpen) ? attributeInstances() : 0; }
  uint32_t attributeInstances();  // at `(*`
  uint32_t withAttributes(uint32_t attrs, uint32_t node) {
    return attrs ? addNode(NodeKind::Attributed, ast_.nodes.at<Ast::MainToken>(attrs), attrs, node) : node;
  }
  uint32_t sideAttributes(uint32_t attrs, uint32_t node) {  // ... kept beside the tree (Ast::sideAttributes)
    if (attrs && node) ast_.sideAttributes.emplace_back(node, attrs);
    return node;
  }
  uint32_t parseRange();  // [msb : lsb]
  // name [dimensions] [= value] {, ...}: pushes one Ident or Declarator per name. Returns
  // false after a syntax error (already reported).
  bool parseDeclarators(bool allowInit);
  uint32_t parseStrength();               // at `(`; the caller has checked isStrengthAhead()
  bool isStrengthAhead() const;           // `(` followed by a strength keyword
  uint32_t parseDelay();                  // at `#`: #value | #(v [, v [, v]])
  uint32_t parseDelayValue();             // number | identifier | ( mintypmax )
  uint32_t parsePortDecl(bool inHeader);  // input|output|inout ...
  uint32_t parseNetOrRegDecl();           // wire, tri, ..., trireg, reg
  uint32_t parseVarDecl();                // integer, real, time, realtime
  uint32_t parseEventDecl();
  uint32_t parseGenvarDecl();
  uint32_t parseParamDecl();                  // ... ;
  uint32_t parseParamGroup(bool inPortList);  // parameter | localparam | specparam
  uint32_t parseParamAssignment(bool specparam);
  uint32_t parseFunction(uint32_t analogTok = kNone32);
  bool parseRoutineHead(uint32_t kw, TK end, const char* directions, size_t m, uint32_t& name);
  uint32_t parseTask();
  static bool startsBlockItemDecl(TK k);  // a declaration that may open a block, a function or a task
  bool atBlockItemDecl() const { return startsBlockItemDecl(peekPastAttributes()); }
  uint32_t parseBlockItemDecl();

  // ---- parser_inst.cpp ----------------------------------------------------------------------
  uint32_t parseInstance();      // module or UDP instance(s)
  uint32_t parseParamset();      // Verilog-AMS paramset ... endparamset (LRM 6.4)
  uint32_t parseConnectRules();  // Verilog-AMS connectrules ... endconnectrules (LRM 7.7): src/mixed/parse_connect.cpp
  uint32_t parseConnectItem();
  uint32_t parseConnectResolution(size_t m);
  uint32_t parseConnectInsertion(uint32_t item, size_t m);
  bool parseConnectPorts();
  uint32_t parseInstanceBody(bool nameOptional);
  uint32_t parseParamAssigns();  // at `#`
  uint32_t parseGateInst();
  uint32_t parseContinuousAssign();
  uint32_t parseDefparam();
  uint32_t parseGenerateRegion();
  uint32_t parseGenerateBlock();  // an item, begin ... end, or `;`
  uint32_t parseGenFor();
  uint32_t parseGenIf();
  uint32_t parseGenCase();
  uint32_t parsePrimitive();
  uint32_t parseSpecify();
  uint32_t parseSpecifyItem();
  uint32_t parsePathDecl();
  uint32_t parsePathTerms(TK stop1, TK stop2);
  uint32_t parseSpecifyTerminal();
  uint32_t parseTimingCheck();
  uint32_t parseConfig();

  // ---- parser_stmt.cpp ----------------------------------------------------------------------
  uint32_t parseStatement();  // EXTEND(syntax): a new statement gets a `case` there
  uint32_t parseStatementNoAttrs();
  uint32_t parseNamedStatement();
  uint32_t parseJump();
  uint32_t notAStatement();
  uint32_t parseLoopBody();
  uint32_t parseBlock(bool parallel);
  uint32_t parseCaseItems(NodeKind kind, uint32_t kw, uint32_t (Parser::*body)(), const char* none);
  uint32_t parseCase();
  bool parseForHeader();
  uint32_t parseFor();
  uint32_t parseEventControl();        // at `@`
  uint32_t parseAssignOrCall();        // a statement that starts with a name or `{`
  uint32_t parseAssignRhs();           // [delay or event control] expression
  uint32_t parseVariableAssignment();  // lvalue = expression  (for, generate for, assign, force)

  // ---- parser_expr.cpp ----------------------------------------------------------------------
  uint32_t parseExpr();
  uint32_t parseBinary(uint8_t minPrec);
  uint32_t parseBinaryFrom(uint32_t lhs, uint8_t minPrec);
  uint32_t parseTernary(uint32_t cond);  // at `?`
  uint32_t parseUnary() { return kPrefixOps[idx(peek())] ? parsePrefixed() : parsePrimary(); }
  uint32_t parsePrefixed();  // a unary operator and its operand
  uint32_t parsePrimary();
  [[gnu::cold]] uint32_t noExpression();  // the report, and an Error node
  uint32_t parsePostfix(uint32_t base);   // selects, members and calls after a name, if there are any
  uint32_t parseSelects(uint32_t base);
  uint32_t parseNumber();
  uint32_t baseWithoutDigits(uint32_t tok);
  void badSize(uint32_t tok);
  void checkNoScaleFactor(uint32_t tok);
  uint32_t parseConcat();
  uint32_t parseAssignPattern();      // '{a, b} or '{n{a, b}}
  uint32_t parseMinTypMax();          // expr [: expr : expr]
  uint32_t parseCondition();          // ( expr ), after `if`, `while`, `case`, ...
  uint32_t parseLvalue();             // a name with selects, or a concatenation of lvalues
  void parseCallArgs(uint32_t open);  // pushes the arguments; consumes the `)`

  const TokenStream& ts_;
  const SourceManager& sm_;
  Language lang_;
  DiagSink& diags_;
  Ast& ast_;
  const TK* k_;
  uint32_t n_;
  uint32_t pos_ = 0;
  uint32_t depth_ = 0;
  uint32_t depthLimit_ = maxDepth();  // read once: maxDepth() is a thread_local with a guard
  uint32_t attrDepth_ = 0;            // inside an attribute value (3.8: attribute instances do not nest)
  uint32_t errorTok_ = kNone32;       // the token of the last error
  bool muted_ = false;
  bool inDefparamTarget_ = false;  // `defparam u.$xposition = ...` (LRM 6.3.6): a system parameter after the last dot
  bool languageReported_ = false;  // the current module item already got a VA0207
  bool inValueRange_ = false;      // `from`, `exclude`: `inf` is an expression there only (A.2.5)
  bool inParamset_ = false;        // a paramset statement: `.name` reads the module's output variable (LRM 6.4.1)
  bool inTimingCheck_ = false;     // `&&&` separates a timing-check event from its condition
  DiagSink mutedSink_;
  std::vector<uint32_t> scratch_;  // child lists under construction (one buffer for the whole parse)
};

// Synchronisation sets, built at compile time.
namespace parser_sets {
using TK = TokenKind;
// What can continue a name: anything else ends it (Parser::parseSelects).
inline constexpr TokenSet kPostfixStart{TK::Dot, TK::LBracket, TK::LParen, TK::AttrOpen};
inline constexpr TokenSet kItemStart{TK::KwModule,    TK::KwMacromodule, TK::KwNature,   TK::KwDiscipline,
                                     TK::KwPrimitive, TK::KwConfig,      TK::KwParamset, TK::KwConnectmodule};
// The attributes of a nature that are keywords (LRM 3.6.1).
inline constexpr TokenSet kNatureAttrKw{TK::KwUnits, TK::KwAccess, TK::KwAbstol, TK::KwDdtNature, TK::KwIdtNature};
inline constexpr TokenSet kModuleItemStart{
    TK::KwEndmodule, TK::KwModule,    TK::KwMacromodule, TK::KwNature,   TK::KwDiscipline,  TK::KwPrimitive,
    TK::KwConfig,    TK::KwInput,     TK::KwOutput,      TK::KwInout,    TK::KwParameter,   TK::KwLocalparam,
    TK::KwReal,      TK::KwInteger,   TK::KwWire,        TK::KwReg,      TK::KwBranch,      TK::KwAnalog,
    TK::KwAssign,    TK::KwAlways,    TK::KwInitial,     TK::KwTime,     TK::KwRealtime,    TK::KwEvent,
    TK::KwGenvar,    TK::KwFunction,  TK::KwTask,        TK::KwGenerate, TK::KwEndgenerate, TK::KwDefparam,
    TK::KwSpecify,   TK::KwSpecparam, TK::KwTri,         TK::KwSupply0,  TK::KwSupply1};
inline constexpr TokenSet kStmtStop{
    TK::KwEnd,        TK::KwEndmodule,    TK::KwElse,     TK::KwModule,      TK::KwMacromodule, TK::KwNature,
    TK::KwDiscipline, TK::KwJoin,         TK::KwEndcase,  TK::KwEndfunction, TK::KwEndtask,     TK::KwEndgenerate,
    TK::KwEndspecify, TK::KwEndprimitive, TK::KwEndtable, TK::KwEndconfig,   TK::KwPrimitive,   TK::KwConfig};
// Tokens a failed statement must leave for its caller (they end the enclosing construct): all of
// those but `else`.
inline constexpr TokenSet kBlockClosers = kStmtStop.without(TK::KwElse);
// Drive and charge strengths (IEEE 1364-2005 A.2.2.2).
inline constexpr TokenSet kStrengthKw{TK::KwSupply0, TK::KwSupply1, TK::KwStrong0, TK::KwStrong1, TK::KwPull0,
                                      TK::KwPull1,   TK::KwWeak0,   TK::KwWeak1,   TK::KwHighz0,  TK::KwHighz1,
                                      TK::KwSmall,   TK::KwMedium,  TK::KwLarge};
// Net types (A.2.2.1) and the variable type `reg`: the keywords a WireDecl starts with.
inline constexpr TokenSet kNetTypeKw{TK::KwWire,   TK::KwTri,  TK::KwTri0, TK::KwTri1,    TK::KwTriand,  TK::KwTrior,
                                     TK::KwTrireg, TK::KwWand, TK::KwWor,  TK::KwSupply0, TK::KwSupply1, TK::KwUwire};
// Gate and switch primitives (A.3.4).
inline constexpr TokenSet kGateKw{
    TK::KwAnd,     TK::KwNand,     TK::KwOr,       TK::KwNor,    TK::KwXor,     TK::KwXnor,  TK::KwBuf,
    TK::KwNot,     TK::KwBufif0,   TK::KwBufif1,   TK::KwNotif0, TK::KwNotif1,  TK::KwNmos,  TK::KwPmos,
    TK::KwRnmos,   TK::KwRpmos,    TK::KwCmos,     TK::KwRcmos,  TK::KwTran,    TK::KwRtran, TK::KwTranif0,
    TK::KwTranif1, TK::KwRtranif0, TK::KwRtranif1, TK::KwPullup, TK::KwPulldown};
}  // namespace parser_sets

// Most names stand alone.
inline uint32_t Parser::parsePostfix(uint32_t base) {
  return parser_sets::kPostfixStart.has(peek()) ? parseSelects(base) : base;
}

}  // namespace vams
