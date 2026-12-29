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
#include <functional>
#include <unistd.h>

#include "spice_netlist.h"
#include "spice_subckt.h"
#include "vams/driver/compilation.h"
#include "vams/source/file_table.h"

namespace vams::hier {
namespace {

using TK = TokenKind;

// Primitive models and the Table E.1 row each type maps to (E.2.2.1, E.4.2).
const std::map<std::string, std::string, std::less<>> kModelTypes = {
    {"r", "resistor"}, {"res", "resistor"}, {"c", "capacitor"}, {"l", "inductor"},  {"d", "diode"},
    {"npn", "bjt"},    {"pnp", "bjt"},      {"nmos", "mosfet"}, {"pmos", "mosfet"}, {"njf", "jfet"},
    {"pjf", "jfet"},   {"nmf", "mesfet"},   {"pmf", "mesfet"}};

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
  // the design includes disciplines.vams already: a file of the netlist does not again
  for (uint32_t child : c.ast.list(NodeId(0)))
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

// What the source defines and what it instantiates, by the names as written.
struct SourceNames {
  std::set<std::string> modules, paramsets, instantiated;
  std::set<std::string> paramsetTargets;  // what a paramset leads to
  bool electrical = false;                // the discipline is declared
  bool defines(const std::string& n) const { return modules.contains(n) || paramsets.contains(n); }
};
SourceNames namesOf(const Compilation& c) {
  SourceNames names;
  const Ast& ast = c.ast;
  auto text = [&](uint32_t tok) {
    return std::string(identName(tokenText(c.tokens, c.sm, tok)));
  };
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    const std::string name = text(ast.mainToken(n));
    switch (ast.kind(n)) {
      case NodeKind::Module:
      case NodeKind::Primitive: names.modules.insert(name); break;
      case NodeKind::Paramset:
        names.paramsets.insert(name);
        names.paramsetTargets.insert(text(ast.mainToken(NodeId(ast.list(n)[0]))));
        break;
      case NodeKind::DisciplineDecl: names.electrical |= name == "electrical"; break;
      default: break;
    }
  }
  for (uint32_t i = 1; i < ast.size(); ++i)
    if (ast.kind(NodeId(i)) == NodeKind::Instance) names.instantiated.insert(text(ast.mainToken(NodeId(i))));
  return names;
}

// Whether anything gives a capacitor or an inductor its initial condition: then a transient
// starts from all of them (the `$uic` modules of stdlib/spice_primitives.vams).
bool startsFromConditions(const Compilation& c, const Netlist& net, const std::set<std::string>& needPrims) {
  bool uic = false;
  for (const Netlist::Model& m : net.models)
    uic |= ((m.type == "c" || m.type == "l") &&
            std::ranges::any_of(m.params, [](const auto& p) { return p.first == "ic"; }));
  for (const Netlist::Subckt& s : net.subckts)
    for (const Card& cd : s.cards)
      if (char kind = lower(cd.words[0])[0]; kind == 'c' || kind == 'l')
        for (const std::string& w : cd.words) uic |= lower(w).starts_with("ic=");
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
  return uic;
}

// The model cards as paramsets of the primitive (or HDL module) their type names, once those are parsed.
std::string modelCards(Compilation& c, const Netlist& net, const SourceNames& source, SpiceNames& names) {
  std::map<std::string, uint32_t> moduleNodes;  // lower-case name -> Module
  for (uint32_t child : c.ast.list(NodeId(0))) {
    NodeId n(child);
    while (c.ast.kind(n) == NodeKind::Attributed) n = c.ast.rhsNode(n);
    if (c.ast.kind(n) == NodeKind::Module)
      moduleNodes.emplace(lower(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(n)))), n.v);
  }
  std::string cards;
  for (const Netlist::Model& m : net.models) {
    if (source.defines(m.name)) continue;
    std::string target;
    if (auto t = kModelTypes.find(m.type); t != kModelTypes.end()) target = t->second;
    // a `.HDL` module (or one of the design) of that name
    else if (moduleNodes.count(m.type))
      target = m.type;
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
  return cards;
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
  auto warn = [&](const std::string& text) {
    c.diags.report(DiagId::HierWarning, DiagSpan()).arg(text);
  };
  const SourceNames source = namesOf(c);
  Netlist net;
  if (c.root.valid())
    net = readNetlist(c.sm.text(c.root), std::filesystem::path(c.sm.path(c.root)).parent_path().string());
  for (const std::string& e : net.warnings) warn("SPICE netlist: " + e);
  for (const std::string& e : net.errors) c.diags.report(DiagId::HierRule, DiagSpan()).arg("SPICE netlist: " + e);

  // Which primitives the design needs: those instantiated by a name no module defines
  // exactly (E.3.3), those a paramset leads to (E.3, 7.5), and those the netlist uses.
  std::set<std::string> needPrims;
  auto needPrimitive = [&](const std::string& p) {
    if (!source.modules.contains(p) && isSpicePrimitive(p)) needPrims.insert(p);
  };
  for (const std::string& n : source.instantiated)
    if (!source.defines(n)) needPrimitive(lower(n));
  for (const std::string& n : source.paramsetTargets)
    if (!source.defines(n)) needPrimitive(n);
  const bool uic = startsFromConditions(c, net, needPrims);

  // First step: HDL files, subcircuits, primitives.
  std::string text = source.electrical ? std::string() : "`include \"disciplines.vams\"\n";
  for (const std::string& h : net.hdlFiles) text += "`include \"" + h + "\"\n";
  std::set<std::string> modelNames, used;
  for (const Netlist::Model& m : net.models) modelNames.insert(m.name);
  for (const Netlist::Subckt& s : net.subckts) {
    if (source.modules.contains(s.name)) {
      warn("the Verilog-AMS module `" + s.name + "` is used instead of the SPICE subcircuit `" + upper(s.name) +
           "` (LRM E.3.3)");
      continue;
    }
    text += SubcktWriter(c, net, s, modelNames, uic, used).text();
    names.spice.insert(s.name);
  }
  for (const std::string& p : used)
    if (isSpicePrimitive(p))
      needPrimitive(p);
    else
      needPrims.insert(p);  // `spice$vsin`, ...
  for (const Netlist::Model& m : net.models) {
    if (source.defines(m.name))
      warn("the Verilog-AMS module `" + m.name + "` is used instead of the SPICE model `" + upper(m.name) +
           "` (LRM E.3.3)");
    else if (auto t = kModelTypes.find(m.type); t != kModelTypes.end())
      needPrimitive(t->second);
  }
  if (needPrims.empty() && net.subckts.empty() && net.models.empty() && net.hdlFiles.empty()) return;
  const std::string file = primitivesFile(c), prims = file.empty() ? std::string() : readSource(file).value_or("");
  for (const std::string& p : needPrims) {
    const bool conditions =
        uic && (p == "capacitor" || p == "inductor");  // `module capacitor$uic(` under the plain name
    text += conditions ? moduleText(prims, p + "$uic").replace(std::string_view("module ").size() + p.size(), 4, "")
                       : moduleText(prims, p);
    names.spice.insert(p);
  }
  prepend(c, "<SPICE definitions>", text);
  if (c.diags.hasErrors()) return;

  // Second step: the model cards, now that the modules they name are parsed.
  if (const std::string cards = modelCards(c, net, source, names); !cards.empty())
    prepend(c, "<SPICE model cards>", cards);
}

