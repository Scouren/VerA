// `--emit=rtlil`: the modules of a design, their names, the driver (docs/rtlil.md).
#include <format>

#include "../driver/stage_timer.h"
#include "gen.h"
#include "vams/backend/rtlil.h"
#include "vams/base/large_stack.h"
#include "vams/driver/compilation.h"
#include "vams/pp/protect.h"
#include "vams/run/digital_run.h"

namespace vams::rtlil {

bool DesignGen::hasAttribute(uint32_t node, std::string_view name) const {
  auto it = attributes.find(node);
  if (it == attributes.end()) return false;
  for (uint32_t list : it->second)
    for (uint32_t s : sim.ast.list(NodeId(list))) {
      if (identName(sim.tokText(sim.ast.mainToken(NodeId(s)))) != name) continue;
      elab::Value v;
      if (sim.ast.lhs(NodeId(s)) == 0 || !sim.constValue(sim.design.topScopes[0], sim.ast.lhs(NodeId(s)), v, true))
        return true;
      return v.isReal ? v.r != 0.0 : !v.v.isZero();
    }
  return false;
}

const std::string& DesignGen::source(uint32_t node) {
  auto [it, fresh] = sources_.emplace(node, std::string());
  if (!fresh) return it->second;
  auto loc = [&](uint32_t tok) {
    SourceLoc l = sim.ts.loc(tok);
    while (const ExpansionInfo* x = sim.sm.expansion(l)) l = x->callBegin;
    return l;
  };
  const uint32_t last = sim.ast.lastToken(NodeId(node));
  const SourceLoc a = loc(sim.ast.firstToken(NodeId(node))), b = loc(last);
  if (sim.sm.protectedEnvelope(a).valid()) return it->second = "\"protected\"";
  const LineCol from = sim.sm.lineCol(a), to = sim.sm.lineCol(b);
  std::string s = sim.sm.path(sim.sm.fileOf(a)) + ":" + std::to_string(from.line) + "." + std::to_string(from.col);
  if (sim.sm.fileOf(a) == sim.sm.fileOf(b))
    s += "-" + std::to_string(to.line) + "." + std::to_string(to.col + sim.tokText(last).size());
  quoted(it->second, s);
  return it->second;
}

void DesignGen::index() {
  const Ast& ast = sim.ast;
  if (ast.mayHave(NodeKind::Attributed))
    for (uint32_t i = 1; i < ast.size(); ++i)
      if (sim.kind(i) == NodeKind::Attributed) attributes[sim.unwrap(i)].push_back(ast.lhs(NodeId(i)));
  for (auto [node, attrs] : ast.sideAttributes) attributes[node].push_back(attrs);
  const size_t n = sim.scopes.size() + 1;
  auto group = [&](std::vector<uint32_t>& at, std::vector<uint32_t>& ids, size_t count, auto&& scopeOf) {
    at.assign(n + 1, 0);
    for (uint32_t i = 0; i < count; ++i)
      if (uint32_t s = scopeOf(i); s != kNone32) ++at[s + 1];
    for (size_t s = 1; s < at.size(); ++s) at[s] += at[s - 1];
    ids.assign(at.back(), 0);
    std::vector<uint32_t> next(at.begin(), at.end() - 1);
    for (uint32_t i = 0; i < count; ++i)
      if (uint32_t s = scopeOf(i); s != kNone32) ids[next[s]++] = i;
  };
  group(itemsAt, items, sim.design.items.size(), [&](uint32_t i) { return moduleScope(sim.design.items[i].scope); });
  group(objectsAt, objects, sim.objects.size(), [&](uint32_t i) {
    const Decl& o = sim.objects[i];
    const elab::Entity named =
        sim.design.member(o.scope, o.name);  // the simulator adds nets of its own for module paths
    if (sim.scopes[o.scope].routine != kNone32 || named.kind != elab::Entity::Object || named.id != i) return kNone32;
    return moduleScope(o.scope);
  });
  group(paramsAt, params, sim.params.size(), [&](uint32_t i) { return sim.params[i].scope; });
  routineObjects.resize(sim.routines.size());
  for (uint32_t i = 0; i < sim.objects.size(); ++i)
    if (uint32_t r = sim.scopes[sim.objects[i].scope].routine; r != kNone32 && sim.objects[i].kind != ObjKind::Real)
      routineObjects[r].push_back(i);
  for (uint32_t i = 0; i < sim.unknown.size(); ++i) unknown[moduleScope(sim.unknown[i].first)].push_back(i);
}

void DesignGen::parameterValue(const elab::Param& p, std::string& out) const {
  if (p.isReal) {
    out += "r64'";
    const LogicVec v = LogicVec(64, std::bit_cast<uint64_t>(p.real));
    for (uint32_t i = 64; i-- > 0;) out += bitChar(v.bit(i));
    return;
  }
  if (p.isString) out += 't';
  if (p.isSigned) out += 's';
  out += std::to_string(p.value.width()) + "'";
  for (uint32_t i = p.value.width(); i-- > 0;) out += p.value.bit(i) == Bit::Z ? '?' : bitChar(p.value.bit(i));
}

// The module of an instance: one per definition, parameter values given to it, and modules
// below (a defparam or a configuration may make those differ).
void DesignGen::name(uint32_t scope) {
  const elab::Scope& s = sim.scopes[scope];
  ModuleInfo m;
  m.scope = scope;
  m.sourceName = "\\" + std::string(sim.symText(s.moduleName));
  m.blackbox = hasAttribute(s.defNode, "blackbox");
  std::string key = std::to_string(s.defNode), given;
  if (!m.blackbox) {
    for (uint32_t i = paramsAt[scope]; i < paramsAt[scope + 1]; ++i) {
      const elab::Param& p = sim.params[params[i]];
      if (p.isLocal || p.specparam || (p.source == elab::Param::Default && !p.presetDefparam)) continue;
      given += "\\" + std::string(sim.symText(p.name)) + "=";
      parameterValue(p, given);
    }
    key += given;
    for (uint32_t i = itemsAt[scope]; i < itemsAt[scope + 1]; ++i)
      if (const elab::Item& it = sim.design.items[items[i]]; it.kind == elab::Item::ModuleInstance)
        key += "/" + std::to_string(moduleOf[it.aux]);
  }
  auto [it, fresh] = known_.emplace(std::move(key), static_cast<uint32_t>(modules.size()));
  moduleOf[scope] = it->second;
  if (!fresh) return;
  if (given.empty()) {
    m.name = m.sourceName;
  } else if (given.size() > 60) {  // as Yosys: a digest instead of a long name
    m.name = "$paramod$";
    for (uint8_t b : protect::sha1(given)) m.name += "0123456789abcdef"[b >> 4], m.name += "0123456789abcdef"[b & 15];
    m.name += m.sourceName;
  } else {
    m.name = "$paramod" + m.sourceName + given;
  }
  if (!names_.insert(m.name).second) {
    uint32_t k = 1;
    while (!names_.insert(m.name + "$" + std::to_string(k)).second) ++k;
    m.name += "$" + std::to_string(k);
  }
  modules.push_back(std::move(m));
}

bool DesignGen::run(std::string& out) {
  index();
  std::vector<uint8_t> inside(sim.scopes.size(), 0);  // of a black box
  std::vector<uint32_t> scopes;
  for (uint32_t s = 1; s < sim.scopes.size(); ++s) {
    const elab::Scope& x = sim.scopes[s];
    if (x.parent != kNone32 && x.parent != 0)
      inside[s] = inside[x.parent] || (sim.scopes[x.parent].kind == elab::ScopeKind::Module &&
                                       hasAttribute(sim.scopes[x.parent].defNode, "blackbox"));
    if (x.kind == elab::ScopeKind::Module && !inside[s]) scopes.push_back(s);
  }
  moduleOf.assign(sim.scopes.size(), kNone32);
  for (size_t i = scopes.size(); i-- > 0;) name(scopes[i]);  // the modules below an instance come first
  if (sim.design.topScopes.size() == 1) modules[moduleOf[sim.design.topScopes[0]]].top = true;
  std::string text;
  for (uint32_t m = 0; m < modules.size(); ++m) ModuleGen(*this, m).run(text);
  if (sim.diags.hasErrors()) return false;
  out += "# Generated by vamsc --emit=rtlil\nautoidx " + std::to_string(counter + 1) + "\n";
  out += text;
  return true;
}

}  // namespace vams::rtlil

