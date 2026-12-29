// The analog VPI host (analog_host_impl.h): the design as written: statements, expressions, natures, disciplines.
#include "analog_host_impl.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

#include "vams/source/file_table.h"

namespace vams::vpi {

// The declaration a scope is of: its module, its generate block (or the one item a generate
// construct without begin/end has), its named block.
uint32_t AnalogHost::moduleNode(uint32_t inst) {
  if (insts_[inst].node) return insts_[inst].node;
  uint32_t m = 0;
  for (uint32_t n = 1; n < ast().size() && !m; ++n)
    if (kindOf(n) == NodeKind::Module && tok(ast().mainToken(NodeId(n))) == insts_[inst].module) m = n;
  return insts_[inst].node = m ? m : c_.hir.modules[top_].node.v;
}

// What stands in a scope, `generate` regions opened.
std::vector<uint32_t> AnalogHost::itemsOf(uint32_t inst) {
  const uint32_t m = moduleNode(inst);
  std::vector<uint32_t> r;
  auto add = [&](auto&& self, uint32_t n) -> void {
    if (const uint32_t u = unwrapNode(n); kindOf(u) != NodeKind::GenerateRegion)
      r.push_back(u);
    else
      for (uint32_t c : ast().list(NodeId(u))) self(self, c);
  };
  if (const NodeKind k = kindOf(m); k == NodeKind::Module || k == NodeKind::GenBlock || k == NodeKind::Block)
    for (uint32_t c : ast().list(NodeId(m))) add(add, c);
  else if (m)
    add(add, m);
  return r;
}

// Access functions and disciplines, from the nature and discipline declarations.
void AnalogHost::buildNatures() {
  if (naturesBuilt_) return;
  naturesBuilt_ = true;
  std::map<std::string, std::string> accessOf;  // nature -> access function
  std::vector<uint32_t> roots;
  for (uint32_t n = 1; n < ast().size(); ++n) {
    NodeKind k = kindOf(n);
    if (k == NodeKind::NatureDecl) {
      for (uint32_t a : ast().list(NodeId(n)))
        if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) == "access" && ast().lhs(NodeId(a)))
          accessOf[std::string(tok(ast().mainToken(NodeId(n))))] =
              std::string(tok(ast().mainToken(NodeId(ast().lhs(NodeId(a))))));
    } else if (k == NodeKind::DisciplineDecl) {
      disciplines_.push_back(n);
    }
  }
  for (uint32_t d : disciplines_)
    for (uint32_t item : ast().list(NodeId(d))) {
      if (kindOf(item) != NodeKind::DisciplineItem) continue;
      std::string_view what = tok(ast().mainToken(NodeId(item)));
      std::string nature(tok(ast().lhs(NodeId(item))));
      auto it = accessOf.find(nature);
      if (it == accessOf.end() || (what != "potential" && what != "flow")) continue;
      access_[it->second] = what == "flow";
    }
}

// The discipline declaration of a net of the flat module (0: none known).
uint32_t AnalogHost::disciplineOfNet(uint32_t net) {
  buildNatures();
  const HModule& m = c_.hir.modules[top_];
  if (net >= m.nets.size() || !m.nets[net].discipline.valid()) return 0;
  for (const HGlobals::Decl& d : c_.hir.globals.disciplines)
    if (d.id == m.nets[net].discipline)
      for (uint32_t n : disciplines_)
        if (tok(ast().mainToken(NodeId(n))) == c_.strings.str(d.name)) return n;
  return 0;
}

int32_t AnalogHost::stmtType(uint32_t n) {
  switch (kindOf(n)) {
    case NodeKind::Block: return vpiBegin;
    case NodeKind::Assign: return vpiAssignment;
    case NodeKind::If: return vpiIf;
    case NodeKind::IfElse: return vpiIfElse;
    case NodeKind::Contribution: return vpiContrib;
    case NodeKind::Case: return vpiCase;
    case NodeKind::For: return vpiFor;
    case NodeKind::While: return vpiWhile;
    case NodeKind::Repeat: return vpiRepeat;
    case NodeKind::EventStmt: return vpiEventControl;
    case NodeKind::TaskEnable: {
      uint32_t call = ast().lhs(NodeId(n));
      return call && tok(ast().mainToken(NodeId(call))).starts_with("$") ? vpiSysTaskCall : vpiTaskCall;
    }
    default: return vpiNullStmt;
  }
}

