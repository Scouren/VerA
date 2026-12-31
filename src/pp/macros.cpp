// Preprocessor: text macros (IEEE 1364-2005 19.3, Verilog-AMS LRM 10.4, 10.5 and 10.7). The
// text of a macro is kept as tokens; a call puts the tokens of its actual arguments in the
// place of the formals and hands the result to scan(), so that it is read like source text.
// Every token made that way gets an expansion location, which leads back to the call.
// See preprocessor_impl.h.
#include <algorithm>
#include <cstring>

#include "preprocessor_impl.h"
#include "vams/lex/token_tables.h"

namespace vams {

constexpr uint32_t kMaxMacroDepth = 4096;  // a chain of distinct macros (a macro that uses itself is refused at once)

// ---- `define and `undef ------------------------------------------------------------------------
// `define name text, `define name(formal, ...) text: the text goes to the end of the line
uint32_t Preprocessor::define(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i), nameAt = i + 1;
  if (last == i || !isName(s.kinds[nameAt])) {
    expected(s, i, "a macro name", "define").label("name missing after this directive");
    return last;
  }
  const std::string_view name = identName(text(s, nameAt));  // `define \n is `define n (3.7.1)
  if (kDirectiveMap.find(name) != kNone32)
    return broken(
        s, i, nameAt,
        "`" + std::string(name) + "` is a compiler directive; it cannot be a macro name (IEEE 1364-2005 19.3.1)", last);
  // With formals only if `(` touches the name: `define F(x) against `define F (x)
  uint32_t t = nameAt + 1;
  std::vector<std::string_view> formals;
  const bool functionLike = kindAt(s, t) == TK::LParen && s.loc(t) == s.loc(nameAt) + text(s, nameAt).size();
  if (functionLike && !readFormals(s, t, last, formals)) return last;
  if (t <= last && isName(s.kinds[t]) && text(s, t).starts_with("__VAMS_") && opts_.language != Language::Verilog)
    return broken(
        s, i, t,
        "the macro text cannot begin with `__VAMS_`: those names are the predefined Verilog-AMS macros (LRM 10.4)",
        last);

  const uint32_t n = last + 1 - t;
  TK* const kinds = macroMemory_.array<TK>(n);
  uint32_t* const locs = macroMemory_.array<uint32_t>(n);
  uint8_t* const flags = macroMemory_.array<uint8_t>(n);
  std::copy_n(s.kinds + t, n, kinds);
  for (uint32_t k = 0; k < n; ++k) locs[k] = s.loc(t + k);
  markLineStarts(s, t, n, flags);
  static constexpr TokenSet k1800Forms{TK::MacroQuote, TK::MacroEscQuote, TK::MacroPaste};  // (22.5.1)
  const bool forms = std::ranges::any_of(kinds, kinds + n, [](TK k) { return k1800Forms.has(k); });
  if (forms && opts_.std.starts_with("1364-"))
    diags_.report(DiagId::PpNotPortable, span(s, nameAt))
        .arg("the macro text form `\"`, `\\`\"` or ``` `` ``` (IEEE 1800-2017 22.5.1)")
        .arg("IEEE " + opts_.std)
        .label("this macro uses it");

