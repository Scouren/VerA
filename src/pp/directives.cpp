// Preprocessor: the directives that later stages need (IEEE 1364-2005 clause 19 and Annex D,
// Verilog-AMS LRM clause 10). Each is checked here and recorded as a TokenStream::Mark; the
// comment of Mark (token_stream.h) says what its fields hold. See preprocessor_impl.h.
#include <algorithm>
#include <bitset>
#include <cstdlib>

#include "preprocessor_impl.h"
#include "vams/lex/token_tables.h"

namespace vams {

uint32_t Preprocessor::plainMark(const Seq& s, uint32_t i, Mark::Kind kind, const char* rule, int32_t a) {
  if (insideModule()) return broken(s, i, i, rule, i);
  mark(kind, a);
  return i;
}

// ---- `begin_keywords "version", `end_keywords (19.11, LRM 10.6) ------------------------------------------
static int keywordSetRank(std::string_view version) {
  if (version == "1364-1995") return 1;
  if (version == "1364-2001" || version == "1364-2001-noconfig") return 2;
  if (version == "1364-2005") return 3;
  return 4;  // the Verilog-AMS sets
}

// The words `version` reserves in a language that has the keywords of `langs`. An empty version: all of those.
Preprocessor::KeywordSet Preprocessor::keywordSet(std::string_view version, uint8_t langs) const {
  // What the versions before 1364-2005 did not have (19.11, Tables 19-2 to 19-4).
  static constexpr std::string_view kNew2001[] = {"automatic",
                                                  "cell",
                                                  "config",
                                                  "design",
                                                  "endconfig",
                                                  "endgenerate",
                                                  "generate",
                                                  "genvar",
                                                  "incdir",
                                                  "include",
                                                  "instance",
                                                  "liblist",
                                                  "library",
                                                  "localparam",
                                                  "noshowcancelled",
                                                  "pulsestyle_ondetect",
                                                  "pulsestyle_onevent",
                                                  "showcancelled",
                                                  "signed",
                                                  "unsigned",
                                                  "use"};
  static constexpr std::string_view kConfigurations[] = {"cell",    "config",   "design",  "endconfig", "incdir",
                                                         "include", "instance", "liblist", "library",   "use"};
  const int number = keywordSetNumber(version);
  auto reserved = [&](std::string_view word) {
    if (number > 1 && !inKeywordSet(word, true, number)) return false;  // an earlier Verilog-AMS set
    if (version == "1364-1995") return word != "uwire" && !std::ranges::contains(kNew2001, word);
    if (version == "1364-2001") return word != "uwire";
    if (version == "1364-2001-noconfig") return word != "uwire" && !std::ranges::contains(kConfigurations, word);
    return true;
  };
  KeywordSet set{.as = {}, .all = true, .number = static_cast<uint8_t>(number), .opened = 0};
  for (size_t k = 0; k < kNumTokens; ++k) {
    const TK kind = static_cast<TK>(k);
    const bool name = isKeyword(kind) && (!(info(kind).langs & langs) || !reserved(info(kind).spelling));
    set.as[k] = name ? TK::Identifier : kind;
    set.all = set.all && !name;
  }
  return set;
}

uint32_t Preprocessor::beginKeywords(const Seq& s, uint32_t i) {
  // The region is open whatever is wrong with it: its `end_keywords is not an error too.
  keywords_.push_back(keywords_.back());
  keywords_.back().opened = s.loc(i);
  if (insideModule())
    return broken(s, i, i, "it is written outside a module (IEEE 1364-2005 19.11)", std::min(i + 1, lastOnLine(s, i)));
  if (kindAt(s, i + 1) != TK::StringLiteral) {  // (on the next line too: no rule keeps the two on one)
    expected(s, i, "a version string such as \"VAMS-2.4\"", "begin_keywords");
    return lastOnLine(s, i);
  }
  const std::string_view version = unquoted(text(s, i + 1));
  Language language;
  if (opts_.std.starts_with("1364-") && keywordSetRank(version) > keywordSetRank(opts_.std)) {
    diags_.report(DiagId::PpUnknownKeywordVersion, span(s, i + 1))
        .arg(version)
        .label("unsupported keyword set: newer than --std=" + opts_.std)
        .help("a tool for IEEE " + opts_.std + " has no later keyword sets (IEEE 1364-2005 19.11)");
    return i + 1;
  }
  if (!languageFromKeywordsVersion(version, language)) {
    diags_.report(DiagId::PpUnknownKeywordVersion, span(s, i + 1))
        .arg(version)
        .label("not a known keyword set")
        .help("known sets: \"1364-1995\", \"1364-2001\", \"1364-2005\", \"VAMS-2.3\", \"VAMS-2.4\", \"VAMS-2023\"");
    return i + 1;
  }
  KeywordSet& set = keywords_.back();
  if (!(langBit(language) & lang::Analog) && opts_.language != Language::Verilog) {
    // In a Verilog-A/AMS file an IEEE 1364 set makes the words only Verilog-AMS reserves
    // identifiers (LRM 10.6: `real sin;`, `wire branch;`). An analog block and an included disciplines.vams keep
    // their meaning ("the directives do not affect the semantics, tokens, and other
    // aspects of the language"): `analog` and the words of natures and disciplines are names only where
    // the language does not use them (releaseWords). The function names are known to sema by their
    // spelling, so a call of `sin` that nothing declares is still the function.
    static constexpr TokenSet kKept{TK::KwAnalog,        TK::KwNature,     TK::KwEndnature, TK::KwDiscipline,
                                    TK::KwEnddiscipline, TK::KwPotential,  TK::KwFlow,      TK::KwDomain,
                                    TK::KwDiscrete,      TK::KwContinuous, TK::KwAbstol,    TK::KwAccess,
                                    TK::KwUnits,         TK::KwIdtNature,  TK::KwDdtNature};
    set = keywordSet(version, langBit(language));
    for (size_t k = kFirstKeyword; k < kNumTokens; ++k)
      if (kKept.has(static_cast<TK>(k))) set.as[k] = static_cast<TK>(k);
  } else {
    set = keywordSet(version, langBit(language));
  }
  set.opened = s.loc(i);
  mark(Mark::KeywordSet, set.number);
  return i + 1;
}

uint32_t Preprocessor::endKeywords(const Seq& s, uint32_t i) {
  if (keywords_.size() == 1) return broken(s, i, i, "it has no matching `begin_keywords (IEEE 1364-2005 19.11)", i);
  keywords_.pop_back();
  mark(Mark::KeywordSet, keywords_.back().number);
  return i;
}

// The words that an IEEE 1364 set leaves in a Verilog-AMS file (beginKeywords), when all tokens are there. Natures and disciplines are
// written outside the design elements; inside one the words are names.
void Preprocessor::releaseWords() {
  if (opts_.language == Language::Verilog) return;
  const TK* k = out_.toks.col<TokenStream::Kind>();
  bool names = false;  // an IEEE 1364 set is in force
  uint32_t t = 0, depth = 0, begin = 0;
  auto scanTo = [&](uint32_t end) {
    if (!names) {
      t = end;
      return;
    }
    for (; t < end; ++t) {
      if (kElementOpen.has(k[t]) && !(k[t] == TK::KwConfig && t > 0 && k[t - 1] == TK::Colon)) {
        if (depth++ == 0) begin = t;
      } else if (kElementClose.has(k[t]) && depth > 0 && --depth == 0) {
        releaseWords(begin, t);
      }
    }
    if (depth > 0) releaseWords(begin, end);  // (never closed)
    depth = 0;
  };
  for (const Mark& m : out_.marks)
    if (m.kind == Mark::KeywordSet) scanTo(m.token), names = m.a == 0;
  scanTo(out_.toks.size());
}

// Inside the design element [from, to) these are language: `analog` before a statement or a function, potential(...) and flow(...) where
// the element declares no such name (LRM 5.4.1), and net.potential.abstol (3.6.1.3).
void Preprocessor::releaseWords(uint32_t from, uint32_t to) {
  static constexpr TokenSet kAttributes{TK::KwAbstol, TK::KwUnits, TK::KwAccess, TK::KwDdtNature, TK::KwIdtNature};
  static constexpr TokenSet kOthers{TK::KwNature, TK::KwEndnature, TK::KwDiscipline, TK::KwEnddiscipline,
                                    TK::KwDomain, TK::KwDiscrete,  TK::KwContinuous};
  static constexpr TokenSet kAfterAnalog{TK::KwBegin,  TK::KwFunction,      TK::KwInitial,   TK::At,     TK::KwIf,
                                         TK::KwCase,   TK::KwCasex,         TK::KwCasez,     TK::KwFor,  TK::KwWhile,
                                         TK::KwRepeat, TK::Identifier,      TK::KwPotential, TK::KwFlow, TK::AttrOpen,
                                         TK::Arrow,    TK::SystemIdentifier};
  // What a declaration or an instance has before its name, and an ANSI list of ports behind it.
  static constexpr TokenSet kBeforeName{TK::KwModule,  TK::KwMacromodule, TK::KwTask, TK::KwFunction, TK::KwAutomatic,
                                        TK::KwInteger, TK::KwReal,        TK::Dot,    TK::RBracket,   TK::Identifier};
  static constexpr TokenSet kPorts{TK::KwInput, TK::KwOutput, TK::KwInout};
  TK* k = out_.toks.col<TokenStream::Kind>();
  auto at = [&](uint32_t t) {
    return t < to ? k[t] : TK::Eof;
  };
  auto isAccess = [&](uint32_t t) {
    return k[t] == TK::KwPotential || k[t] == TK::KwFlow;
  };
  auto ofNet = [&](uint32_t t) {  // net.potential.abstol
    return k[t - 1] == TK::Dot && at(t + 1) == TK::Dot && kAttributes.has(at(t + 2));
  };
  auto call = [&](uint32_t t) {
    const bool label = k[t - 1] == TK::Identifier && k[t - 2] == TK::Colon;  // `begin : body potential(p) <+ ...`
    return at(t + 1) == TK::LParen && (label || !kBeforeName.has(k[t - 1])) && !kPorts.has(at(t + 2));
  };
  bool potential = false, flow = false;  // the element declares it
  for (uint32_t t = from + 1; t < to; ++t)
    if (isAccess(t) && k[t - 1] != TK::Dot && !call(t)) (k[t] == TK::KwFlow ? flow : potential) = true;
  for (uint32_t t = from + 1; t < to; ++t) {
    bool language = true;
    if (isAccess(t))
      language = ofNet(t) || (call(t) && !(k[t] == TK::KwFlow ? flow : potential));
    else if (kAttributes.has(k[t]))
      language = k[t - 1] == TK::Dot && isAccess(t - 2);
    else if (k[t] == TK::KwAnalog)
      language = kAfterAnalog.has(at(t + 1)) &&
                 !(k[t - 1] == TK::Colon && (k[t - 2] == TK::KwBegin || k[t - 2] == TK::KwFork));
    else if (kOthers.has(k[t]))
      language = false;
    if (!language) k[t] = TK::Identifier;
  }
}

// ---- time and nets -------------------------------------------------------------------------------------
// `timescale 1ns / 1ps (19.8). The lexer skips the operand, which is not made of tokens; it is read from the text.
uint32_t Preprocessor::timescale(const Seq& s, uint32_t i) {
  const std::string_view name = text(s, i);
  const TimescaleScan scale = scanTimescale(name.data() + name.size());
  if (scale.ok && scale.precision <= scale.unit) {
    mark(Mark::Timescale, scale.unit, scale.precision);
    return i;
  }
  expected(s, i,
           scale.ok ? "a precision that is not coarser than the time unit"
                    : "a time unit and a precision such as `1ns / 10ps`",
           "timescale")
      .label("1, 10 or 100 of s, ms, us, ns, ps or fs, the precision at most the unit");
  return i;
}

// `default_transition 1n (LRM 10.3): the rise and fall time of a transition() that gives none.
// Sema applies it (and refuses it inside a module).
uint32_t Preprocessor::defaultTransition(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i);
  if (last == i || (s.kinds[i + 1] != TK::IntLiteral && s.kinds[i + 1] != TK::RealLiteral)) {
    expected(s, i, "a non-negative transition time such as `1n`", "default_transition")
        .label("the default rise and fall time of transition()");
    return last;
  }
  markReal(Mark::DefaultTransition, parseNumber(text(s, i + 1)));
  return i + 1;
}