Obj* AnalogHost::stmtObj(uint32_t n, uint32_t inst) {
  n = unwrapNode(n);
  if (const uint32_t b = blockOf(n, inst); b != kNone32) return unit(b);
  return n ? syn(stmtType(n), n, inst) : nullptr;
}

bool AnalogHost::isAccess(uint32_t call, bool* flow) {
  buildNatures();
  auto it = access_.find(std::string(tok(ast().mainToken(NodeId(call)))));
  if (it == access_.end()) return false;
  if (flow) *flow = it->second;
  return true;
}

Obj* AnalogHost::exprObj(uint32_t n, uint32_t inst) {
  n = unwrapNode(n);
  if (!n) return nullptr;
  switch (kindOf(n)) {
    case NodeKind::IntLit:
    case NodeKind::RealLit:
    case NodeKind::StringLit: return syn(vpiConstant, n, inst);
    case NodeKind::Unary:
    case NodeKind::Binary:
    case NodeKind::Ternary: return syn(vpiOperation, n, inst);
    case NodeKind::Call: {
      std::string_view name = tok(ast().mainToken(NodeId(n)));
      if (isAccess(n)) return syn(vpiAccessFunc, n, inst);
      return syn(name.starts_with("$") ? vpiSysFuncCall : vpiFuncCall, n, inst);
    }
    case NodeKind::Ident: {
      std::string name(tok(ast().mainToken(NodeId(n))));
      for (uint32_t u = inst;; u = insts_[u].parent) {  // its own scope, then the ones around it in the module
        if (Obj* o = handleByName(name, unit(u))) return o;
        Vpi::get().clearError();
        if (insts_[u].genvar == name) return constant(insts_[u].genvarValue);
        if (isModule(u)) return nullptr;
      }
    }
    default: return syn(vpiOperation, n, inst);
  }
}

// The branch an access function or a contribution's target names in a scope: one that is
// declared, else the unnamed one of its nets, of which a module instance has one (5.4.2;
// made here if only probes name it). Null for an index that is no constant.
Obj* AnalogHost::accessBranch(uint32_t call, uint32_t inst) {
  std::vector<uint32_t> args;
  for (uint32_t a : ast().list(NodeId(call))) args.push_back(unwrapNode(a));
  if (args.empty() || args.size() > 2) return nullptr;
  uint32_t local = kNone32;
  int32_t bit = -1;
  std::string name;
  if (!nameOf(args[0], inst, name)) return nullptr;
  if (args.size() == 1)
    for (uint32_t u = inst;; u = insts_[u].parent) {
      for (uint32_t i = 0; i < branches_.size(); ++i)
        if (branches_[i].inst == u && !branches_[i].name.empty() && branches_[i].name == name) return branchObj(i);
      if (isModule(u) || findLocal(u, name, local, bit)) break;  // a net of this scope hides a branch further out
    }
  uint32_t net[2] = {kNone32, kNone32};
  for (size_t k = 0; k < args.size(); ++k) {
    if (!nameOf(args[k], inst, name) || !visibleLocal(inst, name, local, bit)) return nullptr;
    if (locals_[local].vector && bit < 0) return nullptr;  // a whole vector: a branch per bit
    net[k] = locals_[local].bits[bit < 0 ? 0 : static_cast<uint32_t>(bit)];
  }
  if (net[0] == kNone32) return nullptr;
  const uint32_t pos = node(net[0]), neg = node(net[1]), owner = moduleOf(inst);
  for (uint32_t i = 0; i < branches_.size(); ++i)
    if (branches_[i].inst == owner && branches_[i].name.empty() && branches_[i].flowUnknown == kNone32 &&
        branches_[i].pos == pos && branches_[i].neg == neg)
      return branchObj(i);
  Branch br;
  br.pos = pos, br.neg = neg, br.rawPos = ground(net[0]), br.rawNeg = ground(net[1]);
  br.inst = owner;
  br.probe = true;
  branches_.push_back(br);
  return branchObj(static_cast<uint32_t>(branches_.size() - 1));
}

