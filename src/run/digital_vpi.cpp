// The digital VPI host (digital_vpi.h): its life, the calls of an application's system tasks and functions (IEEE
// 1364-2005 26.6.19, 27.34), vpi_control (27.5), and what Sim asks of it.
#include "digital_vpi.h"

namespace vams::dig {

// vpi_control (27.5)
int32_t Sim::VpiHost::control(int32_t op, va_list ap) {
  switch (op) {
    case vpiStop:
    case vpiFinish: {
      s.endRun(va_arg(ap, int32_t), op == vpiStop, s.curScope < s.scopes.size() ? s.curScope : 0);
      s.sched.stop();
      return 1;
    }
    case vpiSetInteractiveScope: {  // 27.5: the interactive scope; cbInteractiveScopeChange
      vpiHandle h = va_arg(ap, vpiHandle);
      if (!h || !V().valid(h, "vpi_control"))
        return fail("VPI-CONTROL", "vpi_control: vpiSetInteractiveScope needs a scope handle") ? 1 : 0;
      Obj* o = V().obj(h);
      if (!isScopeType(o->type))
        return fail("VPI-CONTROL",
                    "vpi_control: vpiSetInteractiveScope needs a scope (a module, task, function, named block or "
                    "generate scope)")
                   ? 1
                   : 0;
      s.interactiveScope = static_cast<uint32_t>(o->a);
      V().eachCallback([&](vpi::Callback& cb) {
        if (cb.data.reason == cbInteractiveScopeChange) V().fire(cb, o, nullptr, nullptr);
      });
      return 1;
    }
    case vpiReset: {  // 12.36: stop_value, reset_value, diagnostic_level, as $reset (IEEE 1364-2005 C.7)
      int32_t stopValue = va_arg(ap, int32_t), resetValue = va_arg(ap, int32_t), diag = va_arg(ap, int32_t);
      (void)stopValue;  // no interactive mode: an application that asks goes on at once
      if (V().composite() || !s.resetRun(1, resetValue, diag, s.curScope < s.scopes.size() ? s.curScope : 0))
        return fail("VPI-CONTROL",
                    "vpi_control: vpiReset restarts only a digital design run on its own (not a mixed-signal run)")
                   ? 1
                   : 0;
      s.sched.stop();
      return 1;
    }
    default: return fail("VPI-CONTROL", "vpi_control: " + std::to_string(op) + " is not an operation") ? 1 : 0;
  }
}

Sim::~Sim() {
  if (vpi) Vpi::get().detachHost(vpi);
  delete vpi;
}

void Sim::vpiCreate() {
  vpi = new VpiHost(*this);
  vpiOn = true;
  fio.vpiChannels = true;
  fio.toStdout = [](std::string_view text) {
    std::fwrite(text.data(), 1, text.size(), stdout);
  };
}

const elab::Elaborator::UserSys* Sim::userSystf(std::string_view name) {
  if (!vpi) return nullptr;
  std::vector<vpi::Systf>& list = Vpi::get().systfs();
  for (uint32_t i = 0; i < list.size(); ++i) {
    const vpi::Systf& f = list[i];
    if (f.analog || f.name != name) continue;
    const size_t number = static_cast<size_t>(std::ranges::find(vpi->userSystf, i) - vpi->userSystf.begin());
    if (number == vpi->userSystf.size()) {
      vpi->userSystf.push_back(i);
      UserSys& u = vpi->userInfo.emplace_back();
      u.index = static_cast<uint32_t>(number);
      u.isFunction = f.isFunction();
      switch (f.funcType()) {
        case vpiRealFunc: u.width = 64, u.flags = EF_Real | EF_Signed; break;
        case vpiTimeFunc: u.width = 64, u.flags = 0; break;
        case vpiSizedFunc:
        case vpiSizedSignedFunc: {
          int32_t w = f.width;
          if (f.d.sizetf) {
            std::fflush(stdout);
            w = f.d.sizetf(f.d.user_data);
            std::fflush(stdout);
          }
          u.width = w > 0 ? static_cast<uint32_t>(w) : 32;
          u.flags = f.funcType() == vpiSizedSignedFunc ? EF_Signed : 0;
          break;
        }
        default: u.width = 32, u.flags = EF_Signed; break;
      }
    }
    return &vpi->userInfo[number];
  }
  // 27.33.3 cbUnresolvedSystf: a name nobody knows; the application may register it now.
  if (elab::sysTaskId(name) == kNone32 && elab::sysFuncId(name) == kNone32 &&
      vpi->unresolved.insert(std::string(name)).second && Vpi::get().fireUnresolved(std::string(name)))
    return userSystf(name);
  return nullptr;
}

void Sim::userCallSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t expr) {
  if (!vpi) return;
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto it = vpi->siteOf.find(key);
  uint32_t site;
  if (it == vpi->siteOf.end()) {
    site = static_cast<uint32_t>(vpi->sites.size());
    VpiHost::Site st;
    st.scope = scope, st.node = node, st.systf = vpi->userSystf[index];
    vpi->sites.push_back(st);
    vpi->siteOf[key] = site;
  } else {
    site = it->second;
  }
  VpiHost::Site& st = vpi->sites[site];
  st.expr = expr;
  st.args = exprs[expr].b;
  const vpi::Systf& f = Vpi::get().systfs()[st.systf];
  st.ret.isReal = f.funcType() == vpiRealFunc;
  st.ret.v = LogicVec(exprs[expr].width);
  vpi->exprSite[expr] = site;
}

