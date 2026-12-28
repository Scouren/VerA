// The protect pragma interpreter (IEEE 1364-2005 clause 28) and the key provider. The
// preprocessor hands it each `pragma protect directive as text; it keeps the pragma
// keyword values (28.3, 28.4) and reads a decryption envelope from begin_protected to
// end_protected: decodes and decrypts its key_block, data_block and digest_block, checks
// the digests, and returns the data blocks' cleartext. Nothing it reports quotes
// decrypted text. docs/notes/protect.md.
#include <charconv>
#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>
#include <map>
#include <sstream>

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
// Whether the line that starts at `p` begins (after blanks) with the directive `pragma.
bool startsWithPragma(std::string_view t, size_t p, size_t end, size_t* after = nullptr) {
  p = skipBlanks(t, p, end);
  if (t.substr(p, 7) != "`pragma" || (p + 7 < end && identChar(t[p + 7]))) return false;
  if (after) *after = p + 7;
  return true;
}
// After `pragma at `p`: the offset past the word `protect`, or npos.
size_t afterProtect(std::string_view t, size_t p, size_t end) {
  p = skipBlanks(t, p, end);
  if (t.substr(p, 7) != "protect" || (p + 7 < end && identChar(t[p + 7]))) return std::string_view::npos;
  return p + 7;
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
std::string lower(std::string_view s) {
  std::string r(s);
  for (char& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return r;
}

// ---- pragma expressions (19.10) ----------------------------------------------------------------
//   pragma_expression ::= pragma_keyword [ = pragma_value ]
//   pragma_value ::= ( pragma_expression { , pragma_expression } ) | number | string | identifier
struct PExpr {
  enum Kind : uint8_t { Bare, Str, Num, Id, List } kind = Bare;
  std::string key;    // the keyword (empty for a value in a list)
  std::string text;   // Str / Id
  long long num = 0;  // Num
  std::vector<PExpr> list;
  size_t offset = 0, length = 0;
};

class ExprParser {
 public:
  ExprParser(std::string_view t, size_t begin, size_t end) : t_(t), p_(begin), end_(end) {}
  // The comma- or blank-separated list of expressions up to the end of the line.
  bool parseLine(std::vector<PExpr>& out, std::string& error, size_t& errorAt) {
    for (;;) {
      skip();
      while (p_ < end_ && t_[p_] == ',') ++p_, skip();
      if (p_ >= end_) return true;
      PExpr e;
      if (!expr(e, error, errorAt)) return false;
      out.push_back(std::move(e));
      skip();
      if (p_ < end_ && t_[p_] == ',') ++p_;
    }
  }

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
  bool fail(std::string& error, size_t& at, std::string why) {
    error = std::move(why);
    at = p_;
    return false;
  }
  bool expr(PExpr& e, std::string& error, size_t& at) {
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
        if (!value(e, error, at)) return false;
      } else {
        p_ = save;
      }
      e.length = p_ - e.offset;
      return true;
    }
    if (!value(e, error, at)) return false;  // a value alone (inside a list)
    e.length = p_ - e.offset;
    return true;
  }
  bool value(PExpr& e, std::string& error, size_t& at) {
    if (p_ >= end_) return fail(error, at, "a value follows `=`");
    char c = t_[p_];
    if (c == '"') {
      std::string s;
      ++p_;
      while (p_ < end_ && t_[p_] != '"') {
        if (t_[p_] == '\\' && p_ + 1 < end_) ++p_;
        s += t_[p_++];
      }
      if (p_ >= end_) return fail(error, at, "the string is not closed on this line");
      ++p_;
      e.kind = PExpr::Str;
      e.text = std::move(s);
      return true;
    }
    if (std::isdigit(static_cast<unsigned char>(c))) {
      long long v = 0;
      while (p_ < end_ && (std::isdigit(static_cast<unsigned char>(t_[p_])) || t_[p_] == '_')) {
        if (t_[p_] != '_') v = v * 10 + (t_[p_] - '0');
        if (v > (1ll << 40)) return fail(error, at, "the number is too large");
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
      if (++depth_ > 1000) return fail(error, at, "the lists are nested too deeply");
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
        if (!expr(item, error, at)) return false;
        e.list.push_back(std::move(item));
        skip();
        if (p_ < end_ && t_[p_] == ',') {
          ++p_;
          continue;
        }
        if (p_ < end_ && t_[p_] == ')') continue;
        return fail(error, at, "`,` or `)` expected in the list");
      }
    }
    return fail(error, at, std::string("a string, a number, a name or `(` expected, found `") + c + "`");
  }
  std::string_view t_;
  size_t p_, end_;
  int depth_ = 0;  // of lists
};

// What the keywords take (28.4).
enum class KwKind : uint8_t { Bare, String, Encoding, License, Viewport, Block, NextLine };
struct KwInfo {
  std::string_view name;
  KwKind kind;
};
constexpr KwInfo kKeywords[] = {
    {"begin", KwKind::Bare},
    {"end", KwKind::Bare},
    {"begin_protected", KwKind::Bare},
    {"end_protected", KwKind::Bare},
    {"author", KwKind::String},
    {"author_info", KwKind::String},
    {"encrypt_agent", KwKind::String},
    {"encrypt_agent_info", KwKind::String},
    {"encoding", KwKind::Encoding},
    {"data_keyowner", KwKind::String},
    {"data_method", KwKind::String},
    {"data_keyname", KwKind::String},
    {"data_public_key", KwKind::NextLine},
    {"data_decrypt_key", KwKind::NextLine},
    {"data_block", KwKind::Block},
    {"digest_keyowner", KwKind::String},
    {"digest_key_method", KwKind::String},
    {"digest_keyname", KwKind::String},
    {"digest_public_key", KwKind::NextLine},
    {"digest_decrypt_key", KwKind::NextLine},
    {"digest_method", KwKind::String},
    {"digest_block", KwKind::Block},
    {"key_keyowner", KwKind::String},
    {"key_method", KwKind::String},
    {"key_keyname", KwKind::String},
    {"key_public_key", KwKind::NextLine},
    {"key_block", KwKind::Block},
    {"decrypt_license", KwKind::License},
    {"runtime_license", KwKind::License},
    {"comment", KwKind::String},
    {"reset", KwKind::Bare},
    {"viewport", KwKind::Viewport},
};
const KwInfo* keyword(std::string_view name) {
  for (const KwInfo& k : kKeywords)
    if (k.name == name) return &k;
  return nullptr;
}

