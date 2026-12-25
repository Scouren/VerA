#include "check.h"

static PLI_INT32 stmt(p_cb_data d) {
  printf("  line %d\n", (int)vpi_get(vpiLineNo, d->obj));
  return 0;
}
static PLI_INT32 changed(p_cb_data d) {
  static int asked;
  printf("sum = %d\n", (int)d->value->value.integer);
  if (d->value->value.integer == 3 && !asked++) {
    s_cb_data cb = {cbStmt, stmt, 0, NULL, NULL, 0, NULL};
    cb.obj = vpi_handle_by_name((PLI_BYTE8 *)"late_change", NULL);
    CHECK(vpi_register_cb(&cb) != NULL);
  }
  return 0;
}
static PLI_INT32 begin(p_cb_data d) {
  s_vpi_value v = {vpiIntVal, {0}};
  s_cb_data cb = {cbValueChange, changed, vpi_handle_by_name((PLI_BYTE8 *)"late_change.sum", NULL), NULL, &v, 0, NULL};
  (void)d;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  done("late_change");
  return 0;
}
static void start(void) {
  s_cb_data cb = {cbStartOfSimulation, begin, NULL, NULL, NULL, 0, NULL};
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation, cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {start, NULL};
