#include "check.h"

static int n_mem;
int is_named(vpiHandle h);
static vpiHandle by(const char *name) {
  vpiHandle h = vpi_handle_by_name((PLI_BYTE8 *)name, NULL);
  CHECK(h != NULL);
  return h;
}
static int int_of(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  return v.value.integer;
}
static PLI_INT32 on_mem(p_cb_data d) {
  ++n_mem;
  printf("mem[%d] -> %d\n", (int)d->index, (int)d->value->value.integer);
  CHECK(vpi_get(vpiType, d->obj) == vpiRegArray);
  return 0;
}

static PLI_INT32 walk(p_cb_data d) {
  vpiHandle top = by("behaviour"), it, p, init = NULL, alw = NULL, body, st[16], h;
  int n = 0, k;
  (void)d;
  it = vpi_iterate(vpiProcess, top);
  while ((p = vpi_scan(it)) != NULL) {
    if (vpi_get(vpiType, p) == vpiInitial) { if (!init) init = p; }
    else alw = p;
  }
  CHECK(init && alw);
  body = vpi_handle(vpiStmt, init);
  CHECK(body && vpi_get(vpiType, body) == vpiBegin);
  it = vpi_iterate(vpiStmt, body);
  while (it && n < 16 && (st[n] = vpi_scan(it)) != NULL) ++n;
  CHECK(n == 9);
  {
    static const int types[10] = {vpiAssignment, vpiAssignment, vpiDelayControl, vpiIf, vpiCase, vpiFor, vpiWhile, vpiRepeat, vpiNamedBegin, 0};
    for (k = 0; k < 9; ++k) CHECK(vpi_get(vpiType, st[k]) == types[k]);
  }
  CHECK(vpi_get(vpiBlocking, st[0]) == 1 && vpi_get(vpiBlocking, st[1]) == 0);
  CHECK(vpi_compare_objects(vpi_handle(vpiLhs, st[0]), by("behaviour.a")));
  h = vpi_handle(vpiRhs, st[0]);
  CHECK(h && vpi_get(vpiType, h) == vpiConstant && int_of(h) == 9);
  h = vpi_handle(vpiDelayControl, st[1]);
  CHECK(h && int_of(vpi_handle(vpiDelay, h)) == 2);
  CHECK(vpi_compare_objects(vpi_handle(vpiRhs, st[1]), by("behaviour.a")));
  CHECK(int_of(vpi_handle(vpiDelay, st[2])) == 5);
  h = vpi_handle(vpiStmt, st[2]);
  CHECK(h && vpi_get(vpiType, h) == vpiIfElse);
  CHECK(vpi_get(vpiOpType, vpi_handle(vpiCondition, h)) == vpiEqOp);
  CHECK(vpi_get(vpiType, vpi_handle(vpiElseStmt, h)) == vpiAssignment);
  CHECK(vpi_handle(vpiElseStmt, st[3]) == NULL);
  ERROR();
  CHECK(vpi_get(vpiCaseType, st[4]) == vpiCaseExact && vpi_compare_objects(vpi_handle(vpiCondition, st[4]), by("behaviour.a")));
  k = 0;
  it = vpi_iterate(vpiCaseItem, st[4]);
  while (it && vpi_scan(it)) ++k;
  CHECK(k == 2);
  CHECK(vpi_get(vpiType, vpi_handle(vpiForInitStmt, st[5])) == vpiAssignment && vpi_get(vpiType, vpi_handle(vpiForIncStmt, st[5])) == vpiAssignment);
  CHECK(vpi_get(vpiOpType, vpi_handle(vpiCondition, st[5])) == vpiLtOp);
  CHECK(vpi_get(vpiType, vpi_handle(vpiStmt, st[6])) == vpiAssignment);
  CHECK(int_of(vpi_handle(vpiCondition, st[7])) == 2 && vpi_get(vpiType, vpi_handle(vpiStmt, st[7])) == vpiEventControl);
  CHECK(is_named(st[8]));
  it = vpi_iterate(vpiStmt, st[8]);
  CHECK(it && vpi_get(vpiType, vpi_scan(it)) == vpiForce && vpi_get(vpiType, vpi_scan(it)) == vpiRelease);
  CHECK(vpi_iterate(vpiStmt, st[0]) == NULL);
  ERROR();
  h = vpi_handle(vpiStmt, alw);
  CHECK(h && vpi_get(vpiType, h) == vpiEventControl && vpi_get(vpiType, vpi_handle(vpiStmt, h)) == vpiAssignment);
  CHECK(vpi_get(vpiLineNo, st[0]) == 13);
  CHECK(vpi_get(vpiOpType, vpi_handle(vpiCondition, vpi_handle(vpiStmt, alw))) != vpiEventOrOp);
  CHECK(vpi_compare_objects(vpi_handle(vpiCondition, vpi_handle(vpiStmt, alw)), by("behaviour.a")));
  {
    vpiHandle q = NULL, rc, ec, c, ops;
    it = vpi_iterate(vpiInitial, top);
    while ((p = vpi_scan(it)) != NULL)
      if (vpi_get(vpiType, vpi_handle(vpiStmt, p)) == vpiAssignment) q = vpi_handle(vpiStmt, p);
    CHECK(q != NULL);
    rc = vpi_handle(vpiRepeatControl, q);
    CHECK(rc && vpi_get(vpiType, rc) == vpiRepeatControl && int_of(vpi_handle(vpiExpr, rc)) == 2);
    ec = vpi_handle(vpiEventControl, rc);
    c = vpi_handle(vpiCondition, ec);
    CHECK(c && vpi_get(vpiOpType, c) == vpiEventOrOp);
    ops = vpi_iterate(vpiOperand, c);
    CHECK(ops && vpi_get(vpiOpType, vpi_scan(ops)) == vpiPosedgeOp && vpi_get(vpiOpType, vpi_scan(ops)) == vpiNegedgeOp);
    NO_ERROR();
    CHECK(vpi_handle(vpiStmt, rc) == NULL);
    ERROR();
    CHECK(vpi_handle(vpiSysTfCall, NULL) == NULL);
    CHECK(vpi_handle_by_name((PLI_BYTE8 *)"behaviour.a", NULL) == by("behaviour.a")); /* one handle per object */
  }
  {
    const char *s = vpi_get_str(vpiDecompile, vpi_handle(vpiCondition, vpi_handle(vpiStmt, st[2])));
    CHECK(s && strcmp(s, "a == 9") == 0);
  }
  return 0;
}
static int dummy;
int is_named(vpiHandle h) { return vpi_get(vpiType, h) == vpiNamedBegin && strcmp(vpi_get_str(vpiName, h), "named") == 0; }