bool symmetricMethod(std::string_view m) {
  return m == "des-cbc" || m == "3des-cbc";
}
constexpr std::string_view kKnownMethods[] = {
    "des-cbc",        "3des-cbc",       "aes128-cbc",  "aes256-cbc", "blowfish-cbc", "twofish128-cbc", "twofish256-cbc",
    "serpent128-cbc", "serpent256-cbc", "cast128-cbc", "rsa",        "elgamal",      "pgp-rsa"};

}  // namespace

// ---- the encoded data a lexer must not read -----------------------------------------------------
size_t encodedDataEnd(std::string_view text, size_t afterPragma) {
  size_t le = lineEndOf(text, afterPragma);
  size_t p = afterProtect(text, afterPragma, le);
  if (p == std::string_view::npos) return 0;
  // The last keyword of the line that announces encoded lines decides.
  KwKind found = KwKind::Bare;
  bool any = false;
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
          k && (k->kind == KwKind::Block || k->kind == KwKind::NextLine)) {
        found = k->kind;
        any = true;
      }
      continue;
    }
    ++q;
  }
  if (!any) return 0;
  size_t from = nextLine(text, le);
  if (found == KwKind::NextLine) return nextLine(text, lineEndOf(text, from));
  return encodedEnd(text, from);
}

// ---- the key provider ------------------------------------------------------------------------------
namespace {
// A small JSON reader: enough for the key profile (objects, arrays, strings, numbers, literals).
struct Json {
  enum Kind : uint8_t { Null, Bool, Number, String, Array, Object } kind = Null;
  std::string str;
  std::vector<Json> items;
  std::vector<std::string> names;  // of an object's members; their values are in `items`
  const Json* get(std::string_view k) const {
    const auto at = std::ranges::find(names, k);
    return at == names.end() ? nullptr : &items[static_cast<size_t>(at - names.begin())];
  }
};
class JsonReader {
 public:
  explicit JsonReader(std::string_view t) : t_(t) {}
  bool document(Json& out) {
    if (!value(out, 0)) return false;
    ws();
    return p_ == t_.size();
  }
  size_t where() const { return p_; }

 private:
  void ws() {
    while (p_ < t_.size() && std::isspace(static_cast<unsigned char>(t_[p_]))) ++p_;
  }
  bool string(std::string& s) {
    if (p_ >= t_.size() || t_[p_] != '"') return false;
    ++p_;
    while (p_ < t_.size() && t_[p_] != '"') {
      char c = t_[p_++];
      if (c != '\\') {
        s += c;
        continue;
      }
      if (p_ >= t_.size()) return false;
      char e = t_[p_++];
      switch (e) {
        case 'n': s += '\n'; break;
        case 't': s += '\t'; break;
        case 'r': s += '\r'; break;
        case 'b': s += '\b'; break;
        case 'f': s += '\f'; break;
        case 'u': {
          if (p_ + 4 > t_.size()) return false;
          unsigned v = 0;
          const char* digits = t_.data() + p_;
          if (std::from_chars(digits, digits + 4, v, 16).ptr != digits + 4) return false;
          p_ += 4;
          if (v < 0x80)
            s += static_cast<char>(v);
          else if (v < 0x800)
            s += static_cast<char>(0xC0 | v >> 6), s += static_cast<char>(0x80 | (v & 63));
          else
            s += static_cast<char>(0xE0 | v >> 12), s += static_cast<char>(0x80 | (v >> 6 & 63)),
                s += static_cast<char>(0x80 | (v & 63));
          break;
        }
        default: s += e;
      }
    }
    if (p_ >= t_.size()) return false;
    ++p_;
    return true;
  }
  bool value(Json& v, int depth) {
    if (depth > 64) return false;
    ws();
    if (p_ >= t_.size()) return false;
    char c = t_[p_];
    if (c == '{') {
      v.kind = Json::Object;
      ++p_;
      ws();
      if (p_ < t_.size() && t_[p_] == '}') return ++p_, true;
      for (;;) {
        ws();
        std::string name;
        if (!string(name)) return false;
        ws();
        if (p_ >= t_.size() || t_[p_] != ':') return false;
        ++p_;
        Json item;
        if (!value(item, depth + 1)) return false;
        v.names.push_back(std::move(name)), v.items.push_back(std::move(item));
        ws();
        if (p_ < t_.size() && t_[p_] == ',') {
          ++p_;
          continue;
        }
        if (p_ < t_.size() && t_[p_] == '}') return ++p_, true;
        return false;
      }
    }
    if (c == '[') {
      v.kind = Json::Array;
      ++p_;
      ws();
      if (p_ < t_.size() && t_[p_] == ']') return ++p_, true;
      for (;;) {
        Json item;
        if (!value(item, depth + 1)) return false;
        v.items.push_back(std::move(item));
        ws();
        if (p_ < t_.size() && t_[p_] == ',') {
          ++p_;
          continue;
        }
        if (p_ < t_.size() && t_[p_] == ']') return ++p_, true;
        return false;
      }
    }
    if (c == '"') {
      v.kind = Json::String;
      return string(v.str);
    }
    for (std::string_view lit : {"true", "false", "null"})
      if (t_.substr(p_, lit.size()) == lit) {
        v.kind = lit == "null" ? Json::Null : Json::Bool;
        v.str = std::string(lit);
        p_ += lit.size();
        return true;
      }
    size_t b = p_;
    while (p_ < t_.size() && (std::isdigit(static_cast<unsigned char>(t_[p_])) || std::strchr("+-.eE", t_[p_]))) ++p_;
    if (p_ == b) return false;
    v.kind = Json::Number;
    v.str = std::string(t_.substr(b, p_ - b));
    return true;
  }
  std::string_view t_;
  size_t p_ = 0;
};
}  // namespace

