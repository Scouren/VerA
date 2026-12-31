// Preprocessor: files, `include, the loop over their tokens, `ifdef groups and the output
// (IEEE 1364-2005 clause 19, Verilog-AMS LRM clause 10). See preprocessor_impl.h.
#include "preprocessor_impl.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <tuple>

#include "vams/lex/token_tables.h"
#include "vams/simd/kernels.h"
#include "vams/source/file_table.h"

namespace vams {

void Preprocessor::run(FileId root) {
  out_.toks.clear();
  out_.marks.clear();
  out_.files.assign(1, root);
  // --std=1364-xxxx: that standard's keyword set is the default one (19.11).
  const bool std = opts_.std.starts_with("1364-") || opts_.std == "VAMS-2.3" || opts_.std == "VAMS-2.4";
  keywords_.push_back(keywordSet(std ? opts_.std : "", langBit(opts_.language)));
  keywords_[0].number = static_cast<uint8_t>(opts_.std.starts_with("VAMS-") ? keywordSetNumber(opts_.std) : 1);
  if (keywords_[0].number > 1) mark(Mark::KeywordSet, keywords_[0].number);

  // The keys of protected envelopes come from the command line only (clause 28 leaves key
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
      const size_t eq = d.find('=');
      text += "`define " + d.substr(0, eq) + " " + (eq == std::string::npos ? "1" : d.substr(eq + 1)) + "\n";
    }
    processFile(sm_.addVirtualFile("<command line>", text), 0);
  }
  if (!opts_.fileIncludeDirs.empty())
    if (auto it = opts_.fileIncludeDirs.find(absolutePath(sm_.path(root)).lexically_normal().string());
        it != opts_.fileIncludeDirs.end())
      fileDirs_ = &it->second;
  processFile(root, 0);
  // A `begin_keywords still open here held to the end, across files (IEEE 1364-2005 19.11, LRM 10.6).
  for (size_t i = 1; i < keywords_.size(); ++i)
    diags_.report(DiagId::PpKeywordRegionOpen, spanAt(keywords_[i].opened, TK::TickIdentifier))
        .label("this one")
        .help("close it with `end_keywords: each pair must match (IEEE 1364-2005 19.11)");
  joinNumbers();
  out_.toks.push(TK::Eof, sm_.loc(root, static_cast<uint32_t>(sm_.text(root).size())).raw);
}

// ---- files -----------------------------------------------------------------------------------
void Preprocessor::processFile(FileId file, uint32_t depth) {
  std::vector<Conditional> conditionals;
  const FileId outerFile = std::exchange(file_, file);
  const uint32_t outerDepth = std::exchange(depth_, depth);
  std::vector<Conditional>* const outerConditionals = std::exchange(conditionals_, &conditionals);
  const RawTokens& raw = host_.tokens(file);
  scan(Seq{raw.toks.col<RawTokens::Kind>(), raw.toks.col<RawTokens::Offset>(), raw.size(), sm_.loc(file, 0).raw});
  file_ = outerFile;
  depth_ = outerDepth;
  conditionals_ = outerConditionals;
  for (const Conditional& c : conditionals)
    diags_.report(DiagId::PpUnterminatedConditional, spanAt(c.loc, TK::TickIdentifier))
        .arg(textAt(c.loc, TK::TickIdentifier).substr(1))
        .label("opened here, never closed")
        .help("add `endif` before the end of this file");
}

// `include "file" (19.5)
uint32_t Preprocessor::include(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i);
  if (last == i || s.kinds[i + 1] != TK::StringLiteral) {
    expected(s, i, "a file name in double quotes", "include").label("file name missing");
    return last;
  }
  const std::string name(unquoted(text(s, i + 1)));
  if (name.empty()) {
    expected(s, i + 1, "the name of a file", "include").label("this string is empty");
    return last;
  }
  if (last > i + 1 && !s.inMacro())  // (the text of a macro is on one line whatever it holds)
    return broken(s, i, i + 2, "only white space or a comment follows the file name on its line (IEEE 1364-2005 19.5)",
                  last);
  if (depth_ + 1 > kMaxIncludeDepth)
    diags_.report(DiagId::PpIncludeDepth, span(s, i + 1))
        .arg(static_cast<long long>(kMaxIncludeDepth))
        .label("this include is nested too deeply")
        .note("a file that includes itself, directly or through others, causes this");
  else
    includeFile(name, span(s, i + 1), SourceLoc{s.loc(i)});
  return i + 1;
}

