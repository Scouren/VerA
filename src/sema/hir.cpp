#include "vams/sema/hir.h"

#include <algorithm>
#include <cmath>

namespace vams {

const HGlobals::Decl* HGlobals::findNature(Symbol s) const {
  for (const Decl& d : natures)
    if (d.name == s) return &d;
  return nullptr;
}
const HGlobals::Decl* HGlobals::findDiscipline(Symbol s) const {
  for (const Decl& d : disciplines)
    if (d.name == s) return &d;
  return nullptr;
}

std::string formatConst(const ConstValue& v, const StringInterner& strings) {
  switch (v.type) {
    case Type::Real: return formatReal(v.r);
    case Type::Integer:
    case Type::Long: return std::to_string(v.i);
    case Type::String: return "\"" + std::string(strings.str(v.s)) + "\"";
    default: return "<error>";
  }
}

std::string formatRange(const HRange& r) {
  if (!r.present) return "(-inf:inf)";
  return std::string(r.loInclusive ? "[" : "(") + formatReal(r.lo) + ":" + formatReal(r.hi) +
         (r.hiInclusive ? "]" : ")");
}

bool HModule::isTruth(HExprId e) const {
  switch (op(e)) {
    case HOp::CmpLt:
    case HOp::CmpLe:
    case HOp::CmpGt:
    case HOp::CmpGe:
    case HOp::CmpEq:
    case HOp::CmpNe:
    case HOp::LogAnd:
    case HOp::LogOr:
    case HOp::LogNot: return true;
    case HOp::Cvt: return type(HExprId(a(e))) != Type::Real && isTruth(HExprId(a(e)));
    case HOp::BitAnd:
    case HOp::BitOr:
    case HOp::BitXor: return isTruth(HExprId(b(e))) && isTruth(HExprId(a(e)));
    case HOp::Select: return isTruth(HExprId(extra[b(e) + 1])) && isTruth(HExprId(extra[b(e)]));
    default: return false;
  }
}

uint32_t HModule::shapeOf(HExprId e) const {
  if (auto it = exprShape.find(e.v); it != exprShape.end()) return it->second;
  const uint32_t ofType = (type(e) == Type::Long ? 64 : 32) | kSignedShape;
  auto operand = [&](uint32_t x) {
    return isTruth(HExprId(x)) ? 32 | kSignedShape : shapeOf(HExprId(x));
  };  // in arithmetic a truth is an integer value
  if (type(e) == Type::Integer && isTruth(e)) return 1;
  switch (op(e)) {
    case HOp::IntImm: return b(e) == 0 ? ofType : (b(e) & (kSignedImm - 1)) | (b(e) & kSignedImm ? kSignedShape : 0);
    case HOp::LongNorm: return b(e);
    case HOp::Const: return type(e) == Type::Long && b(e) != 0 ? b(e) : ofType;
    case HOp::ParamRef: return params[a(e)].longShape != 0 ? params[a(e)].longShape : ofType;
    case HOp::Bitcast: return 64;
    case HOp::Neg:
    case HOp::BitNot: return operand(a(e));
    case HOp::Add:
    case HOp::Sub:
    case HOp::Mul:
    case HOp::Div:
    case HOp::Mod:
    case HOp::BitAnd:
    case HOp::BitOr:
    case HOp::BitXor: return commonShape(operand(a(e)), operand(b(e)));
    case HOp::Select: return commonShape(operand(extra[b(e)]), operand(extra[b(e) + 1]));
    case HOp::Call:
      return static_cast<Builtin>(a(e)) == Builtin::KnownBits ? shapeOf(HExprId(extra[b(e) + 1]))
                                                              : ofType;  // the plane of its values
    default: return ofType;
  }
}

void HModule::eachOutput(HExprId e, const std::function<void(uint32_t)>& f) const {
  if (!e.valid()) return;
  const HOp o = op(e);
  auto variable = [&](HExprId x) {
    if (x.valid() && (op(x) == HOp::VarRef || op(x) == HOp::VarIndex)) f(a(x));
  };
  const uint32_t* args = o == HOp::Call || o == HOp::UserCall || o == HOp::Select ? &extra[b(e)] : nullptr;
  if (o == HOp::UserCall) {
    const HFunction& callee = functions[a(e)];
    uint32_t cell = 1;
    for (const HFunction::Arg& formal : callee.args)
      for (uint32_t k = 0; k < vars[formal.var].count; ++k, ++cell)
        if (formal.dir != PortDir::Input) variable(HExprId(args[cell]));
  } else if (o == HOp::Call) {
    for (uint32_t i = 0; i < args[0]; ++i)
      if (const ArgKind kind = builtinArgKind(static_cast<Builtin>(a(e)), i); isOutput(kind) || kind == ArgKind::Seed)
        variable(HExprId(args[1 + i]));
  }
  if (o == HOp::Call || o == HOp::UserCall) {
    for (uint32_t i = 0; i < args[0]; ++i) eachOutput(HExprId(args[1 + i]), f);
  } else if (o == HOp::Select) {
    for (HExprId x : {HExprId(a(e)), HExprId(args[0]), HExprId(args[1])}) eachOutput(x, f);
  } else if (o == HOp::VarIndex) {
    eachOutput(HExprId(b(e)), f);
  } else if (const HShape shape = info(o).shape; shape == HShape::Unary || shape == HShape::Binary) {
    eachOutput(HExprId(a(e)), f);
    if (shape == HShape::Binary) eachOutput(HExprId(b(e)), f);
  }
}

bool HParam::allows(const ConstValue& v) const {
  if (v.type == Type::String) {
    auto in = [&](const std::vector<Symbol>& set) {
      return std::find(set.begin(), set.end(), v.s) != set.end();
    };
    return (!fromStringSet || in(fromStrings)) && !in(excludeStrings);
  }
  if (!v.isNumeric()) return true;
  double x = v.asReal();
  bool anyFrom = false, inFrom = false;
  for (const HValueRange& vr : ranges) {
    if (vr.exclude) {
      if (vr.r.contains(x)) return false;
    } else {
      anyFrom = true;
      inFrom = inFrom || vr.r.contains(x);
    }
  }
  return !anyFrom || inFrom;
}

std::string formatRanges(const HParam& p, const StringInterner& strings) {
  if (p.ranges.size() == 1 && !p.ranges[0].exclude && !p.fromStringSet && p.excludeStrings.empty())
    return formatRange(p.ranges[0].r);  // `from (0:inf)`
  std::string out;
  auto set = [&](const char* kw, const std::vector<Symbol>& syms) {
    out += std::string(out.empty() ? "" : " ") + kw + " '{";
    for (size_t i = 0; i < syms.size(); ++i) out += (i ? ", \"" : "\"") + std::string(strings.str(syms[i])) + "\"";
    out += "}";
  };
  for (const HValueRange& vr : p.ranges) {
    out += std::string(out.empty() ? "" : " ") + (vr.exclude ? "exclude " : "from ");
    if (vr.exclude && vr.r.lo == vr.r.hi && vr.r.loInclusive && vr.r.hiInclusive)
      out += formatReal(vr.r.lo);
    else
      out += formatRange(vr.r);
  }
  if (p.fromStringSet) set("from", p.fromStrings);
  if (!p.excludeStrings.empty()) set("exclude", p.excludeStrings);
  return out.empty() ? formatRange(p.range) : out;
}

namespace {
std::string netName(const HModule& m, uint32_t net, const StringInterner& strings) {
  return net == kNone32 ? "gnd" : std::string(strings.str(m.nets[net].name));
}
}  // namespace

void dumpExpr(const HModule& m, HExprId e, const StringInterner& strings, const InternPool& pool, std::string& out) {
  HOp op = m.op(e);
  auto sub = [&](uint32_t id) {
    dumpExpr(m, HExprId(id), strings, pool, out);
  };
  switch (op) {
    case HOp::Error: out += "<error>"; return;
    case HOp::Const: out += formatConst(pool.value(InternId(m.a(e))), strings); return;
    case HOp::ParamRef: out += "param(" + std::string(strings.str(m.params[m.a(e)].name)) + ")"; return;
    case HOp::VarRef: out += "var(" + std::string(strings.str(m.vars[m.a(e)].name)) + ")"; return;
    case HOp::SignalRef: out += "signal(" + netName(m, m.a(e), strings) + ")"; return;
    case HOp::NetRef: out += "net(" + netName(m, m.a(e), strings) + ")"; return;
    case HOp::IntImm: out += std::to_string(static_cast<int32_t>(m.a(e))); return;
    case HOp::VarIndex:
      out += "var(" + std::string(strings.str(m.vars[m.a(e)].name)) + ")[";
      sub(m.b(e));
      out += "]";
      return;
    case HOp::UserCall: {
      out += std::string(strings.str(m.functions[m.a(e)].name)) + "(";
      uint32_t x = m.b(e), n = m.extra[x];
      for (uint32_t i = 0; i < n; ++i) {
        if (i) out += ", ";
        sub(m.extra[x + 1 + i]);
      }
      out += ")";
      return;
    }
    case HOp::PortFlow: out += "port-flow(<" + netName(m, m.a(e), strings) + ">)"; return;
    case HOp::Potential:
    case HOp::Flow:
      out +=
          std::string(info(op).mnemonic) + "(" + netName(m, m.a(e), strings) + ", " + netName(m, m.b(e), strings) + ")";
      return;
    case HOp::Select:
      out += "select(";
      sub(m.a(e));
      out += ", ";
      sub(m.extra[m.b(e)]);
      out += ", ";
      sub(m.extra[m.b(e) + 1]);
      out += ")";
      return;
    case HOp::Call: {
      out += std::string(info(static_cast<Builtin>(m.a(e))).spelling) + "(";
      uint32_t x = m.b(e), n = m.extra[x];
      for (uint32_t i = 0; i < n; ++i) {
        if (i) out += ", ";
        sub(m.extra[x + 1 + i]);
      }
      out += ")";
      return;
    }
    default: break;
  }
  out += std::string(info(op).mnemonic) + "(";
  sub(m.a(e));
  if (info(op).shape == HShape::Binary) {
    out += ", ";
    sub(m.b(e));
  }
  out += ")";
}

namespace {
void dumpStmt(const HModule& m, HStmtId s, int depth, const StringInterner& strings, const InternPool& pool,
              std::string& out) {
  std::string ind(static_cast<size_t>(depth) * 2, ' ');
  uint32_t a = m.stmts.at<HModule::SA>(s.v), b = m.stmts.at<HModule::SB>(s.v), c = m.stmts.at<HModule::SC>(s.v);
  switch (m.stmts.at<HModule::SKind>(s.v)) {
    case HStmtKind::Error: out += ind + "<error>\n"; break;
    case HStmtKind::Block:
      for (uint32_t i = 0; i < m.extra[a]; ++i) dumpStmt(m, HStmtId(m.extra[a + 1 + i]), depth, strings, pool, out);
      break;
    case HStmtKind::If:
      out += ind + "if ";
      dumpExpr(m, HExprId(a), strings, pool, out);
      out += "\n";
      dumpStmt(m, HStmtId(b), depth + 1, strings, pool, out);
      if (c != kNone32) {
        out += ind + "else\n";
        dumpStmt(m, HStmtId(c), depth + 1, strings, pool, out);
      }
      break;
    case HStmtKind::Contribute:
      out += ind + "contrib ";
      dumpExpr(m, HExprId(a), strings, pool, out);
      out += " <+ ";
      dumpExpr(m, HExprId(b), strings, pool, out);
      out += "\n";
      break;
    case HStmtKind::Assign:
      out += ind + "assign " + std::string(strings.str(m.vars[a].name)) + " = ";
      dumpExpr(m, HExprId(b), strings, pool, out);
      out += "\n";
      break;
    case HStmtKind::AssignIndex:
      out += ind + "assign " + std::string(strings.str(m.vars[a].name)) + "[";
      dumpExpr(m, HExprId(c), strings, pool, out);
      out += "] = ";
      dumpExpr(m, HExprId(b), strings, pool, out);
      out += "\n";
      break;
    case HStmtKind::While:
      out += ind + "while ";
      dumpExpr(m, HExprId(a), strings, pool, out);
      out += "\n";
      dumpStmt(m, HStmtId(b), depth + 1, strings, pool, out);
      break;
    case HStmtKind::Event:
      out += ind + "@ ";
      dumpExpr(m, HExprId(a), strings, pool, out);
      out += "\n";
      dumpStmt(m, HStmtId(b), depth + 1, strings, pool, out);
      break;
    case HStmtKind::SysTask:
      out += ind + std::string(info(static_cast<SysTask>(a)).spelling) + "(";
      for (uint32_t i = 0; i < m.extra[b]; ++i) {
        if (i) out += ", ";
        if (m.extra[b + 1 + i] != kNone32) dumpExpr(m, HExprId(m.extra[b + 1 + i]), strings, pool, out);
      }
      out += ")\n";
      break;
    case HStmtKind::SignalAssign:
    case HStmtKind::SignalAssignNB:
      out += ind + "drive " + netName(m, a, strings) +
             (m.stmts.at<HModule::SKind>(s.v) == HStmtKind::SignalAssign ? " = " : " <= ");
      dumpExpr(m, HExprId(b), strings, pool, out);
      out += "\n";
      break;
  }
}
}  // namespace

void dumpGlobals(const HGlobals& g, const StringInterner& strings, const InternPool& pool, std::string& out) {
  auto str = [&](Symbol s) {
    return std::string(strings.str(s));
  };
  for (const HGlobals::Decl& d : g.natures) {
    InternPool::NatureKey k = pool.nature(d.id);
    out += "nature " + str(d.name) + " access=" + (k.access.valid() ? str(k.access) : "-") + " units=\"" +
           (k.units.valid() ? str(k.units) : "") +
           "\" abstol=" + (k.abstol.valid() ? formatConst(pool.value(k.abstol), strings) : "-") + "\n";
  }
  for (const HGlobals::Decl& d : g.disciplines) {
    InternPool::DisciplineKey k = pool.discipline(d.id);
    auto nat = [&](InternId id) {
      return id.valid() ? str(pool.nature(id).name) : std::string("-");
    };
    out += "discipline " + str(d.name) + " potential=" + nat(k.potential) + " flow=" + nat(k.flow) +
           " domain=" + (k.continuous ? "continuous" : "discrete") + "\n";
  }
}

void dumpModule(const HModule& m, const StringInterner& strings, const InternPool& pool, std::string& out) {
  auto str = [&](Symbol s) {
    return std::string(strings.str(s));
  };
  out += "module " + str(m.name) + "\n";
  for (const HNet& n : m.nets) {
    static const char* const dirs[] = {"", " input", " output", " inout"};
    const char* kind = n.kind == NetKind::Wire     ? "wire"
                       : n.kind == NetKind::Reg    ? "reg"
                       : n.kind == NetKind::Analog ? ""
                                                   : "?";
    out += "  net " + str(n.name) + ": " +
           (n.kind == NetKind::Analog && n.discipline.valid() ? str(pool.discipline(n.discipline).name)
                                                              : std::string(kind)) +
           dirs[idx(n.dir)] + "\n";
  }
  for (const HParam& p : m.params) {
    out += "  param " + std::string(typeName(p.type)) + " " + str(p.name) + " = ";
    if (p.init.valid()) dumpExpr(m, p.init, strings, pool, out);
    for (size_t i = 0; i < p.elems.size(); ++i) {
      out += i ? ", " : "'{";
      dumpExpr(m, p.elems[i], strings, pool, out);
    }
    if (!p.elems.empty()) out += "}";
    if (p.hasConstraints()) {
      std::string r = formatRanges(p, strings);
      out += (r.starts_with("from") || r.starts_with("exclude") ? " " : " from ") + r;
    }
    out += "\n";
  }
  for (const HVar& v : m.vars) {
    out += "  var " + std::string(typeName(v.type)) + " " + str(v.name);
    for (const HDim& d : v.dims) out += "[" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]";
    out += "\n";
  }
  for (const HBranch& b : m.branches)
    out +=
        "  branch " + str(b.name) + " (" + netName(m, b.pos.v, strings) + ", " + netName(m, b.neg.v, strings) + ")\n";
  for (const HInstance& i : m.instances) {
    out += "  instance " + str(i.name) + ": " + str(i.module) + " (";
    for (size_t c = 0; c < i.connections.size(); ++c) out += (c ? ", " : "") + netName(m, i.connections[c].v, strings);
    out += ")";
    for (const HOverride& o : i.overrides) {
      out += " ." + str(o.param) + "=";
      dumpExpr(m, o.value, strings, pool, out);
    }
    out += "\n";
  }
  for (const HProcess& p : m.processes) {
    static const char* const kinds[] = {"analog", "assign", "always", "initial"};
    out += std::string("  ") + kinds[idx(p.kind)];
    if (p.kind == ProcessKind::Always) {
      out += " @(";
      if (p.events.empty()) out += "*";
      for (size_t i = 0; i < p.events.size(); ++i)
        out += std::string(i ? ", " : "") +
               (p.events[i].edge == Edge::Pos   ? "posedge "
                : p.events[i].edge == Edge::Neg ? "negedge "
                                                : "") +
               netName(m, p.events[i].net.v, strings);
      out += ")";
    }
    out += "\n";
    dumpStmt(m, p.body, 2, strings, pool, out);
  }
}

