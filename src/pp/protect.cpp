// The protect pragma interpreter (IEEE 1364-2005 clause 28). The
// preprocessor hands it each `pragma protect directive as text; it keeps the pragma
// keyword values (28.3, 28.4) and reads a decryption envelope from begin_protected to
// end_protected: decodes and decrypts its key_block, data_block and digest_block, checks
// the digests, and returns the data blocks' cleartext. Nothing it reports quotes
// decrypted text. docs/notes/protect.md.
#include <algorithm>
#include <cctype>
#include <utility>

#include "vams/pp/protect.h"

namespace vams::protect {

// ---- text helpers --------------------------------------------------------------------------------
namespace {

// End of the logical line that contains `pos` (a backslash-newline continues it): the
// offset of its '\n', or the text's size.
size_t lineEndOf(std::string_view t, size_t pos) {
  for (size_t i = pos; i < t.size(); ++i) {
    if (t[i] != '\n') continue;
    bool continued = (i > 0 && t[i - 1] == '\\') || (i > 1 && t[i - 1] == '\r' && t[i - 2] == '\\');
    if (!continued) return i;
  }
  return t.size();
}
size_t nextLine(std::string_view t, size_t lineEnd) {
  return lineEnd < t.size() ? lineEnd + 1 : t.size();
}
size_t skipBlanks(std::string_view t, size_t p, size_t end) {
  while (p < end && (t[p] == ' ' || t[p] == '\t' || t[p] == '\r')) ++p;
  return p;
}
bool identStart(char c) {
  return std::isalpha(static_cast<unsigned char>(c)) || c == '_';
}
bool identChar(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
}
// Whether the line [p, end) begins, after blanks, with the directive `pragma.
bool startsWithPragma(std::string_view t, size_t p, size_t end) {
  p = skipBlanks(t, p, end);
  return t.substr(p, 7) == "`pragma" && (p + 7 >= end || !identChar(t[p + 7]));
}
// After `pragma at `p`: the offset past the word `protect`, or npos.
size_t afterProtect(std::string_view t, size_t p, size_t end) {
  p = skipBlanks(t, p, end);
  if (t.substr(p, 7) != "protect" || (p + 7 < end && identChar(t[p + 7]))) return std::string_view::npos;
  return p + 7;
}
// The same for the line [p, end), which may be anything.
size_t protectArgs(std::string_view t, size_t p, size_t end) {
  return startsWithPragma(t, p, end) ? afterProtect(t, skipBlanks(t, p, end) + 7, end) : std::string_view::npos;
}
// Encoded lines run up to the next line that begins with `pragma.
size_t encodedEnd(std::string_view t, size_t from) {
  for (size_t p = from; p < t.size();) {
    size_t le = t.find('\n', p);
    if (le == std::string_view::npos) le = t.size();
    if (startsWithPragma(t, p, le)) return p;
    p = nextLine(t, le);
  }
  return t.size();
}
// ---- pragma expressions (19.10) ----------------------------------------------------------------
//   pragma_expression ::= pragma_keyword [ = pragma_value ]
//   pragma_value ::= ( pragma_expression { , pragma_expression } ) | number | string | identifier
}  // namespace
struct PExpr {
  enum Kind : uint8_t { Bare, Str, Num, Id, List } kind = Bare;
  std::string key;    // the keyword (empty for a value in a list)
  std::string text;   // Str / Id
  long long num = 0;  // Num
  std::vector<PExpr> list;
  size_t offset = 0, length = 0;
};

namespace {
class ExprParser {
 public:
  ExprParser(std::string_view t, size_t begin, size_t end) : t_(t), p_(begin), end_(end) {}
  // The comma- or blank-separated list of expressions up to the end of the line. False: error().
  bool parseLine(std::vector<PExpr>& out) {
    for (;;) {
      skip();
      while (p_ < end_ && t_[p_] == ',') ++p_, skip();
      if (p_ >= end_) return true;
      PExpr e;
      if (!expr(e)) return false;
      out.push_back(std::move(e));
      skip();
      if (p_ < end_ && t_[p_] == ',') ++p_;
    }
  }
  const Problem& error() const { return error_; }