  MacroDef* const def = macroMemory_.make<MacroDef>();
  *def = MacroDef{.nameLoc = SourceLoc{s.loc(nameAt)},
                  .functionLike = functionLike,
                  .plain = formals.empty() && !forms,
                  .n = n,
                  .kinds = kinds,
                  .locs = locs,
                  .flags = flags};
  if (!def->plain) {
    std::string_view* const names = macroMemory_.array<std::string_view>(formals.size());
    std::ranges::copy(formals, names);
    def->formals = {names, formals.size()};
    uint32_t* const formal = macroMemory_.array<uint32_t>(n);
    for (uint32_t k = 0; k < n; ++k) {
      const auto f = isName(kinds[k]) ? std::ranges::find(formals, textAt(locs[k], kinds[k])) : formals.end();
      formal[k] = f == formals.end() ? kNone32 : static_cast<uint32_t>(f - formals.begin());
    }
    def->formal = formal;
    for (uint32_t k = 0, quotes = 0; k < n; ++k) {
      quotes += kinds[k] == TK::MacroQuote;
      def->joins |= kinds[k] == TK::MacroPaste && quotes % 2 == 0;
    }
  }
  MacroDef*& slot = macros_[name];
  if (slot)
    diags_.report(DiagId::PpMacroRedefined, span(s, nameAt))
        .arg(name)
        .label("redefined here")
        .secondary(spanAt(slot->nameLoc.raw, TK::Identifier), "previous definition")
        .help("use `undef " + std::string(name) + " first if the change is intended");
  slot = def;
  return last;
}

// Which of the n tokens from `t` on start a line of a macro's text. (In the text of another macro:
// none, since a `define there ends with its line.)
void Preprocessor::markLineStarts(const Seq& s, uint32_t t, uint32_t n, uint8_t* flags) const {
  std::fill_n(flags, n, uint8_t{0});
  if (s.inMacro() || n == 0) return;
  const char* const source = sm_.text(file_).data();
  const char* const end = source + s.locs[t + n - 1];
  auto nextLine = [&](const char* from) {
    return static_cast<const char*>(std::memchr(from, '\n', static_cast<size_t>(end - from)));
  };
  const char* line = nextLine(source + s.locs[t - 1]);
  for (uint32_t k = 0; line != nullptr; ++k) {
    const char* const token = source + s.locs[t + k];
    if (token < line) continue;
    flags[k] = Seq::StartsLine;
    line = nextLine(token);
  }
}

// (formal {, formal}): simple identifiers (19.3.1, A.9.3). `t`: the `(`, then the first token
// after the `)`. False if there is none on the line.
bool Preprocessor::readFormals(const Seq& s, uint32_t& t, uint32_t last, std::vector<std::string_view>& formals) {
  const uint32_t nameAt = t - 1;
  bool wantName = true;
  for (++t; t <= last && s.kinds[t] != TK::RParen; ++t) {
    const std::string_view word = text(s, t);
    if (wantName && isName(s.kinds[t]) && word[0] != '\\') {
      if (std::ranges::contains(formals, word))
        expected(s, t, "parameter names that differ", "define").label("this name is taken");
      formals.push_back(word);
      wantName = false;
    } else if (!wantName && s.kinds[t] == TK::Comma) {
      wantName = true;
    } else {
      expected(s, t, wantName ? "a parameter name (a simple identifier)" : "`,` between parameter names", "define")
          .label(wantName ? "not a simple identifier" : "a comma is missing before this");
    }
  }
  if (t > last) {
    expected(s, nameAt, "`)` to close the parameter list", "define");
    return false;
  }
  if (wantName && !formals.empty())
    expected(s, t, "a parameter name (a simple identifier)", "define").label("a name is missing before this");
  ++t;
  return true;
}

uint32_t Preprocessor::undef(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i);
  if (last == i || !isName(s.kinds[i + 1])) {
    expected(s, i, "a macro name", "undef").label("name missing after this directive");
    return last;
  }
  const std::string_view name = identName(text(s, i + 1));
  if (isPredefined(name)) {
    diags_.report(DiagId::PpPredefinedMacro, span(s, i + 1))
        .arg("`undef`")
        .arg(name)
        .label("it stays defined (LRM 10.4)");
  } else if (const auto m = macros_.find(name); m != macros_.end()) {
    macros_.erase(m);
  } else {
    diags_.report(DiagId::PpUndefUnknown, span(s, i + 1))
        .arg(name)
        .label("no `define of it is in force here (IEEE 1364-2005 19.3.2)");
  }
  return i + 1;
}

