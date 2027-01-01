// Reading SPICE netlists (spice_netlist.h).
#include "spice_netlist.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <map>
#include <set>
#include <sstream>

#include "vams/lex/token.h"
#include "vams/lex/token_tables.h"
#include "vams/source/file_table.h"

namespace vams::hier {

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

std::string ident(std::string_view name) {
  bool plain = !name.empty() && (std::isalpha(static_cast<unsigned char>(name[0])) || name[0] == '_');
  for (char ch : name) plain = plain && (std::isalnum(static_cast<unsigned char>(ch)) || ch == '_');
  if (plain && keywordOrIdentifier(name) == TokenKind::Identifier) return std::string(name);
  return "\\" + std::string(name) + " ";
}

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

// Numbers with SPICE's scale factors (`2MEG`), `^` as a power, lower-case names.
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

namespace {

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

}  // namespace

Netlist readNetlist(std::string_view source, std::string dir) {
  Netlist net;
  std::vector<std::pair<std::string, uint32_t>> lines;
  std::istringstream in{std::string(source)};
  std::string line;
  for (uint32_t number = 1; std::getline(in, line); ++number) {
    const size_t mark = line.find_first_not_of(" \t");
    if (mark == std::string::npos || line.compare(mark, 3, "//!") != 0) continue;
    const std::string rest = line.substr(mark + 3);
    const size_t word = rest.find_first_not_of(" \t");
    if (word == std::string::npos || rest.compare(word, 5, "spice") != 0) continue;
    if (rest.size() > word + 5 && !std::isspace(static_cast<unsigned char>(rest[word + 5]))) continue;
    lines.emplace_back(rest.substr(word + 5), number);
  }
  Reader(net, std::move(dir)).lines(lines);
  return net;
}

}  // namespace vams::hier