std::expected<void, std::string> KeyRing::setIv(std::string_view hex) {
  auto iv = hexDecode(hex);
  if (!iv || iv->size() != 8)
    return std::unexpected("the IV is 16 hexadecimal digits (8 bytes), got `" + std::string(hex) + "`");
  this->iv = *iv;
  return {};
}

std::expected<void, std::string> KeyRing::addOption(std::string_view spec) {
  size_t eq = spec.rfind('=');
  if (eq == std::string_view::npos || eq == 0)
    return std::unexpected("expected [owner:]name=<hex key>, got `" + std::string(spec) + "`");
  std::string_view who = spec.substr(0, eq);
  Key k;
  if (size_t colon = who.find(':'); colon != std::string_view::npos) {
    k.owner = std::string(who.substr(0, colon));
    k.name = std::string(who.substr(colon + 1));
  } else {
    k.name = std::string(who);
  }
  auto bytes = hexDecode(spec.substr(eq + 1));
  if (k.name.empty() || !bytes || bytes->empty() || bytes->size() % 8 != 0 || bytes->size() > 24)
    return std::unexpected("key `" + std::string(who) +
                           "`: a key is 8 bytes (des-cbc) or 16 or 24 bytes (3des-cbc), written in hexadecimal");
  k.bytes = std::move(*bytes);
  keys.push_back(std::move(k));
  return {};
}

std::expected<void, std::string> KeyRing::loadText(std::string_view text) {
  size_t first = text.find_first_not_of(" \t\r\n");
  if (first != std::string_view::npos && text[first] == '{') {
    Json doc;
    JsonReader r(text);
    if (!r.document(doc) || doc.kind != Json::Object)
      return std::unexpected("not valid JSON (near byte " + std::to_string(r.where()) + ")");
    const Json* profile = doc.get("profile");
    const Json* iv = profile ? profile->get("iv_hex") : doc.get("iv_hex");
    if (iv && iv->kind == Json::String)
      if (auto ok = setIv(iv->str); !ok) return ok;
    if (profile) {
      if (const Json* m = profile->get("data_method"); m && m->kind == Json::String && !symmetricMethod(lower(m->str)))
        return std::unexpected("the profile's data_method `" + m->str + "` is not one vamsc has (des-cbc, 3des-cbc)");
      if (const Json* pad = profile->get("padding");
          pad && pad->kind == Json::String && lower(pad->str).find("pkcs") == std::string::npos)
        return std::unexpected("the profile's padding `" + pad->str + "` is not PKCS#7, the only padding vamsc has");
    }
    const Json* list = doc.get("keys");
    if (!list || list->kind != Json::Array) return std::unexpected("no \"keys\" array");
    for (const Json& k : list->items) {
      const Json* name = k.get("name");
      const Json* hex = k.get("key_hex");
      const Json* owner = k.get("owner");
      if (!name || !hex || name->kind != Json::String || hex->kind != Json::String)
        return std::unexpected("a key without \"name\" and \"key_hex\"");
      std::string spec =
          (owner && owner->kind == Json::String ? owner->str + ":" : std::string()) + name->str + "=" + hex->str;
      if (auto ok = addOption(spec); !ok) return ok;
    }
    return {};
  }
  std::istringstream in{std::string(text)};
  std::string line;
  for (int n = 1; std::getline(in, line); ++n) {
    if (size_t h = line.find('#'); h != std::string::npos) line.resize(h);
    std::istringstream words(line);
    std::vector<std::string> w;
    for (std::string x; words >> x;) w.push_back(x);
    if (w.empty()) continue;
    std::expected<void, std::string> ok;
    if (w[0] == "iv" && w.size() == 2)
      ok = setIv(w[1]);
    else if (w[0] == "key" && w.size() == 4)
      ok = addOption(w[1] + ":" + w[2] + "=" + w[3]);
    else if (w[0] == "key" && w.size() == 3)
      ok = addOption(w[1] + "=" + w[2]);
    else
      ok = std::unexpected(std::string("expected `key <owner> <name> <hex>` or `iv <hex>`"));
    if (!ok) return std::unexpected("line " + std::to_string(n) + ": " + ok.error());
  }
  return {};
}

std::expected<void, std::string> KeyRing::loadFile(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return std::unexpected("cannot read `" + path + "`");
  std::stringstream ss;
  ss << f.rdbuf();
  if (auto ok = loadText(ss.str()); !ok) return std::unexpected("`" + path + "`: " + ok.error());
  return {};
}

const Key* KeyRing::find(std::string_view owner, std::string_view name) const {
  const Key* found = nullptr;
  for (const Key& k : keys) {
    if (k.name != name || (!owner.empty() && k.owner != owner)) continue;
    if (found && found->bytes != k.bytes) return nullptr;  // ambiguous without an owner
    if (!found) found = &k;
  }
  return found;
}

