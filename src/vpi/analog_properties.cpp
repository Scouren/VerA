// The analog VPI host (analog_host_impl.h): vpi_get, vpi_get_str, vpi_get_value.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

std::string number(const char* fmt, double v) {
  char buf[64];
  std::snprintf(buf, sizeof buf, fmt, v);
  return buf;
}

int32_t AnalogHost::get(int32_t prop, Obj* o) {
  if (isSyn(o)) return synGet(prop, o);
  if (o->type == vpiAttribute && prop == vpiDefAttribute) return static_cast<int32_t>(o->b & 1);
  if (o->c == kPort || (o->type == vpiPortBit && (o->c & kHigh) == kPortBit)) return portGet(prop, o);
  if (o->c == kVar || isVarSel(o)) return varGet(prop, o);
  if (o->c == kPar) {
    const HParam& p = c_.hir.modules[top_].params[o->a];
    const uint32_t inst = static_cast<uint32_t>(o->b);
    if (prop == vpiConstType)
      return p.type == Type::Real ? vpiRealConst : p.type == Type::String ? vpiStringConst : vpiDecConst;
    if (prop == vpiLocalParam) return localParam(inst, static_cast<uint32_t>(o->a));
    if (prop == vpiLineNo) return nodeLine(paramDecl(inst, static_cast<uint32_t>(o->a)));
    if (prop == vpiSize)
      return p.type == Type::Real     ? 64
             : p.type == Type::String ? static_cast<int32_t>(8 * c_.strings.str(p.value.s).size())
                                      : 32;
    if (prop == vpiSigned) return p.type != Type::String;
  }
  if (isConst(o)) {
    if (prop == vpiConstType) return vpiDecConst;
    if (prop == vpiSize) return 32;
  }
  if (isSystfObj(o)) return systfGet(prop, o);
  if ((isScope(o) || o->type == vpiGenScopeArray) && o->type != vpiModule) {
    const Inst& in = insts_[o->a];
    if (prop == vpiLineNo) return nodeLine(in.node);
    if (prop == vpiProtected) return 0;
    if (o->type == vpiGenScope && prop == vpiArray) return !in.genvar.empty();
    if (o->type == vpiGenScope && prop == vpiImplicitDecl) return in.unnamed;
    if (o->type == vpiGenScopeArray && prop == vpiSize)
      return static_cast<int32_t>(loopBlocks(static_cast<uint32_t>(o->a)).size());
  }
  if (o->type == vpiModule && prop == vpiTopModule) return insts_[o->a].parent == UINT32_MAX;
  if (o->type == vpiModule && prop == vpiLineNo) return static_cast<int32_t>(insts_[o->a].line);
  if (o->type == vpiModule) {
    const uint32_t inst = static_cast<uint32_t>(o->a), node = moduleNode(inst),
                   at = node ? ast().firstToken(NodeId(node)) : 0;
    switch (prop) {
      case vpiDefLineNo: return nodeLine(node);
      case vpiProtected: return 0;
      case vpiTimeUnit:
      case vpiTimePrecision: return timescaleAt(at, prop == vpiTimePrecision);
      case vpiDefNetType: return toks().defaultNettype(at) == TokenKind::KwWire ? vpiWire : vpiUndefined;
      case vpiDefDelayMode: return vpiDelayModeNone;
      case vpiCellInstance: {
        bool cell = false;
        for (const TokenStream::Mark& mk : toks().marks) {
          if (mk.token > at) break;
          if (mk.kind == TokenStream::Mark::Celldefine) cell = true;
          if (mk.kind == TokenStream::Mark::EndCelldefine || mk.kind == TokenStream::Mark::Resetall) cell = false;
        }
        return cell;
      }
      case vpiUnconnDrive: {
        int32_t drive = vpiHighZ;
        for (const TokenStream::Mark& mk : toks().marks) {
          if (mk.token > at) break;
          if (mk.kind == TokenStream::Mark::UnconnectedDrive)
            drive = static_cast<TokenKind>(mk.a) == TokenKind::KwPull0 ? vpiPull0 : vpiPull1;
          if (mk.kind == TokenStream::Mark::NoUnconnectedDrive || mk.kind == TokenStream::Mark::Resetall)
            drive = vpiHighZ;
        }
        return drive;
      }
      default: break;
    }
  }
  if (o->type == vpiNet || o->type == vpiNode) {
    const NetRef n = netRef(o);
    switch (prop) {
      case vpiSize: return whole(n) ? static_cast<int32_t>(locals_[n.local].bits.size()) : 1;
      case vpiScalar: return !whole(n);
      case vpiVector: return whole(n);
      case vpiImplicitDecl: return n.local != kNone32 && locals_[n.local].implicit;
      case vpiLineNo:
        return n.local == kNone32 || locals_[n.local].implicit
                   ? 0
                   : static_cast<int32_t>(locals_[n.local].line);  // 11.6.8 NOTE 5
      case vpiDomain:
        if (o->type == vpiNet) return vpiContinuous;
        break;
      default: break;
    }
  }
  if (o->type == vpiBranch || o->type == vpiQuantity) {
    const BranchGroup* g = groupOf(o);
    const uint32_t i = static_cast<uint32_t>(o->a - 1);
    auto contributed = [&](bool target) {
      for (uint32_t k : g ? g->members : std::vector<uint32_t>{i})
        for (const Site& at : contribsOf(k, o->b))
          if (!target || indirect(at.node)) return true;
      return false;
    };
    switch (prop) {
      case vpiSize: return g ? static_cast<int32_t>(g->members.size()) : 1;
      case vpiScalar: return !g;
      case vpiVector: return g != nullptr;
      case vpiLineNo:
        if (o->type == vpiBranch) return nodeLine(branchNode(i));
        break;
      case vpiImplicitDecl:  // 5.4.2: a quantity of a branch no declaration names
        if (o->type == vpiQuantity) return branches_[i].name.empty();
        break;
      case vpiSource:
      case vpiEquationTarget:
        if (o->type == vpiQuantity) return contributed(prop == vpiEquationTarget);
        break;
      default: break;
    }
  }
  fail("VPI-PROP", "vpi_get: no property " + std::to_string(prop) + " of a " + typeName(o->type) + " in an analog run");
  return vpiUndefined;
}

