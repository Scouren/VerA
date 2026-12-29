// The analog VPI host (analog_host_impl.h): variables, parameters, values.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

// `x`, or an element of an array, `x[1]` or `x[1][2]`.
Obj* AnalogHost::varByName(uint32_t inst, const std::string& rest) {
  const HModule& m = c_.hir.modules[top_];
  const size_t at = rest.back() == ']' ? rest.find('[') : std::string::npos;
  const std::string name = rest.substr(0, at);
  for (uint32_t i = 0; i < m.vars.size(); ++i) {
    if (m.vars[i].function != kNone32 || varInst(i) != inst || varName(i) != name) continue;
    if (at == std::string::npos) return varObj(inst, i);
    std::vector<int32_t> index;
    for (size_t p = at; p < rest.size() && rest[p] == '['; p = rest.find(']', p) + 1)
      index.push_back(static_cast<int32_t>(std::strtol(rest.c_str() + p + 1, nullptr, 10)));
    return varElement(varObj(inst, i), index);
  }
  return nullptr;
}

// Which instance's module declares a variable or parameter of the flat module: the one
// with the longest prefix whose module has the name.
uint32_t AnalogHost::ownerOf(std::string_view flat) const {
  uint32_t best = 0;
  for (uint32_t i = 0; i < insts_.size(); ++i)
    if (flat.starts_with(insts_[i].prefix) && insts_[i].prefix.size() > insts_[best].prefix.size()) best = i;
  return best;
}

std::string AnalogHost::varName(uint32_t i) const {
  const std::string_view flat = c_.strings.str(c_.hir.modules[top_].vars[i].name);
  if (auto b = blockVars_.find(i); b != blockVars_.end())
    return std::string(tokenText(c_.tokens, c_.sm, c_.ast.mainToken(c_.hir.modules[top_].vars[i].node)));
  return localName(ownerOf(flat), flat);
}

void AnalogHost::findBlockVars() {
  std::map<std::pair<uint32_t, uint32_t>, uint32_t>
      declared;  // (module or generate block, place of the declared name) -> named block
  for (uint32_t b = 0; b < insts_.size(); ++b) {
    if (!isBlock(b)) continue;
    uint32_t outer = b;
    while (isBlock(outer)) outer = insts_[outer].parent;
    for (uint32_t item : itemsOf(b))
      if (kindOf(item) == NodeKind::VarDecl)
        for (uint32_t id : ast().list(NodeId(item)))
          if (kindOf(id) == NodeKind::Ident || kindOf(id) == NodeKind::Declarator)
            declared[{outer, c_.sm.spelling(toks().loc(ast().mainToken(NodeId(id)))).raw}] = b;
  }
  const HModule& m = c_.hir.modules[top_];
  for (uint32_t i = 0; i < m.vars.size() && !declared.empty(); ++i) {
    if (m.vars[i].function != kNone32 || !m.vars[i].node.valid()) continue;
    auto b = declared.find(
        {instanceOf(m.vars[i].node), c_.sm.spelling(c_.tokens.loc(c_.ast.mainToken(m.vars[i].node))).raw});
    if (b != declared.end()) blockVars_[i] = b->second;
  }
}

std::vector<HDim> AnalogHost::varDims(const HVar& v) {
  if (!v.dims.empty() || !v.isArray) return v.dims;
  HDim d;
  d.left = v.left;
  d.right = v.descending ? v.left - static_cast<int64_t>(v.count) + 1 : v.left + static_cast<int64_t>(v.count) - 1;
  return {d};
}

Obj* AnalogHost::varElement(Obj* var, std::span<const int32_t> index) {
  std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[var->a]);
  if (dims.empty() || index.size() != dims.size())
    return failObj("VPI-INDEX", "a variable with " + std::to_string(dims.size()) + " dimensions is selected with " +
                                    std::to_string(index.size()) + " indices");
  uint64_t cell = 0;
  for (size_t k = 0; k < dims.size(); ++k) {
    const int64_t at = dims[k].cell(index[k]);
    if (at < 0)
      return failObj("VPI-INDEX", "the index " + std::to_string(index[k]) + " is outside the variable's range");
    cell = cell * dims[k].count() + static_cast<uint64_t>(at);
  }
  return Vpi::get().make(vpiVarSelect, var->a, var->b, kVarSel | cell);
}

