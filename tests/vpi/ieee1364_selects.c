#include "check.h"

static vpiHandle by(const char *name) { return vpi_handle_by_name((PLI_BYTE8 *)name, NULL); }
static int count(PLI_INT32 type, vpiHandle of, vpiHandle *only) {
  vpiHandle it = vpi_iterate(type, of), h;
  int n = 0;
  while (it && (h = vpi_scan(it))) ++n, *only = h;
  return n;
}
static int scalar(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiScalarVal;
  vpi_get_value(h, &v);
  return v.value.scalar;
}
static vpiHandle at(const char *array, int index) { return vpi_handle_by_index(by(array), index); }
static int named(vpiHandle h, const char *name) { return h && strcmp(vpi_get_str(vpiFullName, h), name) == 0; }

static int changes;
static PLI_INT32 changed(p_cb_data d) {
  CHECK(d->value->value.scalar == vpi0);
  ++changes;
  return 0;
}

static PLI_INT32 at_5(p_cb_data d) {
  vpiHandle x, term, g;
  s_cb_data c;
  s_vpi_time t;
  s_vpi_value v;
  (void)d;
  /* the drivers of a bit */
  CHECK(count(vpiDriver, at("top.w", 3), &x) == 1);
  CHECK(vpi_get(vpiType, x) == vpiPrimTerm && named(vpi_handle(vpiPrimitive, x), "top.g3"));
  CHECK(count(vpiDriver, at("top.w", 2), &x) == 1);
  CHECK(vpi_get(vpiType, x) == vpiContAssignBit && vpi_get(vpiOffset, x) == 1);
  CHECK(count(vpiDriver, at("top.w", 1), &x) == 1);
  CHECK(vpi_get(vpiType, x) == vpiContAssignBit && vpi_get(vpiOffset, x) == 0);
  CHECK(count(vpiDriver, at("top.w", 0), &x) == 0);
  CHECK(count(vpiDriver, by("top.w"), &x) == 2);
  /* of an element, and of a bit of one */
  CHECK(count(vpiDriver, at("top.m", 2), &x) == 1 && vpi_get(vpiType, x) == vpiPrimTerm);
  CHECK(count(vpiDriver, at("top.m", 1), &x) == 1 && vpi_get(vpiType, x) == vpiContAssign);
  CHECK(count(vpiDriver, at("top.m", 0), &x) == 0);
  CHECK(count(vpiDriver, at("top.n", 0), &x) == 1 && vpi_get(vpiType, x) == vpiContAssign);
  CHECK(count(vpiDriver, vpi_handle_by_index(at("top.n", 1), 6), &x) == 1 && vpi_get(vpiType, x) == vpiPrimTerm);
  CHECK(count(vpiDriver, vpi_handle_by_index(at("top.n", 1), 0), &x) == 0);
  /* loads: the connection of u.in reads w[3] and m[2] only */
  CHECK(count(vpiPortInst, at("top.w", 3), &x) == 1 && vpi_get(vpiType, x) == vpiPortBit);
  CHECK(count(vpiPortInst, at("top.w", 2), &x) == 0);
  CHECK(count(vpiPortInst, at("top.m", 2), &x) == 1);
  CHECK(count(vpiPortInst, at("top.m", 1), &x) == 0);
  /* what is driven */
  g = by("top.g3");
  term = vpi_scan(vpi_iterate(vpiPrimTerm, g));
  CHECK(named(vpi_handle(vpiExpr, term), "top.w[3]"));
  CHECK(scalar(term) == vpi1);
  CHECK(scalar(g) == vpi1);
  CHECK(named(vpi_handle(vpiExpr, vpi_scan(vpi_iterate(vpiPrimTerm, by("top.g2")))), "top.m[2]"));
  CHECK(scalar(by("top.g2")) == vpi1);
  CHECK(named(vpi_handle(vpiExpr, vpi_scan(vpi_iterate(vpiPrimTerm, by("top.g6")))), "top.n[1][6]"));
  CHECK(scalar(by("top.g6")) == vpi0);
  count(vpiDriver, at("top.w", 1), &x);
  x = vpi_handle(vpiLhs, vpi_handle(vpiParent, x));
  CHECK(x && vpi_get(vpiType, x) == vpiPartSelect && vpi_get(vpiSize, x) == 2);
  /* a change of the terminal */
  memset(&c, 0, sizeof c);
  t.type = vpiSuppressTime;
  v.format = vpiScalarVal;
  c.reason = cbValueChange;
  c.cb_rtn = changed;
  c.obj = term;
  c.time = &t;
  c.value = &v;
  vpi_register_cb(&c);
  return 0;
}

static PLI_INT32 end(p_cb_data d) {
  (void)d;
  CHECK(changes == 1);
  done("selects");
  return 0;
}

static PLI_INT32 start(p_cb_data d) {
  s_cb_data c;
  s_vpi_time t;
  (void)d;
  memset(&c, 0, sizeof c);
  t.type = vpiSimTime;
  t.high = 0;
  t.low = 5;
  c.reason = cbAfterDelay;
  c.cb_rtn = at_5;
  c.time = &t;
  vpi_register_cb(&c);
  return 0;
}

static void startup(void) {
  s_cb_data c;
  memset(&c, 0, sizeof c);
  c.reason = cbStartOfSimulation;
  c.cb_rtn = start;
  vpi_register_cb(&c);
  c.reason = cbEndOfSimulation;
  c.cb_rtn = end;
  vpi_register_cb(&c);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