bool AnalogHost::getStr(int32_t prop, Obj* o, std::string& out) {
  if (isSyn(o)) return synGetStr(prop, o, out);
  if (o->type == vpiAttribute && prop == vpiName)
    return out = std::string(tok(ast().mainToken(NodeId(static_cast<uint32_t>(o->a))))), true;
  if (prop == vpiFile)
    if (uint32_t n = placeOf(o)) return out = nodeFile(n), true;
  if (o->c == kPort && (prop == vpiName || prop == vpiFullName)) {
    std::vector<uint32_t> names = portNames(static_cast<uint32_t>(o->a));
    std::string name = o->b < names.size() ? std::string(tok(ast().mainToken(NodeId(names[o->b])))) : "";
    out = prop == vpiName ? name : insts_[o->a].path + "." + name;
    return true;
  }
  if (o->type == vpiPortBit) return fail("VPI-PROP", "vpi_get_str: a port bit has no name (11.6.4 NOTE 4)");
  if ((o->c == kVar || isVarSel(o)) && (prop == vpiName || prop == vpiFullName)) {
    std::string name = varName(static_cast<uint32_t>(o->a));
    if (isVarSel(o))
      for (int64_t k : varIndex(o)) name += "[" + std::to_string(k) + "]";
    out = prop == vpiName ? name : insts_[o->b].path + "." + name;
    return true;
  }
  if (o->c == kPar && (prop == vpiName || prop == vpiFullName)) {
    std::string name = localName(static_cast<uint32_t>(o->b), c_.strings.str(c_.hir.modules[top_].params[o->a].name));
    out = prop == vpiName ? name : insts_[o->b].path + "." + name;
    return true;
  }
  if (isConst(o) && prop == vpiDecompile) return out = std::to_string(static_cast<int64_t>(o->a)), true;
  if (isSystfObj(o)) return systfGetStr(prop, o, out);
  std::string name, full;
  switch (o->type) {
    case vpiModule: {
      const Inst& in = insts_[o->a];
      if (prop == vpiDefName) return out = in.module, true;
      if (prop == vpiFile) return out = in.file, true;
      if (prop == vpiDefFile) return out = nodeFile(moduleNode(static_cast<uint32_t>(o->a))), true;
      full = in.path;
      name = full.substr(full.rfind('.') == std::string::npos ? 0 : full.rfind('.') + 1);
      break;
    }
    case vpiGenScope:
    case vpiGenScopeArray:
    case vpiNamedBegin:
      if (prop == vpiFile) return out = nodeFile(insts_[o->a].node), true;
      full = o->type == vpiGenScopeArray ? loopName(static_cast<uint32_t>(o->a)) : insts_[o->a].path;
      name = lastName(full);
      break;
    case vpiNet:
    case vpiNode: {
      const NetRef n = netRef(o);
      if (prop == vpiFile && n.local != kNone32) return out = c_.sm.path(FileId(locals_[n.local].file)), true;
      name = n.local == kNone32 ? localName(n.inst, nets_[n.flat]) : locals_[n.local].name;
      if (n.bit >= 0) name += "[" + std::to_string(bitIndex(locals_[n.local], n.bit)) + "]";
      full = insts_[n.inst].path + "." + name;
      break;
    }
    case vpiBranch: {
      const Branch& br = branches_[o->a - 1];
      const BranchGroup* g = groupOf(o);
      name = g ? g->name : br.name;
      full = insts_[br.inst].path + "." + name;
      break;
    }
    case vpiQuantity: return fail("VPI-PROP", "vpi_get_str: a quantity has no name (11.6.7)");
    default: return fail("VPI-PROP", "vpi_get_str: no string property here");
  }
  if (prop == vpiName) return out = name, true;
  if (prop == vpiFullName) return out = full, true;
  return fail("VPI-PROP", "vpi_get_str: no string property " + std::to_string(prop) + " of a " + typeName(o->type));
}

