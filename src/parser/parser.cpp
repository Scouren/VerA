#include "vams/parser/parser.h"

namespace vams {
namespace {

using TK = TokenKind;
// Bounds parser recursion *and* tree depth (operator chains count), so that every later
// recursive walk over the tree is stack-safe.
constexpr uint32_t kMaxDepth = 1000;

// Synchronisation sets, built at compile time.
constexpr TokenSet kItemStart{TK::KwModule, TK::KwNature, TK::KwDiscipline};
constexpr TokenSet kModuleItemStart{TK::KwEndmodule, TK::KwModule, TK::KwNature, TK::KwDiscipline, TK::KwInput, TK::KwOutput,
                                    TK::KwInout, TK::KwParameter, TK::KwLocalparam, TK::KwReal, TK::KwInteger, TK::KwWire,
                                    TK::KwReg, TK::KwBranch, TK::KwAnalog, TK::KwAssign, TK::KwAlways, TK::KwInitial};
constexpr TokenSet kStmtStop{TK::KwEnd, TK::KwEndmodule, TK::KwElse, TK::KwModule, TK::KwNature, TK::KwDiscipline};
// Tokens a failed statement must leave for its caller (they end the enclosing construct).
constexpr TokenSet kBlockClosers{TK::KwEnd, TK::KwEndmodule, TK::KwModule, TK::KwNature, TK::KwDiscipline};

class Parser {
 public:
  Parser(const TokenStream& ts, const SourceManager& sm, Language lang, DiagSink& diags, Ast& ast)
      : ts_(ts), sm_(sm), lang_(lang), diags_(diags), ast_(ast), k_(ts.toks.col<TokenStream::Kind>()), n_(ts.size()) {}

  void run() {
    ast_.nodes.clear();
    ast_.extra.clear();
    ast_.nodes.reserve(n_ / 2 + 8);   // empirically about one node per two tokens
    ast_.nodes.push(NodeKind::Root, 0u, 0u, 0u);
    if (n_ == 0) return;
    size_t m = mark();
    while (!at(TK::Eof)) {
      switch (peek()) {
        case TK::KwNature: push(parseNature()); break;
        case TK::KwDiscipline: push(parseDiscipline()); break;
        case TK::KwModule: push(parseModule()); break;
        default: {
          uint32_t t = pos_;
          if (!otherLanguageKeyword(t)) error(DiagId::ParseExpectedItem, t).arg(describe(t)).label("not the start of a declaration");
          advance();
          push(addNode(NodeKind::Error, t));
          skipUntil(kItemStart);
        }
      }
    }
    auto r = commit(m);
    ast_.nodes.at<Ast::Lhs>(0) = r.first;
    ast_.nodes.at<Ast::Rhs>(0) = r.second;
  }

 private:
  // ---- token cursor -------------------------------------------------------------------
  TK peek(uint32_t ahead = 0) const { return pos_ + ahead < n_ ? k_[pos_ + ahead] : TK::Eof; }
  bool at(TK k) const { return k_[pos_] == k; }
  uint32_t advance() {
    uint32_t t = pos_;
    if (k_[pos_] != TK::Eof) ++pos_;
    return t;
  }
  bool eat(TK k) {
    if (!at(k)) return false;
    advance();
    return true;
  }
  void skipUntil(const TokenSet& stop) {
    while (!at(TK::Eof) && !stop.has(peek())) advance();
  }
  // Skip the rest of a broken statement: through the next `;`, or up to a block closer.
  void syncStatement() {
    while (!at(TK::Eof) && !kStmtStop.has(peek())) {
      if (advance(), k_[pos_ - 1] == TK::Semi) return;
    }
  }