// E.2.1: an instance of a name no module or paramset defines exactly takes the SPICE
// definition of that name in any case. Its name token is given the definition's symbol.
void resolveSpiceNames(Compilation& c, const SpiceNames& names, TokenValues& values) {
  const Ast& ast = c.ast;
  std::set<std::string> exact;
  for (uint32_t child : ast.list(NodeId(0))) {
    NodeId n(child);
    while (ast.kind(n) == NodeKind::Attributed) n = ast.rhsNode(n);
    if (ast.kind(n) == NodeKind::Module || ast.kind(n) == NodeKind::Paramset || ast.kind(n) == NodeKind::Primitive)
      exact.insert(std::string(identName(tokenText(c.tokens, c.sm, ast.mainToken(n)))));
  }
  for (uint32_t i = 1; i < ast.size(); ++i) {
    if (ast.kind(NodeId(i)) != NodeKind::Instance) continue;
    uint32_t tok = ast.mainToken(NodeId(i));
    std::string name(identName(tokenText(c.tokens, c.sm, tok)));
    std::string low = name;
    for (char& ch : low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (auto u = names.unsupportedModels.find(low); u != names.unsupportedModels.end() && !exact.count(name)) {
      c.diags.report(DiagId::HierRule, DiagSpan::token(tok))
          .arg("`" + low + "` is a SPICE `.MODEL` of type `" + u->second +
               "`, which no primitive or module implements (LRM E.2; level 1 of the semiconductors is built in)");
      continue;
    }
    if (exact.count(name) || !names.spice.count(low) || name == low) continue;
    values.value[tok] = c.strings.intern(low).v;
  }
}

}  // namespace vams::hier