// ---- predefined macros ---------------------------------------------------------------------------
// LRM 10.7: `__LINE__, `__FILE__. LRM 10.5, in Verilog-AMS and its analog subset: __VAMS_ENABLE__;
// __VAMS_COMPACT_MODELING__, which says that every compact modeling extension is supported
// (Annex G, Table G.3); and "a predefined macro so that the module can conditionally include
// (or exclude) portions of the source text specific to a particular simulator": __VAMSC__.
bool Preprocessor::isPredefined(std::string_view name) const {
  if (name == "__LINE__" || name == "__FILE__") return true;
  return opts_.language != Language::Verilog &&
         (name == "__VAMS_ENABLE__" || name == "__VAMS_COMPACT_MODELING__" || name == "__VAMSC__");
}

bool Preprocessor::isDefined(std::string_view name) const {
  name = identName(name);
  return macros_.contains(name) || isPredefined(name);
}

// The definition of a predefined macro for its use at token i.
Preprocessor::MacroDef* Preprocessor::predefined(std::string_view name, const Seq& s, uint32_t i) {
  std::string value = "1";
  if (name == "__LINE__" || name == "__FILE__") {
    // "The current input line": in a macro's text, that of the call. As `line renumbered it.
    const auto [path, line] = sm_.presumed(file_, sm_.lineCol(useOf(s, i)).line);
    if (name == "__LINE__") {
      value = std::to_string(line);
    } else {
      value = "\"";
      for (const char c : path) value += c == '\\' || c == '"' ? std::string{'\\', c} : std::string{c};
      value += "\"";
    }
  }
  const FileId file = sm_.addVirtualFile("<predefined>", std::string(name) + " " + value);
  const RawTokens& raw = host_.tokens(file);
  const auto valueLoc = sm_.loc(file, raw.toks.at<RawTokens::Offset>(1)).raw;
  MacroDef* const def = macroMemory_.make<MacroDef>();
  *def = MacroDef{.nameLoc = sm_.loc(file, 0),
                  .n = 1,
                  .kinds = macroMemory_.make<TK>(raw.toks.at<RawTokens::Kind>(1)),
                  .locs = macroMemory_.make<uint32_t>(valueLoc),
                  .flags = macroMemory_.make<uint8_t>(uint8_t{0})};
  return def;
}

// ---- expansion -----------------------------------------------------------------------------------
// Replaces the macro call at token i; returns its last token.
uint32_t Preprocessor::expandCall(const Seq& s, uint32_t i) {
  const std::string_view name = identName(directiveName(s, i));
  MacroDef* def = nullptr;
  if (const auto m = macros_.find(name); m != macros_.end())
    def = m->second;
  else if (isPredefined(name))
    def = predefined(name, s, i);
  if (!def) {
    const std::string guess = suggestion(name);
    const std::string unknown(name);
    diags_.report(DiagId::PpUndefinedMacro, span(s, i))
        .arg(name)
        .label("not defined at this point")
        .help(guess.empty()
                  ? "define it with `define " + unknown + " ..., or pass `-D " + unknown + "` on the command line"
                  : "did you mean `" + guess + "`?");
    return i;
  }
  Arguments& args = arguments_;
  args.of.clear();
  args.last = i;
  if (def->functionLike && !readArguments(s, i, name, *def, args)) return args.last;
  const uint32_t last = args.last;
  if (def->expanding || s.from.depth >= kMaxMacroDepth) {
    diags_.report(DiagId::PpRecursiveMacro, span(s, i))
        .arg(name)
        .label("recursive use")
        .secondary(spanAt(def->nameLoc.raw, TK::Identifier), "macro defined here")
        .note("macros are expanded by text substitution, so a macro can never refer to itself");
    return last;
  }
  if (expanding_ == texts_.size()) texts_.emplace_back();
  Text& substituted = texts_[expanding_];
  if (def->plain)
    macroTokens_ += def->n;
  else
    substitute(s, *def, args, substituted);
  if (tooManyTokens()) {
    diags_.report(DiagId::PpMacroTooLarge, span(s, i))
        .arg(static_cast<long long>(kMaxMacroTokens))
        .label("in the expansion of this macro")
        .secondary(spanAt(def->nameLoc.raw, TK::Identifier), "macro defined here");
    return last;
  }
  Expansion from{.macro = def, .call = {}, .depth = s.from.depth + 1};
  from.call.begin = mapLoc(s, i);
  from.call.end = SourceLoc{s.loc(last) + static_cast<uint32_t>(text(s, last).size())};
  ++expanding_;
  def->expanding = true;
  scan(def->plain ? Seq{def->kinds, def->locs, def->n, 0, def->flags, from}
                  : Seq{substituted.col<0>(), substituted.col<1>(), substituted.size(), 0, substituted.col<2>(), from});
  def->expanding = false;
  --expanding_;
  return last;
}