  // ---- tree building --------------------------------------------------------------------
  uint32_t addNode(NodeKind k, uint32_t mainTok, uint32_t lhs = 0, uint32_t rhs = 0) { return ast_.nodes.push(k, mainTok, lhs, rhs); }
  size_t mark() const { return scratch_.size(); }
  void push(uint32_t node) { scratch_.push_back(node); }
  std::pair<uint32_t, uint32_t> commit(size_t m) {   // moves scratch_[m..] into ast.extra
    uint32_t b = static_cast<uint32_t>(ast_.extra.size());
    ast_.extra.insert(ast_.extra.end(), scratch_.begin() + static_cast<std::ptrdiff_t>(m), scratch_.end());
    scratch_.resize(m);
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

  // ---- diagnostics ------------------------------------------------------------------------
  std::string describe(uint32_t tok) const {
    TK k = k_[tok];
    std::string text(tokenText(ts_, sm_, tok));
    switch (k) {
      case TK::Eof: return "end of file";
      case TK::Invalid: return "an invalid token";
      case TK::Identifier: return "identifier `" + text + "`";
      case TK::IntLiteral:
      case TK::RealLiteral: return "number `" + text + "`";
      case TK::StringLiteral: return "string " + text;
      case TK::SystemIdentifier: return "system identifier `" + text + "`";
      default: return (isKeyword(k) ? "keyword `" : "`") + text + "`";
    }
  }
  static std::string describeKind(TK k) {
    const TokenInfo& ti = info(k);
    return ti.spelling.empty() ? "an " + std::string(ti.description) : "`" + std::string(ti.spelling) + "`";
  }
  DiagSink::Builder error(DiagId id, uint32_t tok) { return (muted_ ? mutedSink_ : diags_).report(id, DiagSpan::token(tok)); }

  // Consumes `k` or reports. A missing `;` is reported just after the previous token
  // (where it belongs), with a fix-it; `opener` adds a "to match this" label.
  bool expect(TK k, uint32_t opener = kNone32) {
    if (eat(k)) return true;
    bool afterPrev = (k == TK::Semi || k == TK::RParen || k == TK::RBracket) && pos_ > 0;
    DiagSpan where = afterPrev ? DiagSpan::afterToken(pos_ - 1) : DiagSpan::token(pos_);
    auto b = (muted_ ? mutedSink_ : diags_).report(DiagId::ParseExpectedToken, where);
    b.arg(describeKind(k)).arg(describe(pos_)).label("expected " + describeKind(k) + " here");
    if (opener != kNone32) b.secondary(DiagSpan::token(opener), "to match this " + describe(opener));
    if (afterPrev) b.fixit(where, std::string(info(k).spelling));
    return false;
  }
  // `;` at the end of a declaration or statement. If it is missing and the next token
  // starts a new line, the `;` was simply forgotten: carry on from that token so the next
  // line is still checked. Otherwise skip the rest of the broken statement.
  void expectSemi() {
    if (expect(TK::Semi)) return;
    bool newLine = pos_ == 0 || sm_.fileOf(ts_.loc(pos_ - 1)) != sm_.fileOf(ts_.loc(pos_)) ||
                   sm_.lineCol(ts_.loc(pos_ - 1)).line != sm_.lineCol(ts_.loc(pos_)).line;
    if (!newLine) syncStatement();
  }
  // The construct `nk` starts at `tok`: check that the active language has it.
  void requireLang(NodeKind nk, uint32_t tok, const char* what) {
    uint8_t langs = info(nk).langs;
    if ((langs & langBit(lang_)) || languageReported_) return;
    std::string where;
    for (size_t i = 0; i < static_cast<size_t>(Language::Count_); ++i)
      if (langs & langBit(static_cast<Language>(i))) where += (where.empty() ? "`-x " : " or `-x ") + std::string(kLanguages[i].cliName) + "`";
    error(DiagId::ParseNotInLanguage, tok)
        .arg(what)
        .arg(displayName(lang_))
        .label(std::string("this file is being compiled as ") + displayName(lang_))
        .help("compile with " + where + ", or give the file the matching extension (.v, .va, .vams)");
  }
  // An identifier that is a keyword in another language mode gets a targeted error.
  bool otherLanguageKeyword(uint32_t tok) {
    if (k_[tok] != TK::Identifier) return false;
    TK kw = keywordOrIdentifier(tokenText(ts_, sm_, tok));
    if (kw == TK::Identifier) return false;
    error(DiagId::ParseNotInLanguage, tok)
        .arg("`" + std::string(info(kw).spelling) + "`")
        .arg(displayName(lang_))
        .label(std::string("a keyword of Verilog-A/AMS, but this file is being compiled as ") + displayName(lang_))
        .help("compile with `-x verilog-ams` (or `-x verilog-a`), or rename the file to .vams / .va");
    return true;
  }
  bool enter(uint32_t tok) {   // recursion guard
    if (++depth_ <= kMaxDepth) return true;
    if (!muted_) {
      error(DiagId::ParseTooDeep, tok).arg(static_cast<long long>(kMaxDepth)).label("nesting limit reached here");
      muted_ = true;   // everything after this point would be noise
      pos_ = n_ - 1;
    }
    return false;
  }
  void leave() { --depth_; }

  // ---- shared pieces ------------------------------------------------------------------------
  uint32_t identNode() {
    if (at(TK::Identifier)) return addNode(NodeKind::Ident, advance());
    expect(TK::Identifier);
    return addNode(NodeKind::Error, pos_);
  }
  // ident {, ident} ;   -> list node
  uint32_t parseIdentList(NodeKind kind, uint32_t mainTok) {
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
    else syncStatement();   // one error for one mistake
    return addList(kind, mainTok, m);
  }
  uint32_t errorNodeAndSync(uint32_t tok) {
    syncStatement();
    return addNode(NodeKind::Error, tok);
  }

  // ---- top-level declarations ---------------------------------------------------------------
  uint32_t parseNature() {
    uint32_t kw = advance();
    requireLang(NodeKind::NatureDecl, kw, "a nature declaration");
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      skipUntil(TokenSet{TK::KwEndnature, TK::KwModule, TK::KwDiscipline});
      eat(TK::KwEndnature);
      return addNode(NodeKind::Error, kw);
    }
    uint32_t name = advance();
    eat(TK::Semi);
    size_t m = mark();
    while (!at(TK::KwEndnature) && !at(TK::Eof) && !kItemStart.has(peek())) {
      TK k = peek();
      if (k == TK::Identifier || k == TK::KwUnits || k == TK::KwAccess || k == TK::KwAbstol || k == TK::KwDdtNature || k == TK::KwIdtNature) {
        uint32_t attr = advance();
        expect(TK::Assign);
        uint32_t value = parseExpr();
        expectSemi();
        push(addNode(NodeKind::NatureAttr, attr, value));
      } else {
        error(DiagId::ParseExpectedToken, pos_).arg("a nature attribute such as `units`, `access` or `abstol`").arg(describe(pos_));
        advance();
        syncStatement();
      }
    }
    expect(TK::KwEndnature, kw);
    return addList(NodeKind::NatureDecl, name, m);
  }