 private:
  void skip() {
    for (;;) {
      while (p_ < end_ && (t_[p_] == ' ' || t_[p_] == '\t' || t_[p_] == '\r' || t_[p_] == '\n' ||
                           (t_[p_] == '\\' && p_ + 1 < end_ && (t_[p_ + 1] == '\n' || t_[p_ + 1] == '\r'))))
        ++p_;
      if (t_.substr(p_, 2) == "//") {
        p_ = end_;
        return;
      }
      if (t_.substr(p_, 2) == "/*") {
        size_t e = t_.find("*/", p_ + 2);
        p_ = e == std::string_view::npos || e >= end_ ? end_ : e + 2;
        continue;
      }
      return;
    }
  }
  bool fail(std::string why) {
    error_ = Problem{ProblemKind::Syntax, p_, 1, std::move(why)};
    return false;
  }
  bool expr(PExpr& e) {
    e.offset = p_;
    if (p_ < end_ && identStart(t_[p_])) {
      size_t b = p_;
      while (p_ < end_ && identChar(t_[p_])) ++p_;
      e.key = std::string(t_.substr(b, p_ - b));
      size_t save = p_;
      skip();
      if (p_ < end_ && t_[p_] == '=') {
        ++p_;
        skip();
        if (!value(e)) return false;
      } else {
        p_ = save;
      }
      e.length = p_ - e.offset;
      return true;
    }
    if (!value(e)) return false;  // a value alone (inside a list)
    e.length = p_ - e.offset;
    return true;
  }
  bool value(PExpr& e) {
    if (p_ >= end_) return fail("a value follows `=`");
    char c = t_[p_];
    if (c == '"') {
      std::string s;
      ++p_;
      while (p_ < end_ && t_[p_] != '"') {
        if (t_[p_] == '\\' && p_ + 1 < end_) ++p_;
        s += t_[p_++];
      }
      if (p_ >= end_) return fail("the string is not closed on this line");
      ++p_;
      e.kind = PExpr::Str;
      e.text = std::move(s);
      return true;
    }
    if (std::isdigit(static_cast<unsigned char>(c))) {
      long long v = 0;
      while (p_ < end_ && (std::isdigit(static_cast<unsigned char>(t_[p_])) || t_[p_] == '_')) {
        if (t_[p_] != '_') v = v * 10 + (t_[p_] - '0');
        if (v > (1ll << 40)) return fail("the number is too large");
        ++p_;
      }
      e.kind = PExpr::Num;
      e.num = v;
      return true;
    }
    if (identStart(c)) {
      size_t b = p_;
      while (p_ < end_ && identChar(t_[p_])) ++p_;
      e.kind = PExpr::Id;
      e.text = std::string(t_.substr(b, p_ - b));
      return true;
    }
    if (c == '(') {
      if (++depth_ > 1000) return fail("the lists are nested too deeply");
      ++p_;
      e.kind = PExpr::List;
      for (;;) {
        skip();
        if (p_ < end_ && t_[p_] == ')') {
          ++p_;
          --depth_;
          return true;
        }
        PExpr item;
        if (!expr(item)) return false;
        e.list.push_back(std::move(item));
        skip();
        if (p_ < end_ && t_[p_] == ',') {
          ++p_;
          continue;
        }
        if (p_ < end_ && t_[p_] == ')') continue;
        return fail("`,` or `)` expected in the list");
      }
    }
    return fail(std::string("a string, a number, a name or `(` expected, found `") + c + "`");
  }
  std::string_view t_;
  size_t p_, end_;
  int depth_ = 0;  // of lists
  Problem error_{};
};

}  // namespace

// The pragma keyword values in force (28.3); reset restores these defaults (28.4.31).
struct Protector::State {
  std::string enctype = "uuencode";
  long long bytes = -1;  // of the decoded data; -1: not said
  std::string dataKeyowner, dataMethod, dataKeyname;
  std::string digestKeyowner, digestKeyMethod, digestKeyname, digestMethod;
  std::string keyKeyowner, keyMethod, keyKeyname;
  std::optional<std::string> dataDecryptKey, digestDecryptKey;
  struct View {
    Viewport v;
    size_t offset, length;
  };
  std::vector<View> viewports;
};

namespace {
using State = Protector::State;

// What the keywords take (28.4). A String is kept in `value`; author, author_info, encrypt_agent,
// encrypt_agent_info and comment are cleartext metadata, "DECRYPTION INPUT: none" (28.4.5-28.4.8, 28.4.30).
enum class KwKind : uint8_t { Bare, String, Encoding, License, Viewport, Block, NextLine };
struct KwInfo {
  std::string_view name;
  KwKind kind;
  std::string State::*value = nullptr;
};
constexpr KwInfo kKeywords[] = {
    {"begin", KwKind::Bare},
    {"end", KwKind::Bare},
    {"begin_protected", KwKind::Bare},
    {"end_protected", KwKind::Bare},
    {"reset", KwKind::Bare},
    {"author", KwKind::String},
    {"author_info", KwKind::String},
    {"encrypt_agent", KwKind::String},
    {"encrypt_agent_info", KwKind::String},
    {"comment", KwKind::String},
    {"encoding", KwKind::Encoding},
    {"data_keyowner", KwKind::String, &State::dataKeyowner},
    {"data_method", KwKind::String, &State::dataMethod},
    {"data_keyname", KwKind::String, &State::dataKeyname},
    {"data_public_key", KwKind::NextLine},
    {"data_decrypt_key", KwKind::NextLine},
    {"data_block", KwKind::Block},
    {"digest_keyowner", KwKind::String, &State::digestKeyowner},
    {"digest_key_method", KwKind::String, &State::digestKeyMethod},
    {"digest_keyname", KwKind::String, &State::digestKeyname},
    {"digest_public_key", KwKind::NextLine},
    {"digest_decrypt_key", KwKind::NextLine},
    {"digest_method", KwKind::String, &State::digestMethod},
    {"digest_block", KwKind::Block},
    {"key_keyowner", KwKind::String, &State::keyKeyowner},
    {"key_method", KwKind::String, &State::keyMethod},
    {"key_keyname", KwKind::String, &State::keyKeyname},
    {"key_public_key", KwKind::NextLine},
    {"key_block", KwKind::Block},
    {"decrypt_license", KwKind::License},
    {"runtime_license", KwKind::License},
    {"viewport", KwKind::Viewport},
};
const KwInfo* keyword(std::string_view name) {
  const KwInfo* const k = std::ranges::find(kKeywords, name, &KwInfo::name);
  return k == std::end(kKeywords) ? nullptr : k;
}

constexpr std::string_view kKnownMethods[] = {
    "des-cbc",        "3des-cbc",       "aes128-cbc",  "aes256-cbc", "blowfish-cbc", "twofish128-cbc", "twofish256-cbc",
    "serpent128-cbc", "serpent256-cbc", "cast128-cbc", "rsa",        "elgamal",      "pgp-rsa"};
}  // namespace

std::string lower(std::string_view s) {
  std::string r(s);
  for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return r;
}
bool symmetricMethod(std::string_view method) {
  return method == "des-cbc" || method == "3des-cbc";
}

// ---- the encoded data a lexer must not read -----------------------------------------------------
// The end of the encoded lines that start at `from`: one line after a keyword that is followed by
// a key, else those up to the next `pragma.
static size_t encodedLinesEnd(std::string_view text, size_t from, std::string_view kw) {
  return keyword(kw)->kind == KwKind::NextLine ? nextLine(text, lineEndOf(text, from)) : encodedEnd(text, from);
}

size_t encodedDataEnd(std::string_view text, size_t afterPragma) {
  size_t le = lineEndOf(text, afterPragma);
  size_t p = afterProtect(text, afterPragma, le);
  if (p == std::string_view::npos) return 0;
  std::string_view last;  // the last keyword of the line that announces encoded lines decides
  for (size_t q = p; q < le;) {
    char c = text[q];
    if (c == '"') {
      size_t e = q + 1;
      while (e < le && text[e] != '"') e += text[e] == '\\' ? 2 : 1;
      q = e + 1;
      continue;
    }
    if (c == '/' && q + 1 < le && text[q + 1] == '/') break;
    if (identStart(c)) {
      size_t b = q;
      while (q < le && identChar(text[q])) ++q;
      if (const KwInfo* k = keyword(text.substr(b, q - b));
          k && (k->kind == KwKind::Block || k->kind == KwKind::NextLine))
        last = k->name;
      continue;
    }
    ++q;
  }
  return last.empty() ? 0 : encodedLinesEnd(text, nextLine(text, le), last);
}

// ---- the interpreter ----------------------------------------------------------------------------
namespace {
// One envelope being read, or a key_block's cleartext being read.
struct Reader {
  Reader(State& s, const KeyRing* k, std::vector<Problem>& p, std::string_view t, const LicenseCheck* l = nullptr)
      : st(s), keys(k), problems(p), text(t), license(l) {}
  State& st;
  const KeyRing* keys;
  std::vector<Problem>& problems;
  std::string_view text;
  const LicenseCheck* license;
  // Several key_blocks give the same session key under different keys (28.4.27.2): one that
  // a key was provided for is enough. What the others lack is reported only if none has one.
  std::vector<Problem> missingKeys;
  bool haveSessionKey = false, skipDigest = false, decrypted = false;
  bool keyBlock = false;  // reading a key_block's cleartext: problems go to `anchor`, without quoting it
  size_t anchor = 0, anchorLen = 0;
  bool failed = false;
  std::string cleartext;
  // The last key_block or data_block, for a digest_block (28.4.22.2).
  std::string lastClear;
  std::string lastWhat;
  bool haveLast = false;