// `a` or `a[constant]` as the module writes it, in the form the names here have.
bool AnalogHost::nameOf(uint32_t n, uint32_t inst, std::string& name) {
  n = unwrapNode(n);
  if (kindOf(n) == NodeKind::Ident) return name = std::string(tok(ast().mainToken(NodeId(n)))), true;
  if (kindOf(n) != NodeKind::Index) return false;
  double v = 0;
  bool integer = false;
  if (!nameOf(ast().lhs(NodeId(n)), inst, name) || !constOf(ast().rhs(NodeId(n)), inst, v, integer) || !integer)
    return false;
  name += "[" + std::to_string(static_cast<int64_t>(v)) + "]";
  return true;
}

// Natures (11.6.2): (vpiNature, its declaration node, 0, kSyn), in declaration order.
std::vector<uint32_t> AnalogHost::natureDecls() {
  std::vector<uint32_t> r;
  for (uint32_t n = 1; n < ast().size(); ++n)
    if (kindOf(n) == NodeKind::NatureDecl) r.push_back(n);
  return r;
}

uint32_t AnalogHost::natureNamed(std::string_view name) {
  for (uint32_t n : natureDecls())
    if (tok(ast().mainToken(NodeId(n))) == name) return n;
  return 0;
}

// `nature a : b`: b
uint32_t AnalogHost::natureBase(uint32_t nature) {
  for (uint32_t a : ast().list(NodeId(nature)))
    if (kindOf(a) == NodeKind::NatureAttr && tok(ast().mainToken(NodeId(a))) == ":" && ast().lhs(NodeId(a)))
      return natureNamed(tok(ast().mainToken(NodeId(ast().lhs(NodeId(a))))));
  return 0;
}

uint32_t AnalogHost::disciplineNature(uint32_t discipline, bool flow) {
  for (uint32_t item : ast().list(NodeId(discipline)))
    if (kindOf(item) == NodeKind::DisciplineItem && tok(ast().mainToken(NodeId(item))) == (flow ? "flow" : "potential"))
      return natureNamed(tok(ast().lhs(NodeId(item))));
  return 0;
}

Obj* AnalogHost::branchDiscipline(uint32_t branch) {
  const Branch& br = branches_[branch];
  uint32_t n = br.rawPos != kNone32 ? br.rawPos : br.pos;
  return disciplineObj(n == kNone32 ? 0 : disciplineOfNet(n));
}

std::vector<AnalogHost::Site> AnalogHost::contribNodes(uint32_t module) {
  std::vector<Site> r;
  std::function<void(NodeId, uint32_t)> walk = [&](NodeId n, uint32_t scope) {
    if (ast().kind(n) == NodeKind::Contribution) return r.push_back({n.v, scope});
    if (const uint32_t b = blockOf(n.v, scope); b != kNone32) scope = b;
    ast().forEachChild(n, [&](NodeId c) { walk(c, scope); });
  };
  for (uint32_t u = 0; u < insts_.size(); ++u)
    if (!isBlock(u) && moduleOf(u) == module)
      for (uint32_t c : itemsOf(u))
        if (kindOf(c) == NodeKind::AnalogBlock) walk(NodeId(c), u);
  return r;
}

// The named block a statement of a scope is (kNone32: none).
uint32_t AnalogHost::blockOf(uint32_t n, uint32_t scope) const {
  if (kindOf(n) == NodeKind::Block)
    for (uint32_t k = 0; k < insts_.size(); ++k)
      if (insts_[k].node == n && insts_[k].parent == scope && isBlock(k)) return k;
  return kNone32;
}