// ( actual {, actual} ) after the macro name at i. A comma inside parentheses, braces or brackets
// of an actual does not separate actuals: `F({a, b}, c[1:0]) has two (IEEE 1800-2017 22.5.1 states
// it; 1364 19.3.1 names parentheses, and a concatenation is no less one expression).
bool Preprocessor::readArguments(const Seq& s, uint32_t i, std::string_view name, const MacroDef& def,
                                 Arguments& args) {
  auto wrongCount = [&](size_t given, const char* label, const char* where) {
    diags_.report(DiagId::PpMacroArgs, span(s, i))
        .arg(name)
        .arg(static_cast<long long>(def.formals.size()))
        .arg(static_cast<long long>(given))
        .label(label)
        .secondary(spanAt(def.nameLoc.raw, TK::Identifier), where);
    return false;
  };
  if (kindAt(s, i + 1) != TK::LParen)
    return wrongCount(0, "used without an argument list", "macro defined with parameters here");
  static constexpr TokenSet kSeparators{TK::LParen,   TK::RParen, TK::LBrace,   TK::AposBrace,
                                        TK::LBracket, TK::RBrace, TK::RBracket, TK::Comma};
  uint32_t parens = 1, brackets = 0, first = i + 2, t = first;
  for (; t < s.n && s.kinds[t] != TK::Eof; ++t) {
    const TK k = s.kinds[t];
    if (!kSeparators.has(k)) continue;
    if (k == TK::LParen)
      ++parens;
    else if (k == TK::RParen && --parens == 0)
      break;
    else if (k == TK::LBrace || k == TK::AposBrace || k == TK::LBracket)
      ++brackets;
    else if ((k == TK::RBrace || k == TK::RBracket) && brackets > 0)
      --brackets;
    else if (k == TK::Comma && parens == 1 && brackets == 0) {
      args.of.emplace_back(first, t);
      first = t + 1;
    }
  }
  if (kindAt(s, t) != TK::RParen) {
    expected(s, i, "`)` to close the argument list", name).label("argument list starts here");
    // Go on at the end of the statement: the rest of the source is not the argument.
    for (t = i + 2; t + 1 < s.n && s.kinds[t] != TK::Semi && s.kinds[t] != TK::Eof;) ++t;
    args.last = t - 1;
    return false;
  }
  args.last = t;
  if (t > i + 2 || !def.formals.empty()) args.of.emplace_back(first, t);  // `F() of a macro without formals has none
  return args.of.size() == def.formals.size() ||
         wrongCount(args.of.size(), "wrong number of arguments", "macro defined here");
}

// The text of `def` with the actual arguments in place of the formals.
void Preprocessor::substitute(const Seq& s, const MacroDef& def, const Arguments& args, Text& out) {
  out.clear();
  uint64_t made = macroTokens_;
  for (uint32_t t = 0; t < def.n && made <= kMaxMacroTokens; ++t) {
    if (const uint32_t formal = def.formal[t]; formal != kNone32) {
      const auto [first, last] = args.of[formal];
      uint8_t flags = Seq::FromArgument | def.flags[t];
      for (uint32_t a = first; a < last; ++a, flags = Seq::FromArgument) out.push(s.kinds[a], s.loc(a), flags);
      made += last - first;
    } else if (def.kinds[t] == TK::MacroQuote) {
      t = static_cast<uint32_t>(quoted(s, def, args, t, out));
    } else {
      out.push(def.kinds[t], def.locs[t], def.flags[t]);
      ++made;
    }
  }
  macroTokens_ = made;
  if (def.joins) joinPasted(out);
}