// `default_discipline [discipline [qualifier [scope]]] (LRM 10.2): the discipline of nets
// declared without one from here on (with a qualifier, only those of that net type); the
// bare directive clears every default. Sema applies the defaults.
uint32_t Preprocessor::defaultDiscipline(const Seq& s, uint32_t i) {
  static constexpr std::string_view kQualifiers[] = {"integer", "real",  "reg",     "wreal",   "wire", "tri",
                                                     "tri0",    "tri1",  "supply0", "supply1", "wand", "triand",
                                                     "wor",     "trior", "trireg",  "uwire"};
  uint32_t last = i;
  for (const uint32_t end = lastOnLine(s, i); last < end && s.kinds[last + 1] != TK::TickIdentifier;) ++last;
  const uint32_t words = last - i;
  if (words > 3) return broken(s, i, i, "a discipline, a qualifier and a scope at most (Verilog-AMS 10.2)", last);
  int32_t discipline = -1, qualifier = -1;
  if (words > 0) {
    discipline = static_cast<int32_t>(out_.markTexts.size());
    out_.markTexts.emplace_back(identName(text(s, i + 1)));
  }
  if (words > 1) {
    const std::string word(text(s, i + 2));
    if (!std::ranges::contains(kQualifiers, word))
      return broken(
          s, i, i,
          "the qualifier `" + word + "` is not a net type or `integer`, `real`, `reg`, `wreal` (Verilog-AMS 10.2)",
          last);
    qualifier = static_cast<int32_t>(out_.markTexts.size());
    out_.markTexts.push_back(word);
  }
  if (words > 0 && opts_.language == Language::VerilogA)  // LRM C.4: every net of Verilog-A has a discipline of its own
    diags_.report(DiagId::PpNotPortable, span(s, i))
        .arg("the directive `default_discipline")
        .arg("Verilog-A (LRM C.4)")
        .label("declare the discipline of each net");
  mark(Mark::DefaultDiscipline, discipline, qualifier);
  return last;
}