uint32_t Sim::vpiTaskSite(uint32_t scope, uint32_t node, uint32_t index, uint32_t args) {
  uint64_t key = (uint64_t(scope) << 32) | node;
  auto it = vpi->siteOf.find(key);
  if (it != vpi->siteOf.end()) {
    vpi->sites[it->second].args = args;
    return it->second;
  }
  uint32_t site = static_cast<uint32_t>(vpi->sites.size());
  VpiHost::Site st;
  st.scope = scope, st.node = node, st.systf = vpi->userSystf[index], st.args = args;
  vpi->sites.push_back(st);
  vpi->siteOf[key] = site;
  return site;
}

void Sim::vpiEndOfCompile() {
  Vpi& v = Vpi::get();
  v.attach(vpi);
  // From here on applications bind expressions while others are evaluated.
  exprs.keepOld(), extra.keepOld(), consts.keepOld(), realConsts.keepOld(), lvals.keepOld();
  if (v.restarting) {  // after vpiReset: the callbacks on objects again, on this run's design
    v.restarting = false;
    // What the ended run had made for the application alone is gone: expressions it bound, frames, inter-module paths.
    v.forget([&](const Obj& o) {
      return o.type == vpiFrame || o.type == vpiInterModPath || o.type == vpiSchedEvent || o.frame ||
             (vpi->isExprHandle(&o) && o.a >= exprs.size());
    });
    v.eachCallback([&](vpi::Callback& cb) {
      int32_t r = cb.data.reason;
      if (cb.data.obj && v.obj(cb.data.obj)->freed)
        cb.removed = true;
      else if (r == cbValueChange || r == cbStmt || r == cbForce || r == cbRelease || r == cbAssign ||
               r == cbDeassign || r == cbDisable)
        vpi->addCallback(cb);
    });
    v.clearError();
    v.userdata.clear();  // 27.13, 27.31: gone after a reset
    for (VpiHost::Site& st : vpi->sites) st.compiled = true;
    v.fireReason(cbEndOfReset);
    return;
  }
  // compiletf: once per call of a system task or function in the elaborated design (27.34).
  for (uint32_t i = 0; i < vpi->sites.size(); ++i) {
    VpiHost::Site& st = vpi->sites[i];
    if (st.compiled) continue;
    st.compiled = true;
    const vpi::Systf& f = v.systfs()[st.systf];
    if (!f.d.compiletf) continue;
    vpi->callStack.push_back(i);
    vpi->inCompiletf = true;
    std::fflush(stdout);
    f.d.compiletf(f.d.user_data);
    std::fflush(stdout);
    vpi->inCompiletf = false;
    vpi->callStack.pop_back();
  }
  v.fireReason(cbEndOfCompile);
}

