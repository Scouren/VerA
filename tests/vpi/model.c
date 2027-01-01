#include "check.h"

static vpiHandle top;
static int count(PLI_INT32 type, vpiHandle ref) {
  vpiHandle it = vpi_iterate(type, ref);
  int n = 0;
  if (it) while (vpi_scan(it)) n++;
  return n;
}
static int int_of(vpiHandle h) {
  s_vpi_value v = {vpiIntVal};
  vpi_get_value(h, &v);
  return v.value.integer;
}
static vpiHandle first(PLI_INT32 type, vpiHandle ref) {
  vpiHandle it = vpi_iterate(type, ref), h = it ? vpi_scan(it) : NULL;
  if (it && h) vpi_free_object(it);
  return h;
}
static int next_time_at = -1;
static vpiHandle evsel;
static PLI_INT32 next_time(p_cb_data d) {
  s_vpi_time t = {vpiSimTime};
  (void)d;
  vpi_get_time(NULL, &t);
  next_time_at = (int)t.low;
  return 0;
}
static PLI_INT32 at2(p_cb_data d) {   /* a cbReadOnlySynch at 2: y released, nothing in effect */
  vpiHandle y = vpi_handle_by_name("model.y", NULL);
  (void)d;
  CHECK(count(vpiDriver, y) == 0);
  return 0;
}
static PLI_INT32 at1(p_cb_data d) {   /* force y = a is in effect */
  vpiHandle y = vpi_handle_by_name("model.y", NULL), a = vpi_handle_by_name("model.a", NULL), f;
  (void)d;
  f = first(vpiDriver, y);
  CHECK(f && vpi_get(vpiType, f) == vpiForce);
  CHECK(f && vpi_compare_objects(first(vpiLoad, a), f));
  return 0;
}
static PLI_INT32 at4(p_cb_data d) {   /* -> ev[kk][3] from the application: kk is 0 */
  (void)d;
  vpi_put_value(evsel, NULL, NULL, vpiNoDelay);
  NO_ERROR();
  return 0;
}
static PLI_INT32 at3(p_cb_data d) {   /* assign r = a is in effect */
  vpiHandle r = vpi_handle_by_name("model.r", NULL), f;
  (void)d;
  f = first(vpiDriver, r);
  CHECK(f && vpi_get(vpiType, f) == vpiAssignStmt);
  return 0;
}
static PLI_INT32 queue_at0(p_cb_data d) {   /* cbAtStartOfSimTime(0): time 0 has events */
  vpiHandle it = vpi_iterate(vpiTimeQueue, NULL), q;
  s_vpi_time t = {vpiSimTime};
  (void)d;
  q = it ? vpi_scan(it) : NULL;
  if (q) vpi_get_time(q, &t);
  CHECK(q && t.low == 0);
  if (it && q) vpi_free_object(it);
  return 0;
}
static void reg_time(PLI_INT32 reason, PLI_INT32 (*fn)(p_cb_data), unsigned low) {
  s_cb_data cb;
  s_vpi_time t = {vpiSimTime, 0, 0, 0.0};
  memset(&cb, 0, sizeof cb);
  t.low = low;
  cb.reason = reason;
  cb.cb_rtn = fn;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL);
}

