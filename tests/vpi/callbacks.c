#include "check.h"

static int order, eoc_at, sos_at;
static int rw_n, ro_n, vc_r, vc_w, vc_x, vc_bit, removed_hits;
static vpiHandle removed_cb;

static PLI_INT32 nothing(p_cb_data d) { (void)d; return 0; }

static PLI_INT32 on_r(p_cb_data d) {
  ++vc_r;
  CHECK(d->value && d->value->format == vpiBinStrVal);
  CHECK(d->time && d->time->type == vpiSimTime);
  printf("r -> %s at %u (%s)\n", d->value->value.str, d->time->low, vpi_get_str(vpiFullName, d->obj));
  return 0;
}
static PLI_INT32 on_w(p_cb_data d) {
  ++vc_w;
  CHECK(d->value && d->value->format == vpiIntVal);
  CHECK(d->time && d->time->type == vpiScaledRealTime);
  printf("w -> %d at %g\n", (int)d->value->value.integer, d->time->real);
  return 0;
}
static PLI_INT32 on_x(p_cb_data d) {
  ++vc_x;
  CHECK(d->time == NULL); /* vpiSuppressTime */
  printf("x -> %g\n", d->value->value.real);
  return 0;
}
static PLI_INT32 on_bit(p_cb_data d) {
  ++vc_bit;
  printf("r[1] -> %d\n", (int)d->value->value.scalar);
  return 0;
}
static PLI_INT32 on_removed(p_cb_data d) {
  (void)d;
  ++removed_hits;
  return 0;
}
static PLI_INT32 read_write(p_cb_data d) {
  s_vpi_time now = {vpiSimTime};
  ++rw_n;
  vpi_get_time(NULL, &now);
  CHECK(d->time->low == now.low);
  printf("read-write at %u\n", now.low);
  return 0;
}
static PLI_INT32 read_only(p_cb_data d) {
  (void)d;
  ++ro_n;
  if (ro_n == 1) CHECK(eoc_at == 1 && sos_at == 2);
  printf("read-only at %u\n", d->time->low);
  return 0;
}
static PLI_INT32 at_start(p_cb_data d) {
  printf("start of time %u\n", d->time->low);
  return 0;
}
static PLI_INT32 next_time(p_cb_data d) {
  printf("next time %u\n", d->time->low);
  return 0;
}

static void reg_value_change(const char *name, int tformat, int vformat, PLI_INT32 (*rtn)(p_cb_data), vpiHandle *out) {
  static s_vpi_time t;
  static s_vpi_value v;
  s_cb_data cb = {0};
  vpiHandle hd;
  t.type = tformat;
  v.format = vformat;
  cb.reason = cbValueChange;
  cb.cb_rtn = rtn;
  cb.obj = vpi_handle_by_name((PLI_BYTE8 *)name, NULL);
  CHECK(cb.obj != NULL);
  cb.time = &t;
  cb.value = &v;
  cb.user_data = (PLI_BYTE8 *)name;
  hd = vpi_register_cb(&cb);
  CHECK(hd != NULL);
  if (out) *out = hd;
}

static PLI_INT32 end_of_compile(p_cb_data d) {
  s_cb_data cb = {0};
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  s_cb_data info;
  vpiHandle hd;
  (void)d;
  eoc_at = ++order;
  cb.reason = cbReadOnlySynch;
  cb.cb_rtn = read_only;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL); /* t = 0 */
  t.low = 5000; /* 5 ns: the simulation time unit is the finest precision, 1 ps */
  cb.reason = cbReadWriteSynch;
  cb.cb_rtn = read_write;
  CHECK(vpi_register_cb(&cb) != NULL); /* t = 5 */
  t.low = 10000;
  cb.reason = cbAtStartOfSimTime;
  cb.cb_rtn = at_start;
  CHECK(vpi_register_cb(&cb) != NULL); /* t = 10, absolute */
  t.low = 12000;
  CHECK(vpi_register_cb(&cb) != NULL); /* 12 ns: a slot of its own */
  cb.reason = cbNextSimTime;
  cb.cb_rtn = next_time;
  cb.time = NULL;
  CHECK(vpi_register_cb(&cb) != NULL);
  /* a time callback needs a time (27.33.2) */
  cb.reason = cbAfterDelay;
  cb.cb_rtn = nothing;
  CHECK(vpi_register_cb(&cb) == NULL);
  ERROR();
  t.type = vpiSuppressTime;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) == NULL);
  ERROR();
  reg_value_change("callbacks.r", vpiSimTime, vpiBinStrVal, on_r, NULL);
  reg_value_change("callbacks.w", vpiScaledRealTime, vpiIntVal, on_w, NULL);
  reg_value_change("callbacks.x", vpiSuppressTime, vpiRealVal, on_x, NULL);
  reg_value_change("callbacks.r[1]", vpiSimTime, vpiScalarVal, on_bit, NULL);
  reg_value_change("callbacks.s", vpiSimTime, vpiScalarVal, on_removed, &removed_cb);
  memset(&info, 0, sizeof info);
  vpi_get_cb_info(removed_cb, &info);
  NO_ERROR();
  CHECK(info.reason == cbValueChange && info.cb_rtn == on_removed && strcmp(info.user_data, "callbacks.s") == 0);
  CHECK(info.value && info.value->format == vpiScalarVal);
  CHECK(vpi_get(vpiType, removed_cb) == vpiCallback);
  CHECK(vpi_remove_cb(removed_cb) == 1);
  CHECK(vpi_remove_cb(removed_cb) == 0); /* gone */
  ERROR();
  /* a value change needs an object */
  cb.reason = cbValueChange;
  cb.obj = NULL;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) == NULL);
  ERROR();
  hd = vpi_handle_by_name((PLI_BYTE8 *)"callbacks", NULL);
  CHECK(hd != NULL && vpi_get(vpiType, hd) == vpiModule);
  return 0;
}
static PLI_INT32 start_of_sim(p_cb_data d) {
  (void)d;
  sos_at = ++order;
  return 0;
}
static PLI_INT32 end_of_sim(p_cb_data d) {
  (void)d;
  CHECK(rw_n == 1);
  CHECK(ro_n == 1);
  CHECK(removed_hits == 0);
  CHECK(vc_bit == 2); /* r[1]: x -> 0 at 0, 0 -> 1 at 5; r = 2 -> 3 leaves it 1 */
  printf("value changes: r %d, w %d, x %d, r[1] %d\n", vc_r, vc_w, vc_x, vc_bit);
  done("callbacks");
  return 0;
}

static void startup(void) {
  s_cb_data cb = {0};
  s_vpi_systf_data tf = {vpiSysTask, 0, "$unused_task", NULL, NULL, NULL, NULL};
  /* 26.2.4: only registrations; the design does not exist yet */
  CHECK(vpi_handle_by_name((PLI_BYTE8 *)"callbacks", NULL) == NULL);
  ERROR();
  CHECK(vpi_iterate(vpiModule, NULL) == NULL);
  ERROR();
  CHECK(vpi_register_systf(&tf) != NULL);
  NO_ERROR();
  cb.reason = cbReadOnlySynch;
  cb.cb_rtn = nothing;
  CHECK(vpi_register_cb(&cb) == NULL); /* a time callback: not yet */
  ERROR();
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = end_of_compile;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = start_of_sim;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end_of_sim;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = cbPLIError;
  cb.cb_rtn = nothing;
  CHECK(vpi_register_cb(&cb) != NULL);
  cb.reason = 999;
  CHECK(vpi_register_cb(&cb) == NULL);
  ERROR();
}
void (*vlog_startup_routines[])(void) = {startup, 0};