// ---- the interpreter ----------------------------------------------------------------------------
// The pragma keyword values in force (28.3); reset restores these defaults (28.4.31).
struct Protector::State {
  std::string enctype = "uuencode";
  long long bytes = -1, lineLength = -1;
  std::string dataKeyowner, dataMethod, dataKeyname, digestKeyowner, digestKeyMethod, digestKeyname, digestMethod,
      keyKeyowner, keyMethod, keyKeyname;
  std::optional<std::string> dataDecryptKey, digestDecryptKey;
  struct View {
    Viewport v;
    size_t offset, length;
  };
  std::vector<View> viewports;
};

namespace {
// One envelope being read, or a key_block's cleartext being read.
struct Reader {
  Reader(Protector::State& s, const KeyRing* k, std::vector<Problem>& p, std::string_view t,
         const LicenseCheck* l = nullptr)
      : st(s), keys(k), problems(p), text(t), license(l) {}
  Protector::State& st;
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
    if (keyBlock) {
      (void)msg;  // it could quote the cleartext
      problems.push_back(
          Problem{k, anchor, anchorLen,
                  "the cleartext of the key_block is not valid: the details are withheld (IEEE 1364-2005 28.4.27)"});
      return;
    }
    problems.push_back(Problem{k, off, len, std::move(msg)});
  }

  // Sets a value keyword; false for keywords the caller must handle.
  bool setValue(const PExpr& e) {
    const KwInfo* kw = keyword(e.key);
    if (!kw) {
      problem(ProblemKind::Syntax, e.offset, e.key.size(),
              keyBlock ? "a keyword that is not a protect pragma keyword"
                       : "`" + e.key + "` is not a protect pragma keyword (IEEE 1364-2005 28.4)");
      return true;
    }
    auto needKind = [&](PExpr::Kind want, const char* what) {
      if (e.kind == want) return true;
      problem(ProblemKind::Syntax, e.offset, e.length, "`" + e.key + "` takes " + what + " (IEEE 1364-2005 28.4)");
      return false;
    };
    switch (kw->kind) {
      case KwKind::String: {
        if (!needKind(PExpr::Str, "a string value")) return true;
        std::string v = e.text;
        std::string_view k = e.key;
        if (k.ends_with("method")) v = lower(v);
        if (k == "data_keyowner")
          st.dataKeyowner = v;
        else if (k == "data_method")
          st.dataMethod = v;
        else if (k == "data_keyname")
          st.dataKeyname = v;
        else if (k == "digest_keyowner")
          st.digestKeyowner = v;
        else if (k == "digest_key_method")
          st.digestKeyMethod = v;
        else if (k == "digest_keyname")
          st.digestKeyname = v;
        else if (k == "digest_method")
          st.digestMethod = v;
        else if (k == "key_keyowner")
          st.keyKeyowner = v;
        else if (k == "key_method")
          st.keyMethod = v;
        else if (k == "key_keyname")
          st.keyKeyname = v;
        // author, author_info, encrypt_agent, encrypt_agent_info, comment: cleartext
        // metadata, "DECRYPTION INPUT: none" (28.4.5-28.4.8, 28.4.30).
        return true;
      }
      case KwKind::Encoding: {
        if (!needKind(PExpr::List, "a list `(enctype = \"...\", line_length = n, bytes = n)`")) return true;
        Protector::State fresh;
        std::string enctype = fresh.enctype;
        long long bytes = -1, lineLength = -1;
        for (const PExpr& item : e.list) {
          if (item.key == "enctype" && item.kind == PExpr::Str)
            enctype = lower(item.text);
          else if (item.key == "bytes" && item.kind == PExpr::Num)
            bytes = item.num;
          else if (item.key == "line_length" && item.kind == PExpr::Num)
            lineLength = item.num;
          else {
            problem(ProblemKind::Syntax, item.offset, item.length,
                    "an encoding is `enctype = \"<name>\"`, `line_length = <number>` and `bytes = <number>` (IEEE "
                    "1364-2005 28.4.9)");
            return true;
          }
        }
        if (enctype != "uuencode" && enctype != "base64" && enctype != "quoted-printable" && enctype != "raw") {
          problem(ProblemKind::Method, e.offset, e.length,
                  "the encoding `" + enctype +
                      "` is not one of uuencode, base64, quoted-printable and raw (IEEE 1364-2005 28.4.9)");
          return true;
        }
        st.enctype = enctype;
        st.bytes = bytes;
        st.lineLength = lineLength;
        return true;
      }
      case KwKind::Viewport: {
        if (!needKind(PExpr::List, "a list `(object = \"<name>\", access = \"<access>\")`")) return true;
        Viewport v;
        for (const PExpr& item : e.list) {
          if (item.key == "object" && item.kind == PExpr::Str)
            v.object = item.text;
          else if (item.key == "access" && item.kind == PExpr::Str)
            v.access = lower(item.text);
          else {
            problem(ProblemKind::Syntax, item.offset, item.length,
                    "a viewport is `(object = \"<name>\", access = \"<access>\")` (IEEE 1364-2005 28.4.32)");
            return true;
          }
        }
        if (v.object.empty() || v.access.empty()) {
          problem(ProblemKind::Syntax, e.offset, e.length,
                  "a viewport names its object and its access (IEEE 1364-2005 28.4.32)");
          return true;
        }
        if (v.access != "read" && v.access != "write" && v.access != "readwrite" && v.access != "read_write" &&
            v.access != "none") {
          problem(ProblemKind::Viewport, e.offset, e.length,
                  "the access `" + v.access +
                      "` is not one vamsc relaxes: none, read, write or readwrite (IEEE 1364-2005 28.4.32)");
          return true;
        }
        if (v.access == "read_write") v.access = "readwrite";
        st.viewports.push_back(Protector::State::View{std::move(v), e.offset, e.length});
        return true;
      }
      case KwKind::License:
        if (license && *license) {  // --license-library
          checkLicense(e, e.offset, e.length);
          return true;
        }
        // 28.4.28.2, 28.4.29.2: the application loads the library the pragma names and calls
        // its entry function; vamsc loads no library that only a source file names, so without
        // --license-library it is not licensed: "no decryption shall be performed" / "execution shall not begin".
        problem(ProblemKind::NotLicensed, e.offset, e.length,
                "`" + e.key +
                    "`: vamsc loads no license library that --license-library does not name, so the model is not "
                    "licensed to " +
                    (e.key == "decrypt_license" ? "be decrypted" : "run") + " (IEEE 1364-2005 " +
                    (e.key == "decrypt_license" ? "28.4.28" : "28.4.29") + ")");
        return true;
      case KwKind::Bare:
      case KwKind::Block:
      case KwKind::NextLine:
        if (e.kind != PExpr::Bare)
          problem(ProblemKind::Syntax, e.offset, e.length, "`" + e.key + "` takes no value (IEEE 1364-2005 28.4)");
        if (e.key == "reset") {
          st = Protector::State{};
          return true;
        }
        return false;
    }
    return false;
  }