namespace vams {

namespace {
// The analog blocks of Verilog-AMS source, one per module: refused before the digital elaborator meets them.
void refuseAnalogBlocks(Compilation& c) {
  if (!c.ast.mayHave(NodeKind::AnalogBlock)) return;
  auto unwrap = [&](uint32_t node) {
    while (c.ast.kind(NodeId(node)) == NodeKind::Attributed) node = c.ast.rhs(NodeId(node));
    return NodeId(node);
  };
  for (uint32_t child : c.ast.list(NodeId(0))) {
    const NodeId module = unwrap(child);
    if (c.ast.kind(module) != NodeKind::Module) continue;
    for (uint32_t it : c.ast.list(module)) {
      const NodeId item = unwrap(it);
      if (c.ast.kind(item) != NodeKind::AnalogBlock) continue;
      const std::string name(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(module))));
      c.diags.report(DiagId::SynthRefused, tokenSpan(c.ast, item))
          .arg("the analog block of module `" + name + "`")
          .arg("");
      break;
    }
  }
}

// The text of the design in `c`; false: the diagnostics say why there is none.
bool rtlilOf(Compilation& c, const Options& options, std::string& text, std::string& err) {
  parseInput(c, nullptr);
  if (!c.diags.hasErrors()) refuseAnalogBlocks(c);
  if (c.diags.hasErrors()) return false;
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);
  DigitalRunOptions ro = digitalRunOptions(options, c.options);
  ro.vpi = false;
  ro.elaborateOnly = true;
  ro.analogMath =
      c.options.language != Language::Verilog && languageFor(options, options.inputs[0]) != Language::Verilog;
  elab::Options eo;  // the elaborator keeps a reference
  eo.top = ro.top;
  eo.analogMath = ro.analogMath;
  if (!dig::loadLibraryMap(ro, eo, c.diags)) return false;
  const double start = nowMs();
  std::string transcript;  // nothing runs: stays empty
  rtlil::SynthSim sim(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
  if (!sim.elaborate() || c.diags.hasErrors()) return false;
  const double elaborated = nowMs();
  if (!rtlil::DesignGen(sim).run(text)) return false;
  if (options.time)
    err += std::format("elaboration {:.3f} ms   RTLIL {:.3f} ms\n", elaborated - start, nowMs() - elaborated);
  return true;
}
}  // namespace

int emitRtlil(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  int status = 1;
  onLargeStack([&] {  // statements are executed recursively
    Compilation c(digitalParseOptions(options));
    std::string text;
    const bool ok = rtlilOf(c, options, text, err);
    renderCompilationDiagnostics(c, renderOptions(options, stderrIsTerminal), true, err);
    if (ok) status = writeText(options, text, out, err);
  });
  return status;
}

}  // namespace vams