// `default_nettype net_type | none (19.2). Its operand may be on the next line, as that of the
// directives below; an operand that is wrong is only taken for one on the directive's own line.
uint32_t Preprocessor::badOperand(const Seq& s, uint32_t i, const std::string& why) {
  const uint32_t last = lastOnLine(s, i);
  return broken(s, i, std::min(i + 1, last), why, last);
}

uint32_t Preprocessor::defaultNettype(const Seq& s, uint32_t i) {
  static constexpr TokenSet kNetTypes{TK::KwWire,   TK::KwTri, TK::KwTri0,  TK::KwTri1,   TK::KwWand,
                                      TK::KwTriand, TK::KwWor, TK::KwTrior, TK::KwTrireg, TK::KwUwire};
  const uint32_t op = i + 1;
  const TK k = kindAt(s, op);
  if (!kNetTypes.has(k) && (k != TK::Identifier || text(s, op) != "none"))
    return badOperand(s, i,
                      "a net type or `none` follows: wire, tri, tri0, tri1, wand, triand, wor, trior, trireg, uwire "
                      "(IEEE 1364-2005 19.2)");
  if (insideModule()) return broken(s, i, i, "it is written outside a module (IEEE 1364-2005 19.2)", op);
  mark(Mark::DefaultNettype, static_cast<int32_t>(k));
  return op;
}

