// SPICE compatibility (Verilog-AMS LRM 2023 Annex E): the `//! spice` netlist of a source
// file, Table E.1 primitives from stdlib/spice_primitives.vams, and the case-insensitive
// lookup of SPICE names (E.2.1). Everything becomes Verilog-AMS source text that is
// spliced in front of the root file's tokens, so that elaboration and flattening see
// ordinary modules and paramsets:
//
//   .SUBCKT name ports [PARAMS: p=v ...] ... .ENDS  -> module name(ports) with its cards
//   .MODEL name type p=v ...                         -> paramset name <primitive or HDL module>
//   R C L V I E G (and F H inside a subcircuit)      -> primitive instances (or a contribution)
//   D Q M J X                                        -> instances of models and subcircuits
//   .INCLUDE "f", .LIB "f" entry, .HDL "f"           -> read relative to the source file
#include "spice.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <functional>
#include <unistd.h>

#include "vams/driver/compilation.h"

namespace vams::hier {
namespace {

using TK = TokenKind;

std::string lower(std::string_view s) {
  std::string r(s);
  for (char& ch : r) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  return r;
}
std::string upper(std::string_view s) {
  std::string r(s);
  for (char& ch : r) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  return r;
}

// A Verilog-AMS spelling of a SPICE name: plain if it is an identifier, else escaped.
std::string ident(std::string_view name) {
  bool plain = !name.empty() && (std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_');
  for (char ch : name) plain = plain && (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_');
  if (plain && keywordOrIdentifier(name) == TokenKind::Identifier) return std::string(name);
  return "\\" + std::string(name) + " ";
}

// A SPICE number: digits with an optional scale factor and trailing unit letters
// (1K, 10MEG, 3PF, 0.3NS, 1E-18). False when it is not a number.
bool spiceNumber(std::string_view text, double& out) {
  std::string s = upper(text);
  size_t i = 0;
  if (i < s.size() && (s[i] == '+' || s[i] == '-')) ++i;
  size_t digits = i;
  while (i < s.size() && (std::isdigit(static_cast<unsigned char>(s[i])) || s[i] == '.')) ++i;
  if (i == digits) return false;
  if (i < s.size() && s[i] == 'E' && i + 1 < s.size() && (std::isdigit(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '-' || s[i + 1] == '+')) {
    ++i;
    if (s[i] == '+' || s[i] == '-') ++i;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
  }
  double v = std::strtod(s.substr(0, i).c_str(), nullptr);
  std::string_view rest(s);
  rest.remove_prefix(i);
  double scale = 1;
  if (rest.starts_with("MEG")) scale = 1e6;
  else if (rest.starts_with("MIL")) scale = 25.4e-6;
  else if (!rest.empty()) switch (rest[0]) {
      case 'T': scale = 1e12; break;
      case 'G': scale = 1e9; break;
      case 'K': scale = 1e3; break;
      case 'M': scale = 1e-3; break;
      case 'U': scale = 1e-6; break;
      case 'N': scale = 1e-9; break;
      case 'P': scale = 1e-12; break;
      case 'F': scale = 1e-15; break;
      case 'A': scale = 1e-18; break;
      default: break;
    }
  out = v * scale;
  return true;
}
std::string num(double v) { return std::format("{:.17g}", v); }

// A parameter value of a card: a number, or `{expression}` in the subcircuit's parameters.
std::string value(std::string_view text) {
  double v = 0;
  if (text.size() >= 2 && text.front() == '{' && text.back() == '}') return "(" + lower(text.substr(1, text.size() - 2)) + ")";
  if (spiceNumber(text, v)) return num(v);
  return lower(text);
}

struct Card {
  std::vector<std::string> words;   // `a=b` stays one word; parentheses split as words
  uint32_t line = 0;
};

// Primitive models and the Table E.1 row each type maps to (E.2.2.1, E.4.2).
const std::map<std::string, std::string, std::less<>> kModelTypes = {
    {"r", "resistor"}, {"res", "resistor"}, {"c", "capacitor"}, {"l", "inductor"}, {"d", "diode"},  {"npn", "bjt"},     {"pnp", "bjt"},
    {"nmos", "mosfet"}, {"pmos", "mosfet"}, {"njf", "jfet"},     {"pjf", "jfet"},  {"nmf", "mesfet"}, {"pmf", "mesfet"}};

const std::vector<std::string> kPrimitives = {"resistor", "capacitor", "inductor", "iexp",  "vexp", "ipulse", "vpulse", "ipwl",  "vpwl",  "isine",
                                              "vsine",    "tline",     "vccs",     "vcvs",  "diode", "bjt",    "mosfet", "jfet",  "mesfet"};

struct Netlist {
  struct Subckt {
    std::string name;
    std::vector<std::string> ports;
    std::vector<std::pair<std::string, std::string>> params;
    std::vector<Card> cards;
    uint32_t line = 0;
  };
  struct Model {
    std::string name, type;
    std::vector<std::pair<std::string, std::string>> params;   // lower-case names, Verilog values
    uint32_t line = 0;
  };
  std::vector<Subckt> subckts;
  std::vector<Model> models;
  std::vector<std::string> hdlFiles;
  std::vector<std::string> errors;
};

class Reader {
 public:
  Reader(Netlist& n, std::string dir) : net_(n), dir_(std::move(dir)) {}

  void lines(const std::vector<std::pair<std::string, uint32_t>>& in) {
    // Continuation lines (`+`) join the card before them; `*` starts a comment line.
    std::vector<std::pair<std::string, uint32_t>> joined;
    for (const auto& [text, line] : in) {
      std::string t = text;
      size_t a = t.find_first_not_of(" \t\r");
      if (a == std::string::npos) continue;
      t = t.substr(a);
      if (t[0] == '*') continue;
      if (size_t sc = t.find(';'); sc != std::string::npos) t = t.substr(0, sc);
      if (t[0] == '+' && !joined.empty()) {
        joined.back().first += " " + t.substr(1);
        continue;
      }
      joined.emplace_back(t, line);
    }
    for (const auto& [text, line] : joined) card(text, line);
  }

 private:
  Netlist& net_;
  std::string dir_;
  Netlist::Subckt* open_ = nullptr;
  int depth_ = 0;

  static std::vector<std::string> split(const std::string& text) {
    std::vector<std::string> w;
    std::string cur;
    int brace = 0;
    auto flush = [&] {
      if (!cur.empty()) w.push_back(cur);
      cur.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
      char ch = text[i];
      if (ch == '{') ++brace;
      if (ch == '}') --brace;
      if (brace == 0 && (ch == ' ' || ch == '\t' || ch == ',' || ch == '(' || ch == ')')) {
        flush();
        continue;
      }
      if (brace == 0 && ch == '=') {   // `a = b` and `a=b` alike: one word `a=b`
        while (!cur.empty() && cur.back() == ' ') cur.pop_back();
        if (cur.empty() && !w.empty()) {
          cur = w.back();
          w.pop_back();
        }
        cur += '=';
        while (i + 1 < text.size() && (text[i + 1] == ' ' || text[i + 1] == '\t')) ++i;
        continue;
      }
      cur += ch;
    }
    flush();
    return w;
  }

  std::string readFile(const std::string& name, uint32_t line) {
    std::string path = std::filesystem::path(name).is_absolute() ? name : (std::filesystem::path(dir_) / name).string();
    std::ifstream f(path, std::ios::binary);
    if (!f) {
      net_.errors.push_back(std::format("line {}: cannot read the netlist file \"{}\"", line, name));
      return {};
    }
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
  }
  std::vector<std::pair<std::string, uint32_t>> fileLines(const std::string& text, uint32_t line) {
    std::vector<std::pair<std::string, uint32_t>> out;
    std::istringstream in(text);
    std::string l;
    while (std::getline(in, l)) out.emplace_back(l, line);
    return out;
  }
  static std::string unquote(std::string s) {
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'')) s = s.substr(1, s.size() - 2);
    return s;
  }

  void card(const std::string& text, uint32_t line) {
    std::vector<std::string> w = split(text);
    if (w.empty()) return;
    std::string head = lower(w[0]);
    if (head == ".subckt") {
      if (w.size() < 2) return;
      net_.subckts.push_back({lower(w[1]), {}, {}, {}, line});
      open_ = &net_.subckts.back();
      bool params = false;
      for (size_t i = 2; i < w.size(); ++i) {
        std::string x = lower(w[i]);
        if (x == "params:") {
          params = true;
          continue;
        }
        if (size_t eq = x.find('='); eq != std::string::npos) {
          open_->params.emplace_back(x.substr(0, eq), value(w[i].substr(eq + 1)));
          continue;
        }
        if (!params) open_->ports.push_back(x);
      }
      return;
    }
    if (head == ".ends") {
      open_ = nullptr;
      return;
    }
    if (head == ".model") {
      if (w.size() < 3) return;
      Netlist::Model m{lower(w[1]), lower(w[2]), {}, line};
      for (size_t i = 3; i < w.size(); ++i)
        if (size_t eq = w[i].find('='); eq != std::string::npos) m.params.emplace_back(lower(w[i].substr(0, eq)), value(w[i].substr(eq + 1)));
      net_.models.push_back(std::move(m));
      return;
    }
    if (head == ".include" || head == ".inc") {
      if (w.size() < 2 || ++depth_ > 16) return;
      std::string text2 = readFile(unquote(w[1]), line);
      lines(fileLines(text2, line));
      --depth_;
      return;
    }
    if (head == ".lib") {
      if (w.size() < 3 || ++depth_ > 16) return;   // `.LIB "file" entry`; a bare `.LIB entry` opens an entry being read
      std::string text2 = readFile(unquote(w[1]), line);
      std::string entry = lower(w[2]);
      std::vector<std::pair<std::string, uint32_t>> body;
      bool in = false, found = false;
      for (auto& [l, ln] : fileLines(text2, line)) {
        std::vector<std::string> lw = split(l);
        if (!lw.empty() && lower(lw[0]) == ".lib" && lw.size() >= 2 && !in) {
          in = lower(lw[1]) == entry;
          found = found || in;
          continue;
        }
        if (!lw.empty() && lower(lw[0]) == ".endl" && in) {
          in = false;
          continue;
        }
        if (in) body.emplace_back(l, ln);
      }
      if (!found) net_.errors.push_back(std::format("line {}: \"{}\" has no `.lib {}` entry", line, unquote(w[1]), upper(entry)));
      lines(body);
      --depth_;
      return;
    }
    if (head == ".hdl") {
      if (w.size() >= 2) {
        std::string name = unquote(w[1]);
        net_.hdlFiles.push_back(std::filesystem::path(name).is_absolute() ? name : (std::filesystem::path(dir_) / name).string());
      }
      return;
    }
    if (head[0] == '.') return;   // .param, .end, analyses: not read (E.1.2: the flavour is the tool's)
    if (open_) open_->cards.push_back(Card{w, line});
    // A device card outside a subcircuit is not read: this netlist provides definitions.
  }
};

// The primitive modules of stdlib/spice_primitives.vams, by name.
std::string primitivesFile(const Compilation& c) {
  std::vector<std::string> dirs = c.options.includeDirs;
  char exe[4096];
  ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
  if (n > 0) {
    exe[n] = 0;
    dirs.push_back((std::filesystem::path(exe).parent_path() / ".." / "stdlib").string());
  }
  for (const std::string& d : dirs) {
    std::filesystem::path p = std::filesystem::path(d) / "spice_primitives.vams";
    if (std::filesystem::exists(p)) return p.string();
  }
  return {};
}
std::string moduleText(const std::string& file, const std::string& name) {
  std::string key = "module " + name + "(";
  size_t a = file.find(key);
  if (a == std::string::npos) return {};
  size_t b = file.find("endmodule", a);
  if (b == std::string::npos) return {};
  return file.substr(a, b + 9 - a) + "\n";
}

// The parameters of a module of the AST: (name as written, default expression text).
std::vector<std::pair<std::string, std::string>> moduleParams(const Compilation& c, uint32_t moduleNode) {
  std::vector<std::pair<std::string, std::string>> out;
  const Ast& ast = c.ast;
  auto text = [&](uint32_t a, uint32_t b) {
    std::string s;
    for (uint32_t t = a; t <= b; ++t) s += std::string(tokenText(c.tokens, c.sm, t)) + " ";
    return s;
  };
  std::function<void(NodeId)> scan = [&](NodeId n) {
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) == NodeKind::ParamPortList)
      for (uint32_t g : ast.list(n)) scan(NodeId(g));
    if (ast.kind(n) != NodeKind::ParamGroup || c.tokens.kind(ast.mainToken(n)) != TK::KwParameter) return;
    for (uint32_t p : ast.list(n)) {
      NodeId pd(p);
      if (ast.kind(pd) != NodeKind::ParamDecl || ast.lhs(pd) == 0) continue;
      uint32_t a = ast.mainToken(pd) + 2, b = a;
      int depth = 0;
      for (; b + 1 < c.tokens.size(); ++b) {
        TK k = c.tokens.kind(b);
        if (k == TK::LParen || k == TK::LBracket || k == TK::LBrace) ++depth;
        else if (k == TK::RParen || k == TK::RBracket || k == TK::RBrace) --depth;
        else if (depth == 0 && (k == TK::Comma || k == TK::Semi || k == TK::KwFrom || k == TK::KwExclude)) break;
      }
      out.emplace_back(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(pd)))), text(a, b - 1));
    }
  };
  for (uint32_t item : ast.list(NodeId(moduleNode))) scan(NodeId(item));
  return out;
}

