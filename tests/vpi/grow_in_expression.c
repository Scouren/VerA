#include "check.h"

static vpiHandle held[40];

static void result(int n) {
  s_vpi_value v = {vpiIntVal};
  v.value.integer = n;
  vpi_put_value(vpi_handle(vpiSysTfCall, NULL), &v, NULL, vpiNoDelay);
}
static int argument(void) {
  s_vpi_value v = {vpiIntVal};
  vpiHandle it = vpi_iterate(vpiArgument, vpi_handle(vpiSysTfCall, NULL));
  vpi_get_value(vpi_scan(it), &v);
  vpi_free_object(it);
  return v.value.integer;
}
/* Reads the 200 statements of a block: their right sides are bound here. */
static PLI_INT32 grow(PLI_BYTE8* u) {
  int n = 0;
  vpiHandle block = vpi_handle_by_name((PLI_BYTE8*)(argument() ? "t.blk1" : "t.blk0"), NULL), it = vpi_iterate(vpiStmt, block), s;
  (void)u;
  while ((s = vpi_scan(it)) != NULL) {
    vpiHandle rhs = vpi_handle(vpiRhs, s), operands = rhs ? vpi_iterate(vpiOperand, rhs) : NULL;
    if (operands) ++n;
    while (operands && vpi_scan(operands)) continue;
  }
  CHECK(n == 200);
  result(1);
  return 0;
}
/* Forces 40 variables to its argument. */
static void force_all(int x) {
  s_vpi_value v = {vpiIntVal};
  int i;
  v.value.integer = x;
  for (i = 0; i < 40; ++i) {
    vpi_put_value(held[i], &v, NULL, vpiForceFlag);
    NO_ERROR();
  }
}
static PLI_INT32 poke(PLI_BYTE8* u) {
  (void)u;
  force_all(argument());
  result(1);
  return 0;
}
/* Gives the gate new delays, 500 times. */
static PLI_INT32 delays(PLI_BYTE8* u) {
  vpiHandle g = vpi_handle_by_name((PLI_BYTE8*)"t.g", NULL);
  s_vpi_time times[2];
  s_vpi_delay d;
  int i;
  (void)u;
  memset(times, 0, sizeof times);
  memset(&d, 0, sizeof d);
  d.da = times;
  d.no_of_delays = 2;
  d.time_type = vpiScaledRealTime;
  for (i = 0; i < 500; ++i) {
    times[0].real = i, times[1].real = i + 1;
    vpi_put_delays(g, &d);
    NO_ERROR();
  }
  times[0].real = times[1].real = 0;
  vpi_get_delays(g, &d);
  CHECK(times[0].real == 499 && times[1].real == 500);
  result(1);
  return 0;
}
static PLI_INT32 where(PLI_BYTE8* u) {
  const char* name = vpi_get_str(vpiFullName, vpi_handle(vpiScope, vpi_handle(vpiSysTfCall, NULL)));
  (void)u;
  result(name && strcmp(name, "t.u1") == 0 ? 1 : name && strcmp(name, "t.u2") == 0 ? 2 : -1);
  return 0;
}
static PLI_INT32 changed(p_cb_data d) {
  static int busy;
  (void)d;
  if (!busy) busy = 1, force_all(9), busy = 0;
  return 0;
}
static PLI_INT32 start(p_cb_data d) {
  static s_vpi_value v = {vpiIntVal};
  static s_vpi_time t = {vpiSimTime, 0, 0, 0};
  s_cb_data c;
  int i;
  (void)d;
  for (i = 0; i < 40; ++i) {
    char name[20];
    sprintf(name, "t.held[%d]", i);
    CHECK((held[i] = vpi_handle_by_name(name, NULL)) != NULL);
  }
  memset(&c, 0, sizeof c);
  c.reason = cbValueChange;
  c.cb_rtn = changed;
  c.obj = vpi_handle_by_name((PLI_BYTE8*)"t.a", NULL);
  c.value = &v;
  c.time = &t;
  CHECK(vpi_register_cb(&c) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  done("grow_in_expression");
  return 0;
}
static PLI_INT32 size(PLI_BYTE8* u) {
  (void)u;
  return 32;
}
static void function(const char* name, PLI_INT32 (*calltf)(PLI_BYTE8*)) {
  s_vpi_systf_data d;
  memset(&d, 0, sizeof d);
  d.type = vpiSysFunc;
  d.sysfunctype = vpiSizedFunc;
  d.tfname = (PLI_BYTE8*)name;
  d.calltf = calltf;
  d.sizetf = size;
  vpi_register_systf(&d);
}
static void startup(void) {
  s_cb_data c;
  function("$grow", grow), function("$poke", poke), function("$delays", delays), function("$where", where);
  memset(&c, 0, sizeof c);
  c.reason = cbStartOfSimulation, c.cb_rtn = start;
  vpi_register_cb(&c);
  c.reason = cbEndOfSimulation, c.cb_rtn = end;
  vpi_register_cb(&c);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
