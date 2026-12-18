#include "check.h"

static vpiHandle top;
static int count(PLI_INT32 type, vpiHandle ref) {
  vpiHandle it = vpi_iterate(type, ref);
  int n = 0;
  if (it) while (vpi_scan(it)) ++n;
  return n;
}
static vpiHandle by(const char *name) {
  vpiHandle h = vpi_handle_by_name((PLI_BYTE8 *)name, NULL);
  CHECK(h != NULL);
  return h;
}
static int int_of(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  return v.value.integer;
}
static int is(const char *got, const char *want) { return got && strcmp(got, want) == 0; }

static PLI_INT32 walk(p_cb_data d) {
  vpiHandle it, h, u, arr, a1, bus, mem, w;
  (void)d;
  it = vpi_iterate(vpiModule, NULL);
  top = vpi_scan(it);
  CHECK(top && vpi_scan(it) == NULL);
  CHECK(is(vpi_get_str(vpiName, top), "objects") && is(vpi_get_str(vpiFullName, top), "objects") && is(vpi_get_str(vpiDefName, top), "objects"));
  CHECK(is(vpi_get_str(vpiType, top), "vpiModule"));
  CHECK(vpi_get(vpiTopModule, top) == 1);
  CHECK(vpi_get(vpiTimeUnit, top) == -9 && vpi_get(vpiTimePrecision, top) == -12);
  CHECK(vpi_get(vpiTimePrecision, NULL) == -12);
  CHECK(vpi_handle(vpiIndex, top) == NULL);
  NO_ERROR();
  CHECK(vpi_get(vpiSize, top) == vpiUndefined);
  ERROR();
  /* module ->> ... */
  CHECK(count(vpiModule, top) == 3);   /* u, arr[1], arr[0] */
  CHECK(count(vpiModuleArray, top) == 1);
  CHECK(count(vpiNet, top) == 2);      /* bus, s */
  CHECK(count(vpiNetArray, top) == 1);
  CHECK(count(vpiReg, top) == 1);
  CHECK(count(vpiRegArray, top) == 2);
  CHECK(count(vpiMemory, top) == 2);
  CHECK(count(vpiIntegerVar, top) == 2);
  CHECK(count(vpiRealVar, top) == 1);
  CHECK(count(vpiTimeVar, top) == 1);
  CHECK(count(vpiNamedEvent, top) == 1);
  CHECK(count(vpiParameter, top) == 2);
  CHECK(count(vpiPrimitive, top) == 1 && count(vpiGate, top) == 1);
  CHECK(count(vpiContAssign, top) == 1);
  CHECK(count(vpiProcess, top) == 2 && count(vpiInitial, top) == 1 && count(vpiAlways, top) == 1);
  CHECK(count(vpiTask, top) == 1 && count(vpiFunction, top) == 1 && count(vpiNamedBegin, top) == 1);
  CHECK(count(vpiPort, top) == 0);
  NO_ERROR();
  /* instances */
  u = by("objects.u");
  CHECK(is(vpi_get_str(vpiDefName, u), "leaf") && vpi_get(vpiTopModule, u) == 0);
  CHECK(vpi_compare_objects(vpi_handle(vpiModule, u), top));
  CHECK(count(vpiPort, u) == 2);
  h = by("objects.u.a"); /* a port comes before its net of the same name */
  CHECK(vpi_get(vpiType, h) == vpiPort && vpi_get(vpiSize, h) == 8 && vpi_get(vpiDirection, h) == vpiInput);
  h = vpi_handle(vpiLowConn, h);
  CHECK(vpi_get(vpiType, h) == vpiNet && is(vpi_get_str(vpiFullName, h), "objects.u.a"));
  CHECK(int_of(by("objects.u.W")) == 8 && int_of(by("objects.arr[0].W")) == 4);
  CHECK(vpi_get(vpiSize, by("objects.arr[0].a")) == 4);
  CHECK(vpi_handle_by_name((PLI_BYTE8 *)"leaf.a", NULL) == NULL);
  ERROR();
  CHECK(vpi_compare_objects(vpi_handle(vpiModule, by("objects.u.inner")), u));
  /* ports */
  it = vpi_iterate(vpiPort, u);
  h = vpi_scan(it);
  CHECK(h && vpi_get(vpiType, h) == vpiPort && is(vpi_get_str(vpiName, h), "a") && vpi_get(vpiPortIndex, h) == 0 && vpi_get(vpiDirection, h) == vpiInput);
  CHECK(vpi_compare_objects(h, by("objects.u.a")));
  CHECK(vpi_compare_objects(vpi_handle(vpiHighConn, h), by("objects.bus")));
  h = vpi_scan(it);
  CHECK(h && vpi_get(vpiDirection, h) == vpiOutput && vpi_get(vpiSize, h) == 1);
  CHECK(vpi_scan(it) == NULL);
  /* the module array */
  arr = by("objects.arr");
  CHECK(vpi_get(vpiType, arr) == vpiModuleArray && vpi_get(vpiSize, arr) == 2 && is(vpi_get_str(vpiName, arr), "arr"));
  a1 = vpi_handle_by_index(arr, 1);
  CHECK(a1 && is(vpi_get_str(vpiFullName, a1), "objects.arr[1]"));
  CHECK(vpi_get(vpiArray, a1) == 1 && int_of(vpi_handle(vpiIndex, a1)) == 1);
  CHECK(vpi_compare_objects(vpi_handle(vpiModuleArray, a1), arr));
  CHECK(int_of(vpi_handle(vpiLeftRange, arr)) == 1 && int_of(vpi_handle(vpiRightRange, arr)) == 0);
  CHECK(count(vpiModule, arr) == 2);
  NO_ERROR();
  /* nets and regs */
  bus = by("objects.bus");
  CHECK(vpi_get(vpiType, bus) == vpiNet && vpi_get(vpiNetType, bus) == vpiWire && vpi_get(vpiVector, bus) == 1 && vpi_get(vpiScalar, bus) == 0);
  CHECK(vpi_get(vpiSize, bus) == 8 && int_of(bus) == 9);
  CHECK(int_of(vpi_handle(vpiLeftRange, bus)) == 7 && int_of(vpi_handle(vpiRightRange, bus)) == 0);
  CHECK(count(vpiBit, bus) == 8);
  h = vpi_handle_by_index(bus, 3);
  CHECK(h && vpi_get(vpiType, h) == vpiNetBit && is(vpi_get_str(vpiName, h), "bus[3]") && int_of(h) == 1);
  CHECK(vpi_compare_objects(vpi_handle(vpiParent, h), bus));
  CHECK(vpi_compare_objects(h, by("objects.bus[3]")));
  CHECK(vpi_get(vpiScalar, by("objects.s")) == 1);
  CHECK(vpi_get(vpiLineNo, bus) == 10);
  {
    const char *f = vpi_get_str(vpiFile, bus);
    CHECK(f && strstr(f, "objects.v") != NULL);
  }
  CHECK(vpi_handle(vpiNamedEvent, bus) == NULL);
  ERROR();
  /* arrays */
  mem = by("objects.mem");
  CHECK(vpi_get(vpiType, mem) == vpiRegArray && vpi_get(vpiSize, mem) == 4 && vpi_get(vpiIsMemory, mem) == 1);
  h = vpi_handle_by_index(mem, 1);
  CHECK(h && vpi_get(vpiType, h) == vpiReg && vpi_get(vpiSize, h) == 8 && int_of(h) == 0x11 && is(vpi_get_str(vpiName, h), "mem[1]"));
  CHECK(count(vpiMemoryWord, mem) == 4);
  CHECK(vpi_handle_by_index(mem, 7) == NULL);
  ERROR();
  w = by("objects.grid");
  CHECK(vpi_get(vpiMultiArray, w) == 1 && vpi_get(vpiSize, w) == 4);
  {
    PLI_INT32 idx[2] = {1, 3};
    h = vpi_handle_by_multi_index(w, 2, idx);
    CHECK(h && int_of(h) == 2 && is(vpi_get_str(vpiFullName, h), "objects.grid[1][3]"));
  }
  h = by("objects.ints");
  CHECK(vpi_get(vpiType, h) == vpiIntegerVar && vpi_get(vpiArray, h) == 1);
  h = vpi_handle_by_index(h, 2);
  CHECK(h && vpi_get(vpiType, h) == vpiVarSelect && int_of(h) == 42);
  CHECK(vpi_get(vpiType, by("objects.reals")) == vpiRealVar);
  CHECK(vpi_get(vpiType, by("objects.nets")) == vpiNetArray && vpi_get(vpiType, by("objects.nets[1]")) == vpiNet);
  /* parameters */
  h = by("objects.L");
  CHECK(vpi_get(vpiType, h) == vpiParameter && vpi_get(vpiLocalParam, h) == 1 && int_of(h) == 8);
  CHECK(vpi_get(vpiLocalParam, by("objects.P")) == 0);
  /* scopes */
  h = by("objects.blk");
  CHECK(vpi_get(vpiType, h) == vpiNamedBegin && count(vpiReg, h) == 1);
  CHECK(vpi_compare_objects(vpi_handle(vpiScope, by("objects.blk.inner")), h));
  CHECK(vpi_compare_objects(vpi_handle(vpiModule, by("objects.blk.inner")), top));
  h = by("objects.fn");
  CHECK(vpi_get(vpiType, h) == vpiFunction && vpi_get(vpiFuncType, h) == vpiSizedFunc && vpi_get(vpiSize, h) == 4);
  CHECK(vpi_get(vpiType, by("objects.tk")) == vpiTask);
  CHECK(vpi_handle_by_name((PLI_BYTE8 *)"inner", by("objects.u")) != NULL);
  /* a primitive */
  it = vpi_iterate(vpiPrimitive, top);
  h = vpi_scan(it);
  vpi_free_object(it);
  CHECK(h && vpi_get(vpiType, h) == vpiGate && vpi_get(vpiPrimType, h) == vpiAndPrim && is(vpi_get_str(vpiName, h), "g1") && is(vpi_get_str(vpiDefName, h), "and"));
  CHECK(count(vpiPrimTerm, h) == 3);
  /* the continuous assignment */
  it = vpi_iterate(vpiContAssign, top);
  h = vpi_scan(it);
  vpi_free_object(it);
  CHECK(h && vpi_compare_objects(vpi_handle(vpiLhs, h), bus));
  w = vpi_handle(vpiRhs, h);
  CHECK(w && vpi_get(vpiType, w) == vpiOperation && vpi_get(vpiOpType, w) == vpiConcatOp && count(vpiOperand, w) == 2);
  /* iterators */
  it = vpi_iterate(vpiNet, top);
  CHECK(is(vpi_get_str(vpiType, it), "vpiIterator") && vpi_get(vpiIteratorType, it) == vpiNet);
  CHECK(vpi_compare_objects(vpi_handle(vpiUse, it), top));
  vpi_free_object(it);
  CHECK(vpi_iterate(vpiNet, by("objects.blk")) == NULL); /* none there */
  NO_ERROR();
  CHECK(vpi_get(vpiType, NULL) == vpiUndefined);
  ERROR();
  done("objects");
  return 0;
}

static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = walk;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
