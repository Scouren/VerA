#include "check.h"

static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static s_vpi_value v;
static const char *str(const char *n, PLI_INT32 f) {
  v.format = f;
  vpi_get_value(by(n), &v);
  return v.value.str;
}
static int is(const char *a, const char *b) {
  if (a && !strcmp(a, b)) return 1;
  printf("  got \"%s\"\n", a ? a : "(null)");
  return 0;
}
static int integer(const char *n) {
  v.format = vpiIntVal;
  vpi_get_value(by(n), &v);
  return v.value.integer;
}
static PLI_INT32 closest(const char *n) {
  v.format = vpiObjTypeVal;
  vpi_get_value(by(n), &v);
  return v.format;
}

static PLI_INT32 values(PLI_BYTE8 *u) {   /* 27.14, Table 27-3 */
  s_vpi_strengthval st[3];
  char first[64], *p;
  (void)u;
  CHECK(is(str("top.big", vpiHexStrVal), "xz1234567"));
  CHECK(is(str("top.odd", vpiBinStrVal), "1xz0101"));
  CHECK(is(str("top.odd", vpiHexStrVal), "X5"));   /* 1xz: some bits are x */
  CHECK(is(str("top.odd", vpiOctStrVal), "1X5"));
  CHECK(is(str("top.odd", vpiDecStrVal), "X"));
  CHECK(is(str("top.n", vpiDecStrVal), "-5"));
  CHECK(integer("top.odd") == 0x45);   /* x and z read as 0 */
  CHECK(integer("top.n") == -5 && integer("top.big") == 0x01234567);
  v.format = vpiVectorVal;
  vpi_get_value(by("top.big"), &v);
  CHECK((unsigned)v.value.vector[0].aval == 0x01234567 && (unsigned)v.value.vector[0].bval == 0xf0000000u && v.value.vector[1].aval == 0xf && v.value.vector[1].bval == 0xf);
  v.format = vpiTimeVal;
  vpi_get_value(by("top.t"), &v);
  CHECK(v.value.time->high == 1 && v.value.time->low == 2);
  CHECK(is(str("top.x", vpiStringVal), "-2.5") && integer("top.x") == -3);   /* 4.8.2: away from zero */
  CHECK(is(str("top.R", vpiStringVal), "0.1"));
  CHECK(is(str("top.S", vpiStringVal), "ab"));
  CHECK(closest("top.n") == vpiIntVal && closest("top.x") == vpiRealVal && closest("top.one") == vpiScalarVal && closest("top.t") == vpiTimeVal && closest("top.big") == vpiVectorVal && closest("top.S") == vpiStringVal);
  v.format = vpiStrengthVal;
  v.value.strength = st;
  vpi_get_value(by("top.weak"), &v);   /* driven 0 with pull */
  CHECK(st[0].logic == vpi0 && st[0].s0 == vpiPullDrive && st[0].s1 == vpiHiZ);
  vpi_get_value(by("top.bus"), &v);
  CHECK(st[2].logic == vpi0 && st[2].s0 == vpiStrongDrive);
  /* the string buffers of vpi_get_str and vpi_get_value are not the same (27.10) */
  p = (char *)str("top.odd", vpiBinStrVal);
  strcpy(first, p);
  vpi_get_str(vpiFullName, by("top.big"));
  CHECK(is(p, first));
  v.format = 99;
  vpi_get_value(by("top.odd"), &v);
  ERROR();
  return 0;
}

static vpiHandle put(const char *n, PLI_INT32 f, void *p, int i, PLI_INT32 flags, s_vpi_time *t) {
  v.format = f;
  if (p) v.value.str = p;
  else v.value.integer = i;
  return vpi_put_value(by(n), &v, t, flags);
}