double AnalogHost::getReal(int32_t prop, Obj* o) {
  if (o) {
    fail("VPI-PROP", "vpi_get_real: the analysis properties are asked of NULL (12.18)");
    return vpiUndefined;
  }
  if (building_ || !times_) {
    fail("VPI-PROP", "vpi_get_real: no analysis is running yet (12.18)");
    return vpiUndefined;
  }
  const std::vector<double>& t = *times_;
  switch (prop) {
    case vpiStartTime: return t.empty() ? 0.0 : t.front();
    case vpiEndTime: return t.empty() ? 0.0 : t.back();
    case vpiTransientMaxStep: {
      double m = 0.0;
      for (size_t i = 1; i < t.size(); ++i) m = std::max(m, t[i] - t[i - 1]);
      // The grid is start + k * step: the difference of two points carries their rounding.
      char buf[40];
      std::snprintf(buf, sizeof buf, "%.14g", m);
      return std::strtod(buf, nullptr);
    }
    case vpiStartFrequency:
    case vpiEndFrequency:
      if ((analysis_ == AnalysisKind::Ac || analysis_ == AnalysisKind::AcOp) && lastFreq_ >= 0)
        return prop == vpiStartFrequency ? firstFreq_ : lastFreq_;
      fail("VPI-PROP",
           "vpi_get_real: vpiStartFrequency and vpiEndFrequency are properties of a small-signal analysis (12.18)");
      return vpiUndefined;
    default: fail("VPI-PROP", "vpi_get_real: no real property " + std::to_string(prop)); return vpiUndefined;
  }
}

void AnalogHost::getAnalogValue(Obj* o, p_vpi_analog_value v) {
  if (o->type != vpiQuantity) {
    fail("VPI-VALUE", std::string("vpi_get_analog_value: a ") + typeName(o->type) +
                          " is no quantity: read the potential or flow of a branch (12.10)");
    return;
  }
  double value, imag = 0.0;
  if (!valueOf(o, value)) return;
  if (!imag_.empty() && !valueOf(o, imag, true)) return;
  Vpi& vp = Vpi::get();
  switch (v->format) {
    case vpiRealVal:
      v->real.real = value;
      v->imaginary.real = imag;
      return;
    case vpiExpStrVal:
      v->real.str = vp.analogBuf(number("%e", value), 0);
      v->imaginary.str = vp.analogBuf(number("%e", imag), 1);
      return;
    case vpiDecStrVal:
    case vpiStringVal:  // Table 12-2: "%g", and the format reads back as vpiDecStrVal
      v->format = vpiDecStrVal;
      v->real.str = vp.analogBuf(number("%g", value), 0);
      v->imaginary.str = vp.analogBuf(number("%g", imag), 1);
      return;
    default:
      fail("VPI-FORMAT", "vpi_get_analog_value: the format is vpiRealVal, vpiExpStrVal, vpiDecStrVal or vpiStringVal");
  }
}

void AnalogHost::getValue(Obj* o, p_vpi_value v) {
  if (isSyn(o)) return synGetValue(o, v);
  if (o->type == vpiAttribute) return attrValue(o, v);
  if (isSystfObj(o)) return systfGetValue(o, v);
  if (o->c == kVar || isVarSel(o)) return varValue(o, v);
  if (o->c == kPar) return paramValue(o, v);
  if (isConst(o)) return putNumber(v, static_cast<double>(static_cast<int64_t>(o->a)), true);
  double value;
  if (!valueOf(o, value)) return;
  if (v->format == vpiRealVal || v->format == vpiObjTypeVal) {
    v->format = vpiRealVal;
    v->value.real = value;
    return;
  }
  fail("VPI-FORMAT", "vpi_get_value: an analog quantity reads as vpiRealVal (or with vpi_get_analog_value)");
}

}  // namespace vams::vpi