// Tokens of `text` (a file of its own) spliced in front of the stream, and the AST again.
void prepend(Compilation& c, const std::string& name, const std::string& text) {
  FileId f = c.sm.addVirtualFile(name, text);
  std::map<uint32_t, std::unique_ptr<RawTokens>> raws;
  auto rawFor = [&](FileId id) -> const RawTokens& {
    std::unique_ptr<RawTokens>& slot = raws[id.v];
    if (!slot) {
      slot = std::make_unique<RawTokens>();
      lex(c.sm, id, LexOptions{}, c.diags, *slot);
    }
    return *slot;
  };
  PpOptions pp;
  pp.language = c.language;
  pp.includeDirs = c.options.includeDirs;
  if (c.root.valid()) pp.includeDirs.push_back(std::filesystem::path(c.sm.path(c.root)).parent_path().string());
  std::string prim = primitivesFile(c);
  if (!prim.empty()) pp.includeDirs.push_back(std::filesystem::path(prim).parent_path().string());
  pp.defines = c.options.defines;
  for (uint32_t child : c.ast.list(NodeId(0)))   // the design includes disciplines.vams already: a file of the netlist does not again
    if (c.ast.kind(NodeId(child)) == NodeKind::DisciplineDecl && identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(child)))) == "electrical") {
      pp.defines.push_back("DISCIPLINES_VAMS");
      break;
    }
  PpHost host;
  host.tokens = rawFor;
  host.openFile = [&](const std::string& p) { return c.sm.loadFile(p).value_or(FileId()); };
  TokenStream extra;
  preprocess(c.sm, f, pp, host, c.diags, extra);
  TokenStream joined;
  joined.files = c.tokens.files;
  uint32_t shift = extra.size() - 1;
  for (uint32_t t = 0; t + 1 < extra.size(); ++t) joined.toks.push(extra.kind(t), extra.loc(t).raw);
  for (uint32_t t = 0; t < c.tokens.size(); ++t) joined.toks.push(c.tokens.kind(t), c.tokens.loc(t).raw);
  for (TokenStream::Mark m : c.tokens.marks) {
    m.token += shift;
    joined.marks.push_back(m);
  }
  joined.markTexts = c.tokens.markTexts;
  c.tokens = std::move(joined);
  c.ast = Ast();
  parse(c.tokens, c.sm, c.language, c.diags, c.ast);
}

}  // namespace

