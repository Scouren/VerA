#include "vams/sema/elaborate.h"

#include <algorithm>

namespace vams {
namespace {

constexpr uint32_t kMaxHierarchyDepth = 64;

struct Elaborator {
  const ElabHost& host;
  const Ast& ast;
  StringInterner& strings;
  InternPool& pool;
  DiagSink& diags;
  Elaboration& out;
  std::vector<Symbol> path;  // modules on the current instantiation path

  std::string str(Symbol s) const { return std::string(strings.str(s)); }
  std::string instancePath(uint32_t node) const {
    std::string p;
    for (uint32_t n = node; n != kNone32; n = out.nodes[n].parent)
      p = str(out.nodes[n].name) + (p.empty() ? "" : "." + p);
    return p;
  }
  // The instantiation trace: attached to every diagnostic raised below a top module.
  void trace(DiagSink::Builder& b, uint32_t node) const {
    if (node == kNone32 || out.nodes[node].parent == kNone32) return;
    b.note("while elaborating instance `" + instancePath(node) + "` of module `" + str(out.nodes[node].moduleName) +
           "`");
  }
  std::string closestModule(Symbol name) const {
    std::vector<const HModule*> all;
    host.allModules(all);
    std::string best;
    size_t bestDist = strings.str(name).size() < 6 ? 1 : 2;
    for (const HModule* m : all) {
      size_t d = editDistance(strings.str(name), strings.str(m->name));
      if (d > 0 && d <= bestDist) {
        bestDist = d;
        best = str(m->name);
      }
    }
    return best;
  }