  // 28.4.28.2, 28.4.29.2: calls the entry function; not licensed when it returns another value
  // than `match` (absent: 0).
  void checkLicense(const PExpr& e, size_t off, size_t len) {
    License l;
    l.runtime = e.key == "runtime_license";
    bool ok = e.kind == PExpr::List;
    long long match = 0;
    if (ok)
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
    if (!ok || l.library.empty() || l.entry.empty()) {
      problem(ProblemKind::Syntax, off, len,
              "`" + e.key +
                  "` is a list `(library = \"...\", entry = \"...\", feature = \"...\", exit = \"...\", match = "
                  "<number>)` (IEEE 1364-2005 28.4.28, 28.4.29)");
      return;
    }
    auto got = (*license)(l);
    if (!got)
      problem(ProblemKind::NotLicensed, off, len, "`" + e.key + "`: " + got.error());
    else if (*got != match)
      problem(ProblemKind::NotLicensed, off, len,
              "the license function returned " + std::to_string(*got) + ": the model is not licensed to " +
                  (l.runtime ? "run (IEEE 1364-2005 28.4.29)" : "be decrypted (IEEE 1364-2005 28.4.28)"));
  }

  std::optional<std::string> decode(std::string_view encoded, size_t off, size_t len, std::string_view what) {
    std::optional<std::string> r;
    std::string_view body = encoded;
    if (st.enctype == "raw" ||
        st.enctype == "quoted-printable") {  // the line break before the next directive is no data
      if (body.ends_with("\n")) body.remove_suffix(1);
      if (body.ends_with("\r")) body.remove_suffix(1);
    }
    if (st.enctype == "base64")
      r = base64Decode(body);
    else if (st.enctype == "uuencode")
      r = uudecode(body);
    else if (st.enctype == "quoted-printable")
      r = quotedPrintableDecode(body);
    else
      r = st.bytes >= 0 && static_cast<size_t>(st.bytes) <= encoded.size()
              ? std::string(encoded.substr(0, static_cast<size_t>(st.bytes)))
              : std::string(body);
    if (!r) {
      problem(ProblemKind::Encoding, off, len,
              "the " + std::string(what) + " is not valid " + st.enctype + " text (IEEE 1364-2005 28.4.9)");
      return std::nullopt;
    }
    if (st.bytes >= 0 && r->size() != static_cast<size_t>(st.bytes)) {
      problem(ProblemKind::Encoding, off, len,
              "the " + std::string(what) + " decodes to " + std::to_string(r->size()) +
                  " bytes, but its encoding says bytes=" + std::to_string(st.bytes) + " (IEEE 1364-2005 28.4.9)");
      return std::nullopt;
    }
    return r;
  }

  // The key for a block: a session key from the key_block, else the key provider's.
  const std::string* keyFor(const std::optional<std::string>& session, const std::string& owner,
                            const std::string& name, std::string_view what, std::string_view nameKw, size_t off,
                            size_t len) {
    if (session) return &*session;
    if (name.empty()) {
      problem(ProblemKind::NoKey, off, len,
              "the " + std::string(what) + " names no key: no `" + std::string(nameKw) +
                  "` is in force (a `reset` restores the defaults, and no key is one; IEEE 1364-2005 28.3, 28.4.31)");
      return nullptr;
    }
    const Key* k = keys ? keys->find(owner, name) : nullptr;
    if (!k) {
      problem(ProblemKind::NoKey, off, len,
              "no key `" + (owner.empty() ? std::string() : owner + ":") + name + "` for the " + std::string(what) +
                  " was provided (--protect-keys=<file> or --protect-key=" +
                  (owner.empty() ? std::string() : owner + ":") + name + "=<hex>)");
      return nullptr;
    }
    return &k->bytes;
  }
  bool methodOk(const std::string& method, std::string_view kw, std::string_view what, size_t off, size_t len) {
    if (method.empty()) {
      problem(ProblemKind::Method, off, len,
              "the " + std::string(what) + " has no `" + std::string(kw) + "` in force (IEEE 1364-2005 28.4)");
      return false;
    }
    if (symmetricMethod(method)) return true;
    bool known = std::ranges::contains(kKnownMethods, std::string_view(method));
    problem(ProblemKind::Method, off, len,
            "the " + std::string(kw) + " `" + method + "` is " +
                (known ? "an optional method of IEEE 1364-2005 Table 28-3 that vamsc does not have"
                       : "not a method of IEEE 1364-2005 Table 28-3") +
                "; vamsc decrypts des-cbc and 3des-cbc");
    return false;
  }
  std::optional<std::string> decrypt(const std::string& key, const std::string& method, std::string_view cipher,
                                     std::string_view what, size_t off, size_t len) {
    if ((method == "des-cbc" && key.size() != 8) || (method == "3des-cbc" && key.size() != 16 && key.size() != 24)) {
      problem(ProblemKind::Decrypt, off, len,
              "the key for the " + std::string(what) + " has " + std::to_string(key.size()) + " bytes, which " +
                  method + " does not take");
      return std::nullopt;
    }
    std::string_view iv = keys ? std::string_view(keys->iv) : std::string_view();
    auto r = cbcDecrypt(key, iv, cipher);
    if (!r)
      problem(ProblemKind::Decrypt, off, len,
              "the " + std::string(what) +
                  " does not decrypt with its key: the padding is not valid (a wrong key, IV or corrupt data)");
    return r;
  }