// `discipline.h`, `disciplines.va`, `constants.vh`, ...: the standard file meant, or "".
static std::string_view standardFile(std::string_view name) {
  const size_t dot = name.find('.');
  if (dot == std::string_view::npos) return {};
  const std::string_view stem = name.substr(0, dot), ext = name.substr(dot + 1);
  if (ext != "h" && ext != "va" && ext != "vh" && ext != "vams" && ext != "inc") return {};
  if (stem == "discipline" || stem == "disciplines") return "disciplines.vams";
  if (stem == "constant" || stem == "constants") return "constants.vams";
  return {};
}

// Looks for the file beside the one that includes it, then in its own directories
// (fileIncludeDirs), then in those of -I.
void Preprocessor::includeFile(const std::string& name, DiagSpan nameSpan, SourceLoc at) {
  std::vector<std::string> directories;
  if (name.starts_with('/')) {
    directories.emplace_back();
  } else {
    const std::string& self = sm_.path(file_);
    directories.push_back(self.substr(0, self.find_last_of('/') + 1));  // "" in the current directory
    if (fileDirs_)
      for (const std::string& dir : *fileDirs_) directories.push_back(dir + "/");
    for (const std::string& dir : opts_.includeDirs) directories.push_back(dir + "/");
  }
  // The other spellings models use for the two standard files (LRM Annex D): a file of the
  // written name comes first, wherever it is; then the standard file.
  std::vector<std::string> candidates;
  for (const std::string& dir : directories) candidates.push_back(dir + name);
  if (const std::string standard(standardFile(name)); !standard.empty() && standard != name)
    for (const std::string& dir : directories) candidates.push_back(dir + standard);
  FileId file;
  for (const std::string& path : candidates) {
    file = host_.openFile(path);
    if (file.valid()) break;
  }
  if (!file.valid()) {
    std::string searched;
    for (const std::string& path : candidates) searched += (searched.empty() ? "" : ", ") + path;
    diags_.report(DiagId::PpIncludeNotFound, nameSpan)
        .arg(name)
        .label("no such file")
        .note("tried: " + searched)
        .help("add the directory that contains it with `-I <dir>`");
    return;
  }
  sm_.setIncludedFrom(file, at);
  if (!std::ranges::contains(out_.files, file)) out_.files.push_back(file);
  const std::vector<std::string>* const outer = fileDirs_;
  if (auto it = opts_.fileIncludeDirs.find(sm_.path(file)); it != opts_.fileIncludeDirs.end()) fileDirs_ = &it->second;
  processFile(file, depth_ + 1);
  fileDirs_ = outer;
}

// ---- the loop ----------------------------------------------------------------------------------
void Preprocessor::scan(const Seq& s) {
  for (uint32_t i = 0; i < s.n; ++i) {
    if (s.kinds[i] == TK::Eof || tooManyTokens()) return;
    if (s.kinds[i] == TK::TickIdentifier) {
      if (const uint32_t d = kDirectiveMap.find(directiveName(s, i)); d != kNone32) {
        i = directive(static_cast<Directive>(d), s, i);
      } else if (active()) {
        // A call written in an actual argument is expanded as it would be where it was written
        // (IEEE 1364 19.3.1 takes the C preprocessor's model: each actual is macro-expanded
        // before it is substituted), so `MAX(`MAX(a, b), c) is no recursion.
        MacroDef* const caller = s.inMacro() && (s.flags[i] & Seq::FromArgument) ? s.from.macro : nullptr;
        if (caller) caller->expanding = false;
        i = expandCall(s, i);
        if (caller) caller->expanding = true;
      }
      continue;
    }
    // A run of ordinary tokens: its end is found by a SIMD scan of the kind column.
    const auto end = static_cast<uint32_t>(simd::kernels().findEither(reinterpret_cast<const uint8_t*>(s.kinds), i, s.n,
                                                                      static_cast<uint8_t>(TK::Eof),
                                                                      static_cast<uint8_t>(TK::TickIdentifier)));
    if (active()) copyRun(s, i, end);
    i = end - 1;
  }
}

