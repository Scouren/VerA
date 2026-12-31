// The preprocessor class, private to src/pp/. A file and the text of a macro are both a
// sequence of raw tokens (Seq) and go through one loop, scan(): directives act, macro calls
// are replaced by the tokens of their text, everything else is copied to the output.
//
//   preprocessor.cpp   start here: files, `include, the loop, `ifdef groups, the output
//   directives.cpp     the other directives, except `define and `undef
//   macros.cpp         `define, `undef and macro expansion
//   protect.cpp        `pragma protect (its own class, vams/pp/protect.h)
#pragma once
#include <array>
#include <deque>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "vams/base/arena.h"
#include "vams/pp/preprocessor.h"
#include "vams/pp/protect.h"

namespace vams {

constexpr uint64_t kMaxMacroTokens =
    uint64_t(1) << 24;  // all that macros make of a source: 40 that each use the one before twice would make 2^40
constexpr uint32_t kMaxIncludeDepth =
    1024;  // "finite" (IEEE 1364 19.5); bounded by the stack of the thread that preprocesses

// Where a design element begins and ends. (`use lib.cell:config` begins none.)
inline constexpr TokenSet kElementOpen{TokenKind::KwModule,    TokenKind::KwMacromodule, TokenKind::KwConnectmodule,
                                       TokenKind::KwPrimitive, TokenKind::KwParamset,    TokenKind::KwConfig};
inline constexpr TokenSet kElementClose{TokenKind::KwEndmodule, TokenKind::KwEndprimitive, TokenKind::KwEndparamset,
                                        TokenKind::KwEndconfig};

class Preprocessor {
 public:
  Preprocessor(SourceManager& sm, const PpOptions& options, const PpHost& host, DiagSink& diags, TokenStream& out)
      : sm_(sm), opts_(options), host_(host), diags_(diags), out_(out) {}

  void run(FileId root);

 private:
  using TK = TokenKind;
  using Mark = TokenStream::Mark;

  // The text of a `define: its tokens, as columns. All of it lives in macroMemory_, so a macro
  // whose text is being read stays readable when that text undefines it.
  struct MacroDef {
    SourceLoc nameLoc;
    bool functionLike = false;
    bool plain = true;   // no formal, no `" and no ``: the text is used as it stands
    bool joins = false;  // there is a `` in the text, outside `"..`"
    bool expanding = false;
    std::span<const std::string_view> formals = {};
    uint32_t n = 0;  // tokens
    const TK* kinds = nullptr;
    const uint32_t* locs = nullptr;    // where each token is written (a file location)
    const uint8_t* flags = nullptr;    // Seq::Flag
    const uint32_t* formal = nullptr;  // the formal a token names, or kNone32; not of a plain one
  };
  // The macro whose text is being read; for the text of a file, `macro` is null.
  struct Expansion {
    MacroDef* macro = nullptr;
    SourceRange call;  // begin may be an expansion location (nested calls); end is a file location
    uint32_t depth = 0;
  };
  // The tokens being read: a file's (loc = base + offset) or a macro's (base = 0).
  struct Seq {
    enum Flag : uint8_t {
      FromArgument = 1,
      StartsLine = 2
    };  // came from an actual argument; first token of a line of the macro's text
    const TK* kinds;
    const uint32_t* locs;
    uint32_t n;
    uint32_t base = 0;
    const uint8_t* flags = nullptr;  // a macro's text only
    Expansion from = {};
    uint32_t loc(uint32_t i) const { return base + locs[i]; }
    bool inMacro() const { return from.macro != nullptr; }
  };
  struct Conditional {  // an open `ifdef or `ifndef
    uint32_t loc;
    bool parentActive, taken, active, sawElse;
  };
  // The words that are reserved: `as` maps every token kind to itself, or a keyword to Identifier.
  struct KeywordSet {
    std::array<TK, kNumTokens> as;
    bool all;         // nothing is mapped: columns can be copied
    uint8_t number;   // keywordSetNumber (base/language.h)
    uint32_t opened;  // where the `begin_keywords is
  };

