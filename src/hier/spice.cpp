// SPICE compatibility (Verilog-AMS LRM 2023 Annex E): the `//! spice` netlist of a source
// file, Table E.1 primitives from stdlib/spice_primitives.vams, and the case-insensitive
// lookup of SPICE names (E.2.1). Everything becomes Verilog-AMS source text that is
// spliced in front of the root file's tokens, so that elaboration and flattening see
// ordinary modules and paramsets:
//
//   .SUBCKT name ports [PARAMS: p=v ...] ... .ENDS  -> module name(ports) with its cards
//   .MODEL name type p=v ...                         -> paramset name <primitive or HDL module>
//   R C L T V I E G (and F H inside a subcircuit)    -> primitive instances (or a contribution)
//   K                                                -> the coupled inductors' equations
//   B, and VALUE={...} of E and G                    -> a contribution of the expression
//   .PARAM p=v ...                                   -> localparams of every subcircuit it is in
//   D Q M J X                                        -> instances of models and subcircuits
//   .INCLUDE "f", .LIB "f" entry, .HDL "f"           -> read relative to the source file
#include "spice.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <sstream>
#include <functional>
#include <unistd.h>

#include "vams/driver/compilation.h"
#include "vams/source/file_table.h"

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
  if (i < s.size() && s[i] == 'E' && i + 1 < s.size() &&
      (std::isdigit(static_cast<unsigned char>(s[i + 1])) || s[i + 1] == '-' || s[i + 1] == '+')) {
    ++i;
    if (s[i] == '+' || s[i] == '-') ++i;
    while (i < s.size() && std::isdigit(static_cast<unsigned char>(s[i]))) ++i;
  }
  double v = std::strtod(s.substr(0, i).c_str(), nullptr);
  std::string_view rest(s);
  rest.remove_prefix(i);
  double scale = 1;
  if (rest.starts_with("MEG"))
    scale = 1e6;
  else if (rest.starts_with("MIL"))
    scale = 25.4e-6;
  else if (!rest.empty())
    switch (rest[0]) {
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
std::string num(double v) {
  return std::format("{:.17g}", v);
}

// A SPICE expression in Verilog-AMS: numbers with SPICE's scale factors (`2MEG`), `^` as a
// power, lower-case names. `access` writes V(...) and I(...); without it (a parameter's
// value) they are errors. `error` names what cannot be written.
using Access = std::function<std::string(bool potential, const std::vector<std::string>& args)>;
std::string expression(std::string_view text, const Access& access, std::string& error) {
  static const std::map<std::string, std::string, std::less<>> kNames = {
      {"time", "$abstime"}, {"temper", "($temperature - 273.15)"}, {"pi", "3.141592653589793"}};
  static const std::set<std::string, std::less<>> kFunctions = {
      "abs",  "sqrt", "exp",   "ln",    "sin",   "cos",   "tan", "asin", "acos", "atan",  "atan2", "sinh",
      "cosh", "tanh", "asinh", "acosh", "atanh", "hypot", "min", "max",  "pow",  "floor", "ceil"};
  std::string out;
  size_t i = 0;
  auto isName = [](char ch) {
    return std::isalnum(static_cast<unsigned char>(ch)) || ch == '_';
  };
  while (i < text.size()) {
    char ch = text[i];
    if (std::isdigit(static_cast<unsigned char>(ch)) ||
        (ch == '.' && i + 1 < text.size() && std::isdigit(static_cast<unsigned char>(text[i + 1])))) {
      size_t a = i;
      while (i < text.size() && (isName(text[i]) || text[i] == '.' ||
                                 ((text[i] == '-' || text[i] == '+') && (text[i - 1] == 'e' || text[i - 1] == 'E'))))
        ++i;
      double v = 0;
      spiceNumber(text.substr(a, i - a), v);
      out += num(v);
      continue;
    }
    if (std::isalpha(static_cast<unsigned char>(ch)) || ch == '_') {
      size_t a = i;
      while (i < text.size() && isName(text[i])) ++i;
      std::string name = lower(text.substr(a, i - a));
      size_t open = i;
      while (open < text.size() && text[open] == ' ') ++open;
      bool call = open < text.size() && text[open] == '(';
      if (call && (name == "v" || name == "i")) {
        size_t close = text.find(')', open);
        if (close == std::string_view::npos) {
          error = "a `)` is missing";
          return {};
        }
        std::vector<std::string> args(1);
        for (char q : text.substr(open + 1, close - open - 1)) {
          if (q == ',')
            args.emplace_back();
          else if (q != ' ')
            args.back() += q;
        }
        if (!access || args.size() > (name == "v" ? 2u : 1u) ||
            std::ranges::any_of(args, [](const std::string& x) { return x.empty(); })) {
          error = "`" + std::string(text.substr(a, close + 1 - a)) + "` cannot be read here";
          return {};
        }
        std::string q = access(name == "v", args);
        if (q.empty()) {
          error = "`" + args[0] + "` is no voltage source of the subcircuit";
          return {};
        }
        out += q;
        i = close + 1;
        continue;
      }
      if (call) {
        if (name == "log")
          name = "ln";
        else if (name == "log10")
          name = "log";
        else if (!kFunctions.contains(name)) {
          error = "the function `" + name + "` is not supported";
          return {};
        }
        out += name;
        continue;
      }
      if (auto k = kNames.find(name); k != kNames.end())
        out += k->second;
      else
        out += ident(name);
      continue;
    }
    if (ch == '^')
      out += "**";
    else if (std::string_view("+-*/()<>=!&|?:%, \t").find(ch) != std::string_view::npos)
      out += ch;
    else {
      error = std::string("`") + ch + "` is not supported in an expression";
      return {};
    }
    ++i;
  }
  return "(" + out + ")";
}

// A parameter value of a card: a number, or `{expression}` in the subcircuit's parameters.
std::string value(std::string_view text) {
  double v = 0;
  if (text.size() >= 2 &&
      ((text.front() == '{' && text.back() == '}') || (text.front() == '\'' && text.back() == '\''))) {
    std::string error;
    std::string e = expression(text.substr(1, text.size() - 2), {}, error);
    return error.empty() ? e : "(" + std::string(text.substr(1, text.size() - 2)) + ")";  // the parser reports it
  }
  if (spiceNumber(text, v)) return num(v);
  return lower(text);
}

struct Card {
  std::vector<std::string> words;  // `a=b` stays one word; parentheses split as words
  uint32_t line = 0;
  std::string text;  // the whole card, for the ones that hold an expression
};

// Primitive models and the Table E.1 row each type maps to (E.2.2.1, E.4.2).
const std::map<std::string, std::string, std::less<>> kModelTypes = {
    {"r", "resistor"}, {"res", "resistor"}, {"c", "capacitor"}, {"l", "inductor"},  {"d", "diode"},
    {"npn", "bjt"},    {"pnp", "bjt"},      {"nmos", "mosfet"}, {"pmos", "mosfet"}, {"njf", "jfet"},
    {"pjf", "jfet"},   {"nmf", "mesfet"},   {"pmf", "mesfet"}};

const std::vector<std::string> kPrimitives = {"resistor", "capacitor", "inductor", "iexp",  "vexp",  "ipulse", "vpulse",
                                              "ipwl",     "vpwl",      "isine",    "vsine", "tline", "vccs",   "vcvs",
                                              "diode",    "bjt",       "mosfet",   "jfet",  "mesfet"};

struct Netlist {
  struct Subckt {
    std::string name;
    std::vector<std::string> ports;
    std::vector<std::pair<std::string, std::string>> params, locals;  // .SUBCKT's, .PARAM's
    std::vector<Card> cards;
    uint32_t line = 0;
  };
  struct Model {
    std::string name, type;
    std::vector<std::pair<std::string, std::string>> params;  // lower-case names, Verilog values
    uint32_t line = 0;
  };
  std::vector<Subckt> subckts;
  std::vector<Model> models;
  std::vector<std::string> hdlFiles;
  std::vector<std::pair<std::string, std::string>> globals;  // .PARAM outside a subcircuit
  std::vector<std::string> errors, warnings;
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
    bool quote = false;
    auto flush = [&] {
      if (!cur.empty()) w.push_back(cur);
      cur.clear();
    };
    for (size_t i = 0; i < text.size(); ++i) {
      char ch = text[i];
      if (ch == '{') ++brace;
      if (ch == '}') --brace;
      if (ch == '\'') brace += quote ? -1 : 1, quote = !quote;  // 'expression'
      if (brace == 0 && (ch == ' ' || ch == '\t' || ch == ',' || ch == '(' || ch == ')')) {
        flush();
        continue;
      }
      if (brace == 0 && ch == '=') {  // `a = b` and `a=b` alike: one word `a=b`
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
    auto text = readSource(path);
    if (!text) net_.errors.push_back(std::format("line {}: cannot read the netlist file \"{}\"", line, name));
    return text.value_or("");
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
      net_.subckts.push_back({lower(w[1]), {}, {}, {}, {}, line});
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
        if (size_t eq = w[i].find('='); eq != std::string::npos)
          m.params.emplace_back(lower(w[i].substr(0, eq)), value(w[i].substr(eq + 1)));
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
      if (w.size() < 3 || ++depth_ > 16) return;  // `.LIB "file" entry`; a bare `.LIB entry` opens an entry being read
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
      if (!found)
        net_.errors.push_back(std::format("line {}: \"{}\" has no `.lib {}` entry", line, unquote(w[1]), upper(entry)));
      lines(body);
      --depth_;
      return;
    }
    if (head == ".hdl") {
      if (w.size() >= 2) {
        std::string name = unquote(w[1]);
        net_.hdlFiles.push_back(
            std::filesystem::path(name).is_absolute() ? name : (std::filesystem::path(dir_) / name).string());
      }
      return;
    }
    if (head == ".param") {
      for (size_t i = 1; i < w.size(); ++i)
        if (size_t eq = w[i].find('='); eq != std::string::npos)
          (open_ ? open_->locals : net_.globals).emplace_back(lower(w[i].substr(0, eq)), value(w[i].substr(eq + 1)));
      return;
    }
    if (head[0] == '.') {  // analyses and output cards are the testbench's; the rest would change the circuit
      static const std::set<std::string, std::less<>> kNoCircuit = {
          ".end",  ".endl", ".title", ".tran", ".ac",    ".dc",   ".op",   ".noise",   ".tf",
          ".sens", ".four", ".print", ".plot", ".probe", ".save", ".meas", ".measure", ".width"};
      if (!kNoCircuit.contains(head))
        net_.warnings.push_back(std::format("line {}: the card `{}` is not read", line, w[0]));
      return;
    }
    if (open_)
      open_->cards.push_back(Card{w, line, text});
    else
      net_.warnings.push_back(std::format(
          "line {}: the card `{}` is outside a subcircuit and is not read: the netlist gives definitions", line, w[0]));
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
    if (sourceExists(p)) return p.string();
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

// The parameters of a module of the AST: (name as written, default expression text), and
// its aliases: (lower-case alias, lower-case name).
std::vector<std::pair<std::string, std::string>> moduleParams(const Compilation& c, uint32_t moduleNode,
                                                              std::map<std::string, std::string>& aliases) {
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
    if (ast.kind(n) == NodeKind::AliasParam) {  // `aliasparam a = b;`
      uint32_t t = ast.mainToken(n);
      aliases[lower(identName(tokenText(c.tokens, c.sm, t)))] = lower(identName(tokenText(c.tokens, c.sm, t + 2)));
    }
    if (ast.kind(n) != NodeKind::ParamGroup || c.tokens.kind(ast.mainToken(n)) != TK::KwParameter) return;
    for (uint32_t p : ast.list(n)) {
      NodeId pd(p);
      if (ast.kind(pd) != NodeKind::ParamDecl || ast.lhs(pd) == 0) continue;
      uint32_t a = ast.mainToken(pd) + 2, b = a;
      int depth = 0;
      for (; b + 1 < c.tokens.size(); ++b) {
        TK k = c.tokens.kind(b);
        if (k == TK::LParen || k == TK::LBracket || k == TK::LBrace)
          ++depth;
        else if (k == TK::RParen || k == TK::RBracket || k == TK::RBrace)
          --depth;
        else if (depth == 0 && (k == TK::Comma || k == TK::Semi || k == TK::KwFrom || k == TK::KwExclude))
          break;
      }
      out.emplace_back(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(pd)))), text(a, b - 1));
    }
  };
  for (uint32_t item : ast.list(NodeId(moduleNode))) scan(NodeId(item));
  return out;
}