// EXTEND(directive): a new directive gets a `case` here and a row in tokens.def.
uint32_t Preprocessor::directive(Directive d, const Seq& s, uint32_t i) {
  switch (d) {
    case Directive::Ifdef:
    case Directive::Ifndef: return openConditional(d, s, i);
    case Directive::Elsif:
    case Directive::Else: return nextGroup(d, s, i);
    case Directive::Endif: return endConditional(s, i);
    default: break;
  }
  // In a skipped group only the directives above count (19.4). The text of a macro may hold them too.
  if (!active()) return d == Directive::Define ? lastOnLine(s, i) : i;
  switch (d) {
    case Directive::Ifdef:
    case Directive::Ifndef:
    case Directive::Elsif:
    case Directive::Else:
    case Directive::Endif: break;  // above
    case Directive::Define: return define(s, i);
    case Directive::Undef: return undef(s, i);
    case Directive::Include: return include(s, i);
    case Directive::BeginKeywords: return beginKeywords(s, i);
    case Directive::EndKeywords: return endKeywords(s, i);
    case Directive::Timescale: return timescale(s, i);
    case Directive::Resetall:
      return plainMark(s, i, Mark::Resetall, "it is written outside a module (IEEE 1364-2005 19.6)");
    case Directive::DefaultDiscipline: return defaultDiscipline(s, i);
    case Directive::DefaultTransition: return defaultTransition(s, i);
    case Directive::DefaultNettype: return defaultNettype(s, i);
    case Directive::Celldefine: return mark(Mark::Celldefine), i;
    case Directive::Endcelldefine: return mark(Mark::EndCelldefine), i;
    case Directive::Line: return line(s, i);
    case Directive::Pragma: return pragma(s, i);
    case Directive::UnconnectedDrive: return unconnectedDrive(s, i);
    case Directive::NounconnectedDrive:
      return plainMark(s, i, Mark::NoUnconnectedDrive, "it is written outside a module (IEEE 1364-2005 19.9)");
    case Directive::DefaultDecayTime: return defaultDecayTime(s, i);
    case Directive::DefaultTriregStrength: return defaultTriregStrength(s, i);
    case Directive::DelayModePath:
    case Directive::DelayModeDistributed:
    case Directive::DelayModeUnit:
    case Directive::DelayModeZero:  // Annex D.3 to D.6
      return plainMark(s, i, Mark::DelayMode,
                       "it is written before the declaration of the module it controls (IEEE 1364-2005 Annex D)",
                       1 + static_cast<int32_t>(d) - static_cast<int32_t>(Directive::DelayModePath));
    case Directive::Count_: break;
  }
  std::unreachable();
}

// The last token on the line of token i. In a file a backslash at its end continues a line
// (19.3.1); a macro's text knows its lines (Seq::StartsLine).
uint32_t Preprocessor::lastOnLine(const Seq& s, uint32_t i) const {
  if (s.inMacro()) {
    while (i + 1 < s.n && !(s.flags[i + 1] & Seq::StartsLine)) ++i;
    return i;
  }
  const std::string_view source = sm_.text(file_);
  size_t end = source.find('\n', s.locs[i]);
  while (end != std::string_view::npos && (source[end - 1] == '\\' || source.substr(end - 2, 2) == "\\\r"))
    end = source.find('\n', end + 1);
  while (kindAt(s, i + 1) != TK::Eof && s.locs[i + 1] < end) ++i;
  return i;
}

// ---- conditional compilation (19.4) ---------------------------------------------------------------
uint32_t Preprocessor::openConditional(Directive d, const Seq& s, uint32_t i) {
  const bool outer = active(), named = lastOnLine(s, i) > i && isName(s.kinds[i + 1]);
  if (!named) expected(s, i, "a macro name", directiveName(s, i)).label("name missing after this directive");
  const bool defined = named && isDefined(text(s, i + 1));
  const bool chosen = (d == Directive::Ifdef) == defined;
  conditionals_->push_back(Conditional{s.loc(i), outer, !outer || chosen, outer && chosen, false});
  return named ? i + 1 : i;
}