  // ---- preprocessor.cpp ---------------------------------------------------------------
  void processFile(FileId file, uint32_t depth);
  void scan(const Seq& s);
  uint32_t directive(Directive d, const Seq& s, uint32_t i);  // these return the index of the last token consumed
  uint32_t openConditional(Directive d, const Seq& s, uint32_t i);
  uint32_t nextGroup(Directive d, const Seq& s, uint32_t i);
  uint32_t endConditional(const Seq& s, uint32_t i);
  uint32_t include(const Seq& s, uint32_t i);
  void includeFile(const std::string& name, DiagSpan nameSpan, SourceLoc at);
  bool active() const { return conditionals_->empty() || conditionals_->back().active; }

  void copyRun(const Seq& s, uint32_t from, uint32_t to);
  void emit(TK k, SourceLoc loc);
  void joinNumbers();
  std::pair<uint32_t, SourceLoc> joinedNumber(uint32_t t);
  void mark(Mark::Kind kind, int32_t a = 0, int32_t b = 0) { out_.marks.push_back(Mark{kind, out_.toks.size(), a, b}); }
  void markReal(Mark::Kind kind, double value);
  bool insideModule();

  // ---- directives.cpp --------------------------------------------------------------------
  uint32_t beginKeywords(const Seq& s, uint32_t i);
  uint32_t endKeywords(const Seq& s, uint32_t i);
  void releaseWords();
  void releaseWords(uint32_t from, uint32_t to);
  uint32_t timescale(const Seq& s, uint32_t i);
  uint32_t defaultTransition(const Seq& s, uint32_t i);
  uint32_t defaultDiscipline(const Seq& s, uint32_t i);
  uint32_t badOperand(const Seq& s, uint32_t i, const std::string& why);
  uint32_t defaultNettype(const Seq& s, uint32_t i);
  uint32_t unconnectedDrive(const Seq& s, uint32_t i);
  uint32_t defaultDecayTime(const Seq& s, uint32_t i);
  uint32_t defaultTriregStrength(const Seq& s, uint32_t i);
  uint32_t line(const Seq& s, uint32_t i);
  uint32_t pragma(const Seq& s, uint32_t i);
  uint32_t protectPragma(const Seq& s, uint32_t i, size_t args);
  void report(const std::vector<protect::Problem>& problems, uint32_t base);
  // A directive that stands outside modules and has no operand here: records it.
  uint32_t plainMark(const Seq& s, uint32_t i, Mark::Kind kind, const char* rule, int32_t a = 0);
  KeywordSet keywordSet(std::string_view version, uint8_t langs) const;

  // ---- macros.cpp ------------------------------------------------------------------------
  uint32_t define(const Seq& s, uint32_t i);
  bool readFormals(const Seq& s, uint32_t& t, uint32_t last, std::vector<std::string_view>& formals);
  void markLineStarts(const Seq& s, uint32_t t, uint32_t n, uint8_t* flags) const;
  uint32_t undef(const Seq& s, uint32_t i);
  bool isDefined(std::string_view name) const;
  bool isPredefined(std::string_view name) const;
  MacroDef* predefined(std::string_view name, const Seq& s, uint32_t i);
  uint32_t expandCall(const Seq& s, uint32_t i);
  struct Arguments {
    std::vector<std::pair<uint32_t, uint32_t>> of;  // per actual argument: its tokens [first, last) of the calling text
    uint32_t last = 0;                              // the `)`
  };
  bool readArguments(const Seq& s, uint32_t i, std::string_view name, const MacroDef& def, Arguments& args);
  // The tokens a macro call is replaced by: kind, location, Seq::Flag.
  using Text = MultiArray<TK, uint32_t, uint8_t>;
  void substitute(const Seq& s, const MacroDef& def, const Arguments& args, Text& out);
  size_t quoted(const Seq& s, const MacroDef& def, const Arguments& args, size_t t, Text& out);
  void joinPasted(Text& text);
  void lexText(const std::string& text, Text& out);
  std::string suggestion(std::string_view name) const;
  bool tooManyTokens() const { return macroTokens_ > kMaxMacroTokens; }  // reported; what follows is not read

