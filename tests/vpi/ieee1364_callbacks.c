#include <signal.h>
#include "check.h"

static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static void line(const char *t) { vpi_printf((PLI_BYTE8 *)"%s\n", t); }

static vpiHandle reg(PLI_INT32 reason, PLI_INT32 (*f)(p_cb_data), vpiHandle obj, int at, PLI_INT32 format, void *user) {
  static s_vpi_time t;
  static s_vpi_value v;
  s_cb_data d;
  memset(&d, 0, sizeof d);
  t.type = vpiSimTime;
  t.high = 0;
  t.low = at;
  v.format = format;
  d.reason = reason;
  d.cb_rtn = f;
  d.obj = obj;
  d.time = &t;
  d.value = &v;
  d.user_data = user;
  return vpi_register_cb(&d);
}

static PLI_INT32 say(p_cb_data d) { line(d->user_data); return 0; }
static PLI_INT32 readonly(p_cb_data d) {
  s_vpi_value v;
  line(d->user_data);
  v.format = vpiIntVal;
  v.value.integer = 1;
  vpi_put_value(by("top.d"), &v, NULL, vpiNoDelay);
  ERROR();   /* 27.33.2: nothing is written from here */
  return 0;
}
static PLI_INT32 changed(p_cb_data d) {
  vpi_printf("  %d %s = %s\n", d->time->low, d->user_data, d->value ? d->value->value.str : "(no value)");
  return 0;
}
static PLI_INT32 strength(p_cb_data d) {
  vpi_printf("  %d strength of w: %d, %s\n", d->time->low, d->value->value.strength->logic, d->value->value.strength->s1 == vpiWeakDrive ? "weak" : d->value->value.strength->s1 == vpiStrongDrive ? "strong" : "other");
  return 0;
}
static PLI_INT32 element(p_cb_data d) {
  vpi_printf("  %d arr: index %d, value %s\n", d->time->low, d->index, d->value->value.str);   /* the index of the rightmost range */
  return 0;
}
static int stmts[256];
static PLI_INT32 stmt(p_cb_data d) {
  CHECK(d->value == NULL && d->index == 0 && d->time->low == 40);
  ++stmts[vpi_get(vpiType, d->obj)];
  return 0;
}
static PLI_INT32 action(p_cb_data d) {
  vpi_printf("  %s: %s%s%s\n", d->user_data, vpi_get_str(vpiType, d->obj), d->value ? " " : "", d->value ? d->value->value.str : "");
  return 0;
}
static PLI_INT32 onsignal(p_cb_data d) {
  s_vpi_time t = {vpiSimTime};
  vpi_get_time(NULL, &t);
  vpi_printf("signal %s at %d\n", d->index == SIGUSR1 ? "SIGUSR1" : "?", t.low);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  /* Table 27-6: while, on every iteration before its condition: 3; repeat, first and each iteration;
     for, before the control expressions and before each increment */
  printf("while %d repeat %d for %d\n", stmts[vpiWhile], stmts[vpiRepeat], stmts[vpiFor]);
  done("callbacks");
  return 0;
}

static vpiHandle rhs_of_y(void) {
  vpiHandle it = vpi_iterate(vpiContAssign, by("top")), a;
  while ((a = vpi_scan(it)))
    if (!strcmp(vpi_get_str(vpiName, vpi_handle(vpiLhs, a)), "sum")) return a;
  return NULL;
}
static vpiHandle find(PLI_INT32 rel, vpiHandle from, PLI_INT32 type, int n) {
  vpiHandle it = vpi_iterate(rel, from), h;
  if (it) while ((h = vpi_scan(it))) if (vpi_get(vpiType, h) == type && n-- == 0) return h;
  return NULL;
}