// Those whose target is the branch (quantity 0) or its potential (1) or flow (2).
std::vector<AnalogHost::Site> AnalogHost::contribsOf(uint32_t branch, uint64_t quantity) {
  std::vector<Site> r;
  for (const Site& at : contribNodes(moduleOf(branches_[branch].inst))) {
    const uint32_t target = unwrapNode(ast().lhs(NodeId(at.node)));
    bool flow = false;
    if (kindOf(target) != NodeKind::Call || !isAccess(target, &flow) || (quantity && flow != (quantity == 2))) continue;
    if (Obj* b = accessBranch(target, at.scope); b && b->a == branch + 1) r.push_back(at);
  }
  return r;
}

// What a contribution statement put on its branch at the last accepted point: 0 where it
// was not executed; of an indirect one the value its target took.
bool AnalogHost::contribValue(uint32_t n, uint32_t inst, double& value) {
  if (indirect(n)) {
    bool flow = false;
    const uint32_t target = unwrapNode(ast().lhs(NodeId(n)));
    Obj* b = isAccess(target, &flow) ? accessBranch(target, inst) : nullptr;
    if (!b) return fail("VPI-VALUE", "vpi_get_value: the target of this contribution is no one branch");
    return valueOf(Vpi::get().make(vpiQuantity, b->a, flow ? 2 : 1), value);
  }
  const uint32_t at = c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n)))).raw;
  value = 0.0;
  while (isBlock(inst)) inst = insts_[inst].parent;
  for (const ContribValue& k : contributions_)
    if (k.inst == inst && k.loc == at) value += imag_.empty() ? k.value : k.re;
  return true;
}

// `abstol`, or in a discipline `potential.abstol`
std::string AnalogHost::attrName(uint32_t n) const {
  const uint32_t t = ast().mainToken(NodeId(n));
  std::string name(tok(t));
  if (t > 1 && toks().kind(t - 1) == TokenKind::Dot) name = std::string(tok(t - 2)) + "." + name;
  return name;
}