  void problem(ProblemKind k, size_t off, size_t len, std::string msg) {
    failed = true;
    if (keyBlock) {  // the message could quote the cleartext
      off = anchor;
      len = anchorLen;
      msg = "the cleartext of the key_block is not valid: the details are withheld (IEEE 1364-2005 28.4.27)";
    }
    problems.push_back(Problem{k, off, len, std::move(msg)});
  }
  void problem(ProblemKind k, const PExpr& e, std::string msg) { problem(k, e.offset, e.length, std::move(msg)); }
  void reportMissingKeys() {
    for (const Problem& p : missingKeys) problem(p.kind, p.offset, p.length, p.message);
    missingKeys.clear();
  }

  // ---- keywords with a value ------------------------------------------------------------------------
  // Sets a value keyword; false for keywords the caller must handle.
  bool setValue(const PExpr& e) {
    const KwInfo* kw = keyword(e.key);
    if (!kw) {
      problem(ProblemKind::Syntax, e.offset, e.key.size(),
              "`" + e.key + "` is not a protect pragma keyword (IEEE 1364-2005 28.4)");
      return true;
    }
    switch (kw->kind) {
      case KwKind::String:
        if (takes(e, PExpr::Str, "a string value") && kw->value)
          st.*kw->value = kw->name.ends_with("method") ? lower(e.text) : e.text;
        return true;
      case KwKind::Encoding: setEncoding(e); return true;
      case KwKind::Viewport: addViewport(e); return true;
      case KwKind::License: checkLicense(e, e.offset, e.length); return true;
      case KwKind::Bare:
      case KwKind::Block:
      case KwKind::NextLine: break;
    }
    if (e.kind != PExpr::Bare) problem(ProblemKind::Syntax, e, "`" + e.key + "` takes no value (IEEE 1364-2005 28.4)");
    if (e.key != "reset") return false;
    st = State{};
    return true;
  }
  bool takes(const PExpr& e, PExpr::Kind want, const char* what) {
    if (e.kind == want) return true;
    problem(ProblemKind::Syntax, e, "`" + e.key + "` takes " + what + " (IEEE 1364-2005 28.4)");
    return false;
  }