// `elsif NAME, `else
uint32_t Preprocessor::nextGroup(Directive d, const Seq& s, uint32_t i) {
  const bool named = d == Directive::Elsif && lastOnLine(s, i) > i && isName(s.kinds[i + 1]);
  if (conditionals_->empty() || conditionals_->back().sawElse) {
    diags_.report(DiagId::PpUnbalancedConditional, span(s, i))
        .arg(directiveName(s, i))
        .label("no open conditional here");
    return named ? i + 1 : i;
  }
  if (d == Directive::Elsif && !named)
    expected(s, i, "a macro name", "elsif").label("name missing after this directive");
  Conditional& c = conditionals_->back();
  c.sawElse = d == Directive::Else;
  c.active = c.parentActive && !c.taken && (d == Directive::Else || (named && isDefined(text(s, i + 1))));
  c.taken = c.taken || c.active;
  return named ? i + 1 : i;
}

uint32_t Preprocessor::endConditional(const Seq& s, uint32_t i) {
  if (conditionals_->empty())
    diags_.report(DiagId::PpUnbalancedConditional, span(s, i)).arg("endif").label("no open conditional here");
  else
    conditionals_->pop_back();
  return i;
}

// ---- the output ----------------------------------------------------------------------------------
// Appends the tokens [from, to), none of which is a directive or a macro call: two bulk column copies
// (in the location column of a file's tokens one add each) instead of a push per token.
void Preprocessor::copyRun(const Seq& s, uint32_t from, uint32_t to) {
  const KeywordSet& words = keywords_.back();
  const uint32_t count = to - from;
  // Verilog: a `<+` is two tokens there (see emit); such a run goes token by token.
  const bool contributions = opts_.language == Language::Verilog &&
                             std::memchr(s.kinds + from, static_cast<int>(TK::Contrib), count) != nullptr;
  if (contributions) {
    for (uint32_t t = from; t < to; ++t) emit(words.as[idx(s.kinds[t])], mapLoc(s, t));
    return;
  }
  const uint32_t at = out_.toks.grow(count);
  TK* kinds = out_.toks.col<TokenStream::Kind>() + at;
  uint32_t* locs = out_.toks.col<TokenStream::Loc>() + at;
  if (words.all) {
    std::memcpy(kinds, s.kinds + from, count);
  } else {
    for (uint32_t t = 0; t < count; ++t) kinds[t] = words.as[idx(s.kinds[from + t])];
  }
  if (s.inMacro())
    for (uint32_t t = 0; t < count; ++t) locs[t] = mapLoc(s, from + t).raw;
  else
    for (uint32_t t = 0; t < count; ++t) locs[t] = s.base + s.locs[from + t];
}

// `<+` is one token only where the language has contributions; in Verilog `a<+b` is `a < +b`.
// (A `begin_keywords region changes only which words are reserved, LRM 10.6: the file's language decides.)
void Preprocessor::emit(TK k, SourceLoc loc) {
  if (k != TK::Contrib || opts_.language != Language::Verilog) [[likely]] {
    out_.toks.push(k, loc.raw);
    return;
  }
  SourceLoc plus{sm_.spelling(loc).raw + 1};
  if (const ExpansionInfo* e = sm_.expansion(loc))
    plus = sm_.makeExpansion(plus, SourceRange{e->callBegin, e->callEnd}, e->macroName);
  out_.toks.push(TK::Lt, loc.raw);
  out_.toks.push(TK::Plus, plus.raw);
}