static int n_while_body, n_module_stmts;
static PLI_INT32 on_stmt(p_cb_data d) {
  CHECK(d->reason == cbStmt && vpi_get(vpiType, d->obj) == vpiAssignment && d->value == NULL);
  ++n_while_body;
  return 0;
}
static PLI_INT32 on_any(p_cb_data d) {
  (void)d;
  ++n_module_stmts;
  return 0;
}
static PLI_INT32 sos(p_cb_data d) {
  static s_vpi_time t = {vpiSimTime};
  static s_vpi_value v = {vpiIntVal};
  s_cb_data cb = {0};
  vpiHandle it, p, body, w = NULL;
  (void)d;
  it = vpi_iterate(vpiInitial, by("behaviour"));
  p = vpi_scan(it);
  vpi_free_object(it);
  body = vpi_handle(vpiStmt, p);
  it = vpi_iterate(vpiStmt, body);
  while ((p = vpi_scan(it)) != NULL)
    if (vpi_get(vpiType, p) == vpiWhile) w = p;
  CHECK(w != NULL);
  cb.reason = cbStmt;
  cb.cb_rtn = on_stmt;
  cb.obj = vpi_handle(vpiStmt, w);
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.cb_rtn = on_any;
  cb.obj = by("behaviour");
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.obj = by("behaviour.a");
  CHECK(vpi_register_cb(&cb) == NULL); /* a reg is no statement */
  ERROR();
  memset(&cb, 0, sizeof cb);
  cb.reason = cbValueChange;
  cb.cb_rtn = on_mem;
  cb.obj = by("behaviour.mem");
  cb.time = &t;
  cb.value = &v;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  (void)dummy;
  walk(d);
  CHECK(n_mem == 2);
  CHECK(n_while_body == 2);
  printf("statements run: %d\n", n_module_stmts);
  done("behaviour");
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = sos;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
