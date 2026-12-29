// `--emit=rtlil`: the modules of a design, their names, the driver (docs/notes/rtlil.md).
#include <pthread.h>

#include <algorithm>
#include <charconv>
#include <chrono>
#include <fstream>

#include "gen.h"
#include "vams/backend/rtlil.h"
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
  if (sim.sm.protectedEnvelope(a).valid()) return it->second = "protected";
  const LineCol from = sim.sm.lineCol(a), to = sim.sm.lineCol(b);
  std::string s = sim.sm.path(sim.sm.fileOf(a)) + ":" + std::to_string(from.line) + "." + std::to_string(from.col);
  if (sim.sm.fileOf(a) == sim.sm.fileOf(b))
    s += "-" + std::to_string(to.line) + "." + std::to_string(to.col + sim.tokText(last).size());
  return it->second = std::move(s);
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
int emitOnThisStack(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  Compilation c(digitalParseOptions(options));
  parseInput(c, nullptr);
  RenderOptions render;
  render.format = options.errorFormat;
  render.color = options.color == ColorMode::Always || (options.color == ColorMode::Auto && stderrIsTerminal);
  auto finish = [&](int status) {
    renderCompilationDiagnostics(c, render, true, err);
    return status;
  };
  if (c.diags.hasErrors()) return finish(1);
  resolveTokens(c.tokens, c.sm, c.strings, c.pool, c.tokenValues);
  DigitalRunOptions ro = digitalRunOptions(options, c.options);
  ro.vpi = false;
  ro.elaborateOnly = true;
  ro.analogMath =
      c.options.language != Language::Verilog && languageFor(options, options.inputs[0]) != Language::Verilog;
  std::string transcript;
  elab::Options eo;  // the elaborator keeps a reference
  eo.top = ro.top;
  eo.analogMath = ro.analogMath;
  if (!dig::loadLibraryMap(ro, eo, c.diags)) return finish(1);
  double t0 = 0;
  const bool timed = options.time;
  auto now = [] {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
  };
  if (timed) t0 = now();
  // An analog block is refused by its module, before the digital elaborator meets it.
  if (c.ast.mayHave(NodeKind::AnalogBlock)) {
    for (uint32_t child : c.ast.list(NodeId(0))) {
      while (c.ast.kind(NodeId(child)) == NodeKind::Attributed) child = c.ast.rhs(NodeId(child));
      if (c.ast.kind(NodeId(child)) != NodeKind::Module) continue;
      for (uint32_t it : c.ast.list(NodeId(child))) {
        while (c.ast.kind(NodeId(it)) == NodeKind::Attributed) it = c.ast.rhs(NodeId(it));
        if (c.ast.kind(NodeId(it)) != NodeKind::AnalogBlock) continue;
        c.diags.report(DiagId::SynthRefused, tokenSpan(c.ast, NodeId(it)))
            .arg("the analog block of module `" +
                 std::string(identName(tokenText(c.tokens, c.sm, c.ast.mainToken(NodeId(child))))) + "`")
            .arg("");
        break;
      }
    }
    if (c.diags.hasErrors()) return finish(1);
  }
  rtlil::SynthSim sim(c.ast, c.tokens, c.sm, c.strings, c.tokenValues, ro, c.diags, transcript, eo);
  if (!sim.elaborate() || c.diags.hasErrors()) return finish(1);
  const double t1 = timed ? now() : 0;
  std::string text;
  const bool ok = rtlil::DesignGen(sim).run(text);
  if (timed) {
    char line[128];
    std::snprintf(line, sizeof line, "elaboration %.3f ms   RTLIL %.3f ms\n", t1 - t0, now() - t1);
    err += line;
  }
  if (!ok || c.diags.hasErrors()) return finish(1);
  if (options.output.empty()) {
    out += text;
  } else {
    std::ofstream file(options.output, std::ios::binary);
    file << text;
    file.close();  // a full disk shows here
    if (!file) {
      finish(2);
      err += "vamsc: cannot write `" + options.output + "`\n";
      return 2;
    }
  }
  return finish(0);
}
}  // namespace

// Statements are executed recursively, so the work gets a stack of its own, as `--run`.
int emitRtlil(const Options& options, std::string& out, std::string& err, bool stderrIsTerminal) {
  struct Job {
    const Options& options;
    std::string &out, &err;
    bool tty;
    int result = 1;
  } job{options, out, err, stderrIsTerminal};
  pthread_attr_t attr;
  pthread_t thread;
  const bool ok = pthread_attr_init(&attr) == 0 && pthread_attr_setstacksize(&attr, size_t(512) << 20) == 0 &&
                  pthread_create(
                      &thread, &attr,
                      [](void* p) -> void* {
                        Job& j = *static_cast<Job*>(p);
                        j.result = emitOnThisStack(j.options, j.out, j.err, j.tty);
                        return nullptr;
                      },
                      &job) == 0;
  pthread_attr_destroy(&attr);
  if (!ok) return emitOnThisStack(options, out, err, stderrIsTerminal);
  pthread_join(thread, nullptr);
  return job.result;
}

}  // namespace vams