  // A block or key that follows a keyword line: [from, to) of `text`.
  void block(std::string_view kw, size_t from, size_t to, size_t off, size_t len) {
    std::string_view encoded = text.substr(from, to - from);
    auto bytes = decode(encoded, off, len, kw);
    if (!bytes) return;
    if (kw == "data_decrypt_key") {
      st.dataDecryptKey = std::move(*bytes);
      return;
    }
    if (kw == "digest_decrypt_key") {
      st.digestDecryptKey = std::move(*bytes);
      return;
    }
    if (kw.ends_with("_public_key")) return;  // only the asymmetric methods use one; they are refused where used
    if (keyBlock) {
      problem(ProblemKind::Structure, off, len, "a block inside the key_block");
      return;
    }
    if (kw == "data_block" || kw == "key_block") {
      bool data = kw == "data_block";
      skipDigest = false;
      if (data && !haveSessionKey && !st.dataDecryptKey && !missingKeys.empty() &&
          !(keys && keys->find(st.dataKeyowner, st.dataKeyname))) {
        for (const Problem& p : missingKeys) problem(p.kind, p.offset, p.length, p.message);
        missingKeys.clear();
        return;
      }
      if (!data && !st.keyKeyname.empty() && (!keys || !keys->find(st.keyKeyowner, st.keyKeyname))) {
        const bool before = failed;
        keyFor(std::nullopt, st.keyKeyowner, st.keyKeyname, kw, "key_keyname", off, len);
        missingKeys.push_back(std::move(problems.back()));
        problems.pop_back();
        failed = before;
        skipDigest = true;  // its digest cannot be checked either
        return;
      }
      const std::string* key =
          data ? keyFor(st.dataDecryptKey, st.dataKeyowner, st.dataKeyname, kw, "data_keyname", off, len)
               : keyFor(std::nullopt, st.keyKeyowner, st.keyKeyname, kw, "key_keyname", off, len);
      if (!key) return;
      const std::string& method = data ? st.dataMethod : st.keyMethod;
      if (!methodOk(method, data ? "data_method" : "key_method", kw, off, len)) return;
      auto clear = decrypt(*key, method, *bytes, kw, off, len);
      if (!clear) return;
      lastClear = *clear;
      lastWhat = kw;
      haveLast = true;
      if (data) {
        decrypted = true;
        licenseCheck(*clear, off, len);
        cleartext += *clear;
        if (!clear->empty() && clear->back() != '\n') cleartext += '\n';
        return;
      }
      // The key_block's cleartext: protect pragmas that give the session keys (28.4.27.2).
      Reader inner{st, keys, problems, *clear};
      inner.keyBlock = true;
      inner.anchor = off;
      inner.anchorLen = len;
      inner.lines(0);
      failed = failed || inner.failed;
      haveSessionKey = haveSessionKey || st.dataDecryptKey.has_value();
      return;
    }
    // digest_block (28.4.22): the digest of the block before it, encrypted with the digest key.
    if (skipDigest) {
      skipDigest = false;
      return;
    }
    if (!haveLast) {
      problem(ProblemKind::Structure, off, len,
              "a digest_block follows a key_block or a data_block (IEEE 1364-2005 28.4.22)");
      return;
    }
    haveLast = false;
    std::string digest;
    if (st.digestMethod == "sha1") {
      auto d = sha1(lastClear);
      digest.assign(d.begin(), d.end());
    } else if (st.digestMethod == "md5") {
      auto d = md5(lastClear);
      digest.assign(d.begin(), d.end());
    } else {
      problem(ProblemKind::Method, off, len,
              st.digestMethod.empty()
                  ? std::string("the digest_block has no `digest_method` in force (IEEE 1364-2005 28.4.21)")
                  : "the digest_method `" + st.digestMethod +
                        "` is not one vamsc has (sha1, md5; IEEE 1364-2005 Table 28-4)");
      return;
    }
    // 28.4.16 to 28.4.20: what no digest_* keyword gives is what the data_* keywords give. A
    // digest without any key of its own may also stand unencrypted.
    std::string got = *bytes;
    const bool keyed = st.digestDecryptKey || !st.digestKeyname.empty() || !st.digestKeyMethod.empty();
    if (keyed || got != digest) {
      const bool ownKey = st.digestDecryptKey || !st.digestKeyname.empty();
      const std::optional<std::string>& session = ownKey ? st.digestDecryptKey : st.dataDecryptKey;
      const std::string& method = st.digestKeyMethod.empty() ? st.dataMethod : st.digestKeyMethod;
      const std::string* key =
          keyFor(session, st.digestKeyowner.empty() ? st.dataKeyowner : st.digestKeyowner,
                 st.digestKeyname.empty() ? st.dataKeyname : st.digestKeyname, kw, "digest_keyname", off, len);
      if (!key || !methodOk(method, "digest_key_method", kw, off, len)) return;
      auto clear = decrypt(*key, method, *bytes, kw, off, len);
      if (!clear) return;
      got = *clear;
    }
    if (got != digest)
      problem(ProblemKind::Digest, off, len,
              "the " + st.digestMethod + " digest of the " + lastWhat +
                  " does not match its digest_block: the protected text is corrupt");
  }