  uint32_t parseDiscipline() {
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
      if (k == TK::KwPotential || k == TK::KwFlow || k == TK::KwDomain) {
        uint32_t item = advance();
        bool ok = k == TK::KwDomain ? (at(TK::KwContinuous) || at(TK::KwDiscrete)) : at(TK::Identifier);
        if (!ok) {
          error(DiagId::ParseExpectedToken, pos_).arg(k == TK::KwDomain ? "`continuous` or `discrete`" : "a nature name").arg(describe(pos_));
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

  uint32_t parseModule() {
    uint32_t kw = advance();
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      skipUntil(TokenSet{TK::KwEndmodule, TK::KwNature, TK::KwDiscipline});
      eat(TK::KwEndmodule);
      return addNode(NodeKind::Error, kw);
    }
    uint32_t name = advance();
    size_t m = mark();
    if (at(TK::LParen)) {
      uint32_t open = advance();
      size_t pm = mark();
      if (!at(TK::RParen)) {
        do {
          if (!at(TK::Identifier)) {
            expect(TK::Identifier);
            break;
          }
          push(addNode(NodeKind::Ident, advance()));
        } while (eat(TK::Comma));
      }
      expect(TK::RParen, open);
      push(addList(NodeKind::PortList, open, pm));
    }
    if (!expect(TK::Semi)) skipUntil(kModuleItemStart);
    while (!at(TK::KwEndmodule) && !at(TK::Eof) && !kItemStart.has(peek())) push(parseModuleItem());
    expect(TK::KwEndmodule, kw);
    return addList(NodeKind::Module, name, m);
  }

  // EXTEND(syntax): a new module-level construct gets a `case` here.
  uint32_t parseModuleItem() {
    uint32_t t = pos_;
    TK kind = peek();
    // A keyword of another language mode (e.g. `analog` in a Verilog file) is an
    // identifier here. Report that once, then parse the construct as if the keyword
    // were reserved, so the rest of the file is still checked.
    languageReported_ = false;
    if (kind == TK::Identifier && otherLanguageKeyword(t)) {
      kind = keywordOrIdentifier(tokenText(ts_, sm_, t));
      languageReported_ = true;
    }
    switch (kind) {
      case TK::KwInput:
      case TK::KwOutput:
      case TK::KwInout:
        advance();
        return parseIdentList(NodeKind::PortDecl, t);
      case TK::KwParameter:
      case TK::KwLocalparam:
        return parseParam();
      case TK::KwReal:
      case TK::KwInteger:
        advance();
        return parseIdentList(NodeKind::VarDecl, t);
      case TK::KwWire:
      case TK::KwReg:
        advance();
        requireLang(NodeKind::WireDecl, t, "a `wire`/`reg` declaration");
        return parseIdentList(NodeKind::WireDecl, t);
      case TK::KwBranch: {
        advance();
        uint32_t open = pos_;
        expect(TK::LParen);
        uint32_t p = identNode(), n = 0;
        if (eat(TK::Comma)) n = identNode();
        expect(TK::RParen, open);
        if (!at(TK::Identifier)) {
          expect(TK::Identifier);
          return errorNodeAndSync(t);
        }
        uint32_t name = advance();
        expectSemi();
        return addNode(NodeKind::BranchDecl, name, p, n);
      }
      case TK::KwAnalog: {
        advance();
        requireLang(NodeKind::AnalogBlock, t, "an `analog` block");
        return addNode(NodeKind::AnalogBlock, t, parseStatement());
      }
      case TK::KwAssign: {
        advance();
        requireLang(NodeKind::ContinuousAssign, t, "a continuous `assign`");
        uint32_t target = identNode();
        expect(TK::Assign);
        uint32_t value = parseExpr();
        expectSemi();
        return addNode(NodeKind::ContinuousAssign, t, target, value);
      }
      case TK::KwAlways: {
        advance();
        requireLang(NodeKind::AlwaysBlock, t, "an `always` block");
        uint32_t events = at(TK::At) ? parseEventControl() : 0;
        return addNode(NodeKind::AlwaysBlock, t, events, parseStatement());
      }
      case TK::KwInitial: {
        advance();
        requireLang(NodeKind::InitialBlock, t, "an `initial` block");
        return addNode(NodeKind::InitialBlock, t, parseStatement());
      }
      case TK::Identifier:
        // `mod #(...) inst (...)` or `mod inst (...)` is an instance; `disc a, b;` declares nets.
        if (peek(1) == TK::Hash || (peek(1) == TK::Identifier && peek(2) == TK::LParen)) return parseInstance();
        if (peek(1) == TK::Assign || peek(1) == TK::Contrib || peek(1) == TK::LParen) {   // a statement outside any block
          error(DiagId::ParseExpectedModuleItem, t).arg(describe(t)).label("a statement cannot appear directly in a module")
              .help("put it inside `analog begin ... end` (or an `always` / `initial` block for digital code)");
          advance();
          return errorNodeAndSync(t);
        }
        advance();
        requireLang(NodeKind::NetDecl, t, "a net declaration with a discipline");
        return parseIdentList(NodeKind::NetDecl, t);
      default:
        if (languageReported_) {
          // already diagnosed as belonging to another language mode
        } else if (isKeyword(peek()) && !kStmtStop.has(peek()))
          error(DiagId::ParseUnsupported, t).arg(describe(t)).label("not handled by this compiler yet")
              .note("see README.md, \"Where to change what\", for the checklist to add a construct");
        else
          error(DiagId::ParseExpectedModuleItem, t).arg(describe(t)).label("not the start of a module item");
        advance();
        syncStatement();
        return addNode(NodeKind::Error, t);
    }
  }

  uint32_t parseParam() {
    uint32_t kw = advance();
    if (at(TK::KwReal) || at(TK::KwInteger) || at(TK::KwString)) advance();
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      return errorNodeAndSync(kw);
    }
    uint32_t name = advance();
    expect(TK::Assign);
    uint32_t init = parseExpr();
    uint32_t range = 0;
    if (at(TK::KwFrom)) {
      uint32_t from = advance();
      requireLang(NodeKind::ParamRange, from, "a parameter range (`from`)");
      uint32_t flags = 0;
      if (eat(TK::LBracket)) flags |= 1;
      else expect(TK::LParen);
      uint32_t lo = parseExpr();
      expect(TK::Colon);
      uint32_t hi = parseExpr();
      if (eat(TK::RBracket)) flags |= 2;
      else expect(TK::RParen);
      range = addNode(NodeKind::ParamRange, from, addPair(lo, hi), flags);
    }
    expectSemi();
    return addNode(NodeKind::ParamDecl, name, init, range);
  }

  uint32_t parseInstance() {
    uint32_t moduleTok = advance();
    uint32_t overrides = 0;
    if (eat(TK::Hash)) {
      uint32_t open = pos_;
      expect(TK::LParen);
      size_t m = mark();
      if (!at(TK::RParen)) {
        do {
          expect(TK::Dot);
          if (!at(TK::Identifier)) {
            expect(TK::Identifier);
            break;
          }
          uint32_t param = advance();
          uint32_t popen = pos_;
          expect(TK::LParen);
          uint32_t value = parseExpr();
          expect(TK::RParen, popen);
          push(addNode(NodeKind::ParamAssign, param, value));
        } while (eat(TK::Comma));
      }
      expect(TK::RParen, open);
      overrides = addList(NodeKind::ParamAssigns, open, m);
    }
    if (!at(TK::Identifier)) {
      expect(TK::Identifier);
      return errorNodeAndSync(moduleTok);
    }
    uint32_t name = advance();
    uint32_t open = pos_;
    expect(TK::LParen);
    size_t m = mark();
    if (!at(TK::RParen)) {
      do push(parseExpr());
      while (eat(TK::Comma));
    }
    expect(TK::RParen, open);
    expectSemi();
    uint32_t body = addList(NodeKind::InstanceBody, name, m);
    return addNode(NodeKind::Instance, moduleTok, overrides, body);
  }

  // @(posedge a or negedge b) | @(a, b) | @(*) | @*
  uint32_t parseEventControl() {
    uint32_t atTok = advance();
    size_t m = mark();
    if (!eat(TK::Star)) {
      uint32_t open = pos_;
      expect(TK::LParen);
      if (!eat(TK::Star)) {
        do {
          uint32_t first = pos_;
          if (at(TK::KwPosedge) || at(TK::KwNegedge)) advance();
          if (!at(TK::Identifier)) {
            expect(TK::Identifier);
            break;
          }
          uint32_t sig = addNode(NodeKind::Ident, advance());
          push(addNode(NodeKind::EventExpr, first, sig));
        } while (eat(TK::KwOr) || eat(TK::Comma));
      }
      expect(TK::RParen, open);
    }
    return addList(NodeKind::EventControl, atTok, m);
  }

  // ---- statements -------------------------------------------------------------------------------
  // EXTEND(syntax): a new statement gets a `case` here.
  uint32_t parseStatement() {
    uint32_t t = pos_;
    if (!enter(t)) return addNode(NodeKind::Error, t);
    uint32_t result = 0;
    switch (peek()) {
      case TK::KwBegin: {
        advance();
        if (eat(TK::Colon)) expect(TK::Identifier);   // optional block label
        size_t m = mark();
        while (!at(TK::KwEnd) && !at(TK::Eof) && !at(TK::KwEndmodule) && !kItemStart.has(peek())) push(parseStatement());
        expect(TK::KwEnd, t);
        result = addList(NodeKind::Block, t, m);
        break;
      }
      case TK::KwIf: {
        advance();
        uint32_t open = pos_;
        expect(TK::LParen);
        uint32_t cond = parseExpr();
        expect(TK::RParen, open);
        uint32_t thenS = parseStatement();
        if (eat(TK::KwElse)) {
          uint32_t elseS = parseStatement();
          result = addNode(NodeKind::IfElse, t, cond, addPair(thenS, elseS));
        } else {
          result = addNode(NodeKind::If, t, cond, thenS);
        }
        break;
      }
      case TK::SystemIdentifier: {   // `$strobe(...);`: a system task enable
        uint32_t call = parsePrimary();
        expectSemi();
        result = addNode(NodeKind::TaskEnable, t, call);
        break;
      }
      case TK::At: {   // analog event control (LRM 5.10): @(initial_step or cross(...)) statement
        uint32_t at = advance();
        requireLang(NodeKind::AnalogEvent, at, "an analog event control `@(...)`");
        uint32_t open = pos_;
        expect(TK::LParen);
        size_t m = mark();
        do push(parseExpr());
        while (eat(TK::KwOr) || eat(TK::Comma));
        expect(TK::RParen, open);
        uint32_t events = addList(NodeKind::AnalogEventList, open, m);
        result = addNode(NodeKind::AnalogEvent, at, events, parseStatement());
        break;
      }
      case TK::Semi: {   // empty statement
        advance();
        size_t m = mark();
        result = addList(NodeKind::Block, t, m);
        break;
      }
      case TK::Identifier: {
        if (otherLanguageKeyword(t)) {
          advance();
          result = errorNodeAndSync(t);
          break;
        }
        uint32_t target = parsePrimary();
        uint32_t op = pos_;
        NodeKind kind;
        if (at(TK::Contrib)) kind = NodeKind::Contribution;
        else if (at(TK::Assign)) kind = NodeKind::Assign;
        else if (at(TK::Le)) kind = NodeKind::NonBlockingAssign;
        else {
          error(DiagId::ParseExpectedToken, op).arg("`<+`, `=` or `<=`").arg(describe(op)).label("a statement needs an operator here")
              .secondary(tokenSpan(ast_, NodeId(target)), "this is the target");
          result = errorNodeAndSync(t);
          break;
        }
        advance();
        if (kind == NodeKind::Contribution) requireLang(kind, op, "a contribution statement (`<+`)");
        if (kind == NodeKind::NonBlockingAssign) requireLang(kind, op, "a non-blocking assignment (`<=`)");
        uint32_t value = parseExpr();
        expectSemi();
        result = addNode(kind, op, target, value);
        break;
      }
      default: {
        if (isKeyword(peek()) && !kStmtStop.has(peek()))
          error(DiagId::ParseUnsupported, t).arg(describe(t)).label("not handled by this compiler yet")
              .note("see README.md, \"Where to change what\", for the checklist to add a construct");
        else
          error(DiagId::ParseExpectedStatement, t).arg(describe(t)).label("a statement was expected here");
        if (!at(TK::Eof) && !kBlockClosers.has(peek())) {   // never consume a closer: the caller needs it
          advance();
          syncStatement();
        }
        result = addNode(NodeKind::Error, t);
      }
    }
    leave();
    return result;
  }

  // ---- expressions ------------------------------------------------------------------------------
  uint32_t parseExpr() {
    uint32_t t = pos_;
    if (!enter(t)) return addNode(NodeKind::Error, t);
    uint32_t cond = parseBinary(1);
    if (at(TK::Question)) {
      uint32_t q = advance();
      uint32_t a = parseExpr();
      expect(TK::Colon);
      uint32_t b = parseExpr();
      cond = addNode(NodeKind::Ternary, q, cond, addPair(a, b));
    }
    leave();
    return cond;
  }
  // Precedence climbing; the table comes from operators.def.
  uint32_t parseBinary(uint8_t minPrec) {
    if (!enter(pos_)) return addNode(NodeKind::Error, pos_);
    uint32_t entered = 1;
    uint32_t lhs = parseUnary();
    for (;;) {
      BinaryOpInfo op = kBinaryOps[idx(peek())];
      if (op.precedence == 0 || op.precedence < minPrec) break;
      if (!enter(pos_)) break;   // a chain a+b+c+... is a left-deep tree: each link counts
      ++entered;
      uint32_t opTok = advance();
      uint32_t rhs = parseBinary(static_cast<uint8_t>(op.rightAssoc ? op.precedence : op.precedence + 1));
      lhs = addNode(NodeKind::Binary, opTok, lhs, rhs);
    }
    depth_ -= entered;
    return lhs;
  }
  uint32_t parseUnary() {
    if (!kPrefixOps[idx(peek())]) return parsePrimary();
    uint32_t op = advance();
    if (!enter(op)) return addNode(NodeKind::Error, op);
    uint32_t operand = parseUnary();
    leave();
    return k_[op] == TK::Plus ? operand : addNode(NodeKind::Unary, op, operand);
  }
  uint32_t parsePrimary() {
    switch (peek()) {
      case TK::IntLiteral: return addNode(NodeKind::IntLit, advance());
      case TK::RealLiteral: return addNode(NodeKind::RealLit, advance());
      case TK::StringLiteral: return addNode(NodeKind::StringLit, advance());
      case TK::KwInf: return addNode(NodeKind::InfLit, advance());
      case TK::Identifier:
      case TK::SystemIdentifier: {
        uint32_t name = advance();
        if (at(TK::LParen)) {
          uint32_t open = advance();
          size_t m = mark();
          if (!at(TK::RParen)) {
            do push(parseExpr());
            while (eat(TK::Comma));
          }
          expect(TK::RParen, open);
          return addList(NodeKind::Call, name, m);
        }
        if (k_[name] == TK::SystemIdentifier) return addList(NodeKind::Call, name, mark());   // $temperature
        return addNode(NodeKind::Ident, name);
      }
      case TK::LParen: {
        uint32_t open = advance();
        uint32_t e = parseExpr();
        expect(TK::RParen, open);
        return e;
      }
      default:
        error(DiagId::ParseExpectedExpr, pos_).arg(describe(pos_)).label("an expression was expected here");
        return addNode(NodeKind::Error, pos_);
    }
  }

  const TokenStream& ts_;
  const SourceManager& sm_;
  Language lang_;
  DiagSink& diags_;
  Ast& ast_;
  const TK* k_;
  uint32_t n_;
  uint32_t pos_ = 0;
  uint32_t depth_ = 0;
  bool muted_ = false;
  bool languageReported_ = false;   // the current module item already got a VA0207
  DiagSink mutedSink_;
  std::vector<uint32_t> scratch_;   // child lists under construction (one buffer for the whole parse)
};

}  // namespace

void parse(const TokenStream& ts, const SourceManager& sm, Language language, DiagSink& diags, Ast& out) {
  Parser(ts, sm, language, diags, out).run();
}

}  // namespace vams