uint32_t Preprocessor::unconnectedDrive(const Seq& s, uint32_t i) {
  const uint32_t op = i + 1;
  const TK k = kindAt(s, op);
  if (k != TK::KwPull0 && k != TK::KwPull1) return badOperand(s, i, "`pull0` or `pull1` follows (IEEE 1364-2005 19.9)");
  if (insideModule()) return broken(s, i, i, "it is written outside a module (IEEE 1364-2005 19.9)", op);
  mark(Mark::UnconnectedDrive, static_cast<int32_t>(k));
  return op;
}

static constexpr const char* kAnnexDOutside =
    "it is written outside a module: it holds for the modules that follow it (IEEE 1364-2005 Annex D)";

// `default_decay_time integer | real | infinite (Annex D.1)
uint32_t Preprocessor::defaultDecayTime(const Seq& s, uint32_t i) {
  const uint32_t op = i + 1;
  const TK k = kindAt(s, op);
  const std::string_view word = k == TK::Eof ? std::string_view() : text(s, op);
  const bool number =
      (k == TK::IntLiteral || k == TK::RealLiteral) && word.back() >= '0' && word.back() <= '9';  // no scale factor
  if (!number && word != "infinite") return badOperand(s, i, "a time or `infinite` follows (IEEE 1364-2005 Annex D.1)");
  if (insideModule()) return broken(s, i, i, kAnnexDOutside, op);
  markReal(Mark::DecayTime, number ? parseNumber(word) : -1.0);
  return op;
}