  void setEncoding(const PExpr& e) {
    if (!takes(e, PExpr::List, "a list `(enctype = \"...\", line_length = n, bytes = n)`")) return;
    std::string enctype = State{}.enctype;
    long long bytes = -1;
    for (const PExpr& item : e.list) {
      if (item.key == "enctype" && item.kind == PExpr::Str)
        enctype = lower(item.text);
      else if (item.key == "bytes" && item.kind == PExpr::Num)
        bytes = item.num;
      else if (item.key != "line_length" || item.kind != PExpr::Num)  // (the lines tell their length themselves)
        return problem(ProblemKind::Syntax, item,
                       "an encoding is `enctype = \"<name>\"`, `line_length = <number>` and `bytes = <number>` (IEEE "
                       "1364-2005 28.4.9)");
    }
    if (enctype != "uuencode" && enctype != "base64" && enctype != "quoted-printable" && enctype != "raw")
      return problem(ProblemKind::Method, e,
                     "the encoding `" + enctype +
                         "` is not one of uuencode, base64, quoted-printable and raw (IEEE 1364-2005 28.4.9)");
    st.enctype = enctype;
    st.bytes = bytes;
  }

  void addViewport(const PExpr& e) {
    if (!takes(e, PExpr::List, "a list `(object = \"<name>\", access = \"<access>\")`")) return;
    Viewport v;
    for (const PExpr& item : e.list) {
      if (item.key == "object" && item.kind == PExpr::Str)
        v.object = item.text;
      else if (item.key == "access" && item.kind == PExpr::Str)
        v.access = lower(item.text);
      else
        return problem(ProblemKind::Syntax, item,
                       "a viewport is `(object = \"<name>\", access = \"<access>\")` (IEEE 1364-2005 28.4.32)");
    }
    if (v.object.empty() || v.access.empty())
      return problem(ProblemKind::Syntax, e, "a viewport names its object and its access (IEEE 1364-2005 28.4.32)");
    if (v.access == "read_write") v.access = "readwrite";
    if (v.access != "read" && v.access != "write" && v.access != "readwrite" && v.access != "none")
      return problem(ProblemKind::Viewport, e,
                     "the access `" + v.access +
                         "` is not one vamsc relaxes: none, read, write or readwrite (IEEE 1364-2005 28.4.32)");
    st.viewports.push_back(State::View{std::move(v), e.offset, e.length});
  }

  // 28.4.28.2, 28.4.29.2: the application loads the library the pragma names and calls its entry
  // function; not licensed when it returns another value than `match` (absent: 0). vamsc loads
  // no library that only a source file names (--license-library), so without that option: "no
  // decryption shall be performed" / "execution shall not begin".
  void checkLicense(const PExpr& e, size_t off, size_t len) {
    License l;
    l.runtime = e.key == "runtime_license";
    const std::string licensedTo = l.runtime ? "run (IEEE 1364-2005 28.4.29)" : "be decrypted (IEEE 1364-2005 28.4.28)";
    if (!license || !*license)
      return problem(ProblemKind::NotLicensed, off, len,
                     "`" + e.key +
                         "`: vamsc loads no license library that --license-library does not name, so the model is not "
                         "licensed to " +
                         licensedTo);
    bool ok = e.kind == PExpr::List;
    long long match = 0;
    for (const PExpr& item : e.list) {
      if (item.key == "library" && item.kind == PExpr::Str)
        l.library = item.text;
      else if (item.key == "entry" && item.kind == PExpr::Str)
        l.entry = item.text;
      else if (item.key == "feature" && item.kind == PExpr::Str)
        l.feature = item.text;
      else if (item.key == "exit" && item.kind == PExpr::Str)
        l.exit = item.text;
      else if (item.key == "match" && item.kind == PExpr::Num)
        match = item.num;
      else
        ok = false;
    }
    if (!ok || l.library.empty() || l.entry.empty())
      return problem(ProblemKind::Syntax, off, len,
                     "`" + e.key +
                         "` is a list `(library = \"...\", entry = \"...\", feature = \"...\", exit = \"...\", match = "
                         "<number>)` (IEEE 1364-2005 28.4.28, 28.4.29)");
    const std::expected<long long, std::string> got = (*license)(l);
    if (!got)
      problem(ProblemKind::NotLicensed, off, len, "`" + e.key + "`: " + got.error());
    else if (*got != match)
      problem(ProblemKind::NotLicensed, off, len,
              "the license function returned " + std::to_string(*got) + ": the model is not licensed to " + licensedTo);
  }