void dumpParamValues(const HModule& m, const StringInterner& strings, std::string& out) {
  for (const HParam& p : m.params)
    out += std::string(strings.str(m.name)) + "." + std::string(strings.str(p.name)) + " = " +
           formatConst(p.value, strings) + (p.hasConstraints() ? "  in " + formatRanges(p, strings) : "") + "\n";
}

uint64_t fingerprint(const HModule& m, const StringInterner& strings, const InternPool& pool) {
  std::string text;
  dumpModule(m, strings, pool, text);
  uint64_t h = hashCombine(hashString(text), (uint64_t(m.exprs.size()) << 32) | m.stmts.size());
  auto column = [&](const auto* data, size_t n) {
    h = hashBytes(data, n * sizeof(*data), h);
  };
  column(m.exprs.col<HModule::EOp>(), m.exprs.size());
  column(m.exprs.col<HModule::EType>(), m.exprs.size());
  column(m.exprs.col<HModule::EA>(), m.exprs.size());
  column(m.exprs.col<HModule::EB>(), m.exprs.size());
  column(m.stmts.col<HModule::SKind>(), m.stmts.size());
  column(m.stmts.col<HModule::SA>(), m.stmts.size());
  column(m.stmts.col<HModule::SB>(), m.stmts.size());
  column(m.stmts.col<HModule::SC>(), m.stmts.size());
  column(m.extra.data(), m.extra.size());
  for (const HParam& p : m.params)
    h = hashCombine(h, std::bit_cast<uint64_t>(p.value.r) ^ static_cast<uint64_t>(p.value.i));
  forEachNode(const_cast<HModule&>(m), [&](NodeId& n) {
    h = hashCombine(h, n.valid() && n.v != 0 ? m.node.v - n.v : 0xFFFFFFFFull);
  });  // read only
  return h;
}