Obj* AnalogHost::synHandle(int32_t type, Obj* ref) {
  uint32_t n = static_cast<uint32_t>(ref->a), inst = static_cast<uint32_t>(ref->b);
  if (ref->type == vpiParamAssign) {  // 11.6.12; in a nature or discipline: its attribute
    if (type == vpiModule && !paramAttr(kindOf(n))) return module(inst);
    if (type == vpiRhs) {
      if (paramAttr(kindOf(n))) return syn(vpiConstant, unwrapNode(ast().lhs(NodeId(n))), inst);
      const uint32_t up = insts_[inst].parent;
      return exprObj(kindOf(n) == NodeKind::ParamAssign ? ast().lhs(NodeId(n)) : n, up == UINT32_MAX ? inst : up);
    }
    if (type == vpiLhs) {
      if (paramAttr(kindOf(n))) return syn(vpiParameter, n, inst);
      if (kindOf(n) == NodeKind::ParamAssign) return paramByName(inst, std::string(tok(ast().mainToken(NodeId(n)))));
      uint32_t k = 0;  // an ordered one: the module's parameters in their order (6.3.2)
      for (const Override& o : overridesOf(inst))
        if (o.node == n) k = o.position;
      std::vector<Obj*> all = paramsOf(inst, false);
      return k < all.size() ? all[k] : nullptr;
    }
    return failObj("VPI-REL", "vpi_handle: a param assign has vpiLhs and vpiRhs (11.6.12)");
  }
  if (ref->type == vpiDiscipline) {
    buildNatures();
    if (type == vpiPotentialNature || type == vpiFlowNature)
      return natureObj(disciplineNature(n, type == vpiFlowNature));
    return failObj("VPI-REL",
                   "vpi_handle: a discipline has no relationship " + std::to_string(type) + " in an analog run");
  }
  if (ref->type == vpiNature) {
    if (type == vpiParent) return natureObj(natureBase(n));  // none for a base nature: no error
    return failObj("VPI-REL", "vpi_handle: a nature has no relationship " + std::to_string(type) + " (11.6.2)");
  }
  if (type == vpiModule || type == vpiScope) return type == vpiScope ? unit(inst) : module(inst);
  switch (ref->type) {
    case vpiAnalog:
      if (type == vpiStmt) return stmtObj(ast().lhs(NodeId(n)), inst);
      break;
    case vpiContrib:
      if (type == vpiBranch) return accessBranch(unwrapNode(ast().lhs(NodeId(n))), inst);
      if (indirect(n) && (type == vpiLhs || type == vpiRhs)) {  // `V(out): lhs == rhs`
        const NodeId eq(unwrapNode(ast().rhs(NodeId(n))));
        return exprObj(type == vpiLhs ? ast().lhs(eq) : ast().rhs(eq), inst);
      }
      if (type == vpiRhs) return exprObj(ast().rhs(NodeId(n)), inst);
      break;
    case vpiAssignment:
      if (type == vpiLhs) return exprObj(ast().lhs(NodeId(n)), inst);
      if (type == vpiRhs) return exprObj(ast().rhs(NodeId(n)), inst);
      break;
    case vpiIf:
      if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
      if (type == vpiStmt) return stmtObj(ast().rhs(NodeId(n)), inst);
      break;
    case vpiIfElse:
      if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
      if (type == vpiStmt) return stmtObj(ast().pairFirst(ast().rhs(NodeId(n))).v, inst);
      if (type == vpiElseStmt) return stmtObj(ast().pairSecond(ast().rhs(NodeId(n))).v, inst);
      break;
    case vpiWhile:
    case vpiRepeat:
    case vpiEventControl:
      if (type == vpiCondition) return exprObj(ast().lhs(NodeId(n)), inst);
      if (type == vpiStmt) return stmtObj(ast().rhs(NodeId(n)), inst);
      break;
    case vpiSysTaskCall:
      if (type == vpiUserSystf) {
        auto f = findAnalogSystf(tok(ast().mainToken(NodeId(ast().lhs(NodeId(n))))));
        return f ? Vpi::get().systfs()[f->index].handle : nullptr;
      }
      break;
    case vpiAccessFunc:
      if (type == vpiBranch) return accessBranch(n, inst);
      if (type == vpiDiscipline) {
        Obj* br = accessBranch(n, inst);
        return br ? branchDiscipline(static_cast<uint32_t>(br->a - 1)) : nullptr;
      }
      break;
    default: break;
  }
  return failObj("VPI-REL", std::string("vpi_handle: a ") + typeName(ref->type) + " has no relationship " +
                                std::to_string(type) + " in an analog run");
}

void AnalogHost::blockStmts(uint32_t block, uint32_t inst, std::vector<Obj*>& out) {
  for (uint32_t c : ast().list(NodeId(block))) {
    const uint32_t u = unwrapNode(c);
    if (const NodeKind k = kindOf(u); k != NodeKind::Label && k != NodeKind::VarDecl && k != NodeKind::ParamGroup)
      out.push_back(stmtObj(u, inst));
  }
}