  // ---- blocks: decode, find the key, decrypt, check ------------------------------------------------------
  // The keyword that announced a block, and its place: every problem of the block is reported there.
  struct Block {
    std::string_view kw;
    size_t off, len;
  };
  void problem(ProblemKind k, const Block& b, std::string msg) { problem(k, b.off, b.len, std::move(msg)); }

  std::optional<std::string> decode(std::string_view encoded, const Block& b) {
    const bool sized = st.bytes >= 0;
    const auto bytes = static_cast<size_t>(st.bytes);
    std::string_view body = encoded;
    if (st.enctype == "raw" ||
        st.enctype == "quoted-printable") {  // the line break before the next directive is no data
      if (body.ends_with("\n")) body.remove_suffix(1);
      if (body.ends_with("\r")) body.remove_suffix(1);
    }
    std::optional<std::string> r;
    if (st.enctype == "base64")
      r = base64Decode(body);
    else if (st.enctype == "uuencode")
      r = uudecode(body);
    else if (st.enctype == "quoted-printable")
      r = quotedPrintableDecode(body);
    else
      r = std::string(sized && bytes <= encoded.size() ? encoded.substr(0, bytes) : body);
    if (r && (!sized || r->size() == bytes)) return r;
    problem(ProblemKind::Encoding, b,
            "the " + std::string(b.kw) +
                (r ? " decodes to " + std::to_string(r->size()) +
                         " bytes, but its encoding says bytes=" + std::to_string(st.bytes)
                   : " is not valid " + st.enctype + " text") +
                " (IEEE 1364-2005 28.4.9)");
    return std::nullopt;
  }

  // The key for a block: a session key from the key_block, else the key provider's.
  const std::string* keyFor(const Block& b, const std::optional<std::string>& session, const std::string& owner,
                            const std::string& name, std::string_view nameKw) {
    if (session) return &*session;
    if (name.empty()) {
      problem(ProblemKind::NoKey, b,
              "the " + std::string(b.kw) + " names no key: no `" + std::string(nameKw) +
                  "` is in force (a `reset` restores the defaults, and no key is one; IEEE 1364-2005 28.3, 28.4.31)");
      return nullptr;
    }
    if (const Key* k = keys ? keys->find(owner, name) : nullptr) return &k->bytes;
    const std::string key = (owner.empty() ? std::string() : owner + ":") + name;
    problem(ProblemKind::NoKey, b,
            "no key `" + key + "` for the " + std::string(b.kw) +
                " was provided (--protect-keys=<file> or --protect-key=" + key + "=<hex>)");
    return nullptr;
  }

  std::optional<std::string> decrypt(const Block& b, const std::string& key, const std::string& method,
                                     std::string_view methodKw, std::string_view cipher) {
    const std::string what(b.kw);
    if (method.empty()) {
      problem(ProblemKind::Method, b,
              "the " + what + " has no `" + std::string(methodKw) + "` in force (IEEE 1364-2005 28.4)");
      return std::nullopt;
    }
    if (!symmetricMethod(method)) {
      const bool known = std::ranges::contains(kKnownMethods, std::string_view(method));
      problem(ProblemKind::Method, b,
              "the " + std::string(methodKw) + " `" + method + "` is " +
                  (known ? "an optional method of IEEE 1364-2005 Table 28-3 that vamsc does not have"
                         : "not a method of IEEE 1364-2005 Table 28-3") +
                  "; vamsc decrypts des-cbc and 3des-cbc");
      return std::nullopt;
    }
    if (method == "des-cbc" ? key.size() != 8 : key.size() != 16 && key.size() != 24) {
      problem(ProblemKind::Decrypt, b,
              "the key for the " + what + " has " + std::to_string(key.size()) + " bytes, which " + method +
                  " does not take");
      return std::nullopt;
    }
    std::optional<std::string> clear = cbcDecrypt(key, keys ? std::string_view(keys->iv) : std::string_view(), cipher);
    if (!clear)
      problem(
          ProblemKind::Decrypt, b,
          "the " + what + " does not decrypt with its key: the padding is not valid (a wrong key, IV or corrupt data)");
    return clear;
  }