  // "prior to processing the decrypted text" (28.4.28.2): a license pragma in the cleartext.
  void licenseCheck(std::string_view clear, size_t off, size_t len) {
    for (size_t p = 0; p < clear.size();) {
      size_t le = lineEndOf(clear, p), after = 0;
      if (startsWithPragma(clear, p, le, &after)) {
        size_t a = afterProtect(clear, after, le);
        if (a != std::string_view::npos) {
          std::vector<PExpr> es;
          std::string err;
          size_t at = 0;
          ExprParser(clear, a, le).parseLine(es, err, at);
          for (const PExpr& e : es)
            if (e.key != "decrypt_license" && e.key != "runtime_license")
              continue;
            else if (license && *license)
              checkLicense(e, off, len);
            else
              problem(ProblemKind::NotLicensed, off, len,
                      "the data_block holds a `" + e.key +
                          "` pragma: vamsc loads no license library that --license-library does not name, so the model "
                          "is not licensed to " +
                          (e.key == "decrypt_license" ? "be decrypted (IEEE 1364-2005 28.4.28)"
                                                      : "run (IEEE 1364-2005 28.4.29)"));
        }
      }
      p = nextLine(clear, le);
    }
  }

  // Reads lines from `pos`: in an envelope up to end_protected (returns the offset of the
  // expression after it, and sets `endLine`), in a key_block to the end of its text.
  struct End {
    bool found = false;
    size_t trailingBegin = 0, trailingEnd = 0, resume = 0;
  };
  // `first`: the expressions after begin_protected on its line (which ends at `firstEnd`):
  // how expressions are spread over directives makes no difference (28.1).
  End lines(size_t pos, std::vector<PExpr> first = {}, size_t firstEnd = 0) {
    End end;
    if (!first.empty() && expressions(first, firstEnd, end, pos)) return end;
    while (pos < text.size()) {
      size_t le = lineEndOf(text, pos), after = 0;
      size_t start = skipBlanks(text, pos, le);
      if (start == le || text.substr(start, 2) == "//") {
        pos = nextLine(text, le);
        continue;
      }
      if (!startsWithPragma(text, pos, le, &after)) {
        problem(ProblemKind::Structure, start, le - start,
                keyBlock ? std::string("text that is not a protect pragma")
                         : "a decryption envelope holds only `pragma protect directives and their encoded blocks: this "
                           "text is in clear (IEEE 1364-2005 28.1, 28.2.2)");
        pos = nextLine(text, le);
        continue;
      }
      size_t args = afterProtect(text, after, le);
      if (args == std::string_view::npos) {  // another pragma: no effect (19.10)
        pos = nextLine(text, le);
        continue;
      }
      std::vector<PExpr> es;
      std::string err;
      size_t errAt = 0;
      if (!ExprParser(text, args, le).parseLine(es, err, errAt)) {
        problem(ProblemKind::Syntax, errAt, 1, keyBlock ? std::string("a malformed protect pragma") : err);
        pos = nextLine(text, le);
        continue;
      }
      if (expressions(es, le, end, pos)) return end;
    }
    if (!haveSessionKey && !decrypted)
      for (const Problem& p : missingKeys) problem(p.kind, p.offset, p.length, p.message);
    end.resume = text.size();
    return end;
  }