bool AnalogHost::synIterate(int32_t type, Obj* ref, std::vector<Obj*>& out) {
  uint32_t n = static_cast<uint32_t>(ref->a), inst = static_cast<uint32_t>(ref->b);
  switch (ref->type) {
    case vpiNature:
      if (type == vpiChild) {
        for (uint32_t d : natureDecls())
          if (natureBase(d) == n) out.push_back(natureObj(d));
        return true;
      }
      if (type == vpiDiscipline) {  // the disciplines that bind it
        buildNatures();
        for (uint32_t d : disciplines_)
          if (disciplineNature(d, false) == n || disciplineNature(d, true) == n) out.push_back(disciplineObj(d));
        return true;
      }
      if (type == vpiParamAssign) return attrIterateOf(n, out), true;
      break;
    case vpiDiscipline:
      if (type == vpiParamAssign) return attrIterateOf(n, out), true;
      break;
    case vpiBegin:
      if (type != vpiStmt) break;
      blockStmts(n, inst, out);
      return true;
    case vpiSysTaskCall:
    case vpiTaskCall:
    case vpiSysFuncCall:
    case vpiFuncCall:
    case vpiAccessFunc: {
      if (type != vpiArgument) break;
      uint32_t call = ref->type == vpiSysTaskCall || ref->type == vpiTaskCall ? ast().lhs(NodeId(n)) : n;
      for (uint32_t a : ast().list(NodeId(call))) out.push_back(exprObj(a, inst));
      return true;
    }
    case vpiOperation: {
      if (type != vpiOperand) break;
      NodeKind k = kindOf(n);
      if (k == NodeKind::Unary)
        out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
      else if (k == NodeKind::Binary) {
        out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
        out.push_back(exprObj(ast().rhs(NodeId(n)), inst));
      } else if (k == NodeKind::Ternary) {
        out.push_back(exprObj(ast().lhs(NodeId(n)), inst));
        out.push_back(exprObj(ast().pairFirst(ast().rhs(NodeId(n))).v, inst));
        out.push_back(exprObj(ast().pairSecond(ast().rhs(NodeId(n))).v, inst));
      }
      return true;
    }
    default: break;
  }
  return fail("VPI-REL", std::string("vpi_iterate: a ") + typeName(ref->type) + " has no relationship " +
                             std::to_string(type) + " in an analog run");
}

int32_t AnalogHost::opType(std::string_view op, NodeKind k) {
  if (k == NodeKind::Ternary) return vpiConditionOp;
  if (k == NodeKind::Unary) {
    if (op == "-") return vpiMinusOp;
    if (op == "+") return vpiPlusOp;
    if (op == "!") return vpiNotOp;
    if (op == "~") return vpiBitNegOp;
    return vpiUndefined;
  }
  static const std::pair<std::string_view, int32_t> table[] = {
      {"+", vpiAddOp},    {"-", vpiSubOp},    {"*", vpiMultOp},    {"/", vpiDivOp},    {"%", vpiModOp},
      {"**", vpiPowerOp}, {"==", vpiEqOp},    {"!=", vpiNeqOp},    {"<", vpiLtOp},     {"<=", vpiLeOp},
      {">", vpiGtOp},     {">=", vpiGeOp},    {"&&", vpiLogAndOp}, {"||", vpiLogOrOp}, {"&", vpiBitAndOp},
      {"|", vpiBitOrOp},  {"^", vpiBitXorOp}, {"<<", vpiLShiftOp}, {">>", vpiRShiftOp}};
  for (auto [t, v] : table)
    if (t == op) return v;
  return vpiUndefined;
}

int32_t AnalogHost::synGet(int32_t prop, Obj* o) {
  uint32_t n = static_cast<uint32_t>(o->a);
  switch (o->type) {
    case vpiContrib: {
      if (prop == vpiDirect) return tok(ast().mainToken(NodeId(n))) != ":";
      bool flow = false;
      if (prop == vpiFlow) return isAccess(unwrapNode(ast().lhs(NodeId(n))), &flow) && flow;
      break;
    }
    case vpiSysTaskCall:
    case vpiSysFuncCall:
      if (prop == vpiUserDefn) {
        uint32_t call = o->type == vpiSysTaskCall ? ast().lhs(NodeId(n)) : n;
        return findAnalogSystf(tok(ast().mainToken(NodeId(call)))) ? 1 : 0;
      }
      break;
    case vpiOperation:
      if (prop == vpiOpType) return opType(tok(ast().mainToken(NodeId(n))), kindOf(n));
      break;
    case vpiConstant:
      if (prop == vpiConstType)
        return kindOf(n) == NodeKind::RealLit     ? vpiRealConst
               : kindOf(n) == NodeKind::StringLit ? vpiStringConst
                                                  : vpiDecConst;
      if (prop == vpiSize)
        return kindOf(n) == NodeKind::RealLit ? 64
               : kindOf(n) == NodeKind::StringLit
                   ? static_cast<int32_t>(8 * (tok(ast().mainToken(NodeId(n))).size() - 2))
                   : 32;
      break;
    default: break;
  }
  if (prop == vpiLineNo && o->type != vpiDiscipline && o->type != vpiNature) {
    SourceLoc loc = c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n))));
    return static_cast<int32_t>(c_.sm.lineCol(loc).line);
  }
  fail("VPI-PROP", std::string("vpi_get: a ") + typeName(o->type) + " has no property " + std::to_string(prop) +
                       " in an analog run");
  return vpiUndefined;
}

