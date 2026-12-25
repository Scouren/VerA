#include <filesystem>
#include <bitset>
#include "vams/pp/preprocessor.h"
#include "vams/pp/protect.h"

#include <bit>
#include <cstdlib>

#include <cstring>

#include "vams/simd/kernels.h"

#include <algorithm>
#include <map>
#include <memory>

namespace vams {
namespace {

constexpr uint32_t kMaxIncludeDepth = 1024;   // "finite" (IEEE 1364 19.5); bounded by the stack of the thread that preprocesses
// LRM 10.5: "a predefined macro so that the module can conditionally include (or exclude)
// portions of the source text specific to a particular simulator": vamsc's, defined (as 1)
// in Verilog-A and Verilog-AMS like __VAMS_ENABLE__ (documented in docs/notes/analog3.md).
constexpr std::string_view kToolMacro = "__VAMSC__";
// LRM 10.5: defined if and only if every compact modeling extension is supported (Annex G,
// Table G.3): they are.
constexpr std::string_view kCompactMacro = "__VAMS_COMPACT_MODELING__";
bool isPredefinedMacro(std::string_view name) { return name == "__VAMS_ENABLE__" || name == kCompactMacro || name == kToolMacro; }
constexpr uint64_t kMaxMacroTokens = uint64_t(1) << 24;   // all that macros make of a source: 40 that each use the one before twice would make 2^40
constexpr uint32_t kMaxMacroDepth = 4096;     // a chain of distinct macros (a macro that uses itself is refused at once)

struct MacroDef {
  SourceLoc nameLoc;
  bool functionLike = false;
  bool expanding = false;
  bool predefined = false;   // __VAMS_ENABLE__ (LRM 10.5): `undef has no effect on it (10.4)
  std::vector<std::string> params;
  std::vector<TokenKind> kinds;   // body tokens, stored as a token array
  std::vector<uint32_t> locs;     // their spelling locations (file locations)
};

// A token sequence being scanned: a file's raw tokens (loc = base + offset) or a
// substituted macro body (base = 0, locations already global).
struct Seq {
  const TokenKind* kinds;
  const uint32_t* locs;
  uint32_t n;
  uint32_t base;
  uint32_t loc(uint32_t i) const { return base + locs[i]; }
};
// Where emitted tokens come from: directly from a file, or from a macro invocation.
struct ExpCtx {
  bool inMacro = false;
  SourceRange call;       // begin may be an expansion location (nested calls); end is a file location
  SourceLoc macroName;
  uint32_t depth = 0;
};

class Preprocessor {
 public:
  Preprocessor(SourceManager& sm, const PpOptions& o, const PpHost& h, DiagSink& d, TokenStream& out)
      : sm_(sm), opts_(o), host_(h), diags_(d), out_(out), activeLangs_(langBit(o.language)) {
    allReserved_ = reservesAllKeywords(activeLangs_);
  }

  void run(FileId root) {
    out_.toks.clear();
    out_.marks.clear();
    out_.files.clear();
    out_.files.push_back(root);
    // --std=1364-xxxx: that standard's keyword set is the default one (19.11).
    if (opts_.std.starts_with("1364-") || opts_.std == "VAMS-2.3" || opts_.std == "VAMS-2.4") {
      setVersionExclusions(opts_.std);
      if (defaultSet() > 1) out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::KeywordSet, 0, defaultSet(), 0});
      allReserved_ = !excluded_.any() && reservesAllKeywords(activeLangs_);
    }
    // __VAMS_ENABLE__ "shall always be defined during the parsing of Verilog-AMS source
    // text" (LRM 10.5); Verilog-A is its analog subset.
    // It is not a table entry: isDefined() and expandCall() know it (no file is read for it).
    vamsEnable_ = opts_.language != Language::Verilog;
    // The keys of protected envelopes: from the command line only (clause 28 leaves key
    // provisioning to the tool).
    auto keyProblem = [&](const std::expected<void, std::string>& ok) {
      if (!ok) diags_.report(DiagId::ProtectKeys).arg(ok.error());
    };
    for (const std::string& f : opts_.protectKeyFiles) keyProblem(keys_.loadFile(f));
    for (const std::string& k : opts_.protectKeys) keyProblem(keys_.addOption(k));
    if (!opts_.protectIv.empty()) keyProblem(keys_.setIv(opts_.protectIv));
    if (!opts_.defines.empty()) {
      std::string text;
      for (const std::string& d : opts_.defines) {
        size_t eq = d.find('=');
        text += "`define " + d.substr(0, eq) + " " + (eq == std::string::npos ? "1" : d.substr(eq + 1)) + "\n";
      }
      processFile(sm_.addVirtualFile("<command line>", text), 0);
    }
    if (!opts_.fileIncludeDirs.empty()) {
      std::error_code ec;
      if (auto it = opts_.fileIncludeDirs.find(std::filesystem::absolute(sm_.path(root), ec).lexically_normal().string()); it != opts_.fileIncludeDirs.end()) fileDirs_ = &it->second;
    }
    processFile(root, 0);
    // A `begin_keywords still open here held to the end, across files (IEEE 1364-2005 19.11, LRM 10.6).
    for (uint32_t loc : keywordsOpened_)
      diags_.report(DiagId::PpKeywordRegionOpen, spanOf(loc, TokenKind::TickIdentifier)).label("this one").help("close it with `end_keywords: each pair must match (IEEE 1364-2005 19.11)");
    out_.toks.push(TokenKind::Eof, sm_.loc(root, static_cast<uint32_t>(sm_.text(root).size())).raw);
  }

 private:
  struct Cond {
    uint32_t loc;   // of the opening directive
    bool parentActive, taken, active, sawElse;
  };

