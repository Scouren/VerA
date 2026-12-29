// The keys of protected envelopes (vams/pp/protect.h, KeyRing): from the command line, from a file
// of plain lines, or from the JSON profile of a test suite.
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstring>
#include <fstream>
#include <sstream>

#include "vams/pp/protect.h"

namespace vams::protect {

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

}  // namespace vams::protect