bool hasSpiceNetlist(std::string_view source) {
  for (size_t at = source.find("//!"); at != std::string_view::npos; at = source.find("//!", at + 3)) {
    std::string_view rest = source.substr(at + 3);
    size_t a = rest.find_first_not_of(" \t");
    if (a != std::string_view::npos && rest.substr(a).starts_with("spice")) return true;
  }
  return false;
}

void addSpiceDefinitions(Compilation& c, SpiceNames& names) {
  const Ast& ast0 = c.ast;
  auto tokText = [&](uint32_t tok) { return std::string(identName(tokenText(c.tokens, c.sm, tok))); };
  // What the source defines and what it instantiates.
  std::set<std::string> modules, paramsets, instantiated;
  for (uint32_t child : ast0.list(NodeId(0))) {
    NodeId n(child);
    while (ast0.kind(n) == NodeKind::Attributed) n = ast0.rhsNode(n);
    if (ast0.kind(n) == NodeKind::Module || ast0.kind(n) == NodeKind::Primitive) modules.insert(tokText(ast0.mainToken(n)));
    if (ast0.kind(n) == NodeKind::Paramset) paramsets.insert(tokText(ast0.mainToken(n)));
  }
  for (uint32_t i = 1; i < ast0.size(); ++i)
    if (ast0.kind(NodeId(i)) == NodeKind::Instance) instantiated.insert(tokText(ast0.mainToken(NodeId(i))));
  auto defined = [&](const std::string& n) { return modules.count(n) || paramsets.count(n); };
  std::set<std::string> lowerDefined;
  for (const std::string& m : modules) lowerDefined.insert(lower(m));

  // The netlist of the `//! spice` lines.
  Netlist net;
  if (c.root.valid()) {
    std::vector<std::pair<std::string, uint32_t>> lines;
    std::istringstream in{std::string(c.sm.text(c.root))};
    std::string l;
    uint32_t no = 0;
    while (std::getline(in, l)) {
      ++no;
      size_t a = l.find_first_not_of(" \t");
      if (a == std::string::npos || l.compare(a, 3, "//!") != 0) continue;
      std::string rest = l.substr(a + 3);
      size_t b = rest.find_first_not_of(" \t");
      if (b == std::string::npos || rest.compare(b, 5, "spice") != 0 || (rest.size() > b + 5 && !std::isspace(static_cast<unsigned char>(rest[b + 5])))) continue;
      lines.emplace_back(rest.substr(b + 5), no);
    }
    Reader r(net, std::filesystem::path(c.sm.path(c.root)).parent_path().string());
    r.lines(lines);
  }
  for (const std::string& e : net.errors) c.diags.report(DiagId::HierRule, DiagSpan()).arg("SPICE netlist: " + e);

  std::string primFile = primitivesFile(c);
  std::string prims;
  if (!primFile.empty()) {
    std::ifstream f(primFile, std::ios::binary);
    std::stringstream ss;
    ss << f.rdbuf();
    prims = ss.str();
  }
  // Which primitives the design needs: those instantiated by a name no module defines
  // exactly (E.3.3), and those the netlist uses.
  std::set<std::string> needPrims;
  auto needPrimitive = [&](const std::string& p) {
    if (!modules.count(p) && std::ranges::contains(kPrimitives, p)) needPrims.insert(p);
  };
  for (const std::string& n : instantiated)
    if (!defined(n)) needPrimitive(lower(n));
  for (uint32_t child : ast0.list(NodeId(0))) {   // a paramset of a primitive (E.3, 7.5)
    NodeId n(child);
    while (ast0.kind(n) == NodeKind::Attributed) n = ast0.rhsNode(n);
    if (ast0.kind(n) == NodeKind::Paramset && !defined(tokText(ast0.mainToken(NodeId(ast0.list(n)[0]))))) needPrimitive(tokText(ast0.mainToken(NodeId(ast0.list(n)[0]))));
  }

  // Text: HDL files, subcircuits; then (after a parse) the model cards' paramsets.
  // The disciplines the definitions use, when the design does not declare them itself.
  bool electrical = false;
  for (uint32_t child : ast0.list(NodeId(0))) {
    NodeId n(child);
    if (ast0.kind(n) == NodeKind::DisciplineDecl && tokText(ast0.mainToken(n)) == "electrical") electrical = true;
  }
  std::string text = electrical ? std::string() : "`include \"disciplines.vams\"\n";
  for (const std::string& h : net.hdlFiles) text += "`include \"" + h + "\"\n";
  std::set<std::string> subcktNames, modelNames;
  for (const Netlist::Model& m : net.models) modelNames.insert(m.name);
  for (const Netlist::Subckt& s : net.subckts) {
    if (modules.count(s.name)) {   // E.3.3: the HDL module is used instead
      c.diags.report(DiagId::HierWarning, DiagSpan()).arg("the Verilog-AMS module `" + s.name + "` is used instead of the SPICE subcircuit `" + upper(s.name) + "` (LRM E.3.3)");
      continue;
    }
    subcktNames.insert(s.name);
    std::string body;
    std::set<std::string> nodes(s.ports.begin(), s.ports.end());
    bool ground = false;
    int contrib = 0;
    auto node = [&](const std::string& n) {
      std::string x = lower(n);
      if (x == "0" || x == "gnd!") ground = true;
      if (x == "gnd!") x = "0";
      nodes.insert(x);
      return ident(x);
    };
    auto overrides = [&](const std::vector<std::pair<std::string, std::string>>& ps) {
      std::string o;
      for (const auto& [k, v] : ps) o += std::string(o.empty() ? "" : ", ") + (k == "m" ? ".$mfactor" : "." + ident(k)) + "(" + v + ")";
      return o.empty() ? std::string() : "#(" + o + ") ";
    };
    for (const Card& cd : s.cards) {
      const std::vector<std::string>& w = cd.words;
      std::string name = lower(w[0]);
      char kind = name[0];
      std::vector<std::string> pos;
      std::vector<std::pair<std::string, std::string>> kv;
      for (size_t i = 1; i < w.size(); ++i) {
        if (lower(w[i]) == "params:") continue;
        if (size_t eq = w[i].find('='); eq != std::string::npos) kv.emplace_back(lower(w[i].substr(0, eq)), value(w[i].substr(eq + 1)));
        else pos.push_back(w[i]);
      }
      auto inst = [&](const std::string& mod, const std::vector<std::string>& ports, const std::string& ov) {
        body += "  " + mod + " " + ov + ident(name) + "(";
        for (size_t i = 0; i < ports.size(); ++i) body += (i ? ", " : "") + node(ports[i]);
        body += ");\n";
      };
      auto source = [&](bool voltage) {
        // V/I name n+ n- [DC] v | SIN(...) | PULSE(...) | EXP(...)
        std::vector<std::string> a(pos.begin() + 2, pos.end());
        std::string ov, prim = voltage ? "vsine" : "isine";
        double dc = 0;
        size_t i = 0;
        if (i < a.size() && lower(a[i]) == "dc") ++i;
        if (i < a.size() && spiceNumber(a[i], dc)) {
          ++i;
          ov = ".dc(" + num(dc) + "), .offset(" + num(dc) + ")";
        }
        if (i < a.size()) {
          std::string f = lower(a[i]);
          std::vector<std::string> v;
          for (size_t k = i + 1; k < a.size(); ++k) v.push_back(value(a[k]));
          auto set = [&](std::initializer_list<const char*> names) {
            size_t k = 0;
            for (const char* nm : names) {
              if (k >= v.size()) break;
              ov += std::string(ov.empty() ? "" : ", ") + "." + nm + "(" + v[k++] + ")";
            }
          };
          if (f == "sin") {
            prim = voltage ? "vsine" : "isine";
            set({"offset", "ampl", "freq", "td", "damp", "sinephase"});
          } else if (f == "pulse") {
            prim = voltage ? "vpulse" : "ipulse";
            set({"val0", "val1", "td", "rise", "fall", "width", "period"});
          } else if (f == "exp") {
            prim = voltage ? "vexp" : "iexp";
            set({"val0", "val1", "td0", "tau0", "td1", "tau1"});
          }
        }
        needPrimitive(prim);
        inst(prim, {pos[0], pos[1]}, ov.empty() ? std::string() : "#(" + ov + ") ");
      };
      switch (kind) {
        case 'r':
        case 'c':
        case 'l': {
          if (pos.size() < 2) break;
          std::string prim = kind == 'r' ? "resistor" : kind == 'c' ? "capacitor" : "inductor";
          std::string ov;
          if (pos.size() >= 3) {
            std::string mdl = lower(pos[2]);
            if (modelNames.count(mdl)) {   // R1 a b RMOD: an instance of the model card
              inst(mdl, {pos[0], pos[1]}, overrides(kv));
              break;
            }
            ov = "." + std::string(kind == 'r' ? "r" : kind == 'c' ? "c" : "l") + "(" + value(pos[2]) + ")";
          }
          for (const auto& [k, v] : kv) ov += std::string(ov.empty() ? "" : ", ") + (k == "m" ? ".$mfactor" : "." + ident(k)) + "(" + v + ")";
          needPrimitive(prim);
          inst(prim, {pos[0], pos[1]}, ov.empty() ? std::string() : "#(" + ov + ") ");
          break;
        }
        case 'v':
        case 'i':
          if (pos.size() >= 2) source(kind == 'v');
          break;
        case 'e':
        case 'g':
          if (pos.size() >= 5) {
            std::string prim = kind == 'e' ? "vcvs" : "vccs";
            needPrimitive(prim);
            inst(prim, {pos[0], pos[1], pos[2], pos[3]}, "#(." + std::string(kind == 'e' ? "gain" : "gm") + "(" + value(pos[4]) + ")) ");
          }
          break;
        case 'f':
        case 'h':
          // E.3.1: a current-controlled source inside a subcircuit reads the flow of the
          // voltage source it names.
          if (pos.size() >= 4) {
            std::string ctl = ident(lower(pos[2]));
            body += "  analog " + std::string(kind == 'f' ? "I(" : "V(") + node(pos[0]) + ", " + node(pos[1]) + ") <+ " + value(pos[3]) + " * I(" + ctl + ".p, " + ctl +
                    ".n);\n";
            ++contrib;
          }
          break;
        case 'd':
        case 'q':
        case 'm':
        case 'j':
        case 'z': {
          // terminals, then the model, then an area or parameters
          size_t terms = kind == 'd' ? 2 : kind == 'm' ? 4 : 3;
          size_t at = terms;
          if (kind == 'q' && pos.size() > 4 && !modelNames.count(lower(pos[3])) && modelNames.count(lower(pos[4]))) at = 4;   // with a substrate
          if (pos.size() <= at) break;
          std::vector<std::string> ports(pos.begin(), pos.begin() + static_cast<long>(at));
          std::string mdl = lower(pos[at]);
          std::vector<std::pair<std::string, std::string>> ps = kv;
          if (pos.size() > at + 1 && kind != 'm') ps.insert(ps.begin(), {"area", value(pos[at + 1])});
          inst(ident(mdl), ports, overrides(ps));
          break;
        }
        case 'x': {
          if (pos.empty()) break;
          std::string sub = lower(pos.back());
          std::vector<std::string> ports(pos.begin(), pos.end() - 1);
          inst(ident(sub), ports, overrides(kv));
          break;
        }
        default:
          c.diags.report(DiagId::HierRule, DiagSpan()).arg(std::format("SPICE netlist line {}: the card `{}` is not supported", cd.line, w[0]));
          break;
      }
    }
    std::string mod = "module " + ident(s.name) + "(";
    for (size_t i = 0; i < s.ports.size(); ++i) mod += (i ? ", " : "") + ident(s.ports[i]);
    mod += ");\n";
    for (const std::string& p : s.ports) mod += "  inout " + ident(p) + ";\n";
    for (const std::string& n : nodes) mod += "  electrical " + ident(n) + ";\n";
    for (const auto& [k, v] : s.params) mod += "  parameter real " + ident(k) + " = " + v + ";\n";
    if (ground) mod += "  analog V(" + ident("0") + ") <+ 0.0;\n";
    mod += body + "endmodule\n";
    text += mod;
    (void)contrib;
  }
  // Model cards: paramsets of the primitive (or HDL module) their type names.
  for (const Netlist::Model& m : net.models) {
    if (defined(m.name)) {
      c.diags.report(DiagId::HierWarning, DiagSpan()).arg("the Verilog-AMS module `" + m.name + "` is used instead of the SPICE model `" + upper(m.name) + "` (LRM E.3.3)");
      continue;
    }
    auto t = kModelTypes.find(m.type);
    if (t != kModelTypes.end()) needPrimitive(t->second);
  }
  for (const std::string& p : needPrims) text += moduleText(prims, p);
  if (needPrims.empty() && net.subckts.empty() && net.models.empty() && net.hdlFiles.empty()) return;
  for (const std::string& p : needPrims) {
    names.spice.insert(p);
    if (p == "diode" || p == "bjt" || p == "mosfet" || p == "jfet" || p == "mesfet")   // Table E.1 gives them no behaviour (LRM E.2)
      c.diags.report(DiagId::HierWarning, DiagSpan()).arg("the SPICE primitive `" + p + "` has its ports and parameters only (LRM Table E.1): it conducts no current; use a Verilog-A model for its behaviour");
  }
  for (const std::string& s : subcktNames) names.spice.insert(s);
  prepend(c, "<SPICE definitions>", text);
  if (c.diags.hasErrors()) return;

  // Second step: the model cards, now that the modules they name are parsed.
  std::map<std::string, uint32_t> moduleNodes;   // lower-case name -> Module
  for (uint32_t child : c.ast.list(NodeId(0))) {
    NodeId n(child);
    while (c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    if (c.ast.kind(n) == NodeKind::Module) moduleNodes.emplace(lower(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(n)))), n.v);
  }
  std::string cards;
  for (const Netlist::Model& m : net.models) {
    if (defined(m.name)) continue;
    std::string target;
    if (auto t = kModelTypes.find(m.type); t != kModelTypes.end()) target = t->second;
    else if (moduleNodes.count(m.type)) target = m.type;   // a `.HDL` module (or one of the design) of that name
    if (target.empty()) {
      names.unsupportedModels[m.name] = m.type;
      continue;
    }
    if (m.type == "nmos" || m.type == "pmos") names.behaviourless[m.name] = target;
    auto mn = moduleNodes.find(target);
    if (mn == moduleNodes.end()) continue;
    std::vector<std::pair<std::string, std::string>> params = moduleParams(c, mn->second);
    std::string spelled(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(mn->second)))));
    std::string ps = "paramset " + ident(m.name) + " " + ident(spelled) + ";\n";
    std::string assigns;
    for (const auto& [pname, def] : params) {
      std::string v = def;
      for (const auto& [k, val] : m.params)
        if (k == lower(pname)) v = val;
      // SPICE names are case-insensitive (E.2.1): the card's parameter is the lower-case
      // spelling of the module's, whatever case the module declares it in.
      ps += "  parameter real " + ident(lower(pname)) + " = " + v + ";\n";
      assigns += "  ." + ident(pname) + " = " + ident(lower(pname)) + ";\n";
    }
    if (params.empty()) ps += "  real \\$card ;\n";
    ps += assigns + "endparamset\n";
    cards += ps;
    names.spice.insert(m.name);
    names.models[m.name] = target;
  }
  if (!cards.empty()) prepend(c, "<SPICE model cards>", cards);
}

}  // namespace vams::hier
