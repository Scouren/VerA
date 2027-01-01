#include "check.h"
static int count(int type, const char *net, char *names) {
  vpiHandle it = vpi_iterate(type, vpi_handle_by_name((PLI_BYTE8 *)net, NULL)), h;
  int n = 0;
  names[0] = 0;
  while (it && (h = vpi_scan(it))) {
    ++n;
    CHECK(vpi_get(vpiType, h) == vpiPort || vpi_get(vpiType, h) == vpiPortBit); /* 26.6.6 e: a scalar in a concatenation: a port bit */
    strcat(names, vpi_get_str(vpiFullName, vpi_handle(vpiModule, h)));
    sprintf(names + strlen(names), "#%d ", (int)vpi_get(vpiPortIndex, h));
  }
  return n;
}
static PLI_INT32 change(p_cb_data d) {
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  s_vpi_value v = {vpiScalarVal, {0}};
  vpi_get_time(NULL, &t);
  vpi_get_value(d->obj, &v);
  printf("%s = %d at %d\n", vpi_get_str(vpiFullName, d->obj), (int)v.value.scalar, (int)t.low);
  return 0;
}
static PLI_INT32 start(p_cb_data d) {
  char names[400];
  vpiHandle top = vpi_handle_by_name((PLI_BYTE8 *)"net_ports", NULL), u1 = vpi_handle_by_name((PLI_BYTE8 *)"net_ports.u1", NULL);
  (void)d;
  CHECK(vpi_get(vpiDefLineNo, u1) == 7);
  CHECK(vpi_get(vpiDefLineNo, top) == 13);
  CHECK(vpi_get(vpiLineNo, u1) == 17);
  CHECK(count(vpiPortInst, "net_ports.n", names) == 4);
  puts(names);
  CHECK(count(vpiPortInst, "net_ports.w", names) == 1);
  puts(names);
  CHECK(count(vpiPorts, "net_ports.n", names) == 0);
  /* a delay from u1.y into u2.s, on top of the module path */
  {
    vpiHandle out = NULL, in = NULL, it = vpi_iterate(vpiPort, u1), h, path;
    s_vpi_time da[2] = {{vpiSimTime, 0, 4, 0.0}, {vpiSimTime, 0, 6, 0.0}};
    s_vpi_delay delay = {da, 2, vpiSimTime, 0, 0, 0};
    while ((h = vpi_scan(it)))
      if (vpi_get(vpiDirection, h) == vpiOutput) out = h;
    it = vpi_iterate(vpiPort, vpi_handle_by_name((PLI_BYTE8 *)"net_ports.u2", NULL));
    while ((h = vpi_scan(it)))
      if (vpi_get(vpiPortIndex, h) == 1) in = h;
    path = vpi_handle_multi(vpiInterModPath, out, in);
    CHECK(path != NULL);
    vpi_put_delays(path, &delay);
    NO_ERROR();
  }
  {
    static s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
    static s_vpi_value v = {vpiScalarVal, {0}};
    s_cb_data cb = {cbValueChange, change, NULL, &t, &v, 0, NULL};
    cb.obj = vpi_handle_by_name((PLI_BYTE8 *)"net_ports.n", NULL);
    vpi_free_object(vpi_register_cb(&cb));
  }
  {
    static s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
    static s_vpi_value v = {vpiScalarVal, {0}};
    s_cb_data cb = {cbValueChange, change, NULL, &t, &v, 0, NULL};
    vpiHandle it = vpi_iterate(vpiNet, vpi_handle_by_name((PLI_BYTE8 *)"net_ports.u2", NULL)), h;
    while ((h = vpi_scan(it)))
      if (!strcmp(vpi_get_str(vpiName, h), "s")) cb.obj = h;
    vpi_free_object(vpi_register_cb(&cb));
  }
  return 0;
}
static PLI_INT32 finish(p_cb_data d) {
  (void)d;
  done("net_ports");
  return 0;
}
static void boot(void) {
  s_cb_data cb = {cbStartOfSimulation, start, NULL, NULL, NULL, 0, NULL};
  vpi_free_object(vpi_register_cb(&cb));
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = finish;
  vpi_free_object(vpi_register_cb(&cb));
}
void (*vlog_startup_routines[])(void) = {boot, 0};