static PLI_INT32 puts_(PLI_BYTE8 *u) {   /* 27.32 */
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0}, scaled = {vpiScaledRealTime, 0, 0, 0.5};
  s_vpi_strengthval st = {vpi1, vpiHiZ, vpiSupplyDrive}, got[1];
  vpiHandle e;
  (void)u;
  put("top.odd", vpiBinStrVal, "x", 0, vpiNoDelay, NULL);
  CHECK(is(str("top.odd", vpiBinStrVal), "xxxxxxx"));
  put("top.odd", vpiHexStrVal, "3z", 0, vpiNoDelay, NULL);
  CHECK(is(str("top.odd", vpiBinStrVal), "011zzzz"));
  put("top.odd", vpiStringVal, "A", 0, vpiNoDelay, NULL);
  CHECK(integer("top.odd") == 65);
  put("top.x", vpiIntVal, NULL, 7, vpiNoDelay, NULL);
  v.format = vpiRealVal;
  vpi_get_value(by("top.x"), &v);
  CHECK(v.value.real == 7.0);
  put("top.x", vpiStringVal, "1", 0, vpiNoDelay, NULL);   /* illegal on a real */
  ERROR();
  put("top.bus", vpiStrengthVal, &st, 0, vpiNoDelay, NULL);   /* illegal on a vector */
  ERROR();
  put("top.R", vpiIntVal, NULL, 1, vpiNoDelay, NULL);
  ERROR();
  /* a net: until a driver changes; with a strength */
  put("top.strong", vpiStrengthVal, &st, 0, vpiNoDelay, NULL);
  v.format = vpiStrengthVal;
  v.value.strength = got;
  vpi_get_value(by("top.strong"), &v);
  CHECK(got[0].logic == vpi1 && got[0].s1 == vpiSupplyDrive);
  /* force and release: value_p has the value after the release, whatever it held */
  put("top.weak", vpiScalarVal, NULL, vpi1, vpiForceFlag, NULL);
  CHECK(integer("top.weak") == 1);
  v.format = vpiBinStrVal;
  v.value.str = NULL;
  vpi_put_value(by("top.weak"), &v, NULL, vpiReleaseFlag);
  NO_ERROR();
  CHECK(is(v.value.str, "0"));
  /* a sequential primitive: at once, and with vpiNoDelay only */
  put("top.u", vpiBinStrVal, "1", 0, vpiNoDelay, NULL);
  NO_ERROR();
  CHECK(integer("top.w") == 1 && integer("top.u") == 1);
  t.low = 3;
  put("top.u", vpiScalarVal, NULL, vpi0, vpiInertialDelay, &t);
  ERROR();
  put("top.g", vpiScalarVal, NULL, vpi0, vpiNoDelay, NULL);   /* no sequential primitive */
  ERROR();
  /* a named event: at once, and after a delay */
  vpi_put_value(by("top.ev"), NULL, NULL, vpiNoDelay);
  NO_ERROR();
  t.low = 2;
  e = vpi_put_value(by("top.ev"), NULL, &t, vpiInertialDelay | vpiReturnEvent);
  CHECK(e && vpi_get(vpiType, e) == vpiSchedEvent && vpi_get(vpiScheduled, e) == 1);
  /* n: transport removes later events only; inertial removes all; 0.5 of 10 ns is 5 ns */
  t.low = 9;
  put("top.n", vpiIntVal, NULL, 9, vpiPureTransportDelay, &t);
  t.low = 7;
  put("top.n", vpiIntVal, NULL, 7, vpiTransportDelay, &t);   /* 9 goes */
  put("top.n", vpiIntVal, NULL, 5, vpiPureTransportDelay, &scaled);
  t.low = 6;
  put("top.inert", vpiIntVal, NULL, 6, vpiInertialDelay, &t);
  t.low = 8;
  put("top.inert", vpiIntVal, NULL, 8, vpiInertialDelay, &t);   /* 6 goes */
  t.low = 9;
  e = put("top.inert", vpiIntVal, NULL, 99, vpiPureTransportDelay | vpiReturnEvent, &t);
  vpi_put_value(e, NULL, NULL, vpiCancelEvent);
  NO_ERROR();
  CHECK(put("top.n", vpiIntVal, NULL, 1, vpiNoDelay | vpiReturnEvent, NULL) == NULL);   /* nothing was scheduled */
  return 0;
}