uint64_t interfaceFingerprint(const HModule& m, const StringInterner& strings, const InternPool& pool) {
  std::string text(strings.str(m.name));
  uint64_t positions = 0;
  auto node = [&](NodeId n) {
    positions = hashCombine(positions, n.valid() && n.v != 0 ? m.node.v - n.v : 0xFFFFFFFFull);
  };
  for (const HNet& n : m.nets) text += n.isPort ? " port " + std::string(strings.str(n.name)) : std::string();
  for (const HParam& p : m.params) {
    text += " param " + std::string(strings.str(p.name)) + ":" + typeName(p.type) + "=" +
            formatConst(p.value, strings) + formatRanges(p, strings) + "=";
    for (const HDim& d : p.dims) text += "[" + std::to_string(d.left) + ":" + std::to_string(d.right) + "]";
    if (p.init.valid()) dumpExpr(m, p.init, strings, pool, text);
  }
  for (const HInstance& i : m.instances) {
    text += " inst " + std::string(strings.str(i.name)) + ":" + std::string(strings.str(i.module)) + "/" +
            std::to_string(i.connections.size());
    for (const HOverride& o : i.overrides) {
      text += "." + std::string(strings.str(o.param)) + "=";
      dumpExpr(m, o.value, strings, pool, text);
      node(o.node);
    }
    node(i.node);
  }
  return hashCombine(hashString(text), positions);
}

}  // namespace vams