  // A block or key that follows a keyword line.
  void block(const Block& b, std::string_view encoded) {
    std::optional<std::string> bytes = decode(encoded, b);
    if (!bytes) return;
    if (b.kw == "data_decrypt_key")
      st.dataDecryptKey = std::move(*bytes);
    else if (b.kw == "digest_decrypt_key")
      st.digestDecryptKey = std::move(*bytes);
    else if (b.kw.ends_with("_public_key"))
      return;  // only the asymmetric methods use one; they are refused where used
    else if (keyBlock)
      problem(ProblemKind::Structure, b, "a block inside the key_block");
    else if (b.kw == "data_block")
      dataBlock(b, *bytes);
    else if (b.kw == "key_block")
      readKeyBlock(b, *bytes);
    else
      digestBlock(b, *bytes);
  }

  void dataBlock(const Block& b, std::string_view cipher) {
    skipDigest = false;
    const bool haveKey = haveSessionKey || st.dataDecryptKey || (keys && keys->find(st.dataKeyowner, st.dataKeyname));
    if (!haveKey && !missingKeys.empty()) return reportMissingKeys();
    const std::string* key = keyFor(b, st.dataDecryptKey, st.dataKeyowner, st.dataKeyname, "data_keyname");
    if (!key) return;
    std::optional<std::string> clear = decrypt(b, *key, st.dataMethod, "data_method", cipher);
    if (!clear) return;
    decrypted = true;
    checkLicensesIn(*clear, b);
    cleartext += *clear;
    if (!clear->empty() && clear->back() != '\n') cleartext += '\n';
    remember(b, std::move(*clear));
  }

  // Its cleartext: protect pragmas that give the session keys (28.4.27.2).
  void readKeyBlock(const Block& b, std::string_view cipher) {
    skipDigest = false;
    if (!st.keyKeyname.empty() && (!keys || !keys->find(st.keyKeyowner, st.keyKeyname))) {
      const bool before = failed;
      keyFor(b, std::nullopt, st.keyKeyowner, st.keyKeyname, "key_keyname");
      missingKeys.push_back(std::move(problems.back()));
      problems.pop_back();
      failed = before;
      skipDigest = true;  // its digest cannot be checked either
      return;
    }
    const std::string* key = keyFor(b, std::nullopt, st.keyKeyowner, st.keyKeyname, "key_keyname");
    if (!key) return;
    std::optional<std::string> clear = decrypt(b, *key, st.keyMethod, "key_method", cipher);
    if (!clear) return;
    Reader inner{st, keys, problems, *clear};
    inner.keyBlock = true;
    inner.anchor = b.off;
    inner.anchorLen = b.len;
    inner.lines(0);
    failed = failed || inner.failed;
    haveSessionKey = haveSessionKey || st.dataDecryptKey.has_value();
    remember(b, std::move(*clear));
  }
  void remember(const Block& b, std::string clear) {
    lastClear = std::move(clear);
    lastWhat = b.kw;
    haveLast = true;
  }

  // The digest of the block before it, encrypted with the digest key (28.4.22).
  void digestBlock(const Block& b, std::string got) {
    if (std::exchange(skipDigest, false)) return;
    if (!std::exchange(haveLast, false))
      return problem(ProblemKind::Structure, b,
                     "a digest_block follows a key_block or a data_block (IEEE 1364-2005 28.4.22)");
    auto text = [](const auto& digest) {
      return std::string(digest.begin(), digest.end());
    };
    std::string digest;
    if (st.digestMethod == "sha1")
      digest = text(sha1(lastClear));
    else if (st.digestMethod == "md5")
      digest = text(md5(lastClear));
    else
      return problem(ProblemKind::Method, b,
                     st.digestMethod.empty()
                         ? std::string("the digest_block has no `digest_method` in force (IEEE 1364-2005 28.4.21)")
                         : "the digest_method `" + st.digestMethod +
                               "` is not one vamsc has (sha1, md5; IEEE 1364-2005 Table 28-4)");
    // 28.4.16 to 28.4.20: what no digest_* keyword gives is what the data_* keywords give. A
    // digest without any key of its own may also stand unencrypted.
    const bool ownKey = st.digestDecryptKey || !st.digestKeyname.empty();
    if (ownKey || !st.digestKeyMethod.empty() || got != digest) {
      const std::string* key = keyFor(b, ownKey ? st.digestDecryptKey : st.dataDecryptKey,
                                      st.digestKeyowner.empty() ? st.dataKeyowner : st.digestKeyowner,
                                      st.digestKeyname.empty() ? st.dataKeyname : st.digestKeyname, "digest_keyname");
      if (!key) return;
      std::optional<std::string> clear =
          decrypt(b, *key, st.digestKeyMethod.empty() ? st.dataMethod : st.digestKeyMethod, "digest_key_method", got);
      if (!clear) return;
      got = std::move(*clear);
    }
    if (got != digest)
      problem(ProblemKind::Digest, b,
              "the " + st.digestMethod + " digest of the " + lastWhat +
                  " does not match its digest_block: the protected text is corrupt");
  }