  // The expressions of one directive whose line ends at `le`, and the encoded lines a block
  // keyword among them announces; `pos`: where reading goes on. True at end_protected.
  bool expressions(const std::vector<PExpr>& es, size_t le, End& end, size_t& pos) {
    const PExpr* blockKw = nullptr;
    bool ended = false;
    size_t trailing = le;
    for (const PExpr& e : es) {
      if (ended) break;
      if (e.key == "end_protected" && !keyBlock && e.kind == PExpr::Bare) {
        ended = true;
        trailing = e.offset + e.length;
        continue;
      }
      if (e.key == "begin_protected" || e.key == "begin" || e.key == "end" || e.key == "end_protected") {
        problem(ProblemKind::Structure, e.offset, e.length,
                keyBlock ? "`" + e.key + "` in the key_block"
                         : "`" + e.key +
                               "` inside a decryption envelope's directives: a nested envelope is part of the "
                               "encrypted data_block (IEEE 1364-2005 28.1)");
        continue;
      }
      if (setValue(e)) continue;
      if (blockKw) {
        problem(ProblemKind::Syntax, e.offset, e.length, "one block keyword to a directive");
        continue;
      }
      blockKw = &e;
    }
    size_t next = nextLine(text, le);
    if (blockKw) {
      if (ended) {
        problem(ProblemKind::Structure, blockKw->offset, blockKw->length,
                "the encoded lines of a block come before end_protected");
      } else {
        size_t to = keyword(blockKw->key)->kind == KwKind::NextLine ? nextLine(text, lineEndOf(text, next))
                                                                    : encodedEnd(text, next);
        block(blockKw->key, next, to, blockKw->offset, blockKw->length);
        next = to;
      }
    }
    pos = next;
    if (!ended) return false;
    if (!haveSessionKey && !decrypted)
      for (const Problem& p : missingKeys) problem(p.kind, p.offset, p.length, p.message);
    end.found = true;
    end.trailingBegin = trailing;
    end.trailingEnd = le;
    end.resume = next;
    return true;
  }
};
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
  size_t le = lineEndOf(text, args);
  act.resume = nextLine(text, le);
  std::vector<PExpr> es;
  std::string err;
  size_t errAt = 0;
  if (!ExprParser(text, args, le).parseLine(es, err, errAt)) {
    problems.push_back(Problem{ProblemKind::Syntax, errAt, 1, err});
    return act;
  }
  Reader outer{*stack_.back(), keys_, problems, text, &license_};
  for (size_t i = 0; i < es.size(); ++i) {
    const PExpr& e = es[i];
    if (e.key == "begin_protected" && e.kind == PExpr::Bare) {
      act.envelope = true;
      act.envelopeBegin = e.offset;
      stack_.push_back(std::make_unique<State>(*stack_.back()));
      stack_.back()->viewports.clear();
      Reader r{*stack_.back(), keys_, problems, text, &license_};
      Reader::End end = r.lines(act.resume, std::vector<PExpr>(es.begin() + static_cast<long>(i) + 1, es.end()), le);
      if (!end.found) {
        r.problem(ProblemKind::Structure, e.offset, e.length,
                  "this begin_protected has no end_protected (IEEE 1364-2005 28.4.3, 28.4.4)");
        trailing_.emplace_back(0, 0);
      } else {
        trailing_.emplace_back(end.trailingBegin, end.trailingEnd);
      }
      act.resume = end.resume;
      // A viewport's object "shall be contained within the current envelope" (28.4.32.2).
      for (const State::View& v : stack_.back()->viewports) {
        bool found = false;
        for (size_t at = r.cleartext.find(v.v.object); at != std::string::npos && !found;
             at = r.cleartext.find(v.v.object, at + 1))
          found = (at == 0 || !identChar(r.cleartext[at - 1])) &&
                  (at + v.v.object.size() >= r.cleartext.size() || !identChar(r.cleartext[at + v.v.object.size()]));
        if (!found && !r.failed)
          r.problem(
              ProblemKind::Viewport, v.offset, v.length,
              "the viewport's object `" + v.v.object + "` is not declared in this envelope (IEEE 1364-2005 28.4.32)");
        act.viewports.push_back(v.v);
      }
      act.decrypted = !r.failed;
      if (act.decrypted) act.cleartext = std::move(r.cleartext);
      return act;
    }
    if (e.key == "begin" && e.kind == PExpr::Bare) {
      // 28.2.1: only a tool that provides encryption services acts on an encryption
      // envelope. vamsc does not encrypt, and compiling the text in clear would drop the
      // author's request that it be protected.
      problems.push_back(
          Problem{ProblemKind::Encryption, e.offset, e.length,
                  "an encryption envelope (`pragma protect begin`): vamsc provides no encryption service; encrypt the "
                  "file with one, then compile the decryption envelope it writes (IEEE 1364-2005 28.2.1)"});
      // Past the matching `pragma protect end.
      for (size_t p = act.resume; p < text.size();) {
        size_t l = lineEndOf(text, p), after = 0;
        if (startsWithPragma(text, p, l, &after))
          if (size_t a = afterProtect(text, after, l); a != std::string_view::npos) {
            std::vector<PExpr> inner;
            std::string e2;
            size_t at2 = 0;
            ExprParser(text, a, l).parseLine(inner, e2, at2);
            if (std::ranges::any_of(inner, [](const PExpr& x) { return x.key == "end"; })) {
              act.resume = nextLine(text, l);
              return act;
            }
          }
        p = nextLine(text, l);
      }
      act.resume = text.size();
      return act;
    }
    if (e.key == "end_protected" || e.key == "end") {
      problems.push_back(Problem{ProblemKind::Structure, e.offset, e.length,
                                 "`" + e.key + "` without a `" + (e.key == "end" ? "begin" : "begin_protected") +
                                     "` before it (IEEE 1364-2005 28.4)"});
      continue;
    }
    if (e.key == "viewport") {
      problems.push_back(Problem{ProblemKind::Viewport, e.offset, e.length,
                                 "a viewport names an object of the envelope it is in; this one is outside any "
                                 "envelope (IEEE 1364-2005 28.4.32)"});
      continue;
    }
    if (outer.setValue(e)) continue;
    // A block or key outside an envelope.
    problems.push_back(Problem{ProblemKind::Structure, e.offset, e.length,
                               "`" + e.key + "` outside a decryption envelope (IEEE 1364-2005 28.1)"});
    size_t from = act.resume;
    act.resume =
        keyword(e.key)->kind == KwKind::NextLine ? nextLine(text, lineEndOf(text, from)) : encodedEnd(text, from);
  }
  return act;
}

void Protector::reset() {
  *stack_.back() = State{};
}

size_t Protector::leave(std::string_view text, std::vector<Problem>& problems) {
  if (stack_.size() <= 1) return std::string_view::npos;
  stack_.pop_back();
  auto [b, e] = trailing_.back();
  trailing_.pop_back();
  if (b >= e) return std::string_view::npos;
  std::vector<PExpr> es;
  std::string err;
  size_t errAt = 0;
  if (!ExprParser(text, b, e).parseLine(es, err, errAt)) {
    problems.push_back(Problem{ProblemKind::Syntax, errAt, 1, err});
    return std::string_view::npos;
  }
  Reader outer{*stack_.back(), keys_, problems, text, &license_};
  for (const PExpr& x : es) {
    if (x.key == "begin_protected" || x.key == "begin") return x.offset;  // the next envelope, on the same line
    if (!outer.setValue(x))
      problems.push_back(
          Problem{ProblemKind::Structure, x.offset, x.length, "`" + x.key + "` after end_protected on its line"});
  }
  return std::string_view::npos;
}

}  // namespace vams::protect