std::vector<int64_t> AnalogHost::varIndex(const Obj* sel) const {
  std::vector<HDim> dims = varDims(c_.hir.modules[top_].vars[sel->a]);
  std::vector<int64_t> r(dims.size());
  uint64_t cell = sel->c & ~kHigh;
  for (size_t k = dims.size(); k-- > 0; cell /= dims[k].count()) {
    const int64_t at = static_cast<int64_t>(cell % dims[k].count());
    r[k] = dims[k].descending() ? dims[k].left - at : dims[k].left + at;
  }
  return r;
}

// The cells of a variable: as the last accepted point left them; from acbConvergenceTest
// those of the solution awaiting acceptance.
bool AnalogHost::varCell(Obj* o, const char* routine, uint32_t& cell) {
  const HVar& v = c_.hir.modules[top_].vars[o->a];
  if (o->c == kVar && v.isArray)
    return fail("VPI-VALUE", std::string(routine) + ": an array has no value: take a handle to an element (11.6.10)");
  if (!device_ || top_ >= c_.amir.modules.size())
    return fail("VPI-VALUE", std::string(routine) + ": the variables of this run are not kept");
  const AmirModule& am = c_.amir.modules[top_];
  size_t k = 0;  // the outputs are the variables marked so, in order: two blocks may have one name each
  for (uint32_t i = 0; i < o->a; ++i) k += c_.hir.modules[top_].vars[i].output;
  if (v.output && k < am.outputs.size() && am.outputs[k].name == v.name && am.outputs[k].memory < am.memory.size()) {
    cell = am.memory[am.outputs[k].memory].first + (isVarSel(o) ? static_cast<uint32_t>(o->c & ~kHigh) : 0);
    return true;
  }
  return fail("VPI-VALUE", std::string(routine) + ": the variable is not kept in this run");
}

void AnalogHost::varValue(Obj* o, p_vpi_value v) {
  uint32_t cell = 0;
  if (noSolution_) {
    fail("NOSOLUTION", "vpi_get_value: the host attached no solution (an external host's point, 12.10)");
    return;
  }
  if (!varCell(o, "vpi_get_value", cell)) return;
  AmirMachine& m = device_->machine();
  const double x = inConvergence_ ? m.evaluatedMemory()[cell] : m.acceptedMemory()[cell];
  const Type t = c_.hir.modules[top_].vars[o->a].type;
  if (t == Type::String)
    putText(v, std::string(m.stringValue(x)));
  else
    putNumber(v, x, t == Type::Integer);
}

Obj* AnalogHost::putVar(Obj* o, p_vpi_value v) {
  uint32_t cell = 0;
  if (inConvergence_) return failObj("VPI-VALUE", "vpi_put_value: a solution awaiting acceptance is not changed");
  if (!v || !varCell(o, "vpi_put_value", cell)) return v ? nullptr : failObj("VPI-ARG", "vpi_put_value: no value");
  AmirMachine& m = device_->machine();
  const Type t = c_.hir.modules[top_].vars[o->a].type;
  double x = 0.0;
  if (t == Type::String) {
    if (v->format != vpiStringVal || !v->value.str)
      return failObj("VPI-FORMAT", "vpi_put_value: a string variable takes vpiStringVal");
    x = m.stringHandle(v->value.str);
  } else if (v->format == vpiRealVal) {
    x = t == Type::Integer ? static_cast<double>(static_cast<int32_t>(std::llround(v->value.real))) : v->value.real;
  } else if (v->format == vpiIntVal) {
    x = v->value.integer;
  } else {
    return failObj("VPI-FORMAT", "vpi_put_value: a variable of an analog block takes vpiRealVal or vpiIntVal");
  }
  m.acceptedMemory()[cell] = x;
  return nullptr;
}