  // ---- small helpers -----------------------------------------------------------------------
  std::string_view textAt(uint32_t loc, TK k) const {
    const char* p = sm_.ptr(SourceLoc{loc});
    return std::string_view(p, tokenLength(k, p));
  }
  std::string_view text(const Seq& s, uint32_t i) const { return textAt(s.loc(i), s.kinds[i]); }
  std::string_view directiveName(const Seq& s, uint32_t i) const { return text(s, i).substr(1); }
  static std::string_view unquoted(
      std::string_view string) {  // without its quotes (the second is missing in an unterminated one)
    string.remove_prefix(1);
    if (string.ends_with('"')) string.remove_suffix(1);
    return string;
  }
  TK kindAt(const Seq& s, uint32_t i) const { return i < s.n ? s.kinds[i] : TK::Eof; }
  static bool isName(TK k) { return k == TK::Identifier || isKeyword(k); }
  // The place of a token in the output: in a macro's text, with the macro call it comes from.
  SourceLoc mapLoc(const Seq& s, uint32_t i) {
    const SourceLoc at{s.loc(i)};
    return s.inMacro() ? sm_.makeExpansion(at, s.from.call, s.from.macro->nameLoc) : at;
  }
  // Where the source uses token i: of a macro's text, the outermost call.
  SourceLoc useOf(const Seq& s, uint32_t i) const {
    SourceLoc at = s.inMacro() ? s.from.call.begin : SourceLoc{s.loc(i)};
    while (const ExpansionInfo* e = sm_.expansion(at)) at = e->callBegin;
    return at;
  }
  DiagSpan spanAt(uint32_t loc, TK k) const {
    return DiagSpan::source(SourceRange{SourceLoc{loc}, SourceLoc{loc + tokenLength(k, sm_.ptr(SourceLoc{loc}))}});
  }
  DiagSpan span(const Seq& s, uint32_t i) {
    return DiagSpan::source(SourceRange{mapLoc(s, i), SourceLoc{s.loc(i) + static_cast<uint32_t>(text(s, i).size())}});
  }
  // "expected <what> after `<directive>`" (VA0102), at token `at`.
  DiagSink::Builder expected(const Seq& s, uint32_t at, std::string_view what, std::string_view after) {
    auto b = diags_.report(DiagId::PpExpected, span(s, at));
    b.arg(what).arg(after);
    return b;
  }
  // A rule of the directive at `i` is broken (VA1100), shown at token `at`. Returns `last`.
  uint32_t broken(const Seq& s, uint32_t i, uint32_t at, const std::string& why, uint32_t last) {
    diags_.report(DiagId::PpDirectiveRule, span(s, at)).arg(directiveName(s, i)).arg(why);
    return last;
  }
  uint32_t lastOnLine(const Seq& s, uint32_t i) const;

  SourceManager& sm_;
  const PpOptions& opts_;
  const PpHost& host_;
  DiagSink& diags_;
  TokenStream& out_;

  // The file being read.
  FileId file_;
  uint32_t depth_ = 0;
  std::vector<Conditional>* conditionals_ = nullptr;  // open in it; a macro's text can open and close them too (19.3.1)
  const std::vector<std::string>* fileDirs_ = nullptr;  // PpOptions::fileIncludeDirs of the source file

  struct NameHash {
    size_t operator()(std::string_view name) const { return hashString(name); }
  };
  std::unordered_map<std::string_view, MacroDef*, NameHash> macros_;  // (the names stand in the source texts)
  Arena macroMemory_;
  Arguments arguments_;       // of the call at hand, until its text is made; kept for reuse
  std::deque<Text> texts_;    // of the calls being expanded, innermost last; kept for reuse
  size_t expanding_ = 0;      // how many of them
  uint64_t macroTokens_ = 0;  // made by macros so far

  std::vector<KeywordSet> keywords_;        // the default, then one per open `begin_keywords
  uint32_t scanned_ = 0, moduleDepth_ = 0;  // insideModule()

  protect::KeyRing keys_;                          // --protect-keys, --protect-key, --protect-iv
  std::unique_ptr<protect::Protector> protector_;  // made at the first `pragma protect
};

}  // namespace vams