// `"...`" from token t on: a string literal of the text up to the closing `", formals substituted
// and `\`" written as \" (IEEE 1800-2017 22.5.1). Returns the closing token.
size_t Preprocessor::quoted(const Seq& s, const MacroDef& def, const Arguments& args, size_t t, Text& out) {
  std::string string = "\"";
  auto append = [&](uint32_t loc, TK kind, uint32_t& end) {  // with the white space before it as one blank
    const std::string_view token = textAt(loc, kind);
    if (end != 0 && loc > end) string += ' ';
    string += token;
    end = loc + static_cast<uint32_t>(token.size());
  };
  uint32_t end = 0;
  for (++t; t < def.n && def.kinds[t] != TK::MacroQuote; ++t) {
    if (def.formal[t] == kNone32 && def.kinds[t] != TK::MacroEscQuote) {
      append(def.locs[t], def.kinds[t], end);
      continue;
    }
    if (end != 0 && def.locs[t] > end) string += ' ';
    end = def.locs[t] + static_cast<uint32_t>(textAt(def.locs[t], def.kinds[t]).size());
    if (def.formal[t] == kNone32) {
      string += "\\\"";
      continue;
    }
    const auto [first, last] = args.of[def.formal[t]];
    uint32_t actualEnd = 0;
    for (uint32_t a = first; a < last; ++a) append(s.loc(a), s.kinds[a], actualEnd);
  }
  lexText(string + "\"", out);
  return t;
}

// `` joins the tokens on its two sides into one (IEEE 1800-2017 22.5.1).
void Preprocessor::joinPasted(Text& text) {
  Text joined;
  for (uint32_t t = 0; t < text.size(); ++t) {
    if (text.at<0>(t) != TK::MacroPaste) {
      joined.push(text.at<0>(t), text.at<1>(t), text.at<2>(t));
      continue;
    }
    if (joined.empty() || t + 1 == text.size() || text.at<0>(t + 1) == TK::MacroPaste) continue;
    const uint32_t before = joined.size() - 1;
    std::string both(textAt(joined.at<1>(before), joined.at<0>(before)));
    both += textAt(text.at<1>(t + 1), text.at<0>(t + 1));
    joined.clear();
    joined.grow(before);  // all but the last row, as they are
    lexText(both, joined);
    ++t;
  }
  text = std::move(joined);
}

// The tokens of a text that a macro made: they stand in a file of their own.
void Preprocessor::lexText(const std::string& text, Text& out) {
  const FileId file = sm_.addVirtualFile("<macro text>", text);
  const RawTokens& raw = host_.tokens(file);
  const uint32_t base = sm_.loc(file, 0).raw;
  for (uint32_t t = 0; t + 1 < raw.size(); ++t)
    out.push(raw.toks.at<RawTokens::Kind>(t), base + raw.toks.at<RawTokens::Offset>(t), 0);
}

// The name closest to `name`, for "did you mean"; "" if none is close. (Among equals the last in
// the alphabet: the order of the hash table must not show.)
std::string Preprocessor::suggestion(std::string_view name) const {
  std::pair<size_t, std::string_view> best{name.size() < 6 ? 1 : 2, ""};
  auto consider = [&](std::string_view candidate) {
    const size_t distance = editDistance(name, candidate);
    if (distance != 0 && (distance < best.first || (distance == best.first && candidate > best.second)))
      best = {distance, candidate};
  };
  for (const auto& [macro, def] : macros_) consider(macro);
  for (const std::string_view directive : kDirectives) consider(directive);
  return std::string(best.second);
}

}  // namespace vams
