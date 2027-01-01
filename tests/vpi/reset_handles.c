#include "check.h"

static int resets, sums, ands;
static vpiHandle rhs, sum, a;

static PLI_INT32 on_change(p_cb_data d) {
  if (d->obj == sum) ++sums;
  if (d->obj == rhs) ++ands;
  return 0;
}
static vpiHandle watch(vpiHandle h) {
  s_cb_data d;
  memset(&d, 0, sizeof d);
  d.reason = cbValueChange;
  d.cb_rtn = on_change;
  d.obj = h;
  return vpi_register_cb(&d);
}
/* the right-hand side of statement `n` of the initial block (0: the first) */
static vpiHandle rhs_of(int n) {
  vpiHandle it = vpi_iterate(vpiProcess, vpi_handle_by_name((PLI_BYTE8 *)"top", NULL)), p = vpi_scan(it), s;
  it = vpi_iterate(vpiStmt, vpi_handle(vpiStmt, p));
  while ((s = vpi_scan(it)) && n--) {}
  if (vpi_get(vpiType, s) == vpiDelayControl) s = vpi_handle(vpiStmt, s);
  return vpi_handle(vpiRhs, s);
}
static PLI_INT32 start(p_cb_data d) {
  vpiHandle it = vpi_iterate(vpiContAssign, vpi_handle_by_name((PLI_BYTE8 *)"top", NULL));
  (void)d;
  a = vpi_handle_by_name((PLI_BYTE8 *)"top.a", NULL);
  rhs = vpi_handle(vpiRhs, vpi_scan(it)); /* a & b: of the design */
  sum = rhs_of(2);                        /* b + 2: bound for this application */
  CHECK(watch(rhs) != NULL);
  CHECK(watch(sum) != NULL);
  /* 27.33.1: the value of an expression that draws a number at each evaluation cannot be watched. */
  CHECK(watch(rhs_of(3)) == NULL);
  ERROR();
  return 0;
}
static PLI_INT32 again(PLI_BYTE8 *data) {
  (void)data;
  if (resets++ == 0) {
    CHECK(sums == 2 && ands == 2);
    vpi_control(vpiReset, 0, 0, 0);
    return 0;
  }
  CHECK(sums == 2); /* its handle ended with the run */
  CHECK(ands > 2);
  CHECK(vpi_get(vpiType, a) == vpiReg);
  CHECK(vpi_handle_by_name((PLI_BYTE8 *)"top.a", NULL) == a);
  CHECK(vpi_get(vpiType, sum) == vpiUndefined);
  ERROR();
  CHECK(rhs_of(2) != NULL && vpi_get(vpiType, rhs_of(2)) == vpiOperation);
  done("reset_handles");
  return 0;
}
static void startup(void) {
  s_vpi_systf_data f;
  s_cb_data d;
  memset(&f, 0, sizeof f);
  memset(&d, 0, sizeof d);
  f.type = vpiSysTask;
  f.tfname = (PLI_BYTE8 *)"$again";
  f.calltf = again;
  vpi_register_systf(&f);
  d.reason = cbStartOfSimulation;
  d.cb_rtn = start;
  vpi_register_cb(&d);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