bool Sim::vpiCalls(bool elaborated) const {
  return vpi && !(vpi->sites.empty() && Vpi::get().silent(elaborated));
}

void Sim::vpiRunError(uint32_t node, const std::string& what) {
  std::string file;
  int32_t line = 0;
  if (node) vpi->where(ast.firstToken(NodeId(node)), file, line);
  if (Vpi::get().runError(vpiError, "RUN", what, file, line) > 0) errorTaken = true;  // the application took it
}

void Sim::vpiStartOfSimulation() {
  if (Vpi::get().resetRequested) {  // a run after vpiReset: the simulation started once
    Vpi::get().resetRequested = false;
    return;
  }
  Vpi::get().fireReason(cbStartOfSimulation);
  if (Vpi::get().endRequested) finished = true;
}

void Sim::vpiEndOfSimulation() {
  if (Vpi::get().resetRequested) return;  // vpiReset: the run goes on in a new one
  std::fflush(stdout);
  Vpi::get().fireReason(cbEndOfSimulation);
  std::fflush(stdout);
}

Value Sim::vpiCallFunction(uint32_t expr) {
  const Expr e = exprs[expr];
  uint32_t idx = e.a & ~kUserSys;
  uint32_t site = kNone32;
  if (auto it = vpi->exprSite.find(expr); it != vpi->exprSite.end()) site = it->second;
  if (site == kNone32)
    for (uint32_t i = 0; i < vpi->sites.size(); ++i)
      if (vpi->sites[i].node == e.node && vpi->sites[i].expr != kNone32) site = i;
  const vpi::Systf& f = Vpi::get().systfs()[vpi->userSystf[idx]];
  if (site == kNone32) return Value{LogicVec::filled(e.width, Bit::X), 0.0, f.funcType() == vpiRealFunc};
  auto zero = [&] {  // 27.32: the value of a call whose calltf puts none
    Value z;
    z.isReal = f.funcType() == vpiRealFunc;
    z.v = LogicVec(e.width);
    return z;
  };
  // of a call this one is inside of (a function that calls itself through the design)
  Value outer = vpi->sites[site].ret;
  vpi->sites[site].ret = zero();
  if (f.d.calltf) {
    vpi->callStack.push_back(site);
    uint32_t savedScope = curScope;
    std::fflush(stdout);
    f.d.calltf(f.d.user_data);
    std::fflush(stdout);
    curScope = savedScope;
    vpi->callStack.pop_back();
  }
  Value result = vpi->sites[site].ret;
  if (std::ranges::contains(vpi->callStack, site)) vpi->sites[site].ret = outer;
  return result;
}

void Sim::vpiCallTask(const Instr& in) {
  uint32_t site = in.c;
  const vpi::Systf& f = Vpi::get().systfs()[vpi->sites[site].systf];
  if (!f.d.calltf) return;
  vpi->callStack.push_back(site);
  uint32_t savedScope = curScope;
  std::fflush(stdout);
  f.d.calltf(f.d.user_data);
  std::fflush(stdout);
  curScope = savedScope;
  vpi->callStack.pop_back();
}

void Sim::vpiExecute(const Event& ev) {
  if (ev.kind != Event::VpiPut) return;
  VpiHost::Put* due = vpi->livePut(ev.a, ev.b);
  if (!due) return;
  const VpiHost::Put p = *due;
  vpi->endPut(*due);
  if (p.event) return vpi->trigger(p.obj, p.elem);
  Value v;
  v.isReal = p.isReal;
  v.r = p.real;
  v.v = p.value;
  vpi->write(p.obj, p.elem, p.lo, p.width, p.isReal, v);
}

}  // namespace vams::dig
