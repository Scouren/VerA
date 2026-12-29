// The analog VPI host (analog_host_impl.h): attributes, connections, constants.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

std::vector<AnalogHost::Override> AnalogHost::overridesOf(uint32_t inst) {
  std::vector<Override> r;
  const uint32_t item = instanceItem(inst);
  const uint32_t list = item ? ast().lhs(NodeId(item)) : 0;
  if (list && kindOf(list) == NodeKind::ParamAssigns)
    for (uint32_t a : ast().list(NodeId(list))) r.push_back({a, static_cast<uint32_t>(r.size())});
  return r;
}

const std::vector<uint32_t>* AnalogHost::attrsAt(uint32_t node) {
  if (!attrsBuilt_) {
    attrsBuilt_ = true;
    auto add = [&](uint32_t t, const std::vector<uint32_t>& specs) {
      if (specs.size() > attrsOwn_[t].size()) attrsOwn_[t] = specs;
      NodeKind k = kindOf(t);
      if (k == NodeKind::VarDecl || k == NodeKind::PortDecl || k == NodeKind::NetDecl || k == NodeKind::Instance ||
          k == NodeKind::InstanceBodies)
        ast().forEachChild(NodeId(t), [&](NodeId ch) {
          if (specs.size() > attrsShared_[ch.v].size()) attrsShared_[ch.v] = specs;
        });
    };
    for (uint32_t n = 1; n < ast().size(); ++n) {
      if (kindOf(n) != NodeKind::Attributed) continue;
      std::vector<uint32_t> specs;
      uint32_t t = n;
      while (kindOf(t) == NodeKind::Attributed) {
        for (uint32_t sp : ast().list(NodeId(ast().lhs(NodeId(t)))))
          if (kindOf(sp) == NodeKind::AttrSpec) specs.push_back(sp);
        t = ast().rhs(NodeId(t));
      }
      add(t, specs);
    }
    for (auto [node, attrs] : ast().sideAttributes) {
      std::vector<uint32_t> specs;
      for (uint32_t sp : ast().list(NodeId(attrs)))
        if (kindOf(sp) == NodeKind::AttrSpec) specs.push_back(sp);
      add(node, specs);
    }
  }
  if (auto it = attrsOwn_.find(node); it != attrsOwn_.end()) return &it->second;
  if (auto it = attrsShared_.find(node); it != attrsShared_.end()) return &it->second;
  return nullptr;
}

std::vector<AnalogHost::AttrSite> AnalogHost::attrSites(Obj* o) {
  std::vector<AttrSite> r;
  if (o->type == vpiModule) {
    uint32_t inst = static_cast<uint32_t>(o->a);
    r.push_back({moduleNode(inst), inst, true});
    uint32_t up = insts_[inst].parent;
    if (up != UINT32_MAX) {  // the instantiation in the parent's module
      std::string name = insts_[inst].path.substr(insts_[inst].path.rfind('.') + 1);
      for (uint32_t u : itemsOf(up)) {
        if (kindOf(u) != NodeKind::Instance) continue;
        bool mine = false;
        auto check = [&](uint32_t b) {
          mine = mine || (kindOf(b) == NodeKind::InstanceBody && tok(ast().mainToken(NodeId(b))) == name);
        };
        uint32_t bodies = ast().rhs(NodeId(u));
        if (bodies && kindOf(bodies) == NodeKind::InstanceBodies)
          for (uint32_t b : ast().list(NodeId(bodies))) check(b);
        else if (bodies)
          check(bodies);
        if (mine) r.push_back({u, up, false});
      }
    }
  } else if (o->type == vpiPort && o->c == kPort) {
    uint32_t inst = static_cast<uint32_t>(o->a);
    std::vector<uint32_t> names = portNames(inst);
    if (o->b < names.size()) {
      std::string_view name = tok(ast().mainToken(NodeId(names[o->b])));
      r.push_back({names[o->b], inst, false});
      if (uint32_t d = declOf(inst, name, NodeKind::PortDecl)) r.push_back({d, inst, false});
    }
  } else if (o->c == kVar) {
    uint32_t inst = static_cast<uint32_t>(o->b);
    if (uint32_t d = declOf(inst, varName(static_cast<uint32_t>(o->a)), NodeKind::VarDecl))
      r.push_back({d, inst, false});
  } else if (isSyn(o) && o->type != vpiDiscipline) {
    r.push_back({static_cast<uint32_t>(o->a), static_cast<uint32_t>(o->b), false});
  }
  return r;
}

// What the instantiation connects to port k: the expression (0: none), and whether by name.
uint32_t AnalogHost::connection(uint32_t inst, uint32_t k, bool& byName) {
  uint32_t body = 0;
  byName = false;
  if (!instanceItem(inst, &body)) return 0;
  std::vector<uint32_t> names = portNames(inst);
  const std::string_view portName = k < names.size() ? tok(ast().mainToken(NodeId(names[k]))) : std::string_view();
  uint32_t pos = 0, expr = 0;
  for (uint32_t conn : ast().list(NodeId(body))) {
    const uint32_t cu = unwrapNode(conn);
    if (kindOf(cu) == NodeKind::Range) continue;
    if (kindOf(cu) == NodeKind::PortConn) {
      byName = true;
      if (tok(ast().mainToken(NodeId(cu))) == portName) expr = ast().lhs(NodeId(cu));
    } else if (pos == k) {
      expr = cu;
    }
    ++pos;
  }
  return unwrapNode(expr);
}