  // ---- small helpers ------------------------------------------------------------------
  std::string_view textAt(uint32_t loc, TokenKind k) const {
    const char* p = sm_.ptr(SourceLoc{loc});
    return std::string_view(p, tokenLength(k, p));
  }
  DiagSpan spanOf(uint32_t loc, TokenKind k) const {
    return DiagSpan::source(SourceRange{SourceLoc{loc}, SourceLoc{loc + tokenLength(k, sm_.ptr(SourceLoc{loc}))}});
  }
  SourceLoc mapLoc(uint32_t spelling, const ExpCtx& ctx) {
    return ctx.inMacro ? sm_.makeExpansion(SourceLoc{spelling}, ctx.call, ctx.macroName) : SourceLoc{spelling};
  }
  static bool reservesAllKeywords(uint8_t langs) {
    for (size_t k = kFirstKeyword; k < kNumTokens; ++k)
      if (!(kTokenInfo[k].langs & langs)) return false;
    return true;
  }
  // Appends the raw tokens [from, to) of a file, none of which is a directive or macro
  // call: two bulk column copies (the location column is one add per token, which the
  // compiler vectorises) instead of a push per token.
  void emitRun(const Seq& s, uint32_t from, uint32_t to) {
    if (!allReserved_ && opts_.language == Language::Verilog) {
      // Verilog: a `<+` in the run is two tokens there (see emit); such a run goes token by token.
      const TokenKind* b = s.kinds + from;
      if (std::memchr(b, static_cast<int>(TokenKind::Contrib), to - from)) [[unlikely]] {
        for (uint32_t t = from; t < to; ++t) emit(s.kinds[t], SourceLoc{s.base + s.locs[t]});
        return;
      }
    }
    uint32_t count = to - from, at = out_.toks.grow(count);
    TokenKind* kinds = out_.toks.col<TokenStream::Kind>() + at;
    uint32_t* locs = out_.toks.col<TokenStream::Loc>() + at;
    if (allReserved_) {
      std::memcpy(kinds, s.kinds + from, count);
    } else {   // language mode: keywords the active language does not reserve are identifiers
      for (uint32_t t = 0; t < count; ++t) {
        TokenKind k = s.kinds[from + t];
        kinds[t] = (isKeyword(k) && (!(info(k).langs & activeLangs_) || excluded_[static_cast<size_t>(k)])) ? TokenKind::Identifier : k;
      }
    }
    for (uint32_t t = 0; t < count; ++t) locs[t] = s.base + s.locs[from + t];
  }
  void emit(TokenKind k, SourceLoc loc) {
    // Language mode: keywords the active language does not reserve are identifiers.
    if (isKeyword(k) && (!(info(k).langs & activeLangs_) || excluded_[static_cast<size_t>(k)])) k = TokenKind::Identifier;
    // `<+` is one token only where the language has contributions; in Verilog `a<+b`
    // is `a < +b` (IEEE 1364-2005 has no such operator).
    // A `begin_keywords region changes only which words are reserved (LRM 10.6): the
    // file's language decides.
    if (k == TokenKind::Contrib && opts_.language == Language::Verilog) [[unlikely]] {
      out_.toks.push(TokenKind::Lt, loc.raw);
      if (!loc.isExpansion()) {
        out_.toks.push(TokenKind::Plus, loc.raw + 1);
      } else {   // from a macro: the `+` keeps the provenance of the `<`
        SourceLoc sp = sm_.spelling(loc);
        const ExpansionInfo* e = sm_.expansion(loc);
        out_.toks.push(TokenKind::Plus, e ? sm_.makeExpansion(SourceLoc{sp.raw + 1}, SourceRange{e->callBegin, e->callEnd}, e->macroName).raw : sp.raw + 1);
      }
      return;
    }
    // A based number's digits from another macro than its base (`BASE `DIGITS, LRM 2.6.1:
    // "It shall be legal to macro substitute these three tokens"): the base token, written
    // without digits, and its digits become one token.
    if ((k == TokenKind::Identifier || k == TokenKind::IntLiteral) && out_.toks.size() > 0 &&
        out_.toks.at<TokenStream::Kind>(out_.toks.size() - 1) == TokenKind::BasedLiteral) [[unlikely]] {
      uint32_t prev = sm_.spelling(SourceLoc{out_.toks.at<TokenStream::Loc>(out_.toks.size() - 1)}).raw;
      std::string_view base = textAt(prev, TokenKind::BasedLiteral);
      size_t baseEnd = (base.size() > 1 && (base[1] == 's' || base[1] == 'S')) ? 3 : 2;
      if (base.size() <= baseEnd) {
        std::vector<TokenKind> kinds;
        std::vector<uint32_t> locs;
        lexText(std::string(base) + std::string(textAt(sm_.spelling(loc).raw, k)), kinds, locs);
        if (kinds.size() == 1 && kinds[0] == TokenKind::BasedLiteral) {
          out_.toks.col<TokenStream::Loc>()[out_.toks.size() - 1] = locs[0];
          return;
        }
      }
    }
    out_.toks.push(k, loc.raw);
  }
  // True if no line break separates the two byte offsets (backslash-newline does not count).
  static bool sameLine(std::string_view text, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to && i < text.size(); ++i) {
      if (text[i] != '\n') continue;
      bool continued = (i > 0 && text[i - 1] == '\\') || (i > 1 && text[i - 1] == '\r' && text[i - 2] == '\\');
      if (!continued) return false;
    }
    return true;
  }
  // Index of the last raw token on the same logical line as token i.
  uint32_t lineEnd(const RawTokens& raw, std::string_view text, uint32_t i) const {
    const TokenKind* k = raw.toks.col<RawTokens::Kind>();
    const uint32_t* off = raw.toks.col<RawTokens::Offset>();
    uint32_t j = i;
    while (j + 1 < raw.size() && k[j + 1] != TokenKind::Eof &&
           sameLine(text, off[j] + tokenLength(k[j], text.data() + off[j]), off[j + 1]))
      ++j;
    return j;
  }
  std::string suggestion(std::string_view name) const {
    std::string best;
    size_t bestDist = name.size() < 6 ? 1 : 2;
    auto consider = [&](std::string_view cand) {
      size_t d = editDistance(name, cand);
      if (d <= bestDist && d > 0) {
        bestDist = d;
        best = std::string(cand);
      }
    };
    for (const auto& m : macros_) consider(m.first);
    for (const DirectiveInfo& d : kDirectives) consider(d.spelling);
    return best;
  }

  // ---- files and directives -----------------------------------------------------------
  void processFile(FileId file, uint32_t depth) {
    const RawTokens& raw = host_.tokens(file);
    std::string_view text = sm_.text(file);
    Seq s{raw.toks.col<RawTokens::Kind>(), raw.toks.col<RawTokens::Offset>(), raw.size(), sm_.loc(file, 0).raw};
    std::vector<Cond> conds;
    ExpCtx fileCtx;
    FileId outerFile = curFile_;
    uint32_t outerDepth = curDepth_;
    curFile_ = file;
    curDepth_ = depth;
    for (uint32_t i = 0; i < s.n; ++i) {
      TokenKind k = s.kinds[i];
      if (k == TokenKind::Eof || macroTokens_ > kMaxMacroTokens) break;
      bool active = conds.empty() || conds.back().active;
      if (k == TokenKind::TickIdentifier) {
        uint32_t d = kDirectiveMap.find(textAt(s.loc(i), k).substr(1));
        if (d != kNone32) {
          i = directive(static_cast<Directive>(d), file, raw, text, s, i, conds, depth);
          continue;
        }
        if (active) i = expandCall(s, i, fileCtx);
        continue;
      }
      // A run of ordinary tokens. Its end is found by a SIMD scan of the kind column for
      // the only two kinds that need individual attention here.
      uint32_t j = static_cast<uint32_t>(simd::kernels().findEither(reinterpret_cast<const uint8_t*>(s.kinds), i, s.n,
                                                                    static_cast<uint8_t>(TokenKind::Eof), static_cast<uint8_t>(TokenKind::TickIdentifier)));
      if (active) emitRun(s, i, j);
      i = j - 1;
    }
    curFile_ = outerFile;
    curDepth_ = outerDepth;
    for (const Cond& c : conds)
      diags_.report(DiagId::PpUnterminatedConditional, spanOf(c.loc, TokenKind::TickIdentifier))
          .arg(textAt(c.loc, TokenKind::TickIdentifier).substr(1))
          .label("opened here, never closed")
          .help("add `endif` before the end of this file");
  }

  // `discipline.h`, `disciplines.va`, `constants.vh`, ...: the standard file meant, or "".
  static std::string_view standardFile(std::string_view name) {
    size_t dot = name.find('.');
    if (dot == std::string_view::npos) return {};
    std::string_view stem = name.substr(0, dot), ext = name.substr(dot + 1);
    if (ext != "h" && ext != "va" && ext != "vh" && ext != "vams" && ext != "inc") return {};
    if (stem == "discipline" || stem == "disciplines") return "disciplines.vams";
    if (stem == "constant" || stem == "constants") return "constants.vams";
    return {};
  }

  // Opens and preprocesses the file an `include names (relative to `from`, then the -I
  // directories); false after a diagnostic.
  bool includeFile(FileId from, const std::string& name, DiagSpan nameSpan, SourceLoc dirLoc, uint32_t depth) {
    std::vector<std::string> candidates;
    const std::string& self = sm_.path(from);
    size_t slash = self.find_last_of('/');
    const bool absolute = name.starts_with('/');
    candidates.push_back((absolute || slash == std::string::npos ? std::string() : self.substr(0, slash + 1)) + name);
    if (fileDirs_ && !absolute)
      for (const std::string& dir : *fileDirs_) candidates.push_back(dir + "/" + name);
    if (!absolute)
      for (const std::string& dir : opts_.includeDirs) candidates.push_back(dir + "/" + name);
    // The other spellings models use for the two standard files (LRM Annex D): a file of the
    // written name comes first, wherever it is; then the standard file.
    if (std::string_view standard = standardFile(name); !standard.empty() && standard != name)
      for (size_t i = 0, n = candidates.size(); i < n; ++i) candidates.push_back(candidates[i].substr(0, candidates[i].size() - name.size()) + std::string(standard));
    FileId inc;
    for (const std::string& c : candidates) {
      inc = host_.openFile(c);
      if (inc.valid()) break;
    }
    if (!inc.valid()) {
      std::string searched;
      for (const std::string& c : candidates) searched += (searched.empty() ? "" : ", ") + c;
      diags_.report(DiagId::PpIncludeNotFound, nameSpan).arg(name).label("no such file").note("tried: " + searched).help("add the directory that contains it with `-I <dir>`");
      return false;
    }
    sm_.setIncludedFrom(inc, dirLoc);
    if (!std::ranges::contains(out_.files, inc)) out_.files.push_back(inc);
    const std::vector<std::string>* outer = fileDirs_;
    if (auto it = opts_.fileIncludeDirs.find(sm_.path(inc)); it != opts_.fileIncludeDirs.end()) fileDirs_ = &it->second;
    processFile(inc, depth + 1);
    fileDirs_ = outer;
    return true;
  }

  // Returns the index of the last token the directive consumed.
  uint32_t directive(Directive d, FileId file, const RawTokens& raw, std::string_view text, const Seq& s, uint32_t i,
                     std::vector<Cond>& conds, uint32_t depth) {
    bool active = conds.empty() || conds.back().active;
    uint32_t dirLoc = s.loc(i);
    std::string_view dirName = textAt(dirLoc, TokenKind::TickIdentifier).substr(1);
    uint32_t eol = lineEnd(raw, text, i);
    bool hasOperand = eol > i;
    auto operandIsName = [&] {
      return hasOperand && (s.kinds[i + 1] == TokenKind::Identifier || isKeyword(s.kinds[i + 1]));
    };
    auto needName = [&](const char* what) {
      if (operandIsName()) return true;
      diags_.report(DiagId::PpExpected, spanOf(dirLoc, TokenKind::TickIdentifier)).arg(what).arg(dirName).label("name missing after this directive");
      return false;
    };

    switch (d) {
      case Directive::Ifdef:
      case Directive::Ifndef: {
        bool defined = false;
        bool ok = needName("a macro name");
        if (ok) defined = isDefined(textAt(s.loc(i + 1), s.kinds[i + 1]));
        bool cond = (d == Directive::Ifdef) == defined;
        conds.push_back(Cond{dirLoc, active, !active || cond, active && cond, false});
        return ok ? i + 1 : i;
      }
      case Directive::Elsif:
      case Directive::Else: {
        if (conds.empty() || conds.back().sawElse) {
          diags_.report(DiagId::PpUnbalancedConditional, spanOf(dirLoc, TokenKind::TickIdentifier)).arg(dirName).label("no open conditional here");
          return (d == Directive::Elsif && operandIsName()) ? i + 1 : i;
        }
        Cond& c = conds.back();
        if (d == Directive::Else) {
          c.active = c.parentActive && !c.taken;
          c.taken = true;
          c.sawElse = true;
          return i;
        }
        bool ok = needName("a macro name");
        bool defined = ok && isDefined(textAt(s.loc(i + 1), s.kinds[i + 1]));
        c.active = c.parentActive && !c.taken && defined;
        if (c.active) c.taken = true;
        return ok ? i + 1 : i;
      }
      case Directive::Endif:
        if (conds.empty())
          diags_.report(DiagId::PpUnbalancedConditional, spanOf(dirLoc, TokenKind::TickIdentifier)).arg(dirName).label("no open conditional here");
        else
          conds.pop_back();
        return i;
      default:
        break;
    }
    if (!active) return eol;   // other directives in a skipped region: ignore the whole line

    switch (d) {
      case Directive::Define: {
        if (!needName("a macro name")) return eol;
        uint32_t nameTok = i + 1;
        std::string name(identName(textAt(s.loc(nameTok), s.kinds[nameTok])));   // `define \n is `define n (3.7.1)
        if (kDirectiveMap.find(name) != kNone32) return directiveError(s.loc(nameTok), dirName, "`" + name + "` is a compiler directive; it cannot be a macro name (IEEE 1364-2005 19.3.1)", eol);
        MacroDef def;
        def.nameLoc = SourceLoc{s.loc(nameTok)};
        uint32_t body = nameTok + 1;
        // Function-like only if `(` touches the name: `define F(x) vs `define F (x)
        if (body <= eol && s.kinds[body] == TokenKind::LParen && s.loc(body) == s.loc(nameTok) + tokenLength(s.kinds[nameTok], sm_.ptr(SourceLoc{s.loc(nameTok)}))) {
          def.functionLike = true;
          ++body;
          bool wantName = true;   // formals are simple identifiers separated by commas (1364 19.3.1, A.9.3)
          while (body <= eol && s.kinds[body] != TokenKind::RParen) {
            std::string_view w = textAt(s.loc(body), s.kinds[body]);
            if ((s.kinds[body] == TokenKind::Identifier || isKeyword(s.kinds[body])) && wantName && !w.starts_with("\\")) {
              def.params.emplace_back(w);
              wantName = false;
            } else if (s.kinds[body] == TokenKind::Comma && !wantName) {
              wantName = true;
            } else {
              diags_.report(DiagId::PpExpected, spanOf(s.loc(body), s.kinds[body])).arg(wantName ? "a parameter name (a simple identifier)" : "`,` between parameter names").arg("define")
                  .label(wantName ? "not a simple identifier" : "a comma is missing before this");
            }
            ++body;
          }
          if (body > eol) {
            diags_.report(DiagId::PpExpected, spanOf(s.loc(nameTok), s.kinds[nameTok])).arg("`)` to close the parameter list").arg("define");
            return eol;
          }
          ++body;   // the `)`
        }
        for (uint32_t t = body; t <= eol; ++t) {
          def.kinds.push_back(s.kinds[t]);
          def.locs.push_back(s.loc(t));
        }
        if (!def.kinds.empty() && (def.kinds[0] == TokenKind::Identifier || isKeyword(def.kinds[0])) &&
            textAt(def.locs[0], def.kinds[0]).starts_with("__VAMS_") && opts_.language != Language::Verilog)
          return directiveError(def.locs[0], dirName, "the macro text cannot begin with `__VAMS_`: those names are the predefined Verilog-AMS macros (LRM 10.4)", eol);
        if (opts_.std.starts_with("1364-"))
          for (TokenKind k : def.kinds)
            if (k == TokenKind::MacroQuote || k == TokenKind::MacroEscQuote || k == TokenKind::MacroPaste) {
              diags_.report(DiagId::PpNotPortable, spanOf(s.loc(nameTok), s.kinds[nameTok]))
                  .arg("the macro text form `\"`, `\\`\"` or ``` `` ``` (IEEE 1800-2017 22.5.1)")
                  .arg("IEEE " + opts_.std)
                  .label("this macro uses it");
              break;
            }
        auto prev = macros_.find(name);
        if (prev != macros_.end())
          diags_.report(DiagId::PpMacroRedefined, spanOf(s.loc(nameTok), s.kinds[nameTok]))
              .arg(name)
              .label("redefined here")
              .secondary(spanOf(prev->second->nameLoc.raw, TokenKind::Identifier), "previous definition")
              .help("use `undef " + name + " first if the change is intended");
        macros_[name] = std::make_shared<MacroDef>(std::move(def));
        return eol;
      }
      case Directive::Undef:
        if (needName("a macro name")) {
          auto m = macros_.find(std::string(identName(textAt(s.loc(i + 1), s.kinds[i + 1]))));
          const std::string undefined(identName(textAt(s.loc(i + 1), s.kinds[i + 1])));
          if (vamsEnable_ && (isPredefinedMacro(undefined) || (m != macros_.end() && m->second->predefined))) {   // it stays (LRM 10.4)
            diags_.report(DiagId::PpPredefinedMacro, spanOf(s.loc(i + 1), s.kinds[i + 1])).arg("`undef`").arg(undefined).label("it stays defined (LRM 10.4)");
          } else if (m == macros_.end()) {
            diags_.report(DiagId::PpUndefUnknown, spanOf(s.loc(i + 1), s.kinds[i + 1])).arg(undefined).label("no `define of it is in force here (IEEE 1364-2005 19.3.2)");
          } else if (!m->second->predefined) {
            macros_.erase(m);
          }
        }
        return eol;
      case Directive::Include: {
        if (!hasOperand || s.kinds[i + 1] != TokenKind::StringLiteral) {
          diags_.report(DiagId::PpExpected, spanOf(dirLoc, TokenKind::TickIdentifier)).arg("a file name in double quotes").arg(dirName).label("file name missing");
          return eol;
        }
        std::string_view quoted = textAt(s.loc(i + 1), TokenKind::StringLiteral);
        std::string name(quoted.substr(1, quoted.size() >= 2 && quoted.back() == '"' ? quoted.size() - 2 : quoted.size() - 1));
        DiagSpan nameSpan = spanOf(s.loc(i + 1), TokenKind::StringLiteral);
        if (name.empty()) {   // the name of a file, not no name (IEEE 1364 19.5)
          diags_.report(DiagId::PpExpected, nameSpan).arg("the name of a file").arg(dirName).label("this string is empty");
          return eol;
        }
        if (eol > i + 1) {   // "Only white space or a comment may appear on the same line" (IEEE 1364 19.5)
          diags_.report(DiagId::PpDirectiveRule, spanOf(s.loc(i + 2), s.kinds[i + 2])).arg(dirName).arg("only white space or a comment follows the file name on its line (IEEE 1364-2005 19.5)");
          return eol;
        }
        if (depth + 1 > kMaxIncludeDepth) {
          diags_.report(DiagId::PpIncludeDepth, nameSpan).arg(static_cast<long long>(kMaxIncludeDepth)).label("this include is nested too deeply").note("a file that includes itself, directly or through others, causes this");
          return i + 1;
        }
        includeFile(file, name, nameSpan, SourceLoc{dirLoc}, depth);
        return i + 1;
      }
      case Directive::BeginKeywords: {
        ++keywordDepth_;
        keywordsOpened_.push_back(dirLoc);
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module (IEEE 1364-2005 19.11)", hasOperand ? i + 1 : i);
        if (!hasOperand || s.kinds[i + 1] != TokenKind::StringLiteral) {
          diags_.report(DiagId::PpExpected, spanOf(dirLoc, TokenKind::TickIdentifier)).arg("a version string such as \"VAMS-2.4\"").arg(dirName);
          return eol;
        }
        std::string_view quoted = textAt(s.loc(i + 1), TokenKind::StringLiteral);
        std::string_view version = quoted.substr(1, quoted.size() >= 2 ? quoted.size() - 2 : 0);
        Language l;
        if (opts_.std.starts_with("1364-") && keywordSetRank(version) > keywordSetRank(opts_.std)) {
          diags_.report(DiagId::PpUnknownKeywordVersion, spanOf(s.loc(i + 1), TokenKind::StringLiteral))
              .arg(version)
              .label("unsupported keyword set: newer than --std=" + opts_.std)
              .help("a tool for IEEE " + opts_.std + " has no later keyword sets (IEEE 1364-2005 19.11)");
        } else if (languageFromKeywordsVersion(version, l)) {
          langStack_.push_back(activeLangs_);
          versionStack_.push_back(excluded_);
          // In a Verilog-A/AMS file an IEEE 1364 set makes the words only Verilog-AMS reserves
          // identifiers (LRM 10.6: `real sin;`, `wire branch;`), but for `analog` and the words of
          // natures and disciplines: an analog block and an included disciplines.vams keep
          // their meaning ("the directives do not affect the semantics, tokens, and other
          // aspects of the language"). The function names are known to sema by their
          // spelling, so a call of `sin` that nothing declares is still the function
          // (Mark::KeywordSet a = 0).
          static constexpr std::string_view kKept[] = {"analog", "nature", "endnature", "discipline", "enddiscipline", "potential", "flow", "domain", "discrete", "continuous",
                                                       "abstol", "access", "units", "idt_nature", "ddt_nature"};
          bool ieee = !(langBit(l) & lang::Analog);
          setVersionExclusions(version);
          if (!(ieee && opts_.language != Language::Verilog)) activeLangs_ = langBit(l);
          else
            for (size_t k = kFirstKeyword; k < kNumTokens; ++k)
              if (!(kTokenInfo[k].langs & lang::V) && std::ranges::find(kKept, kTokenInfo[k].spelling) == std::ranges::end(kKept)) excluded_.set(k);
          allReserved_ = !excluded_.any() && reservesAllKeywords(activeLangs_);
          keywordSets_.push_back(static_cast<uint8_t>(keywordSetNumber(version)));
          out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::KeywordSet, out_.toks.size(), keywordSets_.back(), 0});
        } else {
          diags_.report(DiagId::PpUnknownKeywordVersion, spanOf(s.loc(i + 1), TokenKind::StringLiteral))
              .arg(version)
              .label("not a known keyword set")
              .help("known sets: \"1364-1995\", \"1364-2001\", \"1364-2005\", \"VAMS-2.3\", \"VAMS-2.4\", \"VAMS-2023\"");
        }
        return i + 1;
      }
      case Directive::EndKeywords:
        if (keywordDepth_ == 0) return directiveError(dirLoc, dirName, "it has no matching `begin_keywords (IEEE 1364-2005 19.11)", i);
        --keywordDepth_;
        keywordsOpened_.pop_back();
        if (!langStack_.empty()) {
          excluded_ = versionStack_.back();
          versionStack_.pop_back();
          activeLangs_ = langStack_.back();
          allReserved_ = !excluded_.any() && reservesAllKeywords(activeLangs_);
          langStack_.pop_back();
          keywordSets_.pop_back();
          out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::KeywordSet, out_.toks.size(), keywordSets_.empty() ? defaultSet() : keywordSets_.back(), 0});
        }
        return i;
      case Directive::Timescale: {
        // `timescale <unit> / <precision>: 1, 10 or 100 of s, ms, us, ns, ps, fs (19.8). The
        // lexer skips the operands (they are not expression syntax); they are read from the text.
        uint32_t off = sm_.offsetOf(SourceLoc{dirLoc}) + static_cast<uint32_t>(dirName.size()) + 1;
        size_t end = text.find('\n', off);
        std::string_view rest = text.substr(off, end == std::string_view::npos ? std::string_view::npos : end - off);
        auto quantity = [&](size_t& i, int32_t& exponent) -> bool {
          while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
          int32_t magnitude = -1;
          if (rest.substr(i, 3) == "100") magnitude = 2, i += 3;
          else if (rest.substr(i, 2) == "10") magnitude = 1, i += 2;
          else if (rest.substr(i, 1) == "1") magnitude = 0, i += 1;
          if (magnitude < 0) return false;
          while (i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
          static constexpr std::pair<std::string_view, int32_t> units[] = {{"ms", -3}, {"us", -6}, {"ns", -9}, {"ps", -12}, {"fs", -15}, {"s", 0}};
          for (const auto& [name, exp] : units)
            if (rest.substr(i, name.size()) == name && (i + name.size() >= rest.size() || !isIdentChar(rest[i + name.size()]))) {
              i += name.size();
              exponent = exp + magnitude;
              return true;
            }
          return false;
        };
        size_t i = 0;
        int32_t unit = 0, precision = 0;
        bool ok = quantity(i, unit);
        while (ok && i < rest.size() && (rest[i] == ' ' || rest[i] == '\t')) ++i;
        ok = ok && i < rest.size() && rest[i] == '/';
        if (ok) ++i;
        ok = ok && quantity(i, precision);
        if (!ok || precision > unit) {
          diags_.report(DiagId::PpExpected, spanOf(dirLoc, TokenKind::TickIdentifier))
              .arg(ok ? "a precision that is not coarser than the time unit" : "a time unit and a precision such as `1ns / 10ps`")
              .arg(dirName)
              .label("1, 10 or 100 of s, ms, us, ns, ps or fs, the precision at most the unit");
          return eol;
        }
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::Timescale, out_.toks.size(), unit, precision});
        return eol;
      }
      case Directive::DefaultTransition: {
        // `default_transition <time>: the rise and fall time of a transition() that gives
        // none (LRM 10.3). The operand is read from the text, like the one of `timescale`;
        // sema applies it (and refuses it inside a module).
        uint32_t off = sm_.offsetOf(SourceLoc{dirLoc}) + static_cast<uint32_t>(dirName.size()) + 1;
        size_t end = text.find('\n', off);
        std::string_view rest = text.substr(off, end == std::string_view::npos ? std::string_view::npos : end - off);
        if (size_t c = rest.find("//"); c != std::string_view::npos) rest = rest.substr(0, c);
        while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) rest.remove_prefix(1);
        while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\t' || rest.back() == '\r')) rest.remove_suffix(1);
        double value = 0.0;
        bool ok = !rest.empty();
        if (ok) {
          std::string num(rest);
          double scale = 1.0;
          static constexpr std::pair<char, double> scales[] = {{'T', 1e12}, {'G', 1e9}, {'M', 1e6}, {'K', 1e3}, {'k', 1e3}, {'m', 1e-3}, {'u', 1e-6}, {'n', 1e-9}, {'p', 1e-12}, {'f', 1e-15}, {'a', 1e-18}};
          for (const auto& [ch, f] : scales)
            if (num.size() > 1 && num.back() == ch) {
              scale = f;
              num.pop_back();
              break;
            }
          std::erase(num, '_');
          char* stop = nullptr;
          value = std::strtod(num.c_str(), &stop);
          ok = stop && *stop == 0 && !num.empty() && value >= 0.0;
          value *= scale;
        }
        if (!ok) {
          diags_.report(DiagId::PpExpected, spanOf(dirLoc, TokenKind::TickIdentifier))
              .arg("a non-negative transition time such as `1n`").arg(dirName).label("the default rise and fall time of transition()");
          return eol;
        }
        uint64_t bits = std::bit_cast<uint64_t>(value);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::DefaultTransition, out_.toks.size(), static_cast<int32_t>(static_cast<uint32_t>(bits)), static_cast<int32_t>(static_cast<uint32_t>(bits >> 32))});
        return eol;
      }
      case Directive::Resetall:
        // No operand: the rest of the line is source text (19.6 restricts nothing there).
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module (IEEE 1364-2005 19.6)", i);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::Resetall, out_.toks.size(), 0, 0});
        return i;
      case Directive::DefaultNettype: {
        // The operand may be on the next line (19.2).
        uint32_t op = i + 1;
        if (op >= s.n || s.kinds[op] == TokenKind::Eof) return directiveError(dirLoc, dirName, "a net type or `none` follows (IEEE 1364-2005 19.2)", i);
        TokenKind k = s.kinds[op];
        std::string_view word = textAt(s.loc(op), k);
        bool ok = k == TokenKind::KwWire || k == TokenKind::KwTri || k == TokenKind::KwTri0 || k == TokenKind::KwTri1 || k == TokenKind::KwWand ||
                  k == TokenKind::KwTriand || k == TokenKind::KwWor || k == TokenKind::KwTrior || k == TokenKind::KwTrireg || k == TokenKind::KwUwire ||
                  (k == TokenKind::Identifier && word == "none");
        if (!ok) return directiveError(s.loc(op), dirName, "`" + std::string(word) + "` is not a net type: wire, tri, tri0, tri1, wand, triand, wor, trior, trireg, uwire or none (IEEE 1364-2005 19.2)", op);
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module (IEEE 1364-2005 19.2)", op);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::DefaultNettype, out_.toks.size(), static_cast<int32_t>(k == TokenKind::Identifier ? TokenKind::Identifier : k), 0});
        return op;
      }
      case Directive::UnconnectedDrive: {
        uint32_t op = i + 1;
        TokenKind k = op < s.n ? s.kinds[op] : TokenKind::Eof;
        if (k != TokenKind::KwPull0 && k != TokenKind::KwPull1) return directiveError(dirLoc, dirName, "`pull0` or `pull1` follows (IEEE 1364-2005 19.9)", k == TokenKind::Eof ? i : op);
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module (IEEE 1364-2005 19.9)", op);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::UnconnectedDrive, out_.toks.size(), static_cast<int32_t>(k), 0});
        return op;
      }
      case Directive::NounconnectedDrive:
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module (IEEE 1364-2005 19.9)", i);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::NoUnconnectedDrive, out_.toks.size(), 0, 0});
        return i;
      case Directive::DefaultDecayTime:
      case Directive::DefaultTriregStrength: {   // Annex D.1, D.2
        const bool decay = d == Directive::DefaultDecayTime;
        uint32_t op = i + 1;
        TokenKind k = op < s.n ? s.kinds[op] : TokenKind::Eof;
        std::string num(k == TokenKind::Eof ? std::string_view() : textAt(s.loc(op), k));
        std::erase(num, '_');
        bool number = (k == TokenKind::IntLiteral && num.find_first_not_of("0123456789") == std::string::npos) || (decay && k == TokenKind::RealLiteral);
        bool ok = number || (decay && k == TokenKind::Identifier && num == "infinite");
        double value = number ? std::strtod(num.c_str(), nullptr) : -1.0;
        if (!ok || (!decay && value > 250.0))
          return directiveError(op > eol ? dirLoc : s.loc(op), dirName, decay ? "a time or `infinite` follows (IEEE 1364-2005 Annex D.1)" : "an integer from 0 to 250 follows (IEEE 1364-2005 Annex D.2)", op > eol ? i : eol);
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written outside a module: it holds for the modules that follow it (IEEE 1364-2005 Annex D)", op);
        uint64_t bits = std::bit_cast<uint64_t>(value);
        if (decay) out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::DecayTime, out_.toks.size(), static_cast<int32_t>(static_cast<uint32_t>(bits)), static_cast<int32_t>(static_cast<uint32_t>(bits >> 32))});
        else out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::TriregStrength, out_.toks.size(), static_cast<int32_t>(value), 0});
        return op;
      }
      case Directive::DelayModePath:
      case Directive::DelayModeDistributed:
      case Directive::DelayModeUnit:
      case Directive::DelayModeZero:   // Annex D.3 to D.6
        if (insideModule()) return directiveError(dirLoc, dirName, "it is written before the declaration of the module it controls (IEEE 1364-2005 Annex D)", i);
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::DelayMode, out_.toks.size(), 1 + static_cast<int32_t>(d) - static_cast<int32_t>(Directive::DelayModePath), 0});
        return i;
      case Directive::Celldefine:
      case Directive::Endcelldefine:
        out_.marks.push_back(TokenStream::Mark{d == Directive::Celldefine ? TokenStream::Mark::Celldefine : TokenStream::Mark::EndCelldefine, out_.toks.size(), 0, 0});
        return i;
      case Directive::Pragma: {
        // `pragma name ...: a pragma this tool does not know has no effect (19.10).
        // `pragma protect is clause 28's (protected envelopes): src/pp/protect.cpp. Its
        // operands are read from the text: the lexer does not tokenize a line that
        // announces encoded data, nor the encoded lines after it.
        size_t p = sm_.offsetOf(SourceLoc{dirLoc}) + dirName.size() + 1;
        while (p < text.size() && (text[p] == ' ' || text[p] == '\t')) ++p;
        if (text.substr(p, 7) == "protect" && (p + 7 >= text.size() || !isIdentChar(text[p + 7]))) return protectDirective(text, s, i, p + 7, depth);
        if (!hasOperand) return directiveError(dirLoc, dirName, "a pragma name follows (IEEE 1364-2005 19.10)", i);
        // The standard pragmas `reset <names>` and `resetall` (19.10.1): `protect` is the only
        // pragma name with a state here.
        if (std::string_view name = textAt(s.loc(i + 1), s.kinds[i + 1]); protector_ && (name == "reset" || name == "resetall")) {
          bool affected = name == "resetall";
          for (uint32_t k = i + 2; k <= eol; ++k) affected = affected || textAt(s.loc(k), s.kinds[k]) == "protect";
          if (affected) protector_->reset();
        }
        return eol;
      }
      case Directive::Line: {
        // `line number "filename" level, alone on its line (19.7).
        auto fail = [&](const char* why) { return directiveError(dirLoc, dirName, why, eol); };
        if (eol < i + 3) return fail("it takes a line number, a file name in quotes and a level (IEEE 1364-2005 19.7)");
        std::string_view num = textAt(s.loc(i + 1), s.kinds[i + 1]);
        if (s.kinds[i + 1] != TokenKind::IntLiteral || num.find_first_not_of("0123456789") != std::string_view::npos || num.find_first_not_of('0') == std::string_view::npos)
          return fail("the line number is a positive integer (IEEE 1364-2005 19.7)");
        if (s.kinds[i + 2] != TokenKind::StringLiteral) return fail("the file name is a string in quotes (IEEE 1364-2005 19.7)");
        std::string_view level = textAt(s.loc(i + 3), s.kinds[i + 3]);
        if (s.kinds[i + 3] != TokenKind::IntLiteral || (level != "0" && level != "1" && level != "2")) return fail("the level is 0, 1 or 2 (IEEE 1364-2005 19.7)");
        if (eol != i + 3) return fail("nothing follows the level on the line (IEEE 1364-2005 19.7)");
        // Nor a comment: the rest of the line is blank.
        uint32_t off = sm_.offsetOf(SourceLoc{s.loc(i + 3)}) + static_cast<uint32_t>(level.size());
        for (uint32_t p = off; p < text.size() && text[p] != '\n'; ++p)
          if (text[p] != ' ' && text[p] != '\t' && text[p] != '\r') return fail("nothing follows the level on the line, not even a comment (IEEE 1364-2005 19.7)");
        // The lines after it are numbered from `num`, in the file named (`__LINE__, `__FILE__).
        std::string_view fname = textAt(s.loc(i + 2), s.kinds[i + 2]);
        if (fname.size() >= 2) fname = fname.substr(1, fname.size() - 2);
        sm_.addLineDirective(sm_.fileOf(SourceLoc{dirLoc}), sm_.lineCol(SourceLoc{dirLoc}).line, std::strtoull(std::string(num).c_str(), nullptr, 10), std::string(fname));
        return eol;
      }
      case Directive::DefaultDiscipline: {
        // `default_discipline [discipline [qualifier [scope]]] (Verilog-AMS 10.2): the
        // discipline of nets declared without one from here on (with a qualifier, only
        // those of that net type); the bare directive clears every default. The operands
        // are read from the text of the line; sema applies the defaults.
        uint32_t off = sm_.offsetOf(SourceLoc{dirLoc}) + static_cast<uint32_t>(dirName.size()) + 1;
        size_t end = text.find('\n', off);
        std::string_view rest = text.substr(off, end == std::string_view::npos ? std::string_view::npos : end - off);
        if (size_t c = rest.find("//"); c != std::string_view::npos) rest = rest.substr(0, c);
        std::vector<std::string> words;
        for (size_t p = 0; p < rest.size();) {
          while (p < rest.size() && (rest[p] == ' ' || rest[p] == '\t' || rest[p] == '\r')) ++p;
          size_t b = p;
          while (p < rest.size() && rest[p] != ' ' && rest[p] != '\t' && rest[p] != '\r') ++p;
          if (p > b) words.emplace_back(rest.substr(b, p - b));
        }
        if (words.size() > 3) return directiveError(dirLoc, dirName, "a discipline, a qualifier and a scope at most (Verilog-AMS 10.2)", eol);
        int32_t disc = -1, qual = -1;
        if (!words.empty()) {
          std::string d = words[0][0] == '\\' ? words[0].substr(1) : words[0];
          out_.markTexts.push_back(d);
          disc = static_cast<int32_t>(out_.markTexts.size() - 1);
        }
        if (words.size() > 1) {
          static constexpr std::string_view kQualifiers[] = {"integer", "real", "reg", "wreal", "wire", "tri", "tri0", "tri1", "supply0", "supply1",
                                                             "wand", "triand", "wor", "trior", "trireg", "uwire"};
          if (std::find(std::begin(kQualifiers), std::end(kQualifiers), words[1]) == std::end(kQualifiers))
            return directiveError(dirLoc, dirName, "the qualifier `" + words[1] + "` is not a net type or `integer`, `real`, `reg`, `wreal` (Verilog-AMS 10.2)", eol);
          out_.markTexts.push_back(words[1]);
          qual = static_cast<int32_t>(out_.markTexts.size() - 1);
        }
        if (disc >= 0 && opts_.language == Language::VerilogA)   // LRM C.4: every net of Verilog-A has a discipline of its own
          diags_.report(DiagId::PpNotPortable, spanOf(dirLoc, TokenKind::TickIdentifier)).arg("the directive `default_discipline").arg("Verilog-A (LRM C.4)").label("declare the discipline of each net");
        out_.marks.push_back(TokenStream::Mark{TokenStream::Mark::DefaultDiscipline, out_.toks.size(), disc, qual});
        return eol;
      }
      default:
        // EXTEND(directive): recognised in tokens.def but marked not implemented.
        diags_.report(DiagId::PpUnsupportedDirective, spanOf(dirLoc, TokenKind::TickIdentifier)).arg(dirName).label("ignored");
        return eol;
    }
  }

  // The text of a macro argument as written (white space inside it kept as one space).
  std::string argText(const Seq& s, const std::vector<uint32_t>& toks) {
    std::string r;
    for (size_t k = 0; k < toks.size(); ++k) {
      uint32_t at = sm_.spelling(SourceLoc{s.loc(toks[k])}).raw;
      if (k > 0) {
        uint32_t prev = sm_.spelling(SourceLoc{s.loc(toks[k - 1])}).raw;
        if (at > prev + tokenLength(s.kinds[toks[k - 1]], sm_.ptr(SourceLoc{prev}))) r += ' ';
      }
      r += textAt(at, s.kinds[toks[k]]);
    }
    return r;
  }
  // Tokens of text made by a macro (a `" string, a `` join): a file of their own.
  void lexText(const std::string& text, std::vector<TokenKind>& kinds, std::vector<uint32_t>& locs) {
    FileId f = sm_.addVirtualFile("<macro text>", text);
    const RawTokens& raw = host_.tokens(f);
    const TokenKind* k = raw.toks.col<RawTokens::Kind>();
    const uint32_t* off = raw.toks.col<RawTokens::Offset>();
    uint32_t base = sm_.loc(f, 0).raw;
    for (uint32_t i = 0; i < raw.size() && k[i] != TokenKind::Eof; ++i) {
      kinds.push_back(k[i]);
      locs.push_back(base + off[i]);
    }
  }
  // `` joins the tokens on its two sides into one (IEEE 1800-2017 22.5.1).
  void joinPasted(std::vector<TokenKind>& kinds, std::vector<uint32_t>& locs) {
    std::vector<TokenKind> k2;
    std::vector<uint32_t> l2;
    for (size_t t = 0; t < kinds.size(); ++t) {
      if (kinds[t] != TokenKind::MacroPaste) {
        k2.push_back(kinds[t]);
        l2.push_back(locs[t]);
        continue;
      }
      if (k2.empty() || t + 1 >= kinds.size() || kinds[t + 1] == TokenKind::MacroPaste) continue;
      std::string text(textAt(l2.back(), k2.back()));
      text += textAt(locs[t + 1], kinds[t + 1]);
      k2.pop_back();
      l2.pop_back();
      lexText(text, k2, l2);
      ++t;
    }
    kinds.swap(k2);
    locs.swap(l2);
  }
  bool isDefined(std::string_view name) const {
    name = identName(name);
    return macros_.contains(std::string(name)) || (vamsEnable_ && isPredefinedMacro(name));
  }
  static int keywordSetRank(std::string_view v) {
    if (v == "1364-1995") return 1;
    if (v == "1364-2001" || v == "1364-2001-noconfig") return 2;
    if (v == "1364-2005") return 3;
    return 4;   // the Verilog-AMS sets
  }

  uint32_t directiveError(uint32_t loc, std::string_view name, const std::string& why, uint32_t ret) {
    diags_.report(DiagId::PpDirectiveRule, spanOf(loc, TokenKind::TickIdentifier)).arg(name).arg(why);
    return ret;
  }
  // Whether the tokens emitted so far leave us inside a module or primitive.
  bool insideModule() {
    const TokenKind* k = out_.toks.col<TokenStream::Kind>();
    for (uint32_t n = out_.toks.size(); scanned_ < n; ++scanned_) {
      TokenKind t = k[scanned_];
      if (t == TokenKind::KwModule || t == TokenKind::KwMacromodule || t == TokenKind::KwPrimitive || t == TokenKind::KwParamset) ++moduleDepth_;
      else if (t == TokenKind::KwConfig && (scanned_ == 0 || k[scanned_ - 1] != TokenKind::Colon)) ++moduleDepth_;   // not the `:config` of a use clause
      else if ((t == TokenKind::KwEndmodule || t == TokenKind::KwEndprimitive || t == TokenKind::KwEndparamset || t == TokenKind::KwEndconfig) && moduleDepth_ > 0) --moduleDepth_;
    }
    return moduleDepth_ > 0;
  }
  // A `pragma protect directive (IEEE 1364-2005 clause 28): the interpreter reads it, and a
  // decryption envelope up to its end_protected; the cleartext of the envelope's data blocks
  // is preprocessed as a file of its own, marked protected in the SourceManager (diagnostics,
  // dumps and VPI keep it hidden). Returns the index of the last token consumed.
  uint32_t protectDirective(std::string_view text, const Seq& s, uint32_t i, size_t args, uint32_t depth) {
    if (!protector_) protector_ = std::make_unique<protect::Protector>(&keys_, protect::licenseLibraries(opts_.licenseLibraries, opts_.runs));
    uint32_t last = i;
    while (args != std::string_view::npos) {
      std::vector<protect::Problem> problems;
      protect::Protector::Action act = protector_->directive(text, args, problems);
      reportProtect(problems, s.base);
      while (last + 1 < s.n && s.kinds[last + 1] != TokenKind::Eof && s.locs[last + 1] < act.resume) ++last;
      if (!act.envelope) return last;
      SourceLoc envelope{s.base + static_cast<uint32_t>(act.envelopeBegin)};
      if (act.decrypted && !act.cleartext.empty()) {
        if (depth + 1 > kMaxIncludeDepth) {
          diags_.report(DiagId::ProtectStructure, DiagSpan::source(SourceRange{envelope, SourceLoc{envelope.raw + 15}})).arg("envelopes are nested more than " + std::to_string(kMaxIncludeDepth) + " deep");
        } else {
          FileId f = sm_.addVirtualFile("<protected>", std::move(act.cleartext));
          sm_.markProtected(f, envelope);
          for (protect::Viewport& v : act.viewports) sm_.addViewport(f, std::move(v.object), std::move(v.access));
          processFile(f, depth + 1);
        }
      }
      problems.clear();
      args = protector_->leave(text, problems);
      reportProtect(problems, s.base);
    }
    return last;
  }
  void reportProtect(const std::vector<protect::Problem>& problems, uint32_t base) {
    static constexpr DiagId kIds[] = {DiagId::ProtectSyntax, DiagId::ProtectNoKey, DiagId::ProtectDecrypt, DiagId::ProtectMethod, DiagId::ProtectEncoding,
                                      DiagId::ProtectDigest, DiagId::ProtectStructure, DiagId::ProtectNotLicensed, DiagId::ProtectViewport, DiagId::ProtectEncryption};
    for (const protect::Problem& p : problems) {
      uint32_t b = base + static_cast<uint32_t>(p.offset);
      diags_.report(kIds[static_cast<size_t>(p.kind)], DiagSpan::source(SourceRange{SourceLoc{b}, SourceLoc{b + static_cast<uint32_t>(std::max<size_t>(p.length, 1))}})).arg(p.message);
    }
  }

  // ---- macro expansion ----------------------------------------------------------------
  // Expands the macro invoked at s[i]; returns the index of the last token of the call.
  uint32_t expandCall(const Seq& s, uint32_t i, const ExpCtx& ctx) {
    uint32_t tick = s.loc(i);
    std::string name(identName(textAt(tick, TokenKind::TickIdentifier).substr(1)));
    auto it = macros_.find(name);
    if ((name == "__LINE__" || name == "__FILE__") && (it == macros_.end() || it->second->predefined)) {
      // LRM 10.7: the current line and file of the source (as `line renumbered them; the
      // file as it was opened), defined afresh at each use.
      SourceLoc at{tick};
      FileId file = sm_.fileOf(at);
      uint64_t line = sm_.lineCol(at).line;
      std::string path = sm_.path(file);
      if (auto [name2, number] = sm_.presumed(file, static_cast<uint32_t>(line)); true) line = number, path = std::string(name2);
      std::string body;
      if (name == "__LINE__") {
        body = std::to_string(line);
      } else {
        body = "\"";
        for (char ch : path) body += ch == '\\' || ch == '"' ? std::string("\\") + ch : std::string(1, ch);
        body += "\"";
      }
      macros_.erase(name);
      FileId f = sm_.addVirtualFile("<predefined>", "`define " + name + " " + body + "\n");
      processFile(f, 0);
      it = macros_.find(name);
      if (it != macros_.end()) it->second->predefined = true;
    }
    if (it == macros_.end() && vamsEnable_ && isPredefinedMacro(name)) {   // used as text: 1
      FileId f = sm_.addVirtualFile("<predefined>", "`define " + name + " 1\n");
      processFile(f, 0);
      it = macros_.find(name);
      it->second->predefined = true;
    }
    if (it == macros_.end()) {
      auto b = diags_.report(DiagId::PpUndefinedMacro, spanOf(tick, TokenKind::TickIdentifier));
      b.arg(name).label("not defined at this point");
      std::string guess = suggestion(name);
      if (!guess.empty()) b.help("did you mean `" + guess + "`?");
      else b.help("define it with `define " + name + " ..., or pass `-D " + name + "` on the command line");
      return i;
    }
    const std::shared_ptr<MacroDef> held = it->second;   // a file that its text includes may define it anew
    MacroDef& def = *held;
    if (macroTokens_ > kMaxMacroTokens) return i;   // reported
    DiagSpan callSpan = spanOf(tick, TokenKind::TickIdentifier);
    DiagSpan defSpan = spanOf(def.nameLoc.raw, TokenKind::Identifier);
    uint32_t last = i;
    std::vector<std::vector<uint32_t>> args;   // token indices into s, per argument
    if (def.functionLike) {
      if (i + 1 >= s.n || s.kinds[i + 1] != TokenKind::LParen) {
        diags_.report(DiagId::PpMacroArgs, callSpan).arg(name).arg(static_cast<long long>(def.params.size())).arg(0LL)
            .label("used without an argument list").secondary(defSpan, "macro defined with parameters here");
        return i;
      }
      // A comma inside parentheses, braces or brackets of an actual does not separate
      // actuals: `F({a, b}, c[1:0]) has two (IEEE 1800-2017 22.5.1 states it; 1364 19.3.1
      // names parentheses, and a concatenation is no less one expression).
      uint32_t j = i + 2, parens = 1, nest = 0;
      args.emplace_back();
      for (; j < s.n && s.kinds[j] != TokenKind::Eof; ++j) {
        TokenKind k = s.kinds[j];
        if (k == TokenKind::LParen) ++parens;
        if (k == TokenKind::RParen && --parens == 0) break;
        if (k == TokenKind::LBrace || k == TokenKind::LBracket) ++nest;
        if ((k == TokenKind::RBrace || k == TokenKind::RBracket) && nest > 0) --nest;
        if (k == TokenKind::Comma && parens == 1 && nest == 0) args.emplace_back();
        else args.back().push_back(j);
      }
      if (j >= s.n || s.kinds[j] != TokenKind::RParen) {
        diags_.report(DiagId::PpExpected, callSpan).arg("`)` to close the argument list").arg(name).label("argument list starts here");
        // Resume at the end of the statement: the rest of the source is not the argument.
        for (last = i + 2; last + 1 < s.n && s.kinds[last] != TokenKind::Semi && s.kinds[last] != TokenKind::Eof;) ++last;
        return last > i ? last - 1 : i;
      }
      last = j;
      if (def.params.empty() && args.size() == 1 && args[0].empty()) args.clear();   // `F()
      if (args.size() != def.params.size()) {
        diags_.report(DiagId::PpMacroArgs, callSpan).arg(name).arg(static_cast<long long>(def.params.size())).arg(static_cast<long long>(args.size()))
            .label("wrong number of arguments").secondary(defSpan, "macro defined here");
        return last;
      }
    }
    if (def.expanding || ctx.depth >= kMaxMacroDepth) {
      diags_.report(DiagId::PpRecursiveMacro, callSpan).arg(name).label("recursive use").secondary(defSpan, "macro defined here")
          .note("macros are expanded by text substitution, so a macro can never refer to itself");
      return last;
    }

    // Substitute parameters, then rescan the result (so nested macro calls expand).
    std::vector<TokenKind> kinds;
    std::vector<uint32_t> locs;
    std::vector<bool> fromArg;   // the token came from an actual argument
    auto paramOf = [&](size_t t) {
      if (def.functionLike && (def.kinds[t] == TokenKind::Identifier || isKeyword(def.kinds[t]))) {
        std::string_view txt = textAt(def.locs[t], def.kinds[t]);
        return static_cast<size_t>(std::find(def.params.begin(), def.params.end(), txt) - def.params.begin());
      }
      return def.params.size();
    };
    bool pasted = false;
    for (size_t t = 0; t < def.kinds.size(); ++t) {
      size_t param = paramOf(t);
      if (def.kinds[t] == TokenKind::MacroQuote) {
        // `"...`": a string literal of the text up to the closing `", formals substituted
        // and `\`" written as \" (IEEE 1800-2017 22.5.1).
        std::string str = "\"";
        size_t u = t + 1;
        for (; u < def.kinds.size() && def.kinds[u] != TokenKind::MacroQuote; ++u) {
          if (u > t + 1) {   // the white space between two tokens of the definition
            uint32_t prevEnd = def.locs[u - 1] + tokenLength(def.kinds[u - 1], sm_.ptr(SourceLoc{def.locs[u - 1]}));
            if (def.locs[u] > prevEnd) str += ' ';
          }
          size_t pu = paramOf(u);
          if (def.kinds[u] == TokenKind::MacroEscQuote) str += "\\\"";
          else if (pu < def.params.size()) str += argText(s, args[pu]);
          else str += textAt(def.locs[u], def.kinds[u]);
        }
        str += "\"";
        lexText(str, kinds, locs);
        t = u;
        continue;
      }
      if (def.kinds[t] == TokenKind::MacroPaste) {
        kinds.push_back(TokenKind::MacroPaste);
        locs.push_back(def.locs[t]);
        pasted = true;
        continue;
      }
      macroTokens_ += param < def.params.size() ? args[param].size() : 1;
      if (macroTokens_ > kMaxMacroTokens) {
        diags_.report(DiagId::PpMacroTooLarge, callSpan).arg(static_cast<long long>(kMaxMacroTokens)).label("in the expansion of this macro").secondary(defSpan, "macro defined here");
        return last;
      }
      if (param < def.params.size()) {
        for (uint32_t a : args[param]) {
          kinds.push_back(s.kinds[a]);
          locs.push_back(sm_.spelling(SourceLoc{s.loc(a)}).raw);
          fromArg.resize(kinds.size(), false);
          fromArg.back() = true;
        }
      } else {
        kinds.push_back(def.kinds[t]);
        locs.push_back(def.locs[t]);
      }
    }
    if (pasted) {
      joinPasted(kinds, locs);
      fromArg.assign(kinds.size(), false);
    }
    fromArg.resize(kinds.size(), false);
    ExpCtx inner;
    inner.inMacro = true;
    inner.call.begin = mapLoc(tick, ctx);
    uint32_t lastLoc = sm_.spelling(SourceLoc{s.loc(last)}).raw;
    inner.call.end = SourceLoc{lastLoc + tokenLength(s.kinds[last], sm_.ptr(SourceLoc{lastLoc}))};
    inner.macroName = def.nameLoc;
    inner.depth = ctx.depth + 1;

    def.expanding = true;
    Seq body{kinds.data(), locs.data(), static_cast<uint32_t>(kinds.size()), 0};
    for (uint32_t t = 0; t < body.n && macroTokens_ <= kMaxMacroTokens; ++t) {
      if (body.kinds[t] == TokenKind::TickIdentifier) {
        std::string_view inName = textAt(body.loc(t), TokenKind::TickIdentifier).substr(1);
        if (inName == "include" && t + 1 < body.n && body.kinds[t + 1] == TokenKind::StringLiteral) {
          // `include in a macro's text: the expansion is part of the text stream (IEEE 1364
          // 19.3.1), so the file is included where the macro is used (LRM 10.7 then numbers
          // its lines as its own).
          std::string_view quoted = textAt(body.loc(t + 1), TokenKind::StringLiteral);
          std::string incName(quoted.substr(1, quoted.size() >= 2 && quoted.back() == '"' ? quoted.size() - 2 : quoted.size() - 1));
          DiagSpan nameSpan = spanOf(body.loc(t + 1), TokenKind::StringLiteral);
          if (curDepth_ + 1 > kMaxIncludeDepth)
            diags_.report(DiagId::PpIncludeDepth, nameSpan).arg(static_cast<long long>(kMaxIncludeDepth)).label("this include is nested too deeply");
          else
            includeFile(curFile_.valid() ? curFile_ : sm_.fileOf(SourceLoc{body.loc(t)}), incName, nameSpan, SourceLoc{body.loc(t)}, curDepth_);
          ++t;
          continue;
        }
        if (kDirectiveMap.find(inName) != kNone32)   // EXTEND(directive): directives inside macro bodies
          diags_.report(DiagId::PpUnsupportedDirective, spanOf(body.loc(t), TokenKind::TickIdentifier)).arg(inName).label("directives inside a macro body are ignored");
        else if (fromArg[t]) {
          // A call written in an actual argument: the argument is expanded as it would be
          // where it was written (IEEE 1364 19.3.1 takes the C preprocessor's model: each
          // actual is macro-expanded before it is substituted), so this macro's own
          // recursion guard does not apply to it: `MAX(`MAX(a, b), c) is no recursion.
          def.expanding = false;
          t = expandCall(body, t, inner);
          def.expanding = true;
        } else
          t = expandCall(body, t, inner);
        continue;
      }
      emit(body.kinds[t], mapLoc(body.loc(t), inner));
    }
    def.expanding = false;
    return last;
  }

  SourceManager& sm_;
  const PpOptions& opts_;
  const std::vector<std::string>* fileDirs_ = nullptr;   // PpOptions::fileIncludeDirs of the source file being read
  const PpHost& host_;
  DiagSink& diags_;
  TokenStream& out_;
  FileId curFile_;            // the file processFile is reading, and its include depth
  uint32_t curDepth_ = 0;
  uint64_t macroTokens_ = 0;   // made by macros so far
  std::map<std::string, std::shared_ptr<MacroDef>> macros_;
  protect::KeyRing keys_;                         // --protect-keys, --protect-key, --protect-iv
  std::unique_ptr<protect::Protector> protector_;   // made at the first `pragma protect   // cold: touched only at directives and macro calls
  uint8_t activeLangs_;
  uint32_t scanned_ = 0, moduleDepth_ = 0;   // insideModule()
  bool allReserved_ = false;
  std::vector<uint32_t> keywordsOpened_;   // where
  uint32_t keywordDepth_ = 0;       // `begin_keywords directives not yet ended (recognised or not)
  std::vector<uint8_t> keywordSets_;   // per open `begin_keywords region: its set reserves the Verilog-AMS words
  bool vamsEnable_ = false;    // __VAMS_ENABLE__ is defined (LRM 10.5): Verilog-AMS and Verilog-A   // every keyword is reserved in the active language (true for Verilog-AMS)
  std::vector<uint8_t> langStack_;
  // The keywords an earlier 1364 version did not have are identifiers under its
  // `begin_keywords (19.11, Tables 19-2 to 19-4).
  std::bitset<256> excluded_;
  std::vector<std::bitset<256>> versionStack_;
  int32_t defaultSet() const { return opts_.std.starts_with("VAMS-") ? keywordSetNumber(opts_.std) : 1; }
  void setVersionExclusions(std::string_view version) {
    excluded_.reset();
    static constexpr std::string_view k2001[] = {"automatic", "cell", "config", "design", "endconfig", "endgenerate", "generate", "genvar", "incdir", "include",
                                                 "instance", "liblist", "library", "localparam", "noshowcancelled", "pulsestyle_ondetect", "pulsestyle_onevent",
                                                 "showcancelled", "signed", "unsigned", "use"};
    static constexpr std::string_view kConfig[] = {"cell", "config", "design", "endconfig", "incdir", "include", "instance", "liblist", "library", "use"};
    auto drop = [&](std::string_view w) {
      for (size_t k = kFirstKeyword; k < kNumTokens; ++k)
        if (kTokenInfo[k].spelling == w) excluded_.set(k);
    };
    for (size_t k = kFirstKeyword; k < kNumTokens; ++k)   // an earlier Verilog-AMS set: without the words added since
      if (keywordSetNumber(version) > 1 && !inKeywordSet(kTokenInfo[k].spelling, true, keywordSetNumber(version))) excluded_.set(k);
    if (version == "1364-1995") {
      for (std::string_view w : k2001) drop(w);
      drop("uwire");
    } else if (version == "1364-2001") {
      drop("uwire");
    } else if (version == "1364-2001-noconfig") {
      for (std::string_view w : kConfig) drop(w);
      drop("uwire");
    }
  }
};

}  // namespace

void preprocess(SourceManager& sm, FileId root, const PpOptions& options, const PpHost& host, DiagSink& diags,
                TokenStream& out) {
  Preprocessor(sm, options, host, diags, out).run(root);
}

}  // namespace vams