static PLI_INT32 delayed(PLI_BYTE8 *u) {
  (void)u;
  CHECK(integer("top.evs") == 2);
  CHECK(integer("top.n") == 7);
  CHECK(integer("top.inert") == 8);
  return 0;
}

static PLI_INT32 delays(PLI_BYTE8 *u) {   /* 27.9, 27.30 */
  s_vpi_time da[9];
  s_vpi_delay d = {NULL, 2, vpiScaledRealTime, 0, 0, 0};
  vpiHandle it = vpi_iterate(vpiModPath, by("top.m")), path = vpi_scan(it);
  (void)u;
  vpi_free_object(it);
  d.da = da;
  memset(da, 0, sizeof da);
  vpi_get_delays(by("top.g"), &d);
  CHECK(da[0].real == 3.0 && da[1].real == 4.0);
  d.no_of_delays = 1;
  vpi_get_delays(by("top.g"), &d);   /* a primitive has 2 or 3 */
  ERROR();
  /* the elements' own type field is not read: time_type says what they are */
  memset(da, 0, sizeof da);
  d.time_type = vpiSimTime;
  da[0].low = 5;
  vpi_put_delays(path, &d);
  NO_ERROR();
  d.pulsere_flag = 1;
  vpi_get_delays(path, &d);
  CHECK(da[0].low == 5 && da[1].low == 20 && da[2].low == 20);   /* 27.30: the pulse limits keep their values, the old delay 2 x 10 ns */
  d.pulsere_flag = 0;
  d.append_flag = 1;
  da[0].low = 3;
  vpi_put_delays(path, &d);
  d.append_flag = 0;
  vpi_get_delays(path, &d);
  CHECK(da[0].low == 8);
  da[0].low = 5;
  vpi_put_delays(path, &d);
  d.pulsere_flag = 1;
  da[1].low = da[2].low = 1;
  vpi_put_delays(path, &d);
  /* the delay of an input port (26.6.5): none yet */
  d.pulsere_flag = 0;
  it = vpi_iterate(vpiPort, by("top.m"));
  path = vpi_scan(it);
  vpi_get_delays(path, &d);
  CHECK(da[0].low == 0);
  return 0;
}

static int calls;
static PLI_INT32 count_call(PLI_BYTE8 *u) {   /* 27.32: a call that puts no value is 0 */
  (void)u;
  if (++calls == 1) {
    v.format = vpiIntVal;
    v.value.integer = 41;
    vpi_put_value(vpi_handle(vpiSysTfCall, NULL), &v, NULL, vpiNoDelay);
  }
  return 0;
}
static PLI_INT32 none(PLI_BYTE8 *u) { (void)u; return 0; }
static PLI_INT32 end(p_cb_data d) { (void)d; done("values"); return 0; }

static void startup(void) {
  static s_vpi_systf_data t[] = {{vpiSysTask, 0, "$check_values", values, 0, 0, 0}, {vpiSysTask, 0, "$check_puts", puts_, 0, 0, 0}, {vpiSysTask, 0, "$check_delayed", delayed, 0, 0, 0},
                                 {vpiSysTask, 0, "$check_delays", delays, 0, 0, 0}, {vpiSysFunc, vpiIntFunc, "$count", count_call, 0, 0, 0},
                                 {vpiSysFunc, vpiSizedFunc, "$nothing", none, 0, 0, 0}, {vpiSysFunc, vpiRealFunc, "$nothing_real", none, 0, 0, 0}, {0}};
  p_vpi_systf_data p = t;
  s_cb_data cb;
  while (p->type) vpi_register_systf(p++);
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