// A net the instance's module names, as an object of an expression.
Obj* AnalogHost::netExpr(uint32_t n, uint32_t inst) {
  std::string name;
  uint32_t local = 0;
  int32_t bit = -1;
  if (n && (kindOf(n) == NodeKind::Ident || kindOf(n) == NodeKind::Index) && nameOf(n, inst, name) &&
      visibleLocal(inst, name, local, bit))
    return netObj(vpiNet, local, bit);
  return exprObj(n, inst);
}

// A constant of the instance: numbers, its parameters, arithmetic, $clog2/$rtoi/$itor.
bool AnalogHost::constOf(uint32_t n, uint32_t inst, double& v, bool& integer) {
  n = unwrapNode(n);
  switch (kindOf(n)) {
    case NodeKind::IntLit: integer = true; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
    case NodeKind::RealLit: integer = false; return parseTbNumber(std::string(tok(ast().mainToken(NodeId(n)))), v);
    case NodeKind::Ident: {
      const std::string name(tok(ast().mainToken(NodeId(n))));
      for (uint32_t u = inst;; u = insts_[u].parent) {
        const std::string flat = insts_[u].prefix + name;
        for (const HParam& p : c_.hir.modules[top_].params)
          if (c_.strings.str(p.name) == flat && p.value.isNumeric()) {
            integer = p.value.type == Type::Integer;
            v = integer ? static_cast<double>(p.value.i) : p.value.r;
            return true;
          }
        if (insts_[u].genvar == name) return integer = true, v = static_cast<double>(insts_[u].genvarValue), true;
        if (isModule(u)) return false;
      }
    }
    case NodeKind::Unary: {
      if (!constOf(ast().lhs(NodeId(n)), inst, v, integer)) return false;
      std::string_view op = tok(ast().mainToken(NodeId(n)));
      if (op == "-")
        v = -v;
      else if (op == "!")
        v = v == 0, integer = true;
      return true;
    }
    case NodeKind::Binary: {
      double a = 0, b = 0;
      bool ia = false, ib = false;
      if (!constOf(ast().lhs(NodeId(n)), inst, a, ia) || !constOf(ast().rhs(NodeId(n)), inst, b, ib)) return false;
      std::string_view op = tok(ast().mainToken(NodeId(n)));
      integer = ia && ib;
      if (op == "+")
        v = a + b;
      else if (op == "-")
        v = a - b;
      else if (op == "*")
        v = a * b;
      else if (op == "/")
        v = integer ? (b == 0 ? 0 : std::trunc(a / b)) : a / b;
      else if (op == "**")
        v = std::pow(a, b);
      else
        return false;
      return true;
    }
    case NodeKind::Call: {
      std::string_view f = tok(ast().mainToken(NodeId(n)));
      auto args = ast().list(NodeId(n));
      if (args.size() != 1) return false;
      double a = 0;
      bool ia = false;
      if (!constOf(args[0], inst, a, ia)) return false;
      if (f == "$clog2")
        v = a <= 1 ? 0 : std::ceil(std::log2(a)), integer = true;
      else if (f == "$rtoi")
        v = std::trunc(a), integer = true;
      else if (f == "$itor")
        v = a, integer = false;
      else
        return false;
      return true;
    }
    default: return false;
  }
}

bool AnalogHost::attrIterate(Obj* owner, std::vector<Obj*>& out) {
  if (owner->type == vpiAttribute)
    return fail("VPI-REL", "vpi_iterate: an attribute has no relationship 105 (vpiAttribute)");
  std::vector<std::pair<std::string, Obj*>> found;
  for (const AttrSite& site : attrSites(owner)) {
    const std::vector<uint32_t>* specs = attrsAt(site.node);
    if (!specs) continue;
    for (uint32_t sp : *specs) {
      std::string name(tok(ast().mainToken(NodeId(sp))));
      Obj* a = Vpi::get().make(vpiAttribute, sp, (uint64_t(site.inst) << 1) | (site.definition ? 1 : 0),
                               reinterpret_cast<uint64_t>(owner));
      auto it = std::find_if(found.begin(), found.end(), [&](auto& f) { return f.first == name; });
      if (it != found.end())
        it->second = a;
      else
        found.emplace_back(name, a);
    }
  }
  for (auto& [name, a] : found) out.push_back(a);
  return true;
}

void AnalogHost::attrValue(Obj* o, p_vpi_value v) {
  uint32_t value = ast().lhs(NodeId(static_cast<uint32_t>(o->a)));
  double d = 1;
  bool integer = true;
  if (value && !constOf(value, static_cast<uint32_t>(o->b >> 1), d, integer)) {
    fail("VPI-VALUE", "vpi_get_value: the attribute's value is not a constant this run can read");
    return;
  }
  switch (v->format) {
    case vpiObjTypeVal:
      v->format = integer ? vpiIntVal : vpiRealVal;
      if (integer)
        v->value.integer = static_cast<PLI_INT32>(d);
      else
        v->value.real = d;
      return;
    case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(std::llround(d)); return;
    case vpiRealVal: v->value.real = d; return;
    default: fail("VPI-FORMAT", "vpi_get_value: an attribute of an analog module reads as vpiIntVal or vpiRealVal");
  }
}

}  // namespace vams::vpi