static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle it, h, defn, u, pa, ga, e;
  s_vpi_value v;
  (void)d;
  top = vpi_handle_by_name("model", NULL);
  /* UDP definitions */
  CHECK(count(vpiUdpDefn, NULL) == 1);
  defn = first(vpiUdpDefn, NULL);
  CHECK(!strcmp(vpi_get_str(vpiDefName, defn), "mlatch"));
  CHECK(vpi_get(vpiSize, defn) == 2 && vpi_get(vpiPrimType, defn) == vpiSeqPrim);
  CHECK(count(vpiIODecl, defn) == 3 && count(vpiTableEntry, defn) == 3);
  CHECK(vpi_compare_objects(vpi_handle(vpiUdpDefn, first(vpiUdp, top)), defn));
  it = vpi_iterate(vpiTableEntry, defn);
  vpi_scan(it);
  h = vpi_scan(it);
  vpi_free_object(it);
  CHECK(vpi_get(vpiSize, h) == 4);
  v.format = vpiStringVal;
  vpi_get_value(h, &v);
  CHECK(!strcmp(v.value.str, "0(01):?:0"));
  v.format = vpiVectorVal;
  vpi_get_value(h, &v);
  CHECK((unsigned)v.value.vector[0].aval == 0x30003031u && (unsigned)v.value.vector[0].bval == 0x3f003000u);
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  ERROR();
  h = vpi_handle(vpiInitial, defn);
  v.format = vpiScalarVal;
  vpi_get_value(h, &v);
  CHECK(v.value.scalar == vpi1);
  /* ports before nets; connections by name */
  h = vpi_handle_by_name("model.u.a", NULL);
  CHECK(vpi_get(vpiType, h) == vpiPort && vpi_get(vpiConnByName, h) == 1);
  CHECK(vpi_get(vpiConnByName, vpi_handle_by_name("model.v.a", NULL)) == 0);
  /* parameter assignments */
  u = vpi_handle_by_name("model.u", NULL);
  pa = first(vpiParamAssign, u);
  CHECK(pa && vpi_get(vpiConnByName, pa) == 1 && int_of(vpi_handle(vpiRhs, pa)) == 2);
  CHECK(vpi_compare_objects(vpi_handle(vpiLhs, pa), vpi_handle_by_name("model.u.W", NULL)));
  pa = first(vpiParamAssign, vpi_handle_by_name("model.v", NULL));
  CHECK(pa && vpi_get(vpiConnByName, pa) == 0 && int_of(vpi_handle(vpiRhs, pa)) == 4);
  /* generate scope arrays; module instances inside generate blocks */
  CHECK(count(vpiGenScopeArray, top) == 1);
  ga = first(vpiGenScopeArray, top);
  CHECK(vpi_get(vpiSize, ga) == 3 && !strcmp(vpi_get_str(vpiFullName, ga), "model.gen"));
  CHECK(count(vpiGenScope, ga) == 3);
  h = vpi_handle_by_name("model.gen[2]", NULL);
  CHECK(int_of(vpi_handle(vpiIndex, h)) == 2 && vpi_get(vpiArray, h) == 1);
  CHECK(vpi_compare_objects(vpi_handle(vpiGenScopeArray, h), ga));
  CHECK(count(vpiModule, top) == 5);   /* u, v and gen[0..2].inner */
  /* vpiIndex iteration: the element's own index first */
  e = vpi_handle_by_name("model.ev[1][3]", NULL);
  it = vpi_iterate(vpiIndex, e);
  CHECK(it && int_of(vpi_scan(it)) == 3 && int_of(vpi_scan(it)) == 1 && vpi_scan(it) == NULL);
  CHECK(vpi_iterate(vpiIndex, vpi_handle_by_name("model.a", NULL)) == NULL);
  NO_ERROR();
  /* event statements: a constant select is the element; a variable one is put on its element now */
  {
    vpiHandle blk = vpi_handle_by_name("model.refs", NULL), st, e1, e2;
    it = vpi_iterate(vpiStmt, blk);
    st = vpi_scan(it);
    e1 = vpi_handle(vpiNamedEvent, vpi_handle(vpiStmt, st));
    e2 = vpi_handle(vpiNamedEvent, vpi_scan(it));
    vpi_free_object(it);
    CHECK(vpi_compare_objects(e1, vpi_handle_by_name("model.ev[1][3]", NULL)));
    CHECK(e2 && vpi_get(vpiType, e2) == vpiNamedEvent && vpi_get(vpiArray, e2) == 1 && vpi_get(vpiAutomatic, e2) == 0);
    CHECK(int_of(vpi_handle(vpiIndex, e2)) == 3);   /* the innermost index */
    it = vpi_iterate(vpiIndex, e2);
    vpi_scan(it);
    CHECK(vpi_compare_objects(vpi_scan(it), vpi_handle_by_name("model.kk", NULL)));
    vpi_free_object(it);
    evsel = e2;
  }
  /* a named event has no value and no size */
  v.format = vpiIntVal;
  vpi_get_value(e, &v);
  ERROR();
  CHECK(vpi_get(vpiSize, e) == vpiUndefined);
  /* attributes: a later one of the same name replaces an earlier one; no value is 1 */
  {
    vpiHandle dd = vpi_handle_by_name("model.d", NULL), at;
    s_vpi_value av;
    int n = 0, sum = 0;
    it = vpi_iterate(vpiAttribute, dd);
    while (it && (at = vpi_scan(it)) != NULL) {
      av.format = vpiIntVal;
      vpi_get_value(at, &av);
      sum += av.value.integer;
      n++;
      CHECK(vpi_compare_objects(vpi_handle(vpiParent, at), dd) && vpi_get(vpiDefAttribute, at) == 0);
    }
    CHECK(n == 2 && sum == 7);
    at = first(vpiAttribute, top);
    CHECK(at && !strcmp(vpi_get_str(vpiName, at), "top_attr") && vpi_get(vpiDefAttribute, at) == 1 && int_of(at) == 2);
    av.format = vpiIntVal;
    av.value.integer = 9;
    vpi_put_value(at, &av, NULL, vpiNoDelay);
    ERROR();
    CHECK(vpi_iterate(vpiAttribute, vpi_handle_by_name("model.en", NULL)) == NULL);
    /* a port: its declaration's attributes and its connection's */
    n = sum = 0;
    it = vpi_iterate(vpiAttribute, vpi_handle_by_name("model.u.a", NULL));
    while (it && (at = vpi_scan(it)) != NULL) {
      n++;
      sum += int_of(at);
    }
    CHECK(n == 2 && sum == 6);
    NO_ERROR();
  }
  /* time callbacks */
  {
    s_cb_data cb;
    memset(&cb, 0, sizeof cb);
    cb.reason = cbNextSimTime;
    cb.cb_rtn = next_time;
    CHECK(vpi_register_cb(&cb) != NULL);
  }
  reg_time(cbAtStartOfSimTime, queue_at0, 0);
  reg_time(cbReadOnlySynch, at1, 1);
  reg_time(cbReadOnlySynch, at2, 2);
  reg_time(cbReadOnlySynch, at3, 3);
  reg_time(cbAfterDelay, at4, 4);
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  CHECK(next_time_at == 1);   /* registered before time 0: the queue after time 0's */
  {
    s_vpi_value v = {vpiIntVal};
    vpi_get_value(vpi_handle_by_name("model.hits", NULL), &v);
    CHECK(v.value.integer == 1);   /* the put at 4; the HDL's at 10 comes after $finish */
  }
  done("model");
  return 0;
}
static void startup(void) {
  s_cb_data cb;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
