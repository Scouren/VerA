// The Verilog-AMS module of a SPICE subcircuit (spice_subckt.h).
#include "spice_subckt.h"

#include <algorithm>
#include <cctype>
#include <format>
#include <map>

namespace vams::hier {

namespace {
constexpr std::string_view kDegrees = " * 3.141592653589793 / 180.0";  // of an angle

std::string overrideList(const NamedValues& values) {  // `m` is the multiplicity
  std::string list;
  for (const auto& [name, v] : values)
    list += std::string(list.empty() ? "" : ", ") + (name == "m" ? ".$mfactor" : "." + ident(name)) + "(" + v + ")";
  return list.empty() ? std::string() : "#(" + list + ") ";
}
bool isBraced(const std::string& x) {
  return x.size() >= 2 && (x[0] == '{' || x[0] == '\'');
}
std::string unbraced(const std::string& x) {
  return isBraced(x) ? x.substr(1, x.size() - 2) : x;
}
bool isValue(const std::string& x) {
  double number;
  return spiceNumber(x, number) || (!x.empty() && (x[0] == '{' || x[0] == '\''));
}
}  // namespace

bool isSpicePrimitive(std::string_view name) {
  static constexpr std::string_view kPrimitives[] = {
      "resistor", "capacitor", "inductor", "iexp", "vexp",  "ipulse", "vpulse", "ipwl", "vpwl",  "isine",
      "vsine",    "tline",     "vccs",     "vcvs", "diode", "bjt",    "mosfet", "jfet", "mesfet"};
  return std::ranges::contains(kPrimitives, name);
}

std::string SubcktWriter::text() {
  for (const Card& cd : s_.cards) {
    const std::string name = lower(cd.words[0]);
    if (name[0] == 'v') voltageSources_.insert(name);
    if (name[0] == 'k')
      for (size_t i = 1; i + 1 < cd.words.size(); ++i) coupled_.insert(lower(cd.words[i]));
  }
  for (const Card& cd : s_.cards) card(cd);
  if (!coupled_.empty()) body_ += coupledInductors();
  std::string module = "module " + ident(s_.name) + "(", ports;
  for (const std::string& p : s_.ports) {
    module += (ports.empty() ? "" : ", ") + ident(p);
    ports += "  inout " + ident(p) + ";\n";
  }
  module += ");\n" + ports;
  for (const std::string& n : nodes_) module += "  electrical " + ident(n) + ";\n";
  std::set<std::string> own;
  for (const auto& [name, v] : s_.params) {
    module += "  parameter real " + ident(name) + " = " + v + ";\n";
    own.insert(name);
  }
  for (const auto& [name, v] : s_.locals) own.insert(name);
  for (const auto& [name, v] : net_.globals)
    if (!own.contains(name)) module += "  localparam real " + ident(name) + " = " + v + ";\n";
  for (const auto& [name, v] : s_.locals) module += "  localparam real " + ident(name) + " = " + v + ";\n";
  if (ground_) module += "  analog V(" + ident("0") + ") <+ 0.0;\n";
  return module + body_ + "endmodule\n";
}

void SubcktWriter::refuse(const Card& card, const std::string& why) {
  c.diags.report(DiagId::HierRule, DiagSpan())
      .arg(std::format("SPICE netlist line {}: the card `{}`: {}", card.line, card.words[0], why));
}

std::string SubcktWriter::node(const std::string& name) {
  std::string x = lower(name);
  if (x == "gnd!") x = "0";
  if (x == "0") ground_ = true;
  nodes_.insert(x);
  return ident(x);
}

void SubcktWriter::instance(const Parts& p, const std::string& module, std::span<const std::string> ports,
                            const std::string& overrides) {
  body_ += "  " + module + " " + overrides + ident(p.name) + "(";
  for (size_t i = 0; i < ports.size(); ++i) body_ += (i ? ", " : "") + node(ports[i]);
  body_ += ");\n";
}

void SubcktWriter::card(const Card& cd) {
  Parts p{cd, lower(cd.words[0]), {}, {}};
  for (const std::string& w : std::span(cd.words).subspan(1)) {
    if (lower(w) == "params:") continue;
    if (const size_t eq = w.find('='); eq != std::string::npos)
      p.named.emplace_back(lower(w.substr(0, eq)), value(w.substr(eq + 1)));
    else
      p.words.push_back(w);
  }
  switch (p.name[0]) {
    case 'r':
    case 'c':
    case 'l': return passive(p);
    case 'v':
    case 'i': return source(p, p.name[0] == 'v');
    case 't': return line(p);
    case 'k': return;  // coupledInductors
    case 'b': return behaviouralSource(p);
    case 'e':
    case 'g': return voltageControlled(p);
    case 'f':
    case 'h': return currentControlled(p);
    case 'd':
    case 'q':
    case 'm':
    case 'j':
    case 'z': return semiconductor(p);
    case 'x': return subcircuit(p);
    default:
      c.diags.report(DiagId::HierRule, DiagSpan())
          .arg(std::format("SPICE netlist line {}: the card `{}` is not supported", cd.line, cd.words[0]));
  }
}

void SubcktWriter::passive(const Parts& p) {
  if (p.words.size() < 2) return refuse(p.card, "two nodes are wanted");
  const char kind = p.name[0];
  if (kind == 'l' && coupled_.contains(p.name)) return;  // with the K cards
  const std::span<const std::string> ports = std::span(p.words).first(2);
  NamedValues values = p.named;
  if (p.words.size() >= 3) {
    if (const std::string model = lower(p.words[2]);
        models_.contains(model))  // R1 a b RMOD: an instance of the model card
      return instance(p, model, ports, overrideList(values));
    values.insert(values.begin(), {std::string(1, kind), value(p.words[2])});
  }
  const std::string primitive = kind == 'r' ? "resistor" : kind == 'c' ? "capacitor" : "inductor";
  need(primitive);
  instance(p, primitive, ports, overrideList(values));
}

// V/I name n+ n- [[DC] v] [AC mag [phase]] [SIN(...) | PULSE(...) | EXP(...) | SFFM(...) | PWL(...)]
void SubcktWriter::source(const Parts& p, bool voltage) {
  static const std::map<std::string, std::vector<std::string>, std::less<>> kWaves = {
      {"sin", {"vo", "va", "freq", "td", "theta", "ph"}},
      {"pulse", {"v1", "v2", "td", "tr", "tf", "pw", "per"}},
      {"exp", {"v1", "v2", "td1", "tau1", "td2", "tau2"}},
      {"sffm", {"vo", "va", "fc", "mdi", "fs"}}};
  if (p.words.size() < 2) return refuse(p.card, "two nodes are wanted");
  const std::vector<std::string> a(p.words.begin() + 2, p.words.end());
  std::string dc, mag, phase, wave;
  std::vector<std::string> v;  // the values of the wave
  for (size_t i = 0; i < a.size();) {
    const std::string word = lower(a[i]);
    if (word == "dc" && i + 1 < a.size()) {
      dc = value(a[i + 1]);
      i += 2;
    } else if (word == "ac") {
      mag = "1.0";
      if (++i < a.size() && isValue(a[i])) mag = value(a[i++]);
      if (i < a.size() && isValue(a[i])) phase = value(a[i++]).append(kDegrees);
    } else if (kWaves.contains(word) || word == "pwl") {
      wave = word;
      for (++i; i < a.size() && lower(a[i]) != "ac" && lower(a[i]) != "dc"; ++i) v.push_back(value(a[i]));
    } else if (i == 0) {
      dc = value(a[i++]);
    } else {
      return refuse(p.card, "`" + a[i] + "` is not supported");
    }
  }
  for (const auto& [name, x] : p.named) {
    if (name != "dc" && name != "ac") return refuse(p.card, "`" + name + "=` is not supported");
    (name == "dc" ? dc : mag) = x;
  }
  NamedValues set;
  std::string primitive = voltage ? "vsine" : "isine";  // a constant: Table E.1's sources (E.2.2.3)
  if (wave == "pwl") {
    if (v.size() < 4 || v.size() % 2) return refuse(p.card, "PWL wants two or more pairs of a time and a value");
    primitive = voltage ? "vpwl" : "ipwl";
    std::string points;
    for (const std::string& x : v) points += (points.empty() ? "" : ", ") + x;
    set = {{"nwave", std::to_string(v.size())}, {"wave", "'{" + points + "}"}};
    if (dc.empty()) dc = v[1];
  } else if (!wave.empty()) {
    const std::vector<std::string>& names = kWaves.find(wave)->second;
    if (v.empty() || v.size() > names.size())
      return refuse(p.card, std::format("{} takes 1 to {} values", upper(wave), names.size()));
    primitive = std::string(voltage ? "spice$v" : "spice$i") + wave;
    for (size_t i = 0; i < v.size(); ++i) set.emplace_back(names[i], names[i] == "ph" ? v[i].append(kDegrees) : v[i]);
  } else if (!dc.empty()) {
    set.emplace_back("offset", dc);
  }
  if (!dc.empty()) set.emplace_back("dc", dc);
  if (!mag.empty()) set.emplace_back("mag", mag);
  if (!phase.empty()) set.emplace_back("phase", phase);
  need(primitive);
  instance(p, primitive, std::span(p.words).first(2), overrideList(set));
}

void SubcktWriter::line(const Parts& p) {
  if (p.words.size() != 4) return refuse(p.card, "four nodes are wanted");
  for (const auto& [name, v] : p.named)
    if (name != "z0" && name != "td" && name != "f" && name != "nl") refuse(p.card, "`" + name + "=` is not supported");
  need("tline");
  instance(p, "tline", p.words, overrideList(p.named));
}

// A contribution of an expression: B cards and VALUE= of E and G.
void SubcktWriter::contribution(const Parts& p, bool potential, const std::string& expr) {
  std::string error;
  const Access access = [&](bool v, const std::vector<std::string>& args) -> std::string {
    if (v) return "V(" + node(args[0]) + (args.size() > 1 ? ", " + node(args[1]) : std::string()) + ")";
    const std::string control = lower(args[0]);
    return voltageSources_.contains(control) ? "I(" + ident(control) + ".p, " + ident(control) + ".n)" : std::string();
  };
  const std::string e = expression(expr, access, error);
  if (!error.empty()) return refuse(p.card, error);
  const std::vector<std::string>& w = p.card.words;
  body_ += std::string("  analog ") + (potential ? "V(" : "I(") + node(w[1]) + ", " + node(w[2]) + ") <+ " + e + ";\n";
}

void SubcktWriter::behaviouralSource(const Parts& p) {  // B n+ n- V=expression: the text of the card after its `=`
  const std::string& text = p.card.text;
  const size_t eq = text.find('=');
  const size_t before = eq == std::string::npos || eq == 0 ? std::string::npos : text.find_last_not_of(" \t", eq - 1);
  const char what =
      before == std::string::npos ? ' ' : static_cast<char>(std::tolower(static_cast<unsigned char>(text[before])));
  if (p.card.words.size() < 4 || (what != 'v' && what != 'i'))
    return refuse(p.card, "`B n+ n- V=expression` or `I=expression` is wanted");
  std::string e = text.substr(eq + 1);
  e = e.substr(std::min(e.find_first_not_of(" \t"), e.size()));
  while (!e.empty() && std::isspace(static_cast<unsigned char>(e.back()))) e.pop_back();
  contribution(p, what == 'v', unbraced(e));
}

void SubcktWriter::voltageControlled(const Parts& p) {
  const bool potential = p.name[0] == 'e';
  if (p.words.size() == 2 && p.named.size() == 1 && p.named[0].first == "value") {
    for (const std::string& w : p.card.words)
      if (const size_t eq = w.find('='); eq != std::string::npos)
        contribution(p, potential, unbraced(w.substr(eq + 1)));
    return;
  }
  if (p.words.size() != 5 || !p.named.empty())
    return refuse(p.card, "four nodes and a gain, or two nodes and `VALUE={expression}`, are wanted");
  const std::string primitive = potential ? "vcvs" : "vccs";
  need(primitive);
  instance(p, primitive, std::span(p.words).first(4), overrideList({{potential ? "gain" : "gm", value(p.words[4])}}));
}

// E.3.1: a current-controlled source inside a subcircuit reads the flow of the voltage source it names.
void SubcktWriter::currentControlled(const Parts& p) {
  if (p.words.size() != 4 || !p.named.empty())
    return refuse(p.card, "two nodes, a voltage source and a gain are wanted");
  if (!voltageSources_.contains(lower(p.words[2])))
    return refuse(p.card, "`" + p.words[2] + "` is no voltage source of the subcircuit");
  const std::string control = ident(lower(p.words[2]));
  body_ += std::string("  analog ") + (p.name[0] == 'f' ? "I(" : "V(") + node(p.words[0]) + ", " + node(p.words[1]) +
           ") <+ " + value(p.words[3]) + " * I(" + control + ".p, " + control + ".n);\n";
}

void SubcktWriter::semiconductor(const Parts& p) {  // terminals, then the model, then an area or parameters
  const char kind = p.name[0];
  const std::vector<std::string>& w = p.words;
  size_t at = kind == 'd' ? 2 : kind == 'm' ? 4 : 3;  // where the model stands
  if (kind == 'q' && w.size() > 4 && !models_.contains(lower(w[3])) && models_.contains(lower(w[4])))
    at = 4;  // with a substrate
  if (w.size() <= at) return refuse(p.card, "a model name is wanted after the nodes");
  const size_t most = at + (kind == 'm' ? 1 : 2);
  if (w.size() > most) return refuse(p.card, "`" + w[most] + "` is not supported");
  NamedValues values = p.named;
  if (w.size() > at + 1) values.insert(values.begin(), {"area", value(w[at + 1])});
  instance(p, ident(lower(w[at])), std::span(w).first(at), overrideList(values));
}

void SubcktWriter::subcircuit(const Parts& p) {
  if (p.words.empty()) return refuse(p.card, "a subcircuit name is wanted");
  instance(p, ident(lower(p.words.back())), std::span(p.words).first(p.words.size() - 1), overrideList(p.named));
}

// The inductors that K cards name: a branch each, `V(l1) <+ ddt(L1*I(l1) + M12*I(l2) ...)`,
// M = k*sqrt(L1*L2); with `uic`, a transient starts from the currents of their IC= (or 0).
std::string SubcktWriter::coupledInductors() {
  struct Winding {
    std::string p, n, l, ic;
  };
  std::map<std::string, Winding> windings;
  for (const Card& cd : s_.cards) {
    std::string name = lower(cd.words[0]);
    if (name[0] != 'l' || !coupled_.contains(name)) continue;
    double dummy = 0;
    if (cd.words.size() < 4 || !(spiceNumber(cd.words[3], dummy) || cd.words[3][0] == '{' || cd.words[3][0] == '\''))
      return refuse(cd, "a coupled inductor wants two nodes and an inductance"), std::string();
    Winding wd{node(cd.words[1]), node(cd.words[2]), value(cd.words[3]), {}};
    for (size_t i = 4; i < cd.words.size(); ++i) {
      if (!lower(cd.words[i]).starts_with("ic="))
        return refuse(cd, "`" + cd.words[i] + "` is not supported on a coupled inductor"), std::string();
      wd.ic = value(std::string_view(cd.words[i]).substr(3));
    }
    windings[name] = wd;
  }
  std::map<std::string, std::map<std::string, std::string>> mutual;
  for (const Card& cd : s_.cards) {
    if (lower(cd.words[0])[0] != 'k') continue;
    if (cd.words.size() < 4) return refuse(cd, "two inductors and a coupling coefficient are wanted"), std::string();
    double k = 0;
    if (spiceNumber(cd.words.back(), k) && std::abs(k) > 1.0)
      return refuse(cd, "the coupling coefficient is above 1"), std::string();
    for (size_t i = 1; i + 1 < cd.words.size(); ++i)
      for (size_t j = 1; j + 1 < cd.words.size(); ++j) {
        std::string a = lower(cd.words[i]), b = lower(cd.words[j]);
        for (size_t k2 : {i, j})
          if (!windings.contains(lower(cd.words[k2])))
            return refuse(cd, "`" + cd.words[k2] + "` is no inductor of the subcircuit"), std::string();
        if (i == j) continue;
        if (a == b || mutual[a].contains(b)) {
          if (i < j)
            return refuse(cd, "`" + cd.words[i] + "` and `" + cd.words[j] + "` are coupled already"), std::string();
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
    if (uic_) {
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

}  // namespace vams::hier
