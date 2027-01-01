#include "check.h"

static int statements, changes, stage;
static PLI_INT32 stmt(p_cb_data d) {
  ++statements;
  if (statements <= 12) printf("statement on line %d at %d\n", (int)vpi_get(vpiLineNo, d->obj), (int)d->time->low);
  return 0;
}
static void watch_statements(const char *name) {
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  s_cb_data cb = {cbStmt, stmt, 0, &t, NULL, 0, NULL};
  vpiHandle top = vpi_handle_by_name((PLI_BYTE8 *)"late_events", NULL);
  cb.obj = top;
  printf("%s\n", name);
  CHECK(vpi_register_cb(&cb) != NULL);
}
static PLI_INT32 look(PLI_BYTE8 *u) {
  (void)u;
  watch_statements("asked by a task");
  return 0;
}
static PLI_INT32 seen(PLI_BYTE8 *u) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), args = vpi_iterate(vpiArgument, call);
  s_vpi_value v = {vpiIntVal, {0}};
  (void)u;
  vpi_get_value(vpi_scan(args), &v);
  vpi_free_object(args);
  v.value.integer += 1;
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  printf("function called after %d statements\n", statements);
  return 0;
}
static PLI_INT32 changed(p_cb_data d) {
  ++changes;
  printf("%s = %d at %d\n", vpi_get_str(vpiName, d->obj), (int)d->value->value.integer, (int)d->time->low);
  return 0;
}
/* In the order last, first, n: not the order of the declarations' storage. */
static PLI_INT32 compiled(p_cb_data d) {
  static const char *const names[] = {"late_events.n", "late_events.last", "late_events.first"};
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  s_vpi_value v = {vpiIntVal, {0}};
  (void)d;
  for (int i = 0; i < 3; ++i) {
    s_cb_data cb = {cbValueChange, changed, vpi_handle_by_name((PLI_BYTE8 *)names[i], NULL), &t, &v, 0, NULL};
    s_vpi_value now = {vpiBinStrVal, {0}};
    vpi_get_value(cb.obj, &now);
    CHECK(strcmp(now.value.str, "xxxxxxxx") == 0);
    CHECK(vpi_register_cb(&cb) != NULL);
  }
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  (void)stage;
  printf("%d statements, %d changes\n", statements, changes);
  done("late_events");
  return 0;
}
static void start(void) {
  s_vpi_systf_data task = {vpiSysTask, 0, (PLI_BYTE8 *)"$look", look, NULL, NULL, NULL}, func = {vpiSysFunc, vpiIntFunc, (PLI_BYTE8 *)"$seen", seen, NULL, NULL, NULL};
  s_cb_data cb = {cbEndOfCompile, compiled, NULL, NULL, NULL, 0, NULL};
  vpi_register_systf(&task);
  vpi_register_systf(&func);
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation, cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {start, NULL};
