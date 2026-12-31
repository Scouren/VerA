// The digital simulator: elaboration. The design is built by the language-neutral
// elaborator (src/elab/); this binds its Items into run-time objects: processes,
// continuous assignments, port connections, primitives (digital_stmt.cpp, digital_ports.cpp, digital_gates.cpp).
#include "digital_sim.h"
#include "vams/dig/operands.h"

namespace vams::dig {

Sim::Sim(const Ast& a, const TokenStream& t, const SourceManager& s, StringInterner& st, const TokenValues& tv,
         const DigitalRunOptions& o, DiagSink& d, std::string& output, const elab::Options& eo)
    : elab::ParamsetElab(a, t, s, st, tv, eo, d), Kernel(Elaborator::design, st, output), options(o) {
  eventBudget = o.eventBudget;
  if (o.verify) verifier = verifyOrEnd;
  elabOptions.delayMode = o.delayMode;
  vamsFormats = eo.analogMath;  // Verilog-AMS
  plusargs = o.plusargs;
  fio.workDir = o.workDir;
  fio.sourceDir = o.sourceDir;
  strictTop = true;
  hideUnnamedGen = true;  // 12.4.2: names in an unnamed generate block are not reachable from outside it
}

bool Sim::elaborate() {
  if (options.vpi) vpiCreate();
  Elaborator::elaborate();
  if (!built) return false;
  bindBehaviour();
  return !diags.hasErrors();
}

// ---- the Kernel's questions about the syntax -----------------------------------------------------------
void Sim::report(Severity s, uint32_t node, const std::string& what) {
  DiagId id = s == Severity::Error ? DiagId::RunError : DiagId::RunWarning;
  if (node)
    diags.report(id, span(node)).arg(what);
  else
    diags.report(id).arg(what);
  if (vpi && s == Severity::Error) vpiRunError(node, what);  // cbError (IEEE 1364-2005 27.33.3)
}

void Sim::reportNoProgress(uint32_t node) {
  diags.report(DiagId::RunNoProgress, span(node))
      .arg(static_cast<long long>(eventBudget))
      .arg(static_cast<long long>(now));
}

bool Sim::isStringLiteral(uint32_t node) {
  return node && kind(node) == NodeKind::StringLit;
}

std::string Sim::nodeText(uint32_t node) {
  std::string text;
  for (uint32_t t = ast.firstToken(NodeId(node)); t <= ast.lastToken(NodeId(node)); ++t) text += tokText(t);
  return text;
}

// The lines the scope is written on, numbered; text of a protected envelope stays hidden (28.3).
std::string Sim::scopeText(uint32_t scope) {
  uint32_t node = scopes[scope].defNode;
  if (!node) return "";
  auto loc = [&](uint32_t tok) {
    SourceLoc l = ts.loc(tok);
    while (const ExpansionInfo* x = sm.expansion(l)) l = x->callBegin;
    return l;
  };
  uint32_t first = ast.firstToken(NodeId(node)), end = ast.lastToken(NodeId(node));
  if (kind(node) == NodeKind::Module && first > 0) first = std::min(first, ast.mainToken(NodeId(node)) - 1);
  {  // the closing keyword is not part of the node
    NodeKind nk = kind(node);
    TK want = nk == NodeKind::Module         ? TK::KwEndmodule
              : nk == NodeKind::FunctionDecl ? TK::KwEndfunction
              : nk == NodeKind::TaskDecl     ? TK::KwEndtask
                                             : TK::Eof;
    uint32_t t = end;
    if (want != TK::Eof)
      while (t + 1 < ts.size() && tokKind(t) != want) ++t;
    else if (t + 1 < ts.size() && (tokKind(t + 1) == TK::KwEnd || tokKind(t + 1) == TK::KwJoin) &&
             tokKind(t) != TK::KwEnd && tokKind(t) != TK::KwJoin)
      ++t;
    end = t;
  }
  SourceLoc a = loc(first), b = loc(end);
  if (sm.protectedEnvelope(a).valid()) return "    (protected)\n";
  if (sm.fileOf(a) != sm.fileOf(b)) b = a;
  std::string_view text = sm.text(sm.fileOf(a));
  size_t p = sm.offsetOf(a), stop = text.find('\n', sm.offsetOf(b));
  p = p == 0 ? 0 : text.rfind('\n', p - 1) == std::string_view::npos ? 0 : text.rfind('\n', p - 1) + 1;
  if (stop == std::string_view::npos) stop = text.size();
  std::string out;
  uint32_t line = sm.lineCol(a).line;
  while (p < stop) {
    size_t e = std::min(text.find('\n', p), stop);
    std::string number = std::to_string(line++);
    out += std::string(number.size() < 5 ? 5 - number.size() : 0, ' ') + number + "  " +
           std::string(text.substr(p, e - p)) + "\n";
    p = e + 1;
  }
  return out;
}

bool Sim::printtimescaleName(uint32_t scope, uint32_t node, uint32_t& found, std::string& name) {
  found = kNone32;
  if (lookupHier(scope, node, &found, true).kind == Entity::None || found == kNone32) return false;
  name = scopes[found].path + "." + std::string(identName(tokText(ast.mainToken(NodeId(node)))));
  return true;
}

bool Sim::ensureCompiled(uint32_t rid, uint32_t node) {
  if (rrt(rid).compiling) {
    runTimeError(node, "function `" + std::string(symText(routines[rid].name)) +
                           "` is called while its own body is being bound");
    return false;
  }
  uint32_t savedRoutine = currentRoutine;
  bool savedFn = inFunction, savedConst = constantContext, savedImplicit = implicitNetsAllowed;
  constantContext = false;
  implicitNetsAllowed = false;
  compileRoutine(rid);
  currentRoutine = savedRoutine;
  inFunction = savedFn;
  constantContext = savedConst;
  implicitNetsAllowed = savedImplicit;
  return rrt(rid).compiled;
}

void Sim::pathOntoPort(uint32_t port) {
  const uint32_t net = rep(port), scope = objects[port].scope;
  auto inside = [&](uint32_t s) {
    return within(s, scope);
  };
  if (net >= objDrivers.size() || std::none_of(objDrivers[net].begin(), objDrivers[net].end(),
                                               [&](uint32_t d) { return inside(drivers[d].scope); }))
    return;
  Object own = objects[port];
  own.isPort = false;
  own.dir = elab::PortDir::None;
  own.net = NetType::Wire;
  uint32_t o = static_cast<uint32_t>(objects.size());
  objects.push_back(own);
  ort(o) = ObjRt{};
  objDrivers.resize(objects.size());
  if (watchers.size() < objects.size()) watchers.resize(objects.size());
  std::erase_if(objDrivers[net], [&](uint32_t d) {
    if (!inside(drivers[d].scope)) return false;
    drivers[d].obj = o;
    objDrivers[o].push_back(d);
    return true;
  });
  const uint32_t lval = wholeLval(port, own.node);
  Expr e;
  e.op = EOp::Read;
  e.a = o;
  e.width = own.width;
  e.node = own.node;
  exprs.push_back(e);
  for (ContAssign& a : assigns)
    if (a.pathOut == port) a.pathInside = true;
  makeContAssign(scope, lval, static_cast<uint32_t>(exprs.size() - 1), own.node);
  assigns.back().isPort = true;
  assigns.back().pathOut = port;
}

// 14.2.1, 14.5: a module path destination has one driver inside the module.
void Sim::checkPathDestinations() {
  for (auto& [port, ids] : portPaths) {
    uint32_t o = rep(port);
    if (objects[o].kind != ObjKind::Net || o >= objDrivers.size()) continue;
    std::vector<uint32_t> perBit(objects[o].width, 0);
    size_t inside = 0;
    for (uint32_t d : objDrivers[o]) {
      if (objects[port].dir == elab::PortDir::Inout && !within(drivers[d].scope, objects[port].scope))
        continue;  // one net with its actual
      for (uint32_t b = 0; b < drivers[d].width; ++b) {
        int64_t at = drivers[d].lo + b;
        if (at >= 0 && at < int64_t(perBit.size()))
          inside = std::max<size_t>(inside, ++perBit[static_cast<size_t>(at)]);
      }
    }
    if (inside > 1)
      errTok(DiagId::DigNotAllowed, objects[port].declTok)
          .arg("`" + std::string(symText(objects[port].name)) + "` with " + std::to_string(inside) + " drivers")
          .arg("as a module path destination: it has one driver inside the module (IEEE 1364-2005 14.5)");
  }
}

// A module path delays what the module drives onto the net of its destination: through a net of
// its own for the drivers. An inout port is one net with its actual (12.3.9.3); for an output
// port the delay is that of the connection, unless something looks at the port itself.
void Sim::delayPathPorts() {
  if (portPaths.empty()) return;
  std::vector<uint32_t> reads(objects.size(), 0);
  for (const Expr& e : exprs)
    if ((e.op == EOp::Read || e.op == EOp::ReadElem) && e.a < reads.size()) ++reads[e.a];
  for (const ContAssign& a : assigns)
    if (a.isPort && a.pathOut != kNone32 && a.pathOut < reads.size() && exprs[a.expr].op == EOp::Read &&
        exprs[a.expr].a == a.pathOut)
      --reads[a.pathOut];
  bool dumped = vpi != nullptr;
  for (const Code& c : codes)
    for (const Instr& in : c.ins)
      if (in.op == SOp::SysTask && !(in.a & kUserSys))
        if (Sys t = static_cast<Sys>(in.a); t == Sys::Dumpvars || t == Sys::Dumpports || t == Sys::Showvars)
          dumped = true;
  for (uint32_t port = 0, n = static_cast<uint32_t>(objects.size()); port < n; ++port) {
    if (!objects[port].isPort || objects[port].kind != ObjKind::Net || !portPaths.count(port)) continue;
    if (objects[port].dir == elab::PortDir::Inout ||
        (objects[port].dir == elab::PortDir::Output && (dumped || reads[port])))
      pathOntoPort(port);
  }
}

// An input port that its own module drives is not turned into an inout, which 12.3.8 allows, so it asks for a warning: the
// value stays inside. A pull is a common way to say what an open input is.
void Sim::checkDrivenInputs() {
  std::unordered_set<uint32_t> pulls, told;
  for (const dig::Gate& g : gates)
    if (g.kind == dig::GateKind::Pullup || g.kind == dig::GateKind::Pulldown)
      pulls.insert(g.outDrivers.begin(), g.outDrivers.end());
  for (uint32_t i = 0; i < objDrivers.size(); ++i) {
    const Object& o = objects[i];
    if (!o.isPort || o.dir != elab::PortDir::Input || objDrivers[i].size() < 2 ||
        inConnectModule(o.scope))  // (its input port is where it gives the receivers their value: Verilog-AMS 9.22)
      continue;
    const uint32_t parent = scopes[moduleOfScope(o.scope)].parent;
    if (parent == kNone32) continue;
    const uint32_t outside = moduleOfScope(parent);
    const bool inside = std::ranges::any_of(
        objDrivers[i], [&](uint32_t d) { return moduleOfScope(drivers[d].scope) != outside && !pulls.contains(d); });
    if (inside && told.insert(o.declTok).second)
      errTok(DiagId::DigWarning, o.declTok)
          .arg("the input port `" + std::string(symText(o.name)) +
               "` is driven by its own module too: the net outside does not see it (IEEE 1364-2005 12.3.8; an `inout` "
               "port "
               "does both)");
  }
}

// A uwire net has one driver (4.6.5).
void Sim::checkUwires() {
  for (uint32_t i = 0; i < objects.size() && i < objDrivers.size(); ++i) {
    if (objects[i].kind != ObjKind::Net || objects[i].net != NetType::Uwire || objDrivers[i].size() < 2) continue;
    std::vector<uint32_t> perBit(size_t(objects[i].width) * objects[i].count, 0);
    uint32_t second = kNone32;  // the first driver that meets another one
    for (uint32_t d : objDrivers[i])
      for (uint32_t b = 0; b < drivers[d].width; ++b) {
        size_t at = size_t(drivers[d].elem) * objects[i].width + static_cast<size_t>(drivers[d].lo + b);
        if (int64_t(drivers[d].lo) + b >= 0 && at < perBit.size())
          if (++perBit[at] > 1 && second == kNone32) second = d;
      }
    if (second == kNone32) continue;
    uint32_t where = 0;  // the continuous assignment that drives it
    for (const ContAssign& a : assigns)
      if (!a.isPort && std::find(a.drivers.begin(), a.drivers.end(), second) != a.drivers.end()) where = a.node;
    (where ? err(DiagId::DigDeclRule, where) : errTok(DiagId::DigDeclRule, objects[i].declTok))
        .arg(symText(objects[i].name))
        .arg("a uwire net accepts a single driver (IEEE 1364-2005 4.6.5)");
  }
}

// Net delays (7.14); a delay in a net declaration assignment is one too (6.1.3).
void Sim::bindNetDelays() {
  for (uint32_t i = 0; i < objects.size(); ++i) {
    const Object& o = objects[i];
    if (o.kind != ObjKind::Net || ort(i).alias != kNone32) continue;
    NetDelayRt d;
    if (o.delayNode != 0 && !o.initialised) {
      d.scope = o.delayScope;
      d.n = static_cast<uint8_t>(delayExprs(o.delayScope, o.delayNode, d.delay));
    }
    if (o.net == NetType::Trireg) {
      const Scope& m = scopes[moduleOfScope(o.scope)];
      if (o.delayNode != 0 &&
          m.delayMode != 0) {  // a decay time is no propagation delay: every `delay_mode_* leaves it
        uint32_t own[3] = {kNone32, kNone32, kNone32};
        uint32_t n = delayExprs(o.delayScope, o.delayNode, own, false);
        if (n < 3)
          d.delay[2] = kNone32;
        else
          d.delay[2] = own[2], d.scope = o.delayScope, d.n = 3;
      } else if (m.decayTime >= 0.0 && d.n < 3) {  // `default_decay_time (Annex D.1)
        if (d.n == 1) d.delay[1] = d.delay[0];
        if (d.n == 0) d.scope = o.scope;
        d.delay[2] = addRealConst(m.decayTime, o.node), d.n = 3;
      }
    }
    if (d.n) netDelays[i] = d;
  }
}

// `wire w = expr;` (6.1.1)
void Sim::bindNetInit(const elab::Item& p) {
  uint32_t init = ast.list(NodeId(p.node)).back();
  const uint32_t lval = wholeLval(p.aux, p.node);
  uint32_t expr = bindAssignRhs(p.scope, init, lvals[lval].width, objects[p.aux].kind == ObjKind::Real);
  uint8_t s0 = 6, s1 = 6;
  if (p.aux2 != 0) strengthOf(p.aux2, s0, s1);
  makeContAssign(p.scope, lval, expr, p.node, s0, s1);
  // The declaration's delay is this assignment's, not a net delay (6.1.3).
  if (objects[p.aux].delayNode) {
    ContAssign& a = assigns.back();
    a.delays = static_cast<uint8_t>(delayExprs(objects[p.aux].delayScope, objects[p.aux].delayNode, a.delay));
  }
}

void Sim::bindBehaviour() {
  for (size_t i = 0; i < design.items.size(); ++i) {
    elab::Item p = design.items[i];
    switch (p.kind) {
      case elab::Item::Process:
      case elab::Item::Assign:
      case elab::Item::Gate:
      case elab::Item::Specify: bindItem(p.scope, p.node); break;
      case elab::Item::UdpInstance: {
        uint32_t body = p.aux2 ? p.aux2 : ast.rhs(NodeId(p.node));
        if (kind(body) == NodeKind::InstanceBodies)
          for (uint32_t b : ast.list(NodeId(body))) bindUdpInstance(p.scope, p.node, b, p.aux);
        else
          bindUdpInstance(p.scope, p.node, body, p.aux);
        break;
      }
      case elab::Item::ModuleInstance: bindPortConnections(p.scope, p.aux); break;
      case elab::Item::NetInit: bindNetInit(p); break;
      case elab::Item::VarInit:
        compileProcess(p.scope, p.node);  // reg r = expr;  is  initial r = expr;
        break;
      case elab::Item::Analog: err(DiagId::DigUnsupported, p.node).arg("an analog block (Verilog-AMS)"); break;
      case elab::Item::Other:
        err(DiagId::DigUnsupported, p.node).arg("this construct (`" + std::string(info(kind(p.node)).dumpName) + "`)");
        break;
    }
  }
  orderProcesses();
  for (uint32_t r = 0; r < routines.size(); ++r)
    if (!routines[r].analog) compileRoutine(r);
  checkDrivenInputs();
  markConnectModules();  // before the input ports collapse: receiver segregation rewires some (Verilog-AMS 9.22.6)
  collapseInputPorts();
  checkPathDestinations();
  delayPathPorts();
  checkUwires();
  bindNetDelays();
}

}  // namespace vams::dig