  // "prior to processing the decrypted text" (28.4.28.2): the license pragmas in a data_block's cleartext.
  void checkLicensesIn(std::string_view clear, const Block& b) {
    for (size_t p = 0, end = 0; p < clear.size(); p = nextLine(clear, end)) {
      end = lineEndOf(clear, p);
      std::vector<PExpr> expressions;
      if (const size_t args = protectArgs(clear, p, end); args != std::string_view::npos)
        ExprParser(clear, args, end).parseLine(expressions);
      for (const PExpr& e : expressions)
        if (e.key == "decrypt_license" || e.key == "runtime_license") checkLicense(e, b.off, b.len);
    }
  }

  // ---- lines ----------------------------------------------------------------------------------------------
  // Reads lines from `pos`: in an envelope up to end_protected, in a key_block to the end of its
  // text. `trailingBegin`: the offset past end_protected, `trailingEnd`: that of its line's end.
  struct End {
    bool found = false;
    size_t trailingBegin = 0, trailingEnd = 0, resume = 0;
  };
  // `first`: the expressions after begin_protected on its line (which ends at `firstEnd`):
  // how expressions are spread over directives makes no difference (28.1).
  End lines(size_t pos, const std::vector<PExpr>& first = {}, size_t firstEnd = 0) {
    End end;
    bool ended = !first.empty() && expressions(first, firstEnd, end, pos);
    while (!ended && pos < text.size()) {
      const size_t lineEnd = lineEndOf(text, pos), start = skipBlanks(text, pos, lineEnd);
      std::vector<PExpr> es;
      if (const size_t args = protectArgs(text, pos, lineEnd); args != std::string_view::npos) {
        ExprParser parser(text, args, lineEnd);
        if (parser.parseLine(es)) {
          ended = expressions(es, lineEnd, end, pos);
          continue;
        }
        const Problem& e = parser.error();
        problem(e.kind, e.offset, e.length, e.message);
      } else if (start != lineEnd && text.substr(start, 2) != "//" && !startsWithPragma(text, pos, lineEnd)) {
        // (another pragma has no effect, 19.10)
        problem(ProblemKind::Structure, start, lineEnd - start,
                "a decryption envelope holds only `pragma protect directives and their encoded blocks: this text is in "
                "clear (IEEE 1364-2005 28.1, 28.2.2)");
      }
      pos = nextLine(text, lineEnd);
    }
    if (!haveSessionKey && !decrypted) reportMissingKeys();
    end.resume = pos;
    return end;
  }