// `default_trireg_strength integer (Annex D.2)
uint32_t Preprocessor::defaultTriregStrength(const Seq& s, uint32_t i) {
  const uint32_t op = i + 1;
  const double value = kindAt(s, op) == TK::IntLiteral ? parseNumber(text(s, op)) : -1.0;
  if (value < 0.0 || value > 250.0)
    return badOperand(s, i, "an integer from 0 to 250 follows (IEEE 1364-2005 Annex D.2)");
  if (insideModule()) return broken(s, i, i, kAnnexDOutside, op);
  mark(Mark::TriregStrength, static_cast<int32_t>(value));
  return op;
}

// ---- `line number "filename" level, alone on its line (19.7) ------------------------------------------------
uint32_t Preprocessor::line(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i);
  auto fail = [&](const char* why) {
    return broken(s, i, i, why, last);
  };
  if (last < i + 3) return fail("it takes a line number, a file name in quotes and a level (IEEE 1364-2005 19.7)");
  const std::string_view number = text(s, i + 1), level = text(s, i + 3);
  if (number.find_first_not_of("0123456789") != std::string_view::npos ||
      number.find_first_not_of('0') == std::string_view::npos)
    return fail("the line number is a positive integer (IEEE 1364-2005 19.7)");
  if (s.kinds[i + 2] != TK::StringLiteral) return fail("the file name is a string in quotes (IEEE 1364-2005 19.7)");
  if (level != "0" && level != "1" && level != "2") return fail("the level is 0, 1 or 2 (IEEE 1364-2005 19.7)");
  if (last != i + 3) return fail("nothing follows the level on the line (IEEE 1364-2005 19.7)");
  const char* rest = level.data() + 1;
  while (*rest == ' ' || *rest == '\t' || *rest == '\r') ++rest;
  if (*rest == '/') return fail("nothing follows the level on the line, not even a comment (IEEE 1364-2005 19.7)");
  // The lines after it are numbered from `number`, in the file named (`__LINE__, `__FILE__).
  sm_.addLineDirective(file_, sm_.lineCol(useOf(s, i)).line, std::strtoull(std::string(number).c_str(), nullptr, 10),
                       std::string(unquoted(text(s, i + 2))));
  return last;
}