// A number whose digits are not beside its base (NumberBase): they come after a line end or a
// comment, or from another macro (LRM 2.6.1: "It shall be legal to macro substitute these three
// tokens"). Base and digits become one BasedLiteral; the marks move along.
void Preprocessor::joinNumbers() {
  const uint32_t n = out_.toks.size();
  TK* kinds = out_.toks.col<TokenStream::Kind>();
  uint32_t* locs = out_.toks.col<TokenStream::Loc>();
  const void* first = n ? std::memchr(kinds, static_cast<int>(TK::NumberBase), n) : nullptr;
  if (first == nullptr) return;
  uint32_t to = static_cast<uint32_t>(static_cast<const TK*>(first) - kinds);
  auto mark = std::ranges::upper_bound(out_.marks, to, {}, &Mark::token);
  for (uint32_t t = to; t < n; ++to) {
    for (; mark != out_.marks.end() && mark->token <= t; ++mark) mark->token = to;
    uint32_t taken = 1;
    SourceLoc loc{locs[t]};
    if (kinds[t] == TK::NumberBase) std::tie(taken, loc) = joinedNumber(t);
    kinds[to] = taken > 1 ? TK::BasedLiteral : kinds[t];
    locs[to] = loc.raw;
    t += taken;
  }
  for (; mark != out_.marks.end(); ++mark) mark->token = to;
  out_.toks.clear();
  out_.toks.grow(to);
}

// How many output tokens from the NumberBase at t on make one number, and where it is written:
// the base alone if no digits follow (it stays a NumberBase, which the parser reports).
std::pair<uint32_t, SourceLoc> Preprocessor::joinedNumber(uint32_t t) {
  const SourceLoc base{out_.toks.at<TokenStream::Loc>(t)};
  const std::pair<uint32_t, SourceLoc> alone{1, base};
  auto written = [&](uint32_t token) {
    return token < out_.toks.size() ? sm_.spelling(SourceLoc{out_.toks.at<TokenStream::Loc>(token)}).raw : 0;
  };
  auto length = [&](uint32_t token) {
    return static_cast<uint32_t>(textAt(written(token), out_.toks.at<TokenStream::Kind>(token)).size());
  };
  const uint32_t from = written(t + 1);
  if (from == 0) return alone;
  const char* p = sm_.ptr(SourceLoc{from});
  const char* end = p;
  while (isIdentChar(*end) || *end == '?') ++end;
  std::string number(textAt(written(t), TK::NumberBase));
  const size_t baseLength = number.size();
  number.append(p, end);
  const BasedScan scan = scanBased(number.c_str());
  if (!scan.digits) return alone;
  number.resize(static_cast<size_t>(scan.end - number.c_str()));
  // The digits can be several tokens (`?1`), but no token is digits only in part.
  const uint32_t to = from + static_cast<uint32_t>(number.size() - baseLength);
  uint32_t next = t + 1, reached = from;
  while (reached < to && written(next) == reached) reached += length(next++);
  if (reached != to) return alone;
  return {next - t, sm_.loc(sm_.addVirtualFile("<number>", number), 0)};
}

void Preprocessor::markReal(Mark::Kind kind, double value) {
  const uint64_t bits = std::bit_cast<uint64_t>(value);
  mark(kind, static_cast<int32_t>(static_cast<uint32_t>(bits)),
       static_cast<int32_t>(static_cast<uint32_t>(bits >> 32)));
}

// Whether the tokens emitted so far leave us inside a module or another design element.
bool Preprocessor::insideModule() {
  static constexpr TokenSet kOpen{TK::KwModule,    TK::KwMacromodule, TK::KwConnectmodule,
                                  TK::KwPrimitive, TK::KwParamset,    TK::KwConfig};
  static constexpr TokenSet kClose{TK::KwEndmodule, TK::KwEndprimitive, TK::KwEndparamset, TK::KwEndconfig};
  const TK* k = out_.toks.col<TokenStream::Kind>();
  for (const uint32_t n = out_.toks.size(); scanned_ < n; ++scanned_) {
    const TK t = k[scanned_];
    const bool ofUse = t == TK::KwConfig && scanned_ > 0 && k[scanned_ - 1] == TK::Colon;  // `use lib.cell:config`
    if (kOpen.has(t) && !ofUse)
      ++moduleDepth_;
    else if (kClose.has(t) && moduleDepth_ > 0)
      --moduleDepth_;
  }
  return moduleDepth_ > 0;
}

void preprocess(SourceManager& sm, FileId root, const PpOptions& options, const PpHost& host, DiagSink& diags,
                TokenStream& out) {
  Preprocessor(sm, options, host, diags, out).run(root);
}

}  // namespace vams
