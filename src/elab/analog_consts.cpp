// What Verilog-AMS adds to the constants of a hierarchy, for generate constructs, ranges and parameter
// values: an element of an array parameter (LRM 3.4.4), $param_given and $port_connected (LRM 9.19), the system
// parameters of the instance (LRM 6.3.6), the first draw of a random function (LRM 9.13), and what is known only to
// the simulator ($simparam, LRM 9.15).
#include <cmath>

#include "vams/elab/elaborator.h"
#include "vams/sim/dist.h"

namespace vams::elab {

std::span<const uint32_t> Elaborator::paramDimensions(uint32_t param) const {
  const uint32_t spec = ast.rhs(NodeId(params[param].node));
  if (spec == 0 || kind(spec) != NodeKind::ParamSpec) return {};
  const std::span<const uint32_t> parts = ast.list(NodeId(spec));
  size_t dims = 0;
  while (dims < parts.size() && kind(parts[dims]) == NodeKind::Range) ++dims;
  return parts.first(dims);
}

// `p[i]`: the element of the pattern that gives p its value, which another array parameter may have (`.p(q)`).
uint32_t Elaborator::bindParamElement(uint32_t scope, uint32_t param, std::span<const PathComp> selects,
                                      uint32_t node) {
  const std::string name(symText(params[param].name));
  const auto refuse = [&](const std::string& why) {
    err(DiagId::DigBadSelect, node).arg(name).arg(why);
    return errorExpr(node);
  };
  const std::vector<uint32_t> dims(paramDimensions(param).begin(), paramDimensions(param).end());
  if (selects.size() != dims.size())
    return refuse("the array parameter has " + std::to_string(dims.size()) +
                  " dimension(s); every one needs an index (LRM 3.4.4)");
  uint32_t value = unwrap(params[param].valueNode), valueScope = params[param].valueScope;
  for (size_t i = 0; i < dims.size(); ++i) {
    Dim range;
    int64_t index = 0;
    if (!evalRange(params[param].scope, dims[i], range) ||
        !constInt(scope, selects[i].node, index, "the index of an array parameter"))
      return errorExpr(node);
    if (range.offset(index) < 0)
      return refuse("the index " + std::to_string(index) + " is outside its range (LRM 3.4.4)");
    const size_t at = range.size() - 1 - static_cast<size_t>(range.offset(index));  // from the left bound
    while (value != 0 && i == 0 && (kind(value) == NodeKind::Ident || kind(value) == NodeKind::Member)) {
      std::vector<PathComp> path;
      flattenPath(value, path);
      size_t used = 0;
      const Entity source = resolvePath(valueScope, path, used, nullptr);
      if (source.kind != Entity::Param || used != path.size() || source.id >= param)
        return refuse("its value is no assignment pattern (LRM 3.4.4)");
      param = source.id;
      value = unwrap(params[param].valueNode);
      valueScope = params[param].valueScope;
    }
    const bool repeated = value != 0 && kind(value) == NodeKind::PatternRepeat;
    if (repeated) value = ast.rhs(NodeId(value));
    const std::span<const uint32_t> elements =
        value != 0 && kind(value) == NodeKind::AssignPattern ? ast.list(NodeId(value)) : std::span<const uint32_t>();
    if (elements.empty() || (!repeated && at >= elements.size()))
      return refuse("its value has no such element (LRM 3.4.4)");
    value = unwrap(elements[at % elements.size()]);
  }
  Value v;
  bool isSigned = false;
  if (!constValue(valueScope, value, v, false, &isSigned)) return errorExpr(node);
  const Param& p = params[param];
  if (p.isReal) return addRealConst(v.isReal ? v.r : lv::toReal(v.v, isSigned), node);
  if (p.stringType) return addConst(v.v, false, node, EF_String);
  const uint32_t width = p.range.size();
  return addConst(v.isReal ? lv::fromReal(v.r, width) : lv::resize(v.v, width, isSigned), p.isSigned, node);
}

// 1 if the parameter was overridden, or the port connected, when the module was instantiated.
uint32_t Elaborator::bindHierarchyDetection(uint32_t scope, uint32_t node, std::string_view name) {
  const std::span<const uint32_t> args = ast.list(NodeId(node));
  const uint32_t arg = args.size() == 1 ? unwrap(args[0]) : 0;
  const bool wantsParam = name == "$param_given";
  const Entity e = arg != 0 && kind(arg) == NodeKind::Ident
                       ? design.lookupLexical(scope, tokSym(ast.mainToken(NodeId(arg))))
                       : Entity{};
  const uint32_t module = scopes[scope].module;
  bool yes = false;
  if (wantsParam && e.kind == Entity::Param) {
    const Param& p = params[e.id];
    const bool ofTop = scopes[p.scope].parent == 0;
    yes = p.source != Param::Default || (ofTop && elabOptions.givenAtTop != nullptr &&
                                         elabOptions.givenAtTop->contains(std::string(symText(p.name))));
  } else if (!wantsParam && e.kind == Entity::Object && objects[e.id].isPort) {
    yes = portConnected(module, objects[e.id].name);
  } else {
    err(DiagId::DigBadCall, node)
        .arg(name)
        .arg(wantsParam ? "its argument is the name of a parameter (LRM 9.19)"
                        : "its argument is the name of a port (LRM 9.19)");
    return errorExpr(node);
  }
  return addConst(LogicVec::fromInt(32, yes), true, node);
}

// Whether the instance statement connects the port; asked while the module is elaborated, before bindPorts().
bool Elaborator::portConnected(uint32_t module, Symbol port) {
  if (scopes[module].instNode == 0) return false;
  size_t position = 0;
  const std::vector<PortInfo>& ports = modulePorts[module];
  for (uint32_t c : ast.list(NodeId(scopes[module].instNode))) {
    if (kind(c) == NodeKind::Range) continue;
    const bool named = kind(c) == NodeKind::PortConn;
    const uint32_t actual = named ? ast.lhs(NodeId(c)) : c;
    const Symbol of = named                     ? tokSym(ast.mainToken(NodeId(c)))
                      : position < ports.size() ? ports[position].name
                                                : Symbol();
    ++position;
    if (of == port) return actual != 0 && kind(unwrap(actual)) != NodeKind::EmptyArg;
  }
  return false;
}

static bool isSimparam(std::string_view name) {
  return name == "$simparam" || name == "$simparam$str";
}

// What an expression has that may come from the simulator: its nodes are asked once, not at every instance.
uint8_t Elaborator::simulatorParts(uint32_t node) {
  if (partsOf_.size() <= node) partsOf_.resize(std::max<size_t>(ast.size(), node + size_t(1)));
  if (partsOf_[node]) return partsOf_[node];
  uint8_t parts = kLooked;
  const NodeKind k = kind(node);
  if (k == NodeKind::Call && isSimparam(tokText(ast.mainToken(NodeId(node))))) parts |= kSimparam;
  if (k == NodeKind::Ident || k == NodeKind::Member)
    parts |= kNames;
  else
    ast.forEachChild(NodeId(node), [&](NodeId child) { parts |= simulatorParts(child.v); });
  return partsOf_[node] = parts;
}

// The value of such a parameter is no error: the flat module has its expression, and the run its value. An error is
// only what the hierarchy itself cannot do without: a range, a generate condition (bindName).
bool Elaborator::asksSimulator(uint32_t scope, uint32_t node) {
  if (!elabOptions.analogMath || node == 0) return false;
  const uint8_t parts = simulatorParts(node);
  if (parts & kSimparam) return true;
  if (!(parts & kNames) || !anyFromSimulator) return false;
  if (kind(node) == NodeKind::Ident || kind(node) == NodeKind::Member) {
    std::vector<PathComp> path;
    flattenPath(node, path);
    size_t used = 0;
    const Entity e = resolvePath(scope, path, used, nullptr);
    return e.kind == Entity::Param && params[e.id].fromSimulator;
  }
  bool asks = false;
  ast.forEachChild(NodeId(node), [&](NodeId child) { asks = asks || asksSimulator(scope, child.v); });
  return asks;
}

// A system parameter of the instance ($mfactor, $angle, ...; LRM 6.3.6, 9.18): Table 9-29's composition down to this
// scope, as the elaborator knows it (the flattener writes the final expression).
double Elaborator::systemParamValue(uint32_t scope, int which) {
  std::vector<uint32_t> path;
  for (uint32_t s = scope; s != kNone32 && s < scopes.size(); s = scopes[s].parent)
    if (sysAssigns.count(s)) path.push_back(s);
  const bool factor = which == 0 || which >= 4, angle = which == 3;
  double v = factor ? 1.0 : 0.0;
  for (size_t k = path.size(); k-- > 0;)
    for (const SysAssign& as : sysAssigns[path[k]]) {
      Value x;
      if (as.which != which || !constValue(as.scope, as.value, x, true)) continue;
      double d = x.isReal ? x.r : lv::toReal(x.v, true);
      v = factor ? v * d : angle ? std::fmod(v + d, 360.0) : v + d;
    }
  return v;
}

// $arandom and $rdist_* of constant arguments in a constant (a paramset statement, a parameter value; LRM 9.13): the
// first draw of the call's own seed. The type string ("global", "instance") selects no other stream for one trial.
// kNone32: not such a call.
uint32_t Elaborator::constantDraw(uint32_t scope, uint32_t node, std::string_view name, bool constant) {
  if (!constant) {  // each evaluation is another draw
    err(DiagId::DigUnsupported, node).arg("`" + std::string(name) + "` in the digital context (LRM 9.13)");
    return errorExpr(node);
  }
  std::span<const uint32_t> args = ast.list(NodeId(node));
  auto refuse = [&](uint32_t at, const char* argument, const char* why) {
    err(DiagId::SemaOperatorArgValue, at).arg(name).arg(argument).arg(why);
    return errorExpr(node);
  };
  std::vector<double> a;
  for (size_t k = 0; k < args.size(); ++k) {
    uint32_t arg = unwrap(args[k]);
    if (kind(arg) == NodeKind::StringLit) {
      if (k + 1 != args.size()) return kNone32;
      std::string_view type = tokText(ast.mainToken(NodeId(arg)));
      if (type != "\"global\"" && type != "\"instance\"")
        return refuse(arg, "type_string", "shall be \"global\" or \"instance\" (LRM 9.13.2)");
      continue;
    }
    Value v;
    if (!constValue(scope, arg, v, true)) return kNone32;
    a.push_back(v.isReal ? v.r : lv::toReal(v.v, true));
  }
  if (a.empty()) return kNone32;
  int32_t seed = static_cast<int32_t>(static_cast<int64_t>(a[0]));
  if (name == "$arandom")
    return a.size() == 1 ? addConst(LogicVec::fromInt(32, dist::random(seed)), true, node) : kNone32;
  const bool erlang = name == "$rdist_erlang", exponential = name == "$rdist_exponential",
             poisson = name == "$rdist_poisson", chiSquare = name == "$rdist_chi_square", t = name == "$rdist_t";
  if ((chiSquare || t || erlang) && a.size() >= 2 && (a[1] != std::floor(a[1]) || a[1] < 1 || a[1] > 2147483647.0))
    return refuse(unwrap(args[1]), erlang ? "k" : "degree_of_freedom",
                  "shall be an integer: a fractional or out-of-range count (LRM 9.13.2)");
  if ((exponential || poisson || erlang) && a.back() <= 0)
    return refuse(unwrap(args[a.size() - 1]), "mean", "shall be greater than 0 (LRM 9.13.2)");
  std::optional<double> r;
  if (a.size() == 2) {
    if (exponential) r = dist::exponentialR(seed, a[1]);
    if (poisson) r = dist::poissonR(seed, a[1]);
    if (chiSquare) r = dist::chiSquareR(seed, static_cast<int32_t>(a[1]));
    if (t) r = dist::tR(seed, static_cast<int32_t>(a[1]));
  } else if (a.size() == 3) {
    if (name == "$rdist_uniform") r = dist::uniformR(seed, a[1], a[2]);
    if (name == "$rdist_normal") r = dist::normalR(seed, a[1], a[2]);
    if (erlang) r = dist::erlangR(seed, static_cast<int32_t>(a[1]), a[2]);
  }
  return r ? addRealConst(*r, node) : kNone32;
}

}  // namespace vams::elab