// A number in the format asked for (27.14: integers in the string formats too).
void AnalogHost::putNumber(p_vpi_value v, double x, bool integer) {
  if (v->format == vpiObjTypeVal) v->format = integer ? vpiIntVal : vpiRealVal;
  const uint32_t bits =
      static_cast<uint32_t>(static_cast<int32_t>(std::llround(std::clamp(x, -2147483648.0, 2147483647.0))));
  switch (v->format) {
    case vpiRealVal: v->value.real = x; return;
    case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(bits); return;
    case vpiDecStrVal:
      v->value.str = Vpi::get().valueBuf(integer ? std::to_string(static_cast<int32_t>(bits)) : number("%g", x));
      return;
    case vpiBinStrVal:
    case vpiOctStrVal:
    case vpiHexStrVal:
      if (integer) {
        const uint32_t w = v->format == vpiBinStrVal ? 1 : v->format == vpiOctStrVal ? 3 : 4;
        std::string t;
        for (uint32_t at = (32 + w - 1) / w; at-- > 0;)
          t.push_back("0123456789abcdef"[(bits >> (at * w)) & ((1u << w) - 1)]);
        v->value.str = Vpi::get().valueBuf(t);
        return;
      }
      [[fallthrough]];
    default:
      fail("VPI-FORMAT", std::string("vpi_get_value: ") + (integer ? "an integer" : "a real number") +
                             " of an analog block does not read in this format");
  }
}

void AnalogHost::putText(p_vpi_value v, const std::string& text) {
  if (v->format != vpiStringVal && v->format != vpiObjTypeVal) {
    fail("VPI-FORMAT", "vpi_get_value: a string reads as vpiStringVal");
    return;
  }
  v->format = vpiStringVal;
  v->value.str = Vpi::get().valueBuf(text);
}

std::vector<Obj*> AnalogHost::paramsOf(uint32_t inst, bool locals) {
  std::vector<Obj*> r;
  const HModule& m = c_.hir.modules[top_];
  for (uint32_t i = 0; i < m.params.size(); ++i)
    if ((locals || !localParam(inst, i)) && ownerOf(c_.strings.str(m.params[i].name)) == inst)
      r.push_back(Vpi::get().make(vpiParameter, i, inst, kPar));
  return r;
}

Obj* AnalogHost::paramByName(uint32_t inst, const std::string& name) {
  for (Obj* o : paramsOf(inst))
    if (c_.strings.str(c_.hir.modules[top_].params[o->a].name) == insts_[inst].prefix + name) return o;
  return nullptr;
}

// The ParamDecl of a parameter in its module (0: none found). The flat module makes the
// parameters of an instance local ones: what they are is in their own declaration.
uint32_t AnalogHost::paramDecl(uint32_t inst, uint32_t i) {
  const std::string name =
      std::string(c_.strings.str(c_.hir.modules[top_].params[i].name)).substr(insts_[inst].prefix.size());
  uint32_t found = 0;
  std::function<void(NodeId)> walk = [&](NodeId n) {
    if (found) return;
    if (ast().kind(n) == NodeKind::ParamDecl && tok(ast().mainToken(n)) == name)
      found = n.v;
    else if (ast().kind(n) != NodeKind::AnalogBlock && ast().kind(n) != NodeKind::FunctionDecl)
      ast().forEachChild(n, walk);
  };
  walk(NodeId(moduleNode(inst)));
  return found;
}

bool AnalogHost::localParam(uint32_t inst, uint32_t i) {
  const uint32_t decl = paramDecl(inst, i);
  if (!decl) return c_.hir.modules[top_].params[i].local;
  for (uint32_t t = ast().mainToken(NodeId(decl)); t > 0 && toks().kind(t) != TokenKind::Semi; --t) {
    if (toks().kind(t) == TokenKind::KwLocalparam) return true;
    if (toks().kind(t) == TokenKind::KwParameter) return false;
  }
  return false;
}

void AnalogHost::paramValue(Obj* o, p_vpi_value v) {
  const HParam& p = c_.hir.modules[top_].params[o->a];
  if (p.isArray()) {
    fail("VPI-VALUE", "vpi_get_value: an array parameter has no one value");
    return;
  }
  double x = p.value.isNumeric() ? p.value.asReal() : 0.0;
  std::string text = p.value.type == Type::String ? std::string(c_.strings.str(p.value.s)) : std::string();
  if (device_)
    for (const DeviceParam& dp : device_->params())  // what the card set
      if (dp.name == c_.strings.str(p.name) && dp.aliasOf.empty()) x = dp.value, text = dp.text;
  if (p.type == Type::String)
    putText(v, text);
  else
    putNumber(v, x, p.type != Type::Real);
}

}  // namespace vams::vpi
