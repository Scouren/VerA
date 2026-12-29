// The digital VPI host (digital_vpi.h). Values and time: vpi_get_value, vpi_put_value, vpi_get_time (IEEE 1364-2005
// 27.14, 27.16, 27.32).
#include "digital_vpi.h"

namespace vams::dig {

void Sim::VpiHost::endPut(Put& p) {
  const uint32_t id = static_cast<uint32_t>(&p - puts.data());
  p.live = false;
  freePuts.push_back(id);
  auto it = livePuts.find(putKey(p));
  std::erase(it->second, id);
  if (it->second.empty()) livePuts.erase(it);
}

// Values (27.14, 27.32)
// The value of a value-carrying handle. False: it has none.
bool Sim::VpiHost::read(Obj* o, Value& v, bool& isSigned, int32_t& kind) {
  kind = 0;         // 1 integer, 2 time, 3 real, 4 scalar
  if (isPrim(o)) {  // 26.6.13: a primitive's value is its (first) output's
    Obj t{};
    t.type = vpiPrimTerm, t.a = o->a, t.b = 1, t.c = o->b;
    return read(&t, v, isSigned, kind);
  }
  if (o->type == vpiPrimTerm && isPass(o)) {
    const SwitchRt& w = s.switches[o->a];
    kind = 4;
    if (o->b == 3) {
      uint32_t saved = s.curScope;
      s.curScope = w.scope;
      v = s.eval(w.ctl);
      s.curScope = saved;
    } else {
      const Terminal& t = o->b == 2 ? w.b : w.a;
      v.v = LogicVec::fromBit(s.objVal(s.rep(t.obj), t.elem).bit(static_cast<uint32_t>(t.lo)));
    }
    return true;
  }
  if (o->type == vpiContAssignBit) {
    if (!read(make(vpiContAssign, o->a), v, isSigned, kind)) return false;
    v.v = LogicVec::fromBit(v.isReal ? Bit::X : v.v.bit(static_cast<uint32_t>(o->b - 1)));
    v.isReal = isSigned = false;
    kind = 4;
    return true;
  }
  if (isObject(o)) {
    uint32_t id = s.rep(static_cast<uint32_t>(o->a));
    const Object& ob = s.objects[static_cast<uint32_t>(o->a)];
    if (isArray(o)) return fail("VPI-VALUE", "vpi_get_value: an array has no value; read its elements");
    uint32_t elem = o->c ? static_cast<uint32_t>(o->c - 1) : 0;
    isSigned = ob.isSigned;
    if (ob.kind == ObjKind::Real) {
      v.isReal = true;
      v.r = s.objReal(id, elem);
      kind = 3;
      return true;
    }
    LogicVec full = s.objVal(id, elem);
    if (ob.kind == ObjKind::Event) {
      v.v = LogicVec::fromBit(Bit::Z);  // an event has no value
      kind = 4;
      return true;
    }
    if (o->b) {
      v.v = LogicVec::fromBit(full.bit(static_cast<uint32_t>(o->b - 1)));
      kind = 4;
      isSigned = false;
      return true;
    }
    v.v = std::move(full);
    if (ob.kind == ObjKind::Var && ob.var == VarType::Integer)
      kind = 1;
    else if (ob.kind == ObjKind::Var && ob.var == VarType::Time)
      kind = 2;
    else if (v.v.width() == 1 && !ob.hasRange)
      kind = 4;
    return true;
  }
  if (o->type == vpiParameter || o->type == vpiSpecParam) {
    const Param& p = s.params[o->a];
    isSigned = p.isSigned;
    if (p.isReal) {
      v.isReal = true;
      v.r = p.real;
      kind = 3;
    } else {
      v.v = p.value;
    }
    return true;
  }
  if (isExprHandle(o) || o->type == vpiPortBit || o->type == vpiPort || o->type == vpiPrimTerm ||
      (o->type == vpiSysFuncCall && o->c == 0)) {
    uint32_t e;
    uint32_t scope;
    if (o->type == vpiSysFuncCall && o->c == 0) {
      const Site& st = sites[o->a];
      // 26.6.19: reading a call evaluates it (its calltf runs), except while it is active
      // (or outside the simulation), where it reads the value put last.
      bool active = std::find(callStack.begin(), callStack.end(), static_cast<uint32_t>(o->a)) != callStack.end();
      if (!active && !callStack.empty() && !inCompiletf && st.expr != kNone32) {
        uint32_t saved = s.curScope;
        s.curScope = st.scope;
        v = s.eval(st.expr);
        s.curScope = saved;
      } else {
        v = st.ret;
      }
      isSigned = s.exprs[st.expr].isSigned();
      return true;
    }
    if (o->type == vpiPort || o->type == vpiPortBit) {
      const PortInfo& p = s.modulePorts[static_cast<uint32_t>(o->a)][o->b];
      if (p.obj == kNone32) {  // a port expression
        const uint32_t sc = static_cast<uint32_t>(o->a), pe = lowExpr(sc, static_cast<uint32_t>(o->b));
        if (pe == kNone32) return fail("VPI-VALUE", "vpi_get_value: a null port has no value");
        uint32_t saved = s.curScope;
        s.curScope = sc;
        v = s.eval(pe);
        s.curScope = saved;
        isSigned = false;
        if (o->type == vpiPortBit) v.v = LogicVec::fromBit(v.v.bit(static_cast<uint32_t>(o->c - 1))), kind = 4;
        return true;
      }
      Obj tmp = *o;
      tmp.type = objType(p.obj);
      tmp.a = p.obj;
      tmp.b = o->type == vpiPortBit ? o->c : 0;
      tmp.c = 0;
      return read(&tmp, v, isSigned, kind);
    }
    if (o->type == vpiPrimTerm) {
      const Gate& g = s.gates[o->a];
      uint32_t t = static_cast<uint32_t>(o->b - 1);
      if (t < g.outputs.size()) {
        std::vector<Part> at;
        lvalParts(g.outputs[t], at);
        if (at.empty()) return fail("VPI-VALUE", "vpi_get_value: the terminal is not connected");
        v.v = LogicVec::fromBit(s.objVal(s.rep(at[0].obj), at[0].elem).bit(static_cast<uint32_t>(at[0].lo)));
        kind = 4;
        return true;
      }
      e = g.inputs[t - g.outputs.size()];
      scope = g.scope;
    } else {
      e = static_cast<uint32_t>(o->a);
      scope = static_cast<uint32_t>(o->b);
    }
    const Expr& x = s.exprs[e];
    if (x.op == EOp::Empty) return fail("VPI-VALUE", "vpi_get_value: an empty argument has no value");
    uint32_t saved = s.curScope;
    s.curScope = scope;
    v = s.eval(e);
    s.curScope = saved;
    isSigned = x.isSigned();
    if (v.isReal)
      kind = 3;
    else if (v.v.width() == 1)
      kind = 4;  // 27.14: a scalar
    if (x.op == EOp::SysCall && (x.a & kUserSys)) {
      const vpi::Systf& f = V().systfs()[userSystf[x.a & ~kUserSys]];
      if (f.funcType() == vpiIntFunc) kind = 1;
      if (f.funcType() == vpiTimeFunc) kind = 2;
    }
    return true;
  }
  if (o->type == vpiContAssign) {  // 26.6.24: the value it drives (its right-hand side at the target's size)
    const ContAssign& a = s.assigns[o->a];
    uint32_t saved = s.curScope;
    s.curScope = a.scope;
    v = s.eval(a.expr);
    s.curScope = saved;
    isSigned = s.exprs[a.expr].isSigned();
    if (!v.isReal) v.v = lv::resize(v.v, s.lvals[a.lval].width, isSigned);
    kind = v.isReal ? 3 : 0;
    return true;
  }
  if (o->type == vpiSysTaskCall) return fail("VPI-VALUE", "vpi_get_value: a system task call has no value");
  return fail("VPI-VALUE", std::string("vpi_get_value: a ") +
                               (vpi::typeName(o->type) ? vpi::typeName(o->type) : "object") + " has no value");
}

bool Sim::VpiHost::netBits(const Obj* o, NetBits& n) const {
  uint32_t id = kNone32;
  if (isObject(o))
    id = static_cast<uint32_t>(o->a),
    n = {0, o->c ? static_cast<uint32_t>(o->c - 1) : 0, o->b ? static_cast<uint32_t>(o->b - 1) : 0, o->b == 0};
  else if (o->type == vpiPort || o->type == vpiPortBit)
    id = s.modulePorts.at(static_cast<uint32_t>(o->a))[o->b].obj,
    n = {0, 0, o->c ? static_cast<uint32_t>(o->c - 1) : 0, o->c == 0};
  if (id == kNone32 || s.objects[id].kind != ObjKind::Net) return false;
  n.net = s.rep(id);
  return true;
}

// Fills `out` (whose format is set) from a value; strings go to the buffer `buf`.
bool Sim::VpiHost::format(const Value& v, bool isSigned, int32_t kind, p_vpi_value out, bool cbMemory, const Obj* of) {
  LogicVec bits;
  if (v.isReal) {
    if (out->format == vpiRealVal) {
      out->value.real = v.r;
      return true;
    }
    if (out->format == vpiObjTypeVal) {
      out->format = vpiRealVal;
      out->value.real = v.r;
      return true;
    }
    if (out->format == vpiStringVal) {  // 27.14: a real reads as its decimal string
      char buf[40];
      for (int prec = 1; prec <= 16; ++prec) {  // the shortest text that reads back as the value; at most 16 digits
        std::snprintf(buf, sizeof buf, "%.*g", prec, v.r);
        if (std::strtod(buf, nullptr) == v.r) break;
      }
      std::string t = buf;
      if (cbMemory) {
        char* p = static_cast<char*>(V().cbValueMem(t.size() + 1));
        std::memcpy(p, t.c_str(), t.size() + 1);
        out->value.str = p;
      } else {
        out->value.str = V().valueBuf(t);
      }
      return true;
    }
    bits = lv::fromReal(v.r, 64);  // other formats: the real rounded to an integer
    isSigned = true;
  } else {
    bits = v.v;
  }
  if (out->format == vpiObjTypeVal) {
    out->format = kind == 1 ? vpiIntVal : kind == 2 ? vpiTimeVal : kind == 4 ? vpiScalarVal : vpiVectorVal;
  }
  Vpi& vp = V();
  auto mem = [&](size_t bytes) {
    return cbMemory ? vp.cbValueMem(bytes) : vp.valueMem(bytes);
  };
  auto str = [&](std::string t) -> char* {
    if (cbMemory) {
      char* p = static_cast<char*>(vp.cbValueMem(t.size() + 1));
      std::memcpy(p, t.c_str(), t.size() + 1);
      return p;
    }
    return vp.valueBuf(std::move(t));
  };
  switch (out->format) {
    case vpiBinStrVal: out->value.str = str(lv::toBinary(bits)); return true;
    case vpiOctStrVal: out->value.str = str(lv::toOctal(bits)); return true;
    case vpiHexStrVal: out->value.str = str(lv::toHex(bits)); return true;
    case vpiDecStrVal: out->value.str = str(lv::toDecimal(bits, isSigned)); return true;
    case vpiScalarVal: out->value.scalar = scalarOf(bits.width() ? bits.bit(0) : Bit::X); return true;
    case vpiIntVal: {
      LogicVec known = bits;
      for (uint32_t i = 0; i < known.width(); ++i)
        if (known.bit(i) == Bit::X || known.bit(i) == Bit::Z) known.setBit(i, Bit::Zero);
      int64_t r = 0;
      LogicVec w = lv::resize(known, 64, isSigned && known.width() < 64);
      lv::toInt64(w, true, r);
      out->value.integer = static_cast<PLI_INT32>(static_cast<uint32_t>(static_cast<uint64_t>(r)));
      return true;
    }
    case vpiRealVal: {
      LogicVec known = bits;
      for (uint32_t i = 0; i < known.width(); ++i)
        if (known.bit(i) == Bit::X || known.bit(i) == Bit::Z) known.setBit(i, Bit::Zero);
      out->value.real = lv::toReal(known, isSigned);
      return true;
    }
    case vpiStringVal: {
      std::string t = lv::toChars(bits);
      size_t nz = 0;
      while (nz < t.size() && t[nz] == '\0') ++nz;
      out->value.str = str(t.substr(nz));
      return true;
    }
    case vpiVectorVal: {
      uint32_t n = (bits.width() + 31) / 32;
      if (n == 0) n = 1;
      auto* vec = static_cast<s_vpi_vecval*>(mem(sizeof(s_vpi_vecval) * n));
      for (uint32_t w = 0; w < n; ++w) {
        uint32_t a = 0, b = 0;
        for (uint32_t i = 0; i < 32; ++i) {
          uint32_t at = w * 32 + i;
          if (at >= bits.width()) break;
          Bit bt = bits.bit(at);
          if (bt == Bit::One || bt == Bit::X) a |= 1u << i;
          if (bt == Bit::Z || bt == Bit::X) b |= 1u << i;
        }
        vec[w].aval = static_cast<PLI_INT32>(a);
        vec[w].bval = static_cast<PLI_INT32>(b);
      }
      out->value.vector = vec;
      return true;
    }
    case vpiStrengthVal: {
      uint32_t n = bits.width() ? bits.width() : 1;
      auto* st = static_cast<s_vpi_strengthval*>(mem(sizeof(s_vpi_strengthval) * n));
      const std::vector<uint8_t>* packed = nullptr;
      NetBits net;
      const bool isNet = of && netBits(of, net);
      if (isNet)
        if (auto it = s.netStrength.find((uint64_t(net.net) << 32) | net.elem); it != s.netStrength.end())
          packed = &it->second;
      for (uint32_t i = 0; i < n; ++i) {
        Bit bt = i < bits.width() ? bits.bit(i) : Bit::X;
        st[i].logic = scalarOf(bt);
        int32_t s0 = vpiStrongDrive, s1 = vpiStrongDrive;  // a variable's strength is strong (27.14)
        if (isNet) {                                       // a net: the strengths of its 0 and its 1 component (7.10)
          const sim::SRange r = packed && net.first + i < packed->size() ? sim::unpackRange((*packed)[net.first + i])
                                                                         : sim::rangeOf(bt, 6, 6);
          s0 = strengthOf(static_cast<uint8_t>(r.lo < 0 ? -r.lo : 0));
          s1 = strengthOf(static_cast<uint8_t>(r.hi > 0 ? r.hi : 0));
        }
        st[i].s0 = s0;
        st[i].s1 = s1;
      }
      out->value.strength = st;
      return true;
    }
    case vpiTimeVal: {
      auto* t = static_cast<s_vpi_time*>(mem(sizeof(s_vpi_time)));
      uint64_t u = 0;
      LogicVec known = lv::resize(bits, 64, false);
      for (uint32_t i = 0; i < 64; ++i)
        if (known.bit(i) == Bit::One) u |= uint64_t(1) << i;
      t->type = vpiSimTime;
      t->high = static_cast<PLI_UINT32>(u >> 32);
      t->low = static_cast<PLI_UINT32>(u);
      t->real = 0.0;
      out->value.time = t;
      return true;
    }
    case vpiSuppressVal: return true;
    default: return fail("VPI-FORMAT", "vpi_get_value: " + std::to_string(out->format) + " is not a value format");
  }
}

void Sim::VpiHost::getValue(Obj* o, p_vpi_value out) {
  if (frameFreed(o)) return;
  const InFrame in(*this, o);
  if (udpValue(o, out)) return;
  if (isEvSel(o)) {
    fail("VPI-VALUE", "vpi_get_value: a named event has no value");
    return;
  }
  if (o->type == vpiAttribute) {
    Value v;
    bool sg = false, str = false;
    if (!attrValue(o, v, sg, str)) return;
    if (str && out->format == vpiObjTypeVal) out->format = vpiStringVal;
    format(v, sg, v.isReal ? 3 : 0, out, false, nullptr);
    return;
  }
  Value v;
  bool isSigned = false;
  int32_t kind = 0;
  if (o->type == vpiSchedEvent) {
    fail("VPI-VALUE", "vpi_get_value: a scheduled event has no value");
    return;
  }
  if (isObject(o) && s.objects[o->a].kind == ObjKind::Event) {  // 26.6.11
    fail("VPI-VALUE", "vpi_get_value: a named event has no value");
    return;
  }
  // 27.14: vpiStrengthVal fills the application's array (one element per bit).
  s_vpi_strengthval* userArray = nullptr;
  if (out->format == vpiStrengthVal) {
    userArray = out->value.strength;
    if (!userArray) {
      fail("VPI-VALUE",
           "vpi_get_value: vpiStrengthVal with a NULL strength array: value.strength must point to one element per bit "
           "(IEEE 1364-2005 27.14)");
      return;
    }
  }
  // 27.14: a string constant reads as vpiStringVal or vpiVectorVal; the closest is the string.
  if (out->format == vpiObjTypeVal &&
      ((o->type == vpiConstant && constType(o->a) == vpiStringConst) ||
       ((o->type == vpiParameter || o->type == vpiSpecParam) && s.params[o->a].isString)))
    out->format = vpiStringVal;
  if (isStringObject(o)) {
    if (out->format == vpiObjTypeVal) out->format = vpiStringVal;
    if (out->format != vpiStringVal) {
      fail("VPI-VALUE", "vpi_get_value: a variable of type string reads as vpiStringVal (Verilog-AMS 3.3)");
      return;
    }
    out->value.str = V().valueBuf(textOf(o));
    return;
  }
  if (!read(o, v, isSigned, kind)) return;
  auto copyOut = [&](uint32_t n) {
    if (!userArray) return;
    std::memcpy(userArray, out->value.strength, sizeof(s_vpi_strengthval) * n);
    out->value.strength = userArray;
  };
  if (userArray && v.isReal) {
    fail("VPI-VALUE", "vpi_get_value: a real value has no strength (vpiStrengthVal)");
    return;
  }
  if (format(v, isSigned, kind, out, false, o)) copyOut(std::max<uint32_t>(1, v.v.width()));
}

// A value from the application, as `width` bits (or a real).
bool Sim::VpiHost::convert(p_vpi_value in, uint32_t width, bool toReal, bool isSigned, Value& v, bool vectorTarget) {
  switch (in->format) {
    case vpiBinStrVal:
    case vpiOctStrVal:
    case vpiHexStrVal:
    case vpiDecStrVal: {
      if (!in->value.str) return fail("VPI-VALUE", "vpi_put_value: the string is NULL");
      unsigned base = in->format == vpiBinStrVal   ? 2
                      : in->format == vpiOctStrVal ? 8
                      : in->format == vpiHexStrVal ? 16
                                                   : 10;
      std::string text = in->value.str;
      bool negative = base == 10 && !text.empty() && text[0] == '-';
      if (negative) text = text.substr(1);
      LogicVec parsed;
      char bad = 0;
      if (text.empty() || !lv::parseDigits(text, base, parsed, bad))
        return fail("VPI-VALUE", "vpi_put_value: `" + std::string(in->value.str) + "` is not a number in this base");
      if (negative) parsed = lv::neg(lv::resize(parsed, std::max<uint32_t>(parsed.width() + 1, width), false));
      if (toReal) {
        v.isReal = true;
        v.r = lv::toReal(parsed, negative);
      } else {
        Bit top = parsed.width() ? parsed.bit(parsed.width() - 1) : Bit::Zero;
        LogicVec r = lv::resize(parsed, width, negative);
        if (!negative && (top == Bit::X || top == Bit::Z))  // an unknown leading digit extends (like a literal)
          for (uint32_t i = parsed.width(); i < width; ++i) r.setBit(i, top);
        v.v = r;
      }
      return true;
    }
    case vpiScalarVal: {
      Bit b;
      switch (in->value.scalar) {
        case vpi0:
        case vpiL: b = Bit::Zero; break;
        case vpi1:
        case vpiH: b = Bit::One; break;
        case vpiZ: b = Bit::Z; break;
        case vpiX:
        case vpiDontCare: b = Bit::X; break;
        default:
          return fail("VPI-VALUE", "vpi_put_value: " + std::to_string(in->value.scalar) + " is not a scalar value");
      }
      if (toReal) {
        v.isReal = true;
        v.r = b == Bit::One ? 1.0 : 0.0;
      } else {
        v.v = lv::resize(LogicVec::fromBit(b), width, false);
      }
      return true;
    }
    case vpiIntVal:
      if (toReal) {
        v.isReal = true;
        v.r = in->value.integer;
      } else {
        v.v = LogicVec::fromInt(width, in->value.integer);
      }
      return true;
    case vpiRealVal:
      if (toReal) {
        v.isReal = true;
        v.r = in->value.real;
      } else {
        v.v = lv::fromReal(in->value.real, width);
      }
      return true;
    case vpiStringVal: {
      if (toReal)
        return fail("VPI-VALUE", "vpi_put_value: vpiStringVal cannot be put onto a real (IEEE 1364-2005 27.32)");
      if (!in->value.str) return fail("VPI-VALUE", "vpi_put_value: the string is NULL");
      std::string t = in->value.str;
      LogicVec r(std::max<uint32_t>(width, 1));
      for (size_t i = 0; i < t.size(); ++i) {
        size_t charPos = t.size() - 1 - i;  // the last character is the least significant
        for (uint32_t b = 0; b < 8; ++b) {
          uint64_t at = uint64_t(i) * 8 + b;
          if (at >= width) break;
          r.setBit(static_cast<uint32_t>(at),
                   ((static_cast<unsigned char>(t[charPos]) >> b) & 1) ? Bit::One : Bit::Zero);
        }
      }
      v.v = lv::resize(r, width, false);
      return true;
    }
    case vpiVectorVal: {
      if (!in->value.vector) return fail("VPI-VALUE", "vpi_put_value: the vector is NULL");
      LogicVec r(std::max<uint32_t>(width, 1));
      uint32_t w = toReal ? 64 : width;
      r = LogicVec(w);
      for (uint32_t i = 0; i < w; ++i) {
        uint32_t a = (static_cast<uint32_t>(in->value.vector[i / 32].aval) >> (i % 32)) & 1;
        uint32_t b = (static_cast<uint32_t>(in->value.vector[i / 32].bval) >> (i % 32)) & 1;
        r.setBit(i, a ? (b ? Bit::X : Bit::One) : (b ? Bit::Z : Bit::Zero));
      }
      if (toReal) {
        v.isReal = true;
        v.r = lv::toReal(r, true);
      } else {
        v.v = r;
      }
      return true;
    }
    case vpiStrengthVal: {
      if (vectorTarget)
        return fail("VPI-VALUE", "vpi_put_value: vpiStrengthVal cannot be put onto a vector (IEEE 1364-2005 27.32)");
      if (!in->value.strength) return fail("VPI-VALUE", "vpi_put_value: the strength is NULL");
      s_vpi_value sc;
      sc.format = vpiScalarVal;
      sc.value.scalar = in->value.strength->logic;
      return convert(&sc, width, toReal, isSigned, v, vectorTarget);
    }
    case vpiTimeVal: {
      if (!in->value.time) return fail("VPI-VALUE", "vpi_put_value: the time is NULL");
      uint64_t u = (uint64_t(in->value.time->high) << 32) | in->value.time->low;
      if (toReal) {
        v.isReal = true;
        v.r = static_cast<double>(u);
      } else {
        v.v = LogicVec(width, u);
      }
      return true;
    }
    default:
      return fail("VPI-VALUE", "vpi_put_value: " + std::to_string(in->format) + " is not a value format for a put");
  }
}

// The scope an object belongs to, whose time unit its times have (27.16); kNone32: none, the simulation's unit.
uint32_t Sim::VpiHost::scopeOf(Obj* o) const {
  if (!o) return kNone32;
  if (isSyntax(o) || isEvSel(o)) return static_cast<uint32_t>(o->b);
  if (isPrim(o) || o->type == vpiPrimTerm) return primScope(o);
  if (o->type == vpiContAssign || o->type == vpiContAssignBit) return s.assigns[o->a].scope;
  if (o->type == vpiInitial || o->type == vpiAlways) return s.design.items[o->a].scope;
  if (o->type == vpiModPath) return s.paths[o->a].scope;
  if (o->type == vpiTchk) return s.timingChecks[o->a].scope;
  if (isObject(o)) return s.objects[o->a].scope;
  if (isScopeType(o->type)) return static_cast<uint32_t>(o->a);
  if (o->type == vpiParameter || o->type == vpiSpecParam) return s.params[o->a].scope;
  if (o->type == vpiPort || o->type == vpiPortBit) return static_cast<uint32_t>(o->a);
  if (o->type == vpiSysTaskCall || (o->type == vpiSysFuncCall && o->c != kBuiltinCall)) return sites[o->a].scope;
  if (isExprHandle(o)) return static_cast<uint32_t>(o->b);
  return kNone32;
}

Obj* Sim::VpiHost::putValue(Obj* o, p_vpi_value in, p_vpi_time t, int32_t flags) {
  if (frameFreed(o)) return nullptr;
  const InFrame inFrame(*this, o);
  int32_t mode = flags & 0xFFF;
  bool returnEvent = (flags & vpiReturnEvent) != 0;
  if (mode == vpiCancelEvent) {
    if (o->type != vpiSchedEvent)
      return failObj("VPI-ARG", "vpi_put_value: vpiCancelEvent takes a vpiSchedEvent handle");
    if (Put* p = livePut(o->a, static_cast<uint32_t>(o->b)))
      endPut(*p);  // cancelling an event that happened is no error
    return nullptr;
  }
  if (o->type == vpiSysFuncCall && o->c == 0) {
    Site& st = sites[o->a];
    if (mode != vpiNoDelay && mode != 0)
      return failObj("VPI-ARG",
                     "vpi_put_value: the value of a system function is put with vpiNoDelay (IEEE 1364-2005 27.32)");
    if (!in) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
    const vpi::Systf& f = V().systfs()[st.systf];
    bool real = f.funcType() == vpiRealFunc;
    Value v;
    if (!convert(in, s.exprs[st.expr].width, real, s.exprs[st.expr].isSigned(), v, true)) return nullptr;
    // Verilog-AMS 12.30: a value put on a function that is not active (its calltf is not
    // running) is ignored.
    bool active =
        !inCompiletf && std::find(callStack.begin(), callStack.end(), static_cast<uint32_t>(o->a)) != callStack.end();
    if (active) st.ret = v;
    return nullptr;
  }
  if (o->type == vpiSysTaskCall) return failObj("VPI-ARG", "vpi_put_value: a system task returns no value");
  if (o->type == vpiAttribute)
    return failObj("VPI-ARG", "vpi_put_value: an attribute is a constant (IEEE 1364-2005 26.6.42)");
  if (isEvSel(o)) {
    Obj* el = nullptr;
    if (!evSelElement(o, el)) return nullptr;
    return putValue(el, in, t, flags);
  }
  if (isObject(o) && s.objects[o->a].kind == ObjKind::Event && s.objects[o->a].isAuto)
    return failObj("VPI-ARG",
                   "vpi_put_value: an event of an automatic task or function lives in an activation frame, which the "
                   "VPI does not reach (IEEE 1364-2005 26.6.20)");
  s_vpi_value asNumber;
  if (isStringObject(o) && in && mode != vpiReleaseFlag) {
    if (in->format != vpiStringVal || !in->value.str)
      return failObj("VPI-VALUE", "vpi_put_value: a variable of type string takes a vpiStringVal (Verilog-AMS 3.3)");
    asNumber.format = vpiIntVal;
    asNumber.value.integer = static_cast<int32_t>(s.stringId(in->value.str));
    in = &asNumber;
  }
  if (inReadOnly)
    return failObj(
        "VPI-TIME",
        "vpi_put_value: no value can be written from a read-only synchronisation callback (IEEE 1364-2005 27.33.2)");
  if (o->type == vpiParameter || o->type == vpiSpecParam)
    return failObj("VPI-ARG", "vpi_put_value: a parameter's value cannot be changed (IEEE 1364-2005 27.32)");
  if (o->type == vpiUdp) {  // 27.32 / Verilog-AMS 12.30: a sequential UDP takes its new state now, whatever its delay
    Gate& g = s.gates[o->a];
    if (g.kind != GateKind::Udp || !s.udps[g.udp].table.sequential())
      return failObj("VPI-ARG", "vpi_put_value: only a sequential UDP takes a value");
    if (mode != vpiNoDelay)
      return failObj("VPI-ARG",
                     "vpi_put_value: a sequential UDP takes its value with vpiNoDelay (IEEE 1364-2005 27.32)");
    if (!in) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
    Value nv;
    if (!convert(in, 1, false, false, nv, false)) return nullptr;
    const Bit b = nv.v.bit(0);
    g.udpState = g.state = b;
    g.hasLast = true;
    ++g.generation;  // a change still scheduled from before is gone
    s.driveGate(static_cast<uint32_t>(o->a), b);
    return nullptr;
  }
  if (!isObject(o)) {
    const char* n = vpi::typeName(o->type);
    return failObj("VPI-ARG", std::string("vpi_put_value: a ") + (n ? n : "object") + " takes no value");
  }
  uint32_t id = s.rep(static_cast<uint32_t>(o->a));
  const Object& ob = s.objects[id];
  if (isArray(o)) return failObj("VPI-ARG", "vpi_put_value: put a value onto an element of an array");
  uint32_t elem = o->c ? static_cast<uint32_t>(o->c - 1) : 0;
  const bool isEvent = ob.kind == ObjKind::Event;
  if (isEvent && (mode == vpiNoDelay || mode == 0))
    return trigger(id, elem), nullptr;  // 27.32: the named event toggles; no value is needed
  if (!in && !isEvent && mode != vpiReleaseFlag) return failObj("VPI-ARG", "vpi_put_value: the value is NULL");
  if (mode != vpiNoDelay && mode != vpiInertialDelay && mode != vpiTransportDelay && mode != vpiPureTransportDelay &&
      mode != vpiForceFlag && mode != vpiReleaseFlag)
    return failObj("VPI-ARG", "vpi_put_value: " + std::to_string(mode) + " is not a delay mode");
  bool real = ob.kind == ObjKind::Real;
  uint32_t width = o->b ? 1 : ob.width;
  int64_t lo = o->b ? static_cast<int64_t>(o->b - 1) : 0;
  bool vectorTarget = !real && width > 1;
  if (isEvent && (mode == vpiForceFlag || mode == vpiReleaseFlag))
    return failObj("VPI-ARG", "vpi_put_value: a named event cannot be forced (IEEE 1364-2005 9.3.2)");
  Value v;
  // A release gives value_p the value after it (27.32): what it holds before is not read.
  if (!isEvent && mode != vpiReleaseFlag && !convert(in, width, real, ob.isSigned, v, vectorTarget)) return nullptr;
  if (mode == vpiForceFlag || mode == vpiReleaseFlag) {
    if (mode == vpiForceFlag) {
      OverrideRt ov;
      ov.obj = id, ov.elem = elem, ov.lo = lo, ov.width = width, ov.scope = ob.scope, ov.force = true, ov.isReal = real;
      ov.value = std::move(v.v), ov.real = v.r;
      s.startOverride(std::move(ov));
    } else {
      s.endOverride(id, elem, lo, width, true);
    }
    overrideDone(mode == vpiForceFlag ? cbForce : cbRelease, nullptr, o);
    if (mode == vpiReleaseFlag && in) getValue(o, in);  // 27.32: value_p holds the value after the release
    return nullptr;
  }
  if (mode == vpiNoDelay) {
    write(id, elem, lo, width, real, v);
    if (in->format == vpiStrengthVal && ob.kind == ObjKind::Net &&
        ob.width == 1) {  // the strength it says, until a driver changes
      s.netStrength[(uint64_t(id) << 32) | elem] = {
          sim::packRange(sim::rangeOf(v.v.bit(0), static_cast<uint8_t>(levelOf(in->value.strength->s0)),
                                      static_cast<uint8_t>(levelOf(in->value.strength->s1))))};
      s.strengthChanged(id);
    }
    return nullptr;
  }
  if (s.objects[id].isAuto)
    return failObj(
        "VPI-ARG",
        "vpi_put_value: a value with a delay cannot be put on an automatic variable (IEEE 1364-2005 26.6.20)");
  if (!t) return failObj("VPI-ARG", "vpi_put_value: a delay mode needs a time");
  if (t->type != vpiSimTime && t->type != vpiScaledRealTime)
    return failObj("VPI-ARG", "vpi_put_value: the delay is vpiSimTime or vpiScaledRealTime");
  const uint64_t at = after(ticksOf(t, ob.scope));
  // Inertial: every event scheduled on the object goes; transport: those later than this one. Another bit
  // of the same vector is another object.
  if (auto it = livePuts.find((uint64_t(id) << 32) | elem); it != livePuts.end())
    for (uint32_t other : std::vector<uint32_t>(it->second)) {
      const Put& q = puts[other];
      const bool same = q.lo < lo + int64_t(width) && lo < q.lo + int64_t(q.width);
      if (same && (mode == vpiInertialDelay || (mode == vpiTransportDelay && q.at > at))) endPut(puts[other]);
    }
  Put p;
  p.obj = id, p.elem = elem, p.lo = lo, p.width = width, p.isReal = real, p.at = at, p.event = isEvent;
  if (real)
    p.real = v.r;
  else
    p.value = v.v;
  p.serial = ++putSerial;
  uint32_t pid = static_cast<uint32_t>(puts.size());
  if (freePuts.empty())
    puts.emplace_back();
  else
    pid = freePuts.back(), freePuts.pop_back();
  puts[pid] = std::move(p);
  livePuts[putKey(puts[pid])].push_back(pid);
  Event ev;
  ev.kind = Event::VpiPut;
  ev.a = pid, ev.b = putSerial;
  s.schedule(at, std::move(ev), at == s.now ? 1 : 0);
  return returnEvent ? make(vpiSchedEvent, pid, uint64_t(id) << 32 | putSerial) : nullptr;
}

void Sim::VpiHost::trigger(uint32_t id, uint32_t elem) {
  LogicVec& cur = s.objVal(id, elem);
  int64_t n = 0;
  lv::toInt64(cur, false, n);
  cur = LogicVec(32, static_cast<uint64_t>(n + 1));
  s.changed(id);
}

// vpiStrongDrive -> 6: strengthOf's inverse
uint32_t Sim::VpiHost::levelOf(int32_t st) {
  for (uint8_t l = 0; l < 8; ++l)
    if (strengthOf(l) == st) return l;
  return 6;
}

void Sim::VpiHost::write(uint32_t id, uint32_t elem, int64_t lo, uint32_t width, bool real, const Value& v) {
  const Object& ob = s.objects[id];
  if (real) {
    s.writeReal(id, elem, v.r);
    return;
  }
  if (ob.kind == ObjKind::Net) {
    // 27.32: the value overrides the resolved value of the net until a driver changes.
    LogicVec& cur = s.objVal(id, elem);
    LogicVec next = cur;
    lv::assignPart(next, lo, lv::resize(v.v, width, false));
    if (next == cur) return;
    cur = std::move(next);
    s.changed(id);
    return;
  }
  s.writeBits(id, elem, lo, lv::resize(v.v, width, false), true);
}

// Delays and time (27.8, 27.16, 27.29)
void Sim::VpiHost::fillTime(s_vpi_time& t, uint64_t ticks, uint32_t scope) {
  t.high = static_cast<PLI_UINT32>(ticks >> 32);
  t.low = static_cast<PLI_UINT32>(ticks);
  int unit = scope == kNone32 ? s.precision : s.scopes[scope].timeUnit;
  t.real = static_cast<double>(ticks) * std::pow(10.0, s.precision - unit);
}

void Sim::VpiHost::getTime(Obj* o, p_vpi_time t) {
  if (o && o->type == vpiTimeQueue) {  // the time of the queue
    fillTime(*t, o->a, kNone32);
    return;
  }
  uint32_t scope = scopeOf(o);
  if (t->type == vpiAnalogTime) {
    t->real = static_cast<double>(s.now) * std::pow(10.0, s.precision);
    t->high = t->low = 0;
    return;
  }
  fillTime(*t, s.now, scope);
}

}  // namespace vams::dig