static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle top = by("top"), it, p, z = NULL, ev = NULL;
  (void)d;
  CHECK(reg(cbReadOnlySynch, readonly, NULL, 10, vpiSuppressVal, "read only") != NULL);
  CHECK(reg(cbAtEndOfSimTime, say, NULL, 10, vpiSuppressVal, "end of the time step") != NULL);
  CHECK(reg(cbNBASynch, say, NULL, 10, vpiSuppressVal, "before the non-blocking updates") != NULL);
  CHECK(reg(cbReadWriteSynch, say, NULL, 10, vpiSuppressVal, "read-write") != NULL);
  CHECK(reg(cbAfterDelay, say, NULL, 10, vpiSuppressVal, "after a delay") != NULL);
  CHECK(reg(cbAtStartOfSimTime, say, NULL, 10, vpiSuppressVal, "start of the time step") != NULL);
  CHECK(reg(cbValueChange, changed, by("top.y"), 0, vpiBinStrVal, "y") != NULL);
  p = rhs_of_y();
  CHECK(reg(cbValueChange, changed, p, 0, vpiHexStrVal, "sum's assignment") != NULL);            /* 26.6.24 b */
  CHECK(reg(cbValueChange, changed, vpi_handle(vpiRhs, p), 0, vpiHexStrVal, "a + b") != NULL);   /* an expression */
  it = vpi_iterate(vpiPrimitive, top);
  while ((p = vpi_scan(it))) if (!strcmp(vpi_get_str(vpiName, p), "g3")) z = p;
  CHECK(reg(cbValueChange, changed, find(vpiPrimTerm, z, vpiPrimTerm, 2), 0, vpiBinStrVal, "g3's terminal b") != NULL);
  CHECK(reg(cbValueChange, strength, by("top.w"), 0, vpiStrengthVal, NULL) != NULL);
  CHECK(reg(cbValueChange, element, by("top.arr"), 0, vpiDecStrVal, NULL) != NULL);
  it = vpi_iterate(vpiInitial, top);
  while ((p = vpi_scan(it))) {   /* the second `-> ev` */
    vpiHandle b = vpi_handle(vpiStmt, p), s, i2 = vpi_get(vpiType, b) == vpiBegin ? vpi_iterate(vpiStmt, b) : NULL;
    if (i2) while ((s = vpi_scan(i2))) if (vpi_get(vpiType, s) == vpiDelayControl && vpi_get(vpiType, vpi_handle(vpiStmt, s)) == vpiEventStmt) ev = vpi_handle(vpiStmt, s);
  }
  CHECK(reg(cbValueChange, changed, ev, 0, vpiBinStrVal, "the event statement") != NULL);        /* 27.33.1: no value */
  it = vpi_iterate(vpiStmt, by("top.loops"));
  while ((p = vpi_scan(it))) if (vpi_get(vpiType, p) != vpiDelayControl) CHECK(reg(cbStmt, stmt, p, 0, vpiSuppressVal, NULL) != NULL);
  reg(cbForce, action, NULL, 0, vpiBinStrVal, "force");
  reg(cbRelease, action, NULL, 0, vpiBinStrVal, "release");
  reg(cbAssign, action, NULL, 0, vpiBinStrVal, "assign");
  reg(cbDeassign, action, NULL, 0, vpiBinStrVal, "deassign");
  return 0;
}

static PLI_INT32 note(PLI_BYTE8 *u) {
  s_vpi_value v;
  vpiHandle it = vpi_iterate(vpiArgument, vpi_handle(vpiSysTfCall, NULL));
  (void)u;
  v.format = vpiStringVal;
  vpi_get_value(vpi_scan(it), &v);
  line(v.value.str);
  return 0;
}
static PLI_INT32 raise_(PLI_BYTE8 *u) { (void)u; raise(SIGUSR1); line("signal raised at 70"); return 0; }
static PLI_INT32 late(PLI_BYTE8 *u) { (void)u; line("$unknown_task runs"); return 0; }
static PLI_INT32 unresolved(p_cb_data d) {
  static s_vpi_systf_data t = {vpiSysTask, 0, NULL, late, 0, 0, 0};
  vpi_printf("unresolved: %s\n", d->user_data);
  t.tfname = d->user_data;
  vpi_register_systf(&t);
  return 0;
}

static void startup(void) {
  static s_vpi_systf_data n = {vpiSysTask, 0, "$note", note, 0, 0, 0}, r = {vpiSysTask, 0, "$raise", raise_, 0, 0, 0};
  s_cb_data d;
  vpi_register_systf(&n);
  vpi_register_systf(&r);
  memset(&d, 0, sizeof d);
  d.reason = cbEndOfCompile, d.cb_rtn = compiled, vpi_register_cb(&d);
  d.reason = cbUnresolvedSystf, d.cb_rtn = unresolved, vpi_register_cb(&d);
  d.reason = cbEndOfSimulation, d.cb_rtn = end, vpi_register_cb(&d);
  d.reason = cbEnterInteractive, d.cb_rtn = say, d.user_data = "$stop", vpi_register_cb(&d);
  d.reason = cbSignal, d.cb_rtn = onsignal, d.index = SIGUSR1, vpi_register_cb(&d);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