  void instantiate(const HModule& m, Symbol instName, uint32_t parent, uint32_t depth,
                   const std::vector<ParamOverride>& overrides, const HInstance* via) {
    uint32_t self = static_cast<uint32_t>(out.nodes.size());
    InstanceNode node;
    node.name = instName;
    node.moduleName = m.name;
    node.parent = parent;
    node.depth = depth;
    std::vector<InternPool::Binding> bindings;
    for (const ParamOverride& o : overrides) bindings.push_back(InternPool::Binding{o.name, pool.get(o.value)});
    node.paramEnv = pool.getParamEnv(bindings);

    // const_value(module, ParamEnv)
    std::vector<ParamIssue> issues;
    if (host.paramValues)
      host.paramValues(m, node.paramEnv, overrides, node.params, issues);
    else
      evalModuleParams(m, pool, strings, overrides, node.params, issues);
    out.nodes.push_back(node);
    for (const ParamIssue& issue : issues) {
      const HParam& p = m.params[issue.param.v];
      if (!via || issue.kind != ParamIssue::OutOfRange) continue;  // defaults were already checked by sema
      DiagSpan where = tokenSpan(ast, via->node);
      for (const HOverride& o : via->overrides)
        if (o.param == p.name) where = tokenSpan(ast, o.node);
      auto b = diags.report(DiagId::ConstOutOfRange, where);
      b.arg(formatConst(out.nodes[self].params[issue.param.v], strings))
          .arg(str(p.name))
          .arg(formatRanges(p, strings))
          .label("this instance gives the parameter an illegal value")
          .secondary(tokenSpan(ast, p.rangeNode.valid() ? p.rangeNode : p.node), "range declared here");
      trace(b, self);
    }

    path.push_back(m.name);
    for (const HInstance& inst : m.instances) {
      DiagSpan where = DiagSpan::token(ast.mainToken(inst.node));
      const HModule* child = host.findModule(inst.module);
      if (!child) {
        auto b = diags.report(DiagId::ElabUnknownModule, where);
        b.arg(str(inst.module)).label("no module with this name");
        std::string guess = closestModule(inst.module);
        if (!guess.empty()) b.help("a similar name exists: `" + guess + "`");
        trace(b, self);
        continue;
      }
      if (std::ranges::contains(path, child->name) || depth + 1 >= kMaxHierarchyDepth) {
        auto b = diags.report(DiagId::ElabRecursiveInstance, where);
        b.arg(str(child->name)).label("this instance makes the hierarchy infinite");
        trace(b, self);
        continue;
      }
      if (inst.connections.size() != child->portCount()) {
        auto b = diags.report(DiagId::ElabPortCount, tokenSpan(ast, inst.node));
        b.arg(str(inst.name))
            .arg(static_cast<long long>(inst.connections.size()))
            .arg(str(child->name))
            .arg(static_cast<long long>(child->portCount()))
            .label("wrong number of connections")
            .secondary(tokenSpan(ast, child->node), "module declared here");
        trace(b, self);
      }
      // Override values are constant expressions of the *parent*, evaluated in its environment.
      std::vector<ParamOverride> childOverrides;
      for (const HOverride& o : inst.overrides) {
        bool known = false;
        for (const HParam& p : child->params) known = known || p.name == o.param;
        if (!known) {
          auto b = diags.report(DiagId::ElabUnknownParam, DiagSpan::token(ast.mainToken(o.node)));
          b.arg(str(child->name)).arg(str(o.param)).label("not a parameter of the instantiated module");
          std::string names;
          for (const HParam& p : child->params) names += (names.empty() ? "`" : ", `") + str(p.name) + "`";
          b.help(names.empty() ? "module `" + str(child->name) + "` has no parameters"
                               : "its parameters are: " + names);
          trace(b, self);
          continue;
        }
        auto v = evalConst(m, o.value, out.nodes[self].params, pool, strings);
        if (v) {
          childOverrides.push_back(ParamOverride{o.param, *v});
        } else if (v.error().kind == ConstEvalError::DivByZero) {
          auto b = diags.report(DiagId::ConstDivByZero, tokenSpan(ast, m.nodeOf(v.error().where)));
          b.label("the divisor evaluates to 0 for this instance");
          trace(b, self);
        }
      }
      instantiate(*child, inst.name, self, depth + 1, childOverrides, &inst);
    }
    path.pop_back();
  }
};

}  // namespace

void elaborate(const ElabHost& host, const Ast& ast, StringInterner& strings, InternPool& pool,
               const ElabOptions& options, DiagSink& diags, Elaboration& out) {
  out.nodes.clear();
  std::vector<const HModule*> all;
  host.allModules(all);
  Elaborator e{host, ast, strings, pool, diags, out, {}};
  std::vector<const HModule*> tops;
  if (options.top.valid()) {
    if (const HModule* m = host.findModule(options.top))
      tops.push_back(m);
    else
      diags.report(DiagId::ElabUnknownModule).arg(std::string(strings.str(options.top))).note("requested with --top");
  } else {
    // A top is a module no *other* module instantiates. One pass over all instances
    // marks the instantiated names in a table indexed by Symbol.
    std::vector<uint8_t> instantiated(strings.size(), 0);
    for (const HModule* other : all)
      for (const HInstance& inst : other->instances)
        if (inst.module != other->name && inst.module.v < instantiated.size()) instantiated[inst.module.v] = 1;
    for (const HModule* m : all)
      if (m->name.v >= instantiated.size() || !instantiated[m->name.v]) tops.push_back(m);
    if (tops.empty()) tops = all;  // every module is inside a cycle: elaborate each to report it
  }
  if (tops.empty() && !options.top.valid()) {
    diags.report(DiagId::ElabNoTop).help("declare a module, or pass `--stop-after=sema` to check a header on its own");
    return;
  }
  for (const HModule* m : tops) e.instantiate(*m, m->name, kNone32, 0, {}, nullptr);
}

void dumpElaboration(const Elaboration& e, const ElabHost& host, const StringInterner& strings, std::string& out) {
  for (const InstanceNode& n : e.nodes) {
    out.append(size_t(n.depth) * 2, ' ');
    out += std::string(strings.str(n.name));
    if (n.parent != kNone32) out += ": " + std::string(strings.str(n.moduleName));
    const HModule* m = host.findModule(n.moduleName);
    if (m && !n.params.empty()) {
      out += " (";
      for (size_t i = 0; i < n.params.size() && i < m->params.size(); ++i)
        out += (i ? ", " : "") + std::string(strings.str(m->params[i].name)) + "=" + formatConst(n.params[i], strings);
      out += ")";
    }
    out += "\n";
  }
}

}  // namespace vams