// The inductors that K cards name: a branch each, `V(l1) <+ ddt(L1*I(l1) + M12*I(l2) ...)`,
// M = k*sqrt(L1*L2); with `uic`, a transient starts from the currents of their IC= (or 0).
std::string coupledInductors(Compilation& c, const Netlist::Subckt& s, const std::set<std::string>& coupled, bool uic,
                             const std::function<std::string(const std::string&)>& node) {
  struct Winding {
    std::string p, n, l, ic;
  };
  std::map<std::string, Winding> windings;
  auto bad = [&](const Card& cd, const std::string& why) {
    c.diags.report(DiagId::HierRule, DiagSpan())
        .arg(std::format("SPICE netlist line {}: the card `{}`: {}", cd.line, cd.words[0], why));
    return std::string();
  };
  for (const Card& cd : s.cards) {
    std::string name = lower(cd.words[0]);
    if (name[0] != 'l' || !coupled.contains(name)) continue;
    double dummy = 0;
    if (cd.words.size() < 4 || !(spiceNumber(cd.words[3], dummy) || cd.words[3][0] == '{' || cd.words[3][0] == '\''))
      return bad(cd, "a coupled inductor wants two nodes and an inductance");
    Winding wd{node(cd.words[1]), node(cd.words[2]), value(cd.words[3]), {}};
    for (size_t i = 4; i < cd.words.size(); ++i) {
      if (!lower(cd.words[i]).starts_with("ic="))
        return bad(cd, "`" + cd.words[i] + "` is not supported on a coupled inductor");
      wd.ic = value(std::string_view(cd.words[i]).substr(3));
    }
    windings[name] = wd;
  }
  std::map<std::string, std::map<std::string, std::string>> mutual;
  for (const Card& cd : s.cards) {
    if (lower(cd.words[0])[0] != 'k') continue;
    if (cd.words.size() < 4) return bad(cd, "two inductors and a coupling coefficient are wanted");
    double k = 0;
    if (spiceNumber(cd.words.back(), k) && std::abs(k) > 1.0) return bad(cd, "the coupling coefficient is above 1");
    for (size_t i = 1; i + 1 < cd.words.size(); ++i)
      for (size_t j = 1; j + 1 < cd.words.size(); ++j) {
        std::string a = lower(cd.words[i]), b = lower(cd.words[j]);
        for (size_t k2 : {i, j})
          if (!windings.contains(lower(cd.words[k2])))
            return bad(cd, "`" + cd.words[k2] + "` is no inductor of the subcircuit");
        if (i == j) continue;
        if (a == b || mutual[a].contains(b)) {
          if (i < j) return bad(cd, "`" + cd.words[i] + "` and `" + cd.words[j] + "` are coupled already");
          continue;
        }
        if (i < j)
          mutual[a][b] = mutual[b][a] =
              value(cd.words.back()) + " * sqrt(" + windings[a].l + " * " + windings[b].l + ")";
      }
  }
  if (windings.empty()) return {};
  std::string out;
  for (const auto& [name, wd] : windings) out += "  branch (" + wd.p + ", " + wd.n + ") " + ident(name) + ";\n";
  std::string ic, flow;
  for (const auto& [name, wd] : windings) {
    const std::string v = "\\ddt$" + name + " ";
    std::string flux = wd.l + " * I(" + ident(name) + ")";
    for (const auto& [other, m] : mutual[name]) flux += " + " + m + " * I(" + ident(other) + ")";
    out += "  real " + v + ";\n";
    flow += "    " + v + "= ddt(" + flux + ");\n";
    std::string start;  // the flux of the initial currents, as the inductor's own
    if (uic) {
      start = "analysis(\"ic\") ? 1.0e18 * (" + flux + " - " + wd.l + " * " + (wd.ic.empty() ? "0.0" : wd.ic);
      for (const auto& [other, m] : mutual[name])
        start += " - " + m + " * " + (windings[other].ic.empty() ? "0.0" : windings[other].ic);
      start += ") : ";
    }
    flow += "    V(" + ident(name) + ") <+ " + start + v + ";\n";
  }
  out += "  analog begin\n" + flow + "  end\n";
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
  for (uint32_t child :
       c.ast.list(NodeId(0)))  // the design includes disciplines.vams already: a file of the netlist does not again
    if (c.ast.kind(NodeId(child)) == NodeKind::DisciplineDecl &&
        identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(child)))) == "electrical") {
      pp.defines.push_back("DISCIPLINES_VAMS");
      break;
    }
  PpHost host;
  host.tokens = rawFor;
  host.openFile = [&](const std::string& p) {
    return c.sm.loadFile(p).value_or(FileId());
  };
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
  reparse(c.tokens, c.sm, c.language, c.diags, c.ast);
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
  auto tokText = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  // What the source defines and what it instantiates.
  std::set<std::string> modules, paramsets, instantiated;
  for (uint32_t child : ast0.list(NodeId(0))) {
    NodeId n(child);
    while (ast0.kind(n) == NodeKind::Attributed) n = ast0.rhsNode(n);
    if (ast0.kind(n) == NodeKind::Module || ast0.kind(n) == NodeKind::Primitive)
      modules.insert(tokText(ast0.mainToken(n)));
    if (ast0.kind(n) == NodeKind::Paramset) paramsets.insert(tokText(ast0.mainToken(n)));
  }
  for (uint32_t i = 1; i < ast0.size(); ++i)
    if (ast0.kind(NodeId(i)) == NodeKind::Instance) instantiated.insert(tokText(ast0.mainToken(NodeId(i))));
  auto defined = [&](const std::string& n) {
    return modules.count(n) || paramsets.count(n);
  };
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
      if (b == std::string::npos || rest.compare(b, 5, "spice") != 0 ||
          (rest.size() > b + 5 && !std::isspace(static_cast<unsigned char>(rest[b + 5]))))
        continue;
      lines.emplace_back(rest.substr(b + 5), no);
    }
    Reader r(net, std::filesystem::path(c.sm.path(c.root)).parent_path().string());
    r.lines(lines);
  }
  for (const std::string& e : net.warnings) c.diags.report(DiagId::HierWarning, DiagSpan()).arg("SPICE netlist: " + e);
  for (const std::string& e : net.errors) c.diags.report(DiagId::HierRule, DiagSpan()).arg("SPICE netlist: " + e);

  std::string primFile = primitivesFile(c);
  std::string prims = primFile.empty() ? std::string() : readSource(primFile).value_or("");
  // Which primitives the design needs: those instantiated by a name no module defines
  // exactly (E.3.3), and those the netlist uses.
  std::set<std::string> needPrims;
  auto needPrimitive = [&](const std::string& p) {
    if (!modules.count(p) && std::ranges::contains(kPrimitives, p)) needPrims.insert(p);
  };
  for (const std::string& n : instantiated)
    if (!defined(n)) needPrimitive(lower(n));
  for (uint32_t child : ast0.list(NodeId(0))) {  // a paramset of a primitive (E.3, 7.5)
    NodeId n(child);
    while (ast0.kind(n) == NodeKind::Attributed) n = ast0.rhsNode(n);
    if (ast0.kind(n) == NodeKind::Paramset && !defined(tokText(ast0.mainToken(NodeId(ast0.list(n)[0])))))
      needPrimitive(tokText(ast0.mainToken(NodeId(ast0.list(n)[0]))));
  }

  // Does anything give a capacitor or an inductor its initial condition? Then a transient
  // starts from all of them (the `$uic` modules of stdlib/spice_primitives.vams).
  bool uic = false;
  for (const Netlist::Model& m : net.models)
    uic = uic || ((m.type == "c" || m.type == "l") &&
                  std::ranges::any_of(m.params, [](const auto& p) { return p.first == "ic"; }));
  for (const Netlist::Subckt& s : net.subckts)
    for (const Card& cd : s.cards)
      if (char kind = lower(cd.words[0])[0]; kind == 'c' || kind == 'l')
        for (const std::string& w : cd.words) uic = uic || lower(w).starts_with("ic=");
  const bool reactive =
      !net.subckts.empty() || !net.models.empty() || needPrims.contains("capacitor") || needPrims.contains("inductor");
  for (uint32_t t = 1; reactive && t + 1 < c.tokens.size() && !uic; ++t) {
    if (c.tokens.kind(t) != TK::Identifier) continue;
    std::string name = lower(identName(tokenText(c.tokens, c.sm, t)));
    if (name == "ic")
      uic = c.tokens.kind(t - 1) == TK::Dot && (c.tokens.kind(t + 1) == TK::LParen ||
                                                c.tokens.kind(t + 1) == TK::Assign);  // `.ic(1)`, `defparam c1.ic = 1`
    else if ((name == "capacitor" || name == "inductor") && c.tokens.kind(t + 1) == TK::Hash &&
             t + 3 < c.tokens.size() && c.tokens.kind(t + 3) != TK::Dot) {  // `#(1u, 1)`
      int depth = 0;
      for (uint32_t k = t + 2; k < c.tokens.size(); ++k) {
        TK q = c.tokens.kind(k);
        if (q == TK::LParen || q == TK::LBrace || q == TK::LBracket)
          ++depth;
        else if ((q == TK::RParen || q == TK::RBrace || q == TK::RBracket) && --depth == 0)
          break;
        else if (q == TK::Comma && depth == 1)
          uic = true;
      }
    }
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
    if (modules.count(s.name)) {  // E.3.3: the HDL module is used instead
      c.diags.report(DiagId::HierWarning, DiagSpan())
          .arg("the Verilog-AMS module `" + s.name + "` is used instead of the SPICE subcircuit `" + upper(s.name) +
               "` (LRM E.3.3)");
      continue;
    }
    subcktNames.insert(s.name);
    std::string body;
    std::set<std::string> nodes(s.ports.begin(), s.ports.end());
    bool ground = false;
    std::set<std::string> voltageSources, coupled;
    for (const Card& cd : s.cards) {
      std::string name = lower(cd.words[0]);
      if (name[0] == 'v') voltageSources.insert(name);
      if (name[0] == 'k')
        for (size_t i = 1; i + 1 < cd.words.size(); ++i) coupled.insert(lower(cd.words[i]));
    }
    auto node = [&](const std::string& n) {
      std::string x = lower(n);
      if (x == "0" || x == "gnd!") ground = true;
      if (x == "gnd!") x = "0";
      nodes.insert(x);
      return ident(x);
    };
    auto overrides = [&](const std::vector<std::pair<std::string, std::string>>& ps) {
      std::string o;
      for (const auto& [k, v] : ps)
        o += std::string(o.empty() ? "" : ", ") + (k == "m" ? ".$mfactor" : "." + ident(k)) + "(" + v + ")";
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
        if (size_t eq = w[i].find('='); eq != std::string::npos)
          kv.emplace_back(lower(w[i].substr(0, eq)), value(w[i].substr(eq + 1)));
        else
          pos.push_back(w[i]);
      }
      auto inst = [&](const std::string& mod, const std::vector<std::string>& ports, const std::string& ov) {
        body += "  " + mod + " " + ov + ident(name) + "(";
        for (size_t i = 0; i < ports.size(); ++i) body += (i ? ", " : "") + node(ports[i]);
        body += ");\n";
      };
      auto bad = [&](const std::string& why) {
        c.diags.report(DiagId::HierRule, DiagSpan())
            .arg(std::format("SPICE netlist line {}: the card `{}`: {}", cd.line, w[0], why));
      };
      auto source = [&](bool voltage) {
        // V/I name n+ n- [[DC] v] [AC mag [phase]] [SIN(...) | PULSE(...) | EXP(...) | SFFM(...) | PWL(...)]
        static const std::map<std::string, std::vector<const char*>, std::less<>> kTime = {
            {"sin", {"vo", "va", "freq", "td", "theta", "ph"}},
            {"pulse", {"v1", "v2", "td", "tr", "tf", "pw", "per"}},
            {"exp", {"v1", "v2", "td1", "tau1", "td2", "tau2"}},
            {"sffm", {"vo", "va", "fc", "mdi", "fs"}}};
        std::vector<std::string> a(pos.begin() + 2, pos.end());
        std::string dc, mag, phase, time, ov;
        std::vector<std::string> v;
        auto isValue = [](const std::string& x) {
          double d;
          return spiceNumber(x, d) || (!x.empty() && (x[0] == '{' || x[0] == '\''));
        };
        for (size_t i = 0; i < a.size();) {
          std::string f = lower(a[i]);
          if (f == "dc" && i + 1 < a.size()) {
            dc = value(a[i + 1]);
            i += 2;
          } else if (f == "ac") {
            mag = "1.0";
            if (++i < a.size() && isValue(a[i])) mag = value(a[i++]);
            if (i < a.size() && isValue(a[i])) phase = value(a[i++]) + " * 3.141592653589793 / 180.0";
          } else if (kTime.contains(f) || f == "pwl") {
            time = f;
            for (++i; i < a.size() && lower(a[i]) != "ac" && lower(a[i]) != "dc"; ++i) v.push_back(value(a[i]));
          } else if (i == 0) {
            dc = value(a[i++]);
          } else {
            bad("`" + a[i] + "` is not supported");
            return;
          }
        }
        for (const auto& [k, x] : kv) {
          if (k == "dc")
            dc = x;
          else if (k == "ac")
            mag = x;
          else
            return bad("`" + k + "=` is not supported");
        }
        auto set = [&](const std::string& k, const std::string& x) {
          ov += (ov.empty() ? "." : ", .") + k + "(" + x + ")";
        };
        std::string prim = voltage ? "vsine" : "isine";  // a constant: Table E.1's sources (E.2.2.3)
        if (time == "pwl") {
          if (v.size() < 4 || v.size() % 2) return bad("PWL wants two or more pairs of a time and a value");
          prim = voltage ? "vpwl" : "ipwl";
          std::string wave;
          for (const std::string& x : v) wave += (wave.empty() ? "" : ", ") + x;
          set("nwave", std::to_string(v.size()));
          set("wave", "'{" + wave + "}");
          if (dc.empty()) dc = v[1];
        } else if (!time.empty()) {
          const std::vector<const char*>& names = kTime.find(time)->second;
          if (v.empty() || v.size() > names.size())
            return bad(std::format("{} takes 1 to {} values", upper(time), names.size()));
          prim = std::string(voltage ? "spice$v" : "spice$i") + time;
          for (size_t i = 0; i < v.size(); ++i)
            set(names[i], std::string_view(names[i]) == "ph" ? v[i] + " * 3.141592653589793 / 180.0" : v[i]);
        } else if (!dc.empty()) {
          set("offset", dc);
        }
        if (!dc.empty()) set("dc", dc);
        if (!mag.empty()) set("mag", mag);
        if (!phase.empty()) set("phase", phase);
        if (prim[0] == 's')
          needPrims.insert(prim);
        else
          needPrimitive(prim);
        inst(prim, {pos[0], pos[1]}, ov.empty() ? std::string() : "#(" + ov + ") ");
      };
      // A contribution of an expression: B cards and VALUE= of E and G.
      auto behavioural = [&](bool potential, const std::string& text2) {
        std::string error;
        std::string e = expression(
            text2,
            [&](bool v, const std::vector<std::string>& args) -> std::string {
              if (v) return "V(" + node(args[0]) + (args.size() > 1 ? ", " + node(args[1]) : std::string()) + ")";
              std::string ctl = lower(args[0]);
              return voltageSources.contains(ctl) ? "I(" + ident(ctl) + ".p, " + ident(ctl) + ".n)" : std::string();
            },
            error);
        if (!error.empty()) return bad(error);
        body += std::string("  analog ") + (potential ? "V(" : "I(") + node(pos[0]) + ", " + node(pos[1]) + ") <+ " +
                e + ";\n";
      };
      auto braced = [](const std::string& x) {
        return x.size() >= 2 && (x[0] == '{' || x[0] == '\'') ? x.substr(1, x.size() - 2) : x;
      };
      switch (kind) {
        case 'r':
        case 'c':
        case 'l': {
          if (pos.size() < 2) {
            bad("two nodes are wanted");
            break;
          }
          if (kind == 'l' && coupled.contains(name)) break;  // with the K cards, below
          std::string prim = kind == 'r' ? "resistor" : kind == 'c' ? "capacitor" : "inductor";
          std::string ov;
          if (pos.size() >= 3) {
            std::string mdl = lower(pos[2]);
            if (modelNames.count(mdl)) {  // R1 a b RMOD: an instance of the model card
              inst(mdl, {pos[0], pos[1]}, overrides(kv));
              break;
            }
            ov = "." + std::string(kind == 'r' ? "r" : kind == 'c' ? "c" : "l") + "(" + value(pos[2]) + ")";
          }
          for (const auto& [k, v] : kv)
            ov += std::string(ov.empty() ? "" : ", ") + (k == "m" ? ".$mfactor" : "." + ident(k)) + "(" + v + ")";
          needPrimitive(prim);
          inst(prim, {pos[0], pos[1]}, ov.empty() ? std::string() : "#(" + ov + ") ");
          break;
        }
        case 'v':
        case 'i':
          if (pos.size() >= 2)
            source(kind == 'v');
          else
            bad("two nodes are wanted");
          break;
        case 't': {
          if (pos.size() != 4) {
            bad("four nodes are wanted");
            break;
          }
          for (auto& [k, v] : kv)
            if (k != "z0" && k != "td" && k != "f" && k != "nl") bad("`" + k + "=` is not supported");
          needPrimitive("tline");
          inst("tline", pos, overrides(kv));
          break;
        }
        case 'k': break;  // below
        case 'b': {
          size_t eq = cd.text.find('=');
          size_t q = eq == std::string::npos || eq == 0 ? eq : cd.text.find_last_not_of(" \t", eq - 1);
          char what =
              q == std::string::npos ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(cd.text[q])));
          if (w.size() < 4 || (what != 'v' && what != 'i')) {
            bad("`B n+ n- V=expression` or `I=expression` is wanted");
            break;
          }
          pos = {w[1], w[2]};
          std::string e = cd.text.substr(eq + 1);
          e = e.substr(std::min(e.find_first_not_of(" \t"), e.size()));
          while (!e.empty() && std::isspace(static_cast<unsigned char>(e.back()))) e.pop_back();
          behavioural(what == 'v', braced(e));
          break;
        }
        case 'e':
        case 'g':
          if (pos.size() == 2 && kv.size() == 1 && kv[0].first == "value") {
            for (const std::string& x : w)
              if (size_t eq = x.find('='); eq != std::string::npos) behavioural(kind == 'e', braced(x.substr(eq + 1)));
            break;
          }
          if (pos.size() != 5 || !kv.empty()) {
            bad("four nodes and a gain, or two nodes and `VALUE={expression}`, are wanted");
            break;
          }
          {
            std::string prim = kind == 'e' ? "vcvs" : "vccs";
            needPrimitive(prim);
            inst(prim, {pos[0], pos[1], pos[2], pos[3]},
                 "#(." + std::string(kind == 'e' ? "gain" : "gm") + "(" + value(pos[4]) + ")) ");
          }
          break;
        case 'f':
        case 'h':
          // E.3.1: a current-controlled source inside a subcircuit reads the flow of the
          // voltage source it names.
          if (pos.size() != 4 || !kv.empty()) {
            bad("two nodes, a voltage source and a gain are wanted");
            break;
          }
          if (!voltageSources.contains(lower(pos[2]))) {
            bad("`" + pos[2] + "` is no voltage source of the subcircuit");
            break;
          }
          {
            std::string ctl = ident(lower(pos[2]));
            body += "  analog " + std::string(kind == 'f' ? "I(" : "V(") + node(pos[0]) + ", " + node(pos[1]) +
                    ") <+ " + value(pos[3]) + " * I(" + ctl + ".p, " + ctl + ".n);\n";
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
          if (kind == 'q' && pos.size() > 4 && !modelNames.count(lower(pos[3])) && modelNames.count(lower(pos[4])))
            at = 4;  // with a substrate
          if (pos.size() <= at) {
            bad("a model name is wanted after the nodes");
            break;
          }
          if (pos.size() > at + (kind == 'm' ? 1u : 2u)) {
            bad("`" + pos[at + (kind == 'm' ? 1 : 2)] + "` is not supported");
            break;
          }
          std::vector<std::string> ports(pos.begin(), pos.begin() + static_cast<long>(at));
          std::string mdl = lower(pos[at]);
          std::vector<std::pair<std::string, std::string>> ps = kv;
          if (pos.size() > at + 1 && kind != 'm') ps.insert(ps.begin(), {"area", value(pos[at + 1])});
          inst(ident(mdl), ports, overrides(ps));
          break;
        }
        case 'x': {
          if (pos.empty()) {
            bad("a subcircuit name is wanted");
            break;
          }
          std::string sub = lower(pos.back());
          std::vector<std::string> ports(pos.begin(), pos.end() - 1);
          inst(ident(sub), ports, overrides(kv));
          break;
        }
        default:
          c.diags.report(DiagId::HierRule, DiagSpan())
              .arg(std::format("SPICE netlist line {}: the card `{}` is not supported", cd.line, w[0]));
          break;
      }
    }
    if (!coupled.empty()) body += coupledInductors(c, s, coupled, uic, node);
    std::string mod = "module " + ident(s.name) + "(";
    for (size_t i = 0; i < s.ports.size(); ++i) mod += (i ? ", " : "") + ident(s.ports[i]);
    mod += ");\n";
    for (const std::string& p : s.ports) mod += "  inout " + ident(p) + ";\n";
    for (const std::string& n : nodes) mod += "  electrical " + ident(n) + ";\n";
    for (const auto& [k, v] : s.params) mod += "  parameter real " + ident(k) + " = " + v + ";\n";
    {
      std::set<std::string> own;
      for (const auto& [k, v] : s.params) own.insert(k);
      for (const auto& [k, v] : s.locals) own.insert(k);
      for (const auto& [k, v] : net.globals)
        if (!own.contains(k)) mod += "  localparam real " + ident(k) + " = " + v + ";\n";
      for (const auto& [k, v] : s.locals) mod += "  localparam real " + ident(k) + " = " + v + ";\n";
    }
    if (ground) mod += "  analog V(" + ident("0") + ") <+ 0.0;\n";
    mod += body + "endmodule\n";
    text += mod;
  }
  // Model cards: paramsets of the primitive (or HDL module) their type names.
  for (const Netlist::Model& m : net.models) {
    if (defined(m.name)) {
      c.diags.report(DiagId::HierWarning, DiagSpan())
          .arg("the Verilog-AMS module `" + m.name + "` is used instead of the SPICE model `" + upper(m.name) +
               "` (LRM E.3.3)");
      continue;
    }
    auto t = kModelTypes.find(m.type);
    if (t != kModelTypes.end()) needPrimitive(t->second);
  }
  for (const std::string& p : needPrims) {
    if (uic && (p == "capacitor" || p == "inductor"))
      text += moduleText(prims, p + "$uic").replace(7 + p.size(), 4, "");  // `module capacitor$uic(`
    else
      text += moduleText(prims, p);
  }
  if (needPrims.empty() && net.subckts.empty() && net.models.empty() && net.hdlFiles.empty()) return;
  for (const std::string& p : needPrims) names.spice.insert(p);
  for (const std::string& s : subcktNames) names.spice.insert(s);
  prepend(c, "<SPICE definitions>", text);
  if (c.diags.hasErrors()) return;

  // Second step: the model cards, now that the modules they name are parsed.
  std::map<std::string, uint32_t> moduleNodes;  // lower-case name -> Module
  for (uint32_t child : c.ast.list(NodeId(0))) {
    NodeId n(child);
    while (c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    if (c.ast.kind(n) == NodeKind::Module)
      moduleNodes.emplace(lower(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(n)))), n.v);
  }
  std::string cards;
  for (const Netlist::Model& m : net.models) {
    if (defined(m.name)) continue;
    std::string target;
    if (auto t = kModelTypes.find(m.type); t != kModelTypes.end())
      target = t->second;
    else if (moduleNodes.count(m.type))
      target = m.type;  // a `.HDL` module (or one of the design) of that name
    if (target.empty()) {
      names.unsupportedModels[m.name] = m.type;
      continue;
    }
    const bool primitive = kModelTypes.contains(m.type);
    // The semiconductors are the level 1 models (stdlib/spice_primitives.vams).
    auto level = std::ranges::find(m.params, "level", [](const auto& kv) { return kv.first; });
    if (primitive && level != m.params.end() && std::strtod(level->second.c_str(), nullptr) != 1.0) {
      names.unsupportedModels[m.name] = m.type + " LEVEL=" + level->second;
      continue;
    }
    auto mn = moduleNodes.find(target);
    if (mn == moduleNodes.end()) continue;
    std::map<std::string, std::string> aliases;
    std::vector<std::pair<std::string, std::string>> params = moduleParams(c, mn->second, aliases);
    std::map<std::string, std::string> given;  // the card's values by the module's lower-case names
    std::set<std::string> known;
    for (const auto& [pname, def] : params) known.insert(lower(pname));
    for (const auto& [k, val] : m.params) {
      auto al = aliases.find(k);
      std::string name = !known.contains(k) && al != aliases.end() ? al->second : k;
      if (known.contains(name))
        given[name] = val;
      else if (!(primitive && k == "level"))
        c.diags.report(DiagId::HierWarning, DiagSpan())
            .arg(std::format(
                "SPICE netlist line {}: the model `{}` gives `{}`, which `{}` has no parameter for: it is ignored",
                m.line, upper(m.name), upper(k), target));
    }
    if (known.contains("type") && primitive) given["type"] = m.type[0] == 'p' ? "-1" : "1";
    std::string spelled(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(mn->second)))));
    std::string ps = "paramset " + ident(m.name) + " " + ident(spelled) + ";\n";
    std::string assigns;
    for (const auto& [pname, def] : params) {
      auto g = given.find(lower(pname));
      std::string v = g != given.end() ? g->second : def;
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
