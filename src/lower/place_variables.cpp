// Where the variables of a module live (LRM 3.2): in memory if they keep a value from point to point, are arrays, or
// carry a value around a loop; else as SSA values.
#include "lowering.h"

namespace vams {

bool Lowering::assigns(HStmtId s, uint32_t var) {
  VarSet assigned(arena);
  if (s.valid()) loopAssignments(s, true, assigned);
  return assigned.has(var);
}

// What the loops of statement `s` assign (`inLoop`: the statement is in one).
void Lowering::loopAssignments(HStmtId s, bool inLoop, VarSet& into) {
  uint32_t a = h.stmts.at<HModule::SA>(s.v), bb = h.stmts.at<HModule::SB>(s.v), c = h.stmts.at<HModule::SC>(s.v);
  switch (h.stmts.at<HModule::SKind>(s.v)) {
    case HStmtKind::Block:
      for (uint32_t i = 0; i < h.extra[a]; ++i) loopAssignments(HStmtId(h.extra[a + 1 + i]), inLoop, into);
      break;
    case HStmtKind::Assign:
      if (inLoop) into.insert(a);
      outputsOf(HExprId(bb), inLoop, into);
      break;
    case HStmtKind::AssignIndex:
      if (inLoop) into.insert(a);
      outputsOf(HExprId(bb), inLoop, into);
      outputsOf(HExprId(c), inLoop, into);
      break;
    case HStmtKind::If:
      outputsOf(HExprId(a), inLoop, into);
      loopAssignments(HStmtId(bb), inLoop, into);
      if (c != kNone32) loopAssignments(HStmtId(c), inLoop, into);
      break;
    case HStmtKind::Event: loopAssignments(HStmtId(bb), inLoop, into); break;
    case HStmtKind::While:
      outputsOf(HExprId(a), true, into);
      loopAssignments(HStmtId(bb), true, into);
      break;
    case HStmtKind::Contribute: outputsOf(HExprId(bb), inLoop, into); break;
    case HStmtKind::SysTask:
      for (uint32_t i = 0; i < h.extra[bb]; ++i) outputsOf(HExprId(h.extra[bb + 1 + i]), inLoop, into);
      break;
    default: break;
  }
}

// A call inside a loop assigns its `output` arguments there: those of an analog
// function, the variables a system function fills ($fgets, $sscanf, ...) and the seed
// of a random function. Calls anywhere in the expression count.
void Lowering::outputsOf(HExprId e, bool inLoop, VarSet& into) {
  if (!inLoop || !e.valid()) return;
  HOp op = h.op(e);
  if (op == HOp::UserCall) {
    const HFunction& f = h.functions[h.a(e)];
    uint32_t cell = 0;
    for (uint32_t i = 0; i < f.args.size(); ++i)
      for (uint32_t k = 0; k < h.vars[f.args[i].var].count; ++k) {
        HExprId actual(h.extra[h.b(e) + 1 + cell++]);
        if (f.args[i].dir != PortDir::Input && (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
          into.insert(h.a(actual));
      }
  }
  if (op == HOp::Call) {
    Builtin bi = static_cast<Builtin>(h.a(e));
    for (uint32_t i = 0; i < h.extra[h.b(e)]; ++i) {
      HExprId actual(h.extra[h.b(e) + 1 + i]);
      ArgKind kind = builtinArgKind(bi, i);
      if ((isOutput(kind) || kind == ArgKind::Seed) && actual.valid() &&
          (h.op(actual) == HOp::VarRef || h.op(actual) == HOp::VarIndex))
        into.insert(h.a(actual));
    }
  }
  switch (op) {
    case HOp::Call:
    case HOp::UserCall:
      for (uint32_t i = 0; i < h.extra[h.b(e)]; ++i) outputsOf(HExprId(h.extra[h.b(e) + 1 + i]), inLoop, into);
      break;
    case HOp::Select:
      outputsOf(HExprId(h.a(e)), inLoop, into);
      outputsOf(HExprId(h.extra[h.b(e)]), inLoop, into);
      outputsOf(HExprId(h.extra[h.b(e) + 1]), inLoop, into);
      break;
    case HOp::VarIndex: outputsOf(HExprId(h.b(e)), inLoop, into); break;
    default:
      if (info(op).shape == HShape::Unary) outputsOf(HExprId(h.a(e)), inLoop, into);
      if (info(op).shape == HShape::Binary) {
        outputsOf(HExprId(h.a(e)), inLoop, into);
        outputsOf(HExprId(h.b(e)), inLoop, into);
      }
      break;
  }
}

// The scalar variables the loop `s` assigns that are SSA values where it stands: `found`
// carry a value from turn to turn or out of the loop, `local` do not.
void Lowering::loopVariables(HStmtId s, ArenaVec<uint32_t>& found, ArenaVec<uint32_t>& local) {
  VarSet assigned(arena);
  loopAssignments(s, true, assigned);
  assigned.each([&](uint32_t v) {
    if (!inMemory[v]) (memoryOf[v] != kNone32 && (!carried || carried->carried(s, v)) ? found : local).push_back(v);
  });
}

uint32_t Lowering::addMemory(uint32_t v) {
  AmirModule::MemoryVar mv{h.vars[v].name, h.vars[v].type, out.memoryCells(), h.vars[v].count, {}};
  const ConstValue& init = h.vars[v].init;
  auto cellValue = [&](const ConstValue& cv) {
    return cv.type == Type::String ? static_cast<double>(internString(withoutNul(strings.str(cv.s))))
           : cv.isNumeric()        ? cv.asReal()
                                   : 0.0;
  };
  if (!h.vars[v].inits.empty()) {  // real x[0:1] = '{1, 2}: per cell
    for (uint32_t k = 0; k < mv.count; ++k)
      mv.init.push_back(k < h.vars[v].inits.size() ? cellValue(h.vars[v].inits[k]) : 0.0);
    if (h.vars[v].type == Type::String) internString("");
  } else if (init.type == Type::String) {
    mv.init.assign(mv.count, cellValue(init));
  } else if (init.isNumeric()) {
    mv.init.assign(mv.count, init.asReal());
  }
  out.memory.push_back(std::move(mv));
  return static_cast<uint32_t>(out.memory.size() - 1);
}

uint32_t Lowering::internString(std::string_view text) {
  // entry 0 is "": what a string variable holds before it is assigned
  if (out.strings.empty()) out.strings.emplace_back();
  for (uint32_t i = 0; i < out.strings.size(); ++i)
    if (out.strings[i] == text) return i;
  out.strings.emplace_back(text);
  return static_cast<uint32_t>(out.strings.size() - 1);
}

// Does a statement of the analog block itself (not one inside an `if`, a loop, an event) assign
// every variable before the first expression that reads it? Expressions are numbered in source
// order, so one pass over them tells. Most small models are like this; for any other one
// ReadBeforeAssigned finds out which variables are not.
bool Lowering::assignedFirst() {
  if (!h.functions.empty() || h.processes.size() != 1 || h.processes[0].kind != ProcessKind::Analog) return false;
  ArenaVec<uint32_t> since(arena, h.vars.size(), kNone32);  // the expression a variable is assigned first
  const uint32_t body = h.processes[0].body.v;
  if (h.stmts.at<HModule::SKind>(body) != HStmtKind::Block) return false;
  const uint32_t* list = &h.extra[h.stmts.at<HModule::SA>(body)];
  for (uint32_t i = 1; i <= list[0]; ++i)
    if (h.stmts.at<HModule::SKind>(list[i]) == HStmtKind::Assign) {
      uint32_t& at = since[h.stmts.at<HModule::SA>(list[i])];
      at = std::min(at, h.stmts.at<HModule::SB>(list[i]));
    }
  const HOp* op = h.exprs.col<HModule::EOp>();
  const uint32_t* a = h.exprs.col<HModule::EA>();
  for (uint32_t e = 0; e < h.exprs.size(); ++e)
    if (op[e] == HOp::VarRef && since[a[e]] >= e) return false;
  return true;
}

void Lowering::placeVariables() {
  internString("");  // string handle 0 is "": what a string variable holds before it is assigned
  if (h.vars.empty()) return;
  inMemory.assign(h.vars.size(), 0);
  VarSet persistent(arena), looped(arena);
  if (!assignedFirst()) {
    ReadBeforeAssigned scan(arena, h, pool, persistent);
    for (const HProcess& p : h.processes)
      if (p.kind == ProcessKind::Analog) scan.scan(p.body);
  }
  bool loops = false;  // what a loop assigns is only looked for where there is one
  for (HStmtKind k : h.stmts.column<HModule::SKind>()) loops |= k == HStmtKind::While;
  for (const HProcess& p : h.processes)
    if (p.kind == ProcessKind::Analog && loops) loopAssignments(p.body, false, looped);
  if (loops) {
    carried.emplace(arena, h, [this](HExprId e, double& v) { return known(e, v); });
    VarSet live(arena);  // read after the evaluation
    for (uint32_t v = 0; v < h.vars.size(); ++v)
      if (persistent.has(v) || h.vars[v].output || h.vars[v].isArray) live.insert(v);
    for (size_t k = h.processes.size(); k-- > 0;)
      if (h.processes[k].kind == ProcessKind::Analog) carried->scan(h.processes[k].body, live);
    for (const HFunction& f : h.functions) {
      if (!f.body.valid()) continue;
      VarSet after(arena);
      after.insert(f.result);
      for (const auto& arg : f.args)
        if (arg.dir != PortDir::Input) after.insert(arg.var);
      carried->scan(f.body, after);
    }
    looped.each([&](uint32_t v) { inMemory[v] = h.vars[v].isArray || carried->carriedByAny(v); });
  }
  memoryOf.assign(h.vars.size(), kNone32);
  for (uint32_t v = 0; v < h.vars.size(); ++v) {
    if (h.vars[v].function != kNone32) continue;  // placed per call, when the call is inlined
    if (h.vars[v].isArray) inMemory[v] = 1;
    // an output variable: observable after the evaluation
    if (!persistent.has(v) && !inMemory[v] && !h.vars[v].output) continue;
    memoryOf[v] = addMemory(v);
    out.memory.back().retained = persistent.has(v) || h.vars[v].isArray;
    inMemory[v] = h.vars[v].isArray;
    if (h.vars[v].output)
      out.outputs.push_back(AmirModule::OutputVar{h.vars[v].name, h.vars[v].desc, h.vars[v].units, memoryOf[v]});
  }
}

}  // namespace vams