  // The expressions of one directive whose line ends at `lineEnd`, and the encoded lines a block
  // keyword among them announces; `pos`: where reading goes on. True at end_protected.
  bool expressions(const std::vector<PExpr>& es, size_t lineEnd, End& end, size_t& pos) {
    const PExpr* blockKw = nullptr;
    for (const PExpr& e : es) {
      if (e.key == "end_protected" && !keyBlock && e.kind == PExpr::Bare) {
        end = End{.found = true, .trailingBegin = e.offset + e.length, .trailingEnd = lineEnd};
        break;
      }
      if (e.key == "begin_protected" || e.key == "begin" || e.key == "end" || e.key == "end_protected")
        problem(ProblemKind::Structure, e,
                "`" + e.key +
                    "` inside a decryption envelope's directives: a nested envelope is part of the encrypted "
                    "data_block (IEEE 1364-2005 28.1)");
      else if (setValue(e))
        continue;
      else if (blockKw)
        problem(ProblemKind::Syntax, e, "one block keyword to a directive");
      else
        blockKw = &e;
    }
    pos = nextLine(text, lineEnd);
    if (blockKw && end.found) {
      problem(ProblemKind::Structure, *blockKw, "the encoded lines of a block come before end_protected");
    } else if (blockKw) {
      const size_t from = std::exchange(pos, encodedLinesEnd(text, pos, blockKw->key));
      block(Block{blockKw->key, blockKw->offset, blockKw->length}, text.substr(from, pos - from));
    }
    return end.found;
  }
};

// Whether `name` stands in `text` as a word.
bool holdsName(std::string_view text, std::string_view name) {
  for (size_t at = text.find(name); at != std::string_view::npos; at = text.find(name, at + 1)) {
    const size_t end = at + name.size();
    if ((at == 0 || !identChar(text[at - 1])) && (end == text.size() || !identChar(text[end]))) return true;
  }
  return false;
}

// Past the line of the `pragma protect end that closes the encryption envelope whose lines start at `from`.
size_t encryptionEnvelopeEnd(std::string_view text, size_t from) {
  while (from < text.size()) {
    const size_t lineEnd = lineEndOf(text, from), args = protectArgs(text, from, lineEnd);
    std::vector<PExpr> es;
    if (args != std::string_view::npos) ExprParser(text, args, lineEnd).parseLine(es);
    from = nextLine(text, lineEnd);
    if (std::ranges::contains(es, "end", &PExpr::key)) break;
  }
  return from;
}
}  // namespace

Protector::Protector(const KeyRing* keys, LicenseCheck license) : keys_(keys), license_(std::move(license)) {
  stack_.push_back(std::make_unique<State>());
}
Protector::~Protector() = default;
uint32_t Protector::depth() const {
  return static_cast<uint32_t>(stack_.size() - 1);
}

Protector::Action Protector::directive(std::string_view text, size_t args, std::vector<Problem>& problems) {
  Action act;
  const size_t lineEnd = lineEndOf(text, args);
  act.resume = nextLine(text, lineEnd);
  std::vector<PExpr> es;
  if (ExprParser parser(text, args, lineEnd); !parser.parseLine(es)) {
    problems.push_back(parser.error());
    return act;
  }
  Reader outer{*stack_.back(), keys_, problems, text, &license_};
  for (auto e = es.begin(); e != es.end(); ++e) {
    if (e->key == "begin_protected" && e->kind == PExpr::Bare) {
      readEnvelope(text, *e, std::vector<PExpr>(e + 1, es.end()), lineEnd, act, problems);
      return act;
    }
    if (e->key == "begin" && e->kind == PExpr::Bare) {
      // 28.2.1: only a tool that provides encryption services acts on an encryption
      // envelope. vamsc does not encrypt, and compiling the text in clear would drop the
      // author's request that it be protected.
      outer.problem(ProblemKind::Encryption, *e,
                    "an encryption envelope (`pragma protect begin`): vamsc provides no encryption service; encrypt "
                    "the file with one, then compile the decryption envelope it writes (IEEE 1364-2005 28.2.1)");
      act.resume = encryptionEnvelopeEnd(text, act.resume);
      return act;
    }
    if (e->key == "end_protected" || e->key == "end") {
      outer.problem(ProblemKind::Structure, *e,
                    "`" + e->key + "` without a `" + (e->key == "end" ? "begin" : "begin_protected") +
                        "` before it (IEEE 1364-2005 28.4)");
    } else if (e->key == "viewport") {
      outer.problem(ProblemKind::Viewport, *e,
                    "a viewport names an object of the envelope it is in; this one is outside any envelope (IEEE "
                    "1364-2005 28.4.32)");
    } else if (!outer.setValue(*e)) {
      outer.problem(ProblemKind::Structure, *e, "`" + e->key + "` outside a decryption envelope (IEEE 1364-2005 28.1)");
      act.resume = encodedLinesEnd(text, act.resume, e->key);
    }
  }
  return act;
}

// The decryption envelope that `begin` starts; `rest`: what follows it on its line.
void Protector::readEnvelope(std::string_view text, const PExpr& begin, const std::vector<PExpr>& rest, size_t lineEnd,
                             Action& act, std::vector<Problem>& problems) {
  act.envelope = true;
  act.envelopeBegin = begin.offset;
  stack_.push_back(std::make_unique<State>(*stack_.back()));
  State& state = *stack_.back();
  state.viewports.clear();
  Reader r{state, keys_, problems, text, &license_};
  const Reader::End end = r.lines(act.resume, rest, lineEnd);
  if (!end.found)
    r.problem(ProblemKind::Structure, begin,
              "this begin_protected has no end_protected (IEEE 1364-2005 28.4.3, 28.4.4)");
  trailing_.emplace_back(end.trailingBegin, end.trailingEnd);
  act.resume = end.resume;
  // A viewport's object "shall be contained within the current envelope" (28.4.32.2).
  for (const State::View& v : state.viewports) {
    if (!r.failed && !holdsName(r.cleartext, v.v.object))
      r.problem(ProblemKind::Viewport, v.offset, v.length,
                "the viewport's object `" + v.v.object + "` is not declared in this envelope (IEEE 1364-2005 28.4.32)");
    act.viewports.push_back(v.v);
  }
  act.decrypted = !r.failed;
  if (act.decrypted) act.cleartext = std::move(r.cleartext);
}

void Protector::reset() {
  *stack_.back() = State{};
}

size_t Protector::leave(std::string_view text, std::vector<Problem>& problems) {
  if (stack_.size() <= 1) return std::string_view::npos;
  stack_.pop_back();
  const auto [from, to] = trailing_.back();
  trailing_.pop_back();
  std::vector<PExpr> es;
  if (ExprParser parser(text, from, to); !parser.parseLine(es)) problems.push_back(parser.error());
  Reader outer{*stack_.back(), keys_, problems, text, &license_};
  for (const PExpr& e : es) {
    if (e.key == "begin_protected" || e.key == "begin") return e.offset;  // the next envelope, on the same line
    if (!outer.setValue(e)) outer.problem(ProblemKind::Structure, e, "`" + e.key + "` after end_protected on its line");
  }
  return std::string_view::npos;
}

}  // namespace vams::protect
