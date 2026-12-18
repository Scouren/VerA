#include "check.h"

static vpiHandle h(const char *name) {
  vpiHandle r = vpi_handle_by_name((PLI_BYTE8 *)name, NULL);
  CHECK(r != NULL);
  return r;
}
static int int_of(vpiHandle x) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(x, &v);
  return v.value.integer;
}
static const char *str_of(vpiHandle x, int format) {
  s_vpi_value v;
  v.format = format;
  vpi_get_value(x, &v);
  return v.value.str;
}

static PLI_INT32 at_one(p_cb_data d) {
  vpiHandle known = h("values.known"), text = h("values.text"), k = h("values.k"), tv = h("values.tv"), wn = h("values.wn");
  s_vpi_value v;
  (void)d;
  CHECK(strcmp(str_of(known, vpiBinStrVal), "101001110001") == 0);
  CHECK(strcmp(str_of(known, vpiOctStrVal), "5161") == 0);
  CHECK(strcmp(str_of(known, vpiHexStrVal), "a71") == 0);
  CHECK(strcmp(str_of(known, vpiDecStrVal), "2673") == 0);
  CHECK(strcmp(str_of(text, vpiStringVal), "VerA!") == 0);
  CHECK(strcmp(str_of(k, vpiDecStrVal), "-7") == 0);
  CHECK(int_of(k) == -7);
  v.format = vpiObjTypeVal;
  vpi_get_value(k, &v);
  CHECK(v.format == vpiIntVal && v.value.integer == -7);
  v.format = vpiObjTypeVal;
  vpi_get_value(tv, &v);
  CHECK(v.format == vpiTimeVal && v.value.time->high == 1 && v.value.time->low == 705032704u);
  v.format = vpiObjTypeVal;
  vpi_get_value(h("values.rv"), &v);
  CHECK(v.format == vpiRealVal);
  v.format = vpiObjTypeVal;
  vpi_get_value(h("values.a"), &v);
  CHECK(v.format == vpiScalarVal);
  CHECK(int_of(h("values.mem[2]")) == 0x5a);
  /* a net: the put overrides the resolved value until a driver changes (27.32) */
  v.format = vpiIntVal;
  v.value.integer = 0xAA;
  vpi_put_value(wn, &v, NULL, vpiNoDelay);
  NO_ERROR();
  CHECK(int_of(wn) == 0xAA);
  /* a named event toggles, with no value */
  vpi_put_value(h("values.ev"), NULL, NULL, vpiNoDelay);
  NO_ERROR();
  /* refusals */
  v.format = vpiIntVal;
  v.value.integer = 9;
  vpi_put_value(h("values.P"), &v, NULL, vpiNoDelay);
  ERROR();
  CHECK(int_of(h("values.P")) == 3);
  v.format = vpiStringVal;
  v.value.str = (PLI_BYTE8 *)"3.5";
  vpi_put_value(h("values.rv"), &v, NULL, vpiNoDelay);
  ERROR();
  {
    s_vpi_strengthval st = {vpi1, vpiStrongDrive, vpiStrongDrive};
    v.format = vpiStrengthVal;
    v.value.strength = &st;
    vpi_put_value(h("values.d"), &v, NULL, vpiNoDelay);
    ERROR();
  }
  CHECK(vpi_put_value(h("values.d"), NULL, NULL, vpiCancelEvent) == NULL);
  ERROR();
  return 0;
}

static PLI_INT32 observe(p_cb_data d) {
  vpiHandle a = h("values.a"), b = h("values.b"), c = h("values.c");
  (void)d;
  CHECK(int_of(a) == 1);
  CHECK(int_of(b) == 0);
  CHECK(int_of(c) == 0);
  NO_ERROR();
  return 0;
}

static PLI_INT32 start(p_cb_data cb) {
  s_vpi_value value = {0};
  s_vpi_vecval words[2] = {{12, 6}, {5, 0}};
  vpiHandle wide = h("values.wide"), nib = h("values.nib"), rv = h("values.rv");
  (void)cb;
  value.format = vpiVectorVal;
  value.value.vector = words;
  CHECK(vpi_put_value(wide, &value, NULL, vpiNoDelay) == NULL);
  NO_ERROR();
  vpi_get_value(wide, &value);
  CHECK((PLI_UINT32)value.value.vector[0].aval == 12 && (PLI_UINT32)value.value.vector[0].bval == 6);
  CHECK(((PLI_UINT32)value.value.vector[1].aval & 7) == 5 && ((PLI_UINT32)value.value.vector[1].bval & 7) == 0);
  value.format = vpiVectorVal;
  value.value.vector = words;
  vpi_put_value(nib, &value, NULL, vpiNoDelay);
  CHECK(int_of(nib) == 8); /* x and z read as 0 */
  value.format = vpiBinStrVal;
  vpi_get_value(nib, &value);
  CHECK(strcmp(value.value.str, "1xz0") == 0);
  {
    const char *saved = value.value.str; /* vpi_get_str has a buffer of its own */
    CHECK(strcmp(vpi_get_str(vpiName, nib), "nib") == 0);
    CHECK(strcmp(saved, "1xz0") == 0);
  }
  value.format = vpiRealVal;
  value.value.real = -2.5;
  vpi_put_value(rv, &value, NULL, vpiNoDelay);
  CHECK(int_of(rv) == -3); /* 4.8.2: away from zero */
  /* scheduled events */
  {
    vpiHandle a = h("values.a"), b = h("values.b"), c = h("values.c"), ev;
    s_vpi_value v = {0};
    s_vpi_time t = {0};
    s_cb_data later = {0};
    v.format = vpiIntVal;
    v.value.integer = 0;
    vpi_put_value(a, &v, NULL, vpiNoDelay);
    vpi_put_value(b, &v, NULL, vpiNoDelay);
    vpi_put_value(c, &v, NULL, vpiNoDelay);
    t.type = vpiSimTime;
    t.low = 3;
    v.value.integer = 1;
    ev = vpi_put_value(a, &v, &t, vpiPureTransportDelay | vpiReturnEvent);
    CHECK(ev != NULL && vpi_get(vpiScheduled, ev) == 1);
    CHECK(vpi_get(vpiType, ev) == vpiSchedEvent);
    CHECK(vpi_free_object(ev) == 1); /* the event stays */
    ev = vpi_put_value(b, &v, &t, vpiPureTransportDelay | vpiReturnEvent);
    CHECK(ev != NULL);
    vpi_put_value(ev, NULL, NULL, vpiCancelEvent);
    NO_ERROR();
    CHECK(vpi_get(vpiScheduled, ev) == 0);
    t.low = 2;
    vpi_put_value(c, &v, &t, vpiPureTransportDelay);
    t.low = 4;
    v.value.integer = 2;
    ev = vpi_put_value(c, &v, &t, vpiInertialDelay | vpiReturnEvent); /* removes c@2 */
    vpi_put_value(ev, NULL, NULL, vpiCancelEvent);
    NO_ERROR();
    t.low = 5;
    later.reason = cbAfterDelay;
    later.cb_rtn = observe;
    later.time = &t;
    CHECK(vpi_register_cb(&later) != NULL);
    t.low = 1;
    later.cb_rtn = at_one;
    CHECK(vpi_register_cb(&later) != NULL);
  }
  return 0;
}

static PLI_INT32 end(p_cb_data d) {
  (void)d;
  done("values");
  return 0;
}

static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = start;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