bool AnalogHost::synGetStr(int32_t prop, Obj* o, std::string& out) {
  uint32_t n = static_cast<uint32_t>(o->a);
  if (o->type == vpiParameter && (prop == vpiName || prop == vpiFullName)) return out = attrName(n), true;
  if (prop == vpiFile && o->type != vpiDiscipline && o->type != vpiNature)
    return out = c_.sm.path(c_.sm.fileOf(c_.sm.spelling(toks().loc(ast().firstToken(NodeId(n)))))), true;
  if ((o->type == vpiDiscipline || o->type == vpiNature) && (prop == vpiName || prop == vpiFullName))
    return out = std::string(tok(ast().mainToken(NodeId(n)))), true;
  if ((o->type == vpiSysTaskCall || o->type == vpiTaskCall) && prop == vpiName)
    return out = std::string(tok(ast().mainToken(NodeId(ast().lhs(NodeId(n)))))), true;
  if ((o->type == vpiSysFuncCall || o->type == vpiFuncCall || o->type == vpiAccessFunc) && prop == vpiName)
    return out = std::string(tok(ast().mainToken(NodeId(n)))), true;
  if (prop == vpiDecompile) {
    for (uint32_t t = ast().firstToken(NodeId(n)); t <= ast().lastToken(NodeId(n)); ++t) out += tok(t);
    return true;
  }
  return fail("VPI-PROP", std::string("vpi_get_str: a ") + typeName(o->type) + " has no string property " +
                              std::to_string(prop) + " in an analog run");
}

void AnalogHost::synGetValue(Obj* o, p_vpi_value v) {
  uint32_t n = static_cast<uint32_t>(o->a);
  if (o->type == vpiContrib) {
    double x = 0.0;
    if (contribValue(n, static_cast<uint32_t>(o->b), x)) putNumber(v, x, false);
    return;
  }
  if (o->type == vpiParameter)
    n = unwrapNode(ast().lhs(NodeId(n)));
  else if (o->type != vpiConstant) {
    fail("VPI-VALUE",
         std::string("vpi_get_value: the value of a ") + typeName(o->type) + " is not kept in an analog run");
    return;
  }
  std::string text(tok(ast().mainToken(NodeId(n))));
  if (kindOf(n) == NodeKind::StringLit) {
    if (v->format != vpiStringVal && v->format != vpiObjTypeVal) {
      fail("VPI-FORMAT", "vpi_get_value: a string constant reads as vpiStringVal");
      return;
    }
    v->format = vpiStringVal;
    v->value.str = Vpi::get().valueBuf(text.size() >= 2 ? text.substr(1, text.size() - 2) : text);
    return;
  }
  double d = 0.0;
  if (!parseTbNumber(text, d)) d = std::strtod(text.c_str(), nullptr);
  switch (v->format) {
    case vpiObjTypeVal:
      v->format = kindOf(n) == NodeKind::RealLit ? vpiRealVal : vpiIntVal;
      if (v->format == vpiRealVal)
        v->value.real = d;
      else
        v->value.integer = static_cast<PLI_INT32>(d);
      return;
    case vpiRealVal: v->value.real = d; return;
    case vpiIntVal: v->value.integer = static_cast<PLI_INT32>(std::llround(d)); return;
    case vpiDecStrVal: v->value.str = Vpi::get().valueBuf(number("%g", d)); return;
    default:
      fail("VPI-FORMAT",
           "vpi_get_value: a numeric constant of an analog block reads as vpiRealVal, vpiIntVal or vpiDecStrVal");
  }
}

}  // namespace vams::vpi