// ---- `pragma (19.10) ------------------------------------------------------------------------------------
// A pragma this tool does not know has no effect. `pragma protect is clause 28's: protect.cpp
// reads its operands from the text, because the lexer does not tokenize a line that announces
// encoded data, nor the encoded lines after it.
uint32_t Preprocessor::pragma(const Seq& s, uint32_t i) {
  const uint32_t last = lastOnLine(s, i);
  const std::string_view name = text(s, i);
  const char* p = name.data() + name.size();
  while (*p == ' ' || *p == '\t') ++p;
  if (const char* const end = scanIdent(p); std::string_view(p, static_cast<size_t>(end - p)) == "protect") {
    if (s.inMacro())
      return broken(
          s, i, i,
          "`pragma protect` is written in the source text itself: its encoded lines follow it (IEEE 1364-2005 28.1)",
          last);
    return protectPragma(s, i, static_cast<size_t>(end - sm_.text(file_).data()));
  }
  if (last == i) return broken(s, i, i, "a pragma name follows (IEEE 1364-2005 19.10)", i);
  // The standard pragmas `reset <names>` and `resetall` (19.10.1): `protect` is the only
  // pragma name with a state here.
  bool reset = text(s, i + 1) == "resetall";
  if (text(s, i + 1) == "reset")
    for (uint32_t k = i + 2; k <= last; ++k) reset = reset || text(s, k) == "protect";
  if (reset && protector_) protector_->reset();
  return last;
}

// The interpreter reads the directive, and a decryption envelope up to its end_protected; the
// cleartext of the envelope's data blocks is preprocessed as a file of its own, marked
// protected in the SourceManager (diagnostics, dumps and VPI keep it hidden).
uint32_t Preprocessor::protectPragma(const Seq& s, uint32_t i, size_t args) {
  const std::string_view source = sm_.text(file_);
  if (!protector_)
    protector_ =
        std::make_unique<protect::Protector>(&keys_, protect::licenseLibraries(opts_.licenseLibraries, opts_.runs));
  uint32_t last = i;
  while (args != std::string_view::npos) {
    std::vector<protect::Problem> problems;
    protect::Protector::Action act = protector_->directive(source, args, problems);
    report(problems, s.base);
    while (kindAt(s, last + 1) != TK::Eof && s.locs[last + 1] < act.resume) ++last;
    if (!act.envelope) return last;
    const SourceLoc envelope{s.base + static_cast<uint32_t>(act.envelopeBegin)};
    if (act.decrypted && !act.cleartext.empty()) {
      if (depth_ + 1 > kMaxIncludeDepth) {
        diags_.report(DiagId::ProtectStructure, DiagSpan::source(SourceRange{envelope, SourceLoc{envelope.raw + 15}}))
            .arg("envelopes are nested more than " + std::to_string(kMaxIncludeDepth) + " deep");
      } else {
        const FileId clear = sm_.addVirtualFile("<protected>", std::move(act.cleartext));
        sm_.markProtected(clear, envelope);
        for (protect::Viewport& v : act.viewports) sm_.addViewport(clear, std::move(v.object), std::move(v.access));
        processFile(clear, depth_ + 1);
      }
    }
    problems.clear();
    args = protector_->leave(source, problems);
    report(problems, s.base);
  }
  return last;
}

void Preprocessor::report(const std::vector<protect::Problem>& problems, uint32_t base) {
  static constexpr DiagId kIds[] = {DiagId::ProtectSyntax,    DiagId::ProtectNoKey,       DiagId::ProtectDecrypt,
                                    DiagId::ProtectMethod,    DiagId::ProtectEncoding,    DiagId::ProtectDigest,
                                    DiagId::ProtectStructure, DiagId::ProtectNotLicensed, DiagId::ProtectViewport,
                                    DiagId::ProtectEncryption};
  for (const protect::Problem& p : problems) {
    const uint32_t b = base + static_cast<uint32_t>(p.offset);
    diags_
        .report(kIds[static_cast<size_t>(p.kind)],
                DiagSpan::source(
                    SourceRange{SourceLoc{b}, SourceLoc{b + static_cast<uint32_t>(std::max<size_t>(p.length, 1))}}))
        .arg(p.message);
  }
}

}  // namespace vams
