/* The banner of tests/vpi/analog_model.va's run:
 *! analysis op
 *! print    none
 */
#include "check.h"

static int count(PLI_INT32 type, vpiHandle ref) {
  vpiHandle it = vpi_iterate(type, ref);
  int n = 0;
  if (it) while (vpi_scan(it)) n++;
  return n;
}
static vpiHandle nth(PLI_INT32 type, vpiHandle ref, int k) {
  vpiHandle it = vpi_iterate(type, ref), h = NULL;
  while (it && (h = vpi_scan(it)) != NULL && k-- > 0) {}
  if (h) vpi_free_object(it);
  return h;
}
static int attr(vpiHandle owner, const char *name, int def) {   /* its value, -1 if absent */
  vpiHandle it = vpi_iterate(vpiAttribute, owner), a;
  int r = -1;
  while (it && (a = vpi_scan(it)) != NULL)
    if (!strcmp(vpi_get_str(vpiName, a), name) && vpi_get(vpiDefAttribute, a) == def &&
        vpi_compare_objects(vpi_handle(vpiParent, a), owner)) {
      s_vpi_value v = {vpiIntVal};
      vpi_get_value(a, &v);
      r = v.value.integer;
    }
  return r;
}
static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle top = vpi_handle_by_name("analog_model", NULL), a = vpi_handle_by_name("analog_model.a", NULL);
  vpiHandle proc, blk, st, c, rhs, acc, br;
  s_vpi_value v;
  (void)d;
  CHECK(attr(top, "top_attr", 1) == 3);
  CHECK(attr(a, "def_attr", 1) == 1 && attr(a, "inst_attr", 0) == 11);
  CHECK(attr(nth(vpiPort, a, 0), "port_attr", 0) == 2 && !strcmp(vpi_get_str(vpiName, nth(vpiPort, a, 0)), "t"));
  CHECK(attr(vpi_handle_by_name("analog_model.a.saved", NULL), "var_attr", 0) == 4);
  CHECK(count(vpiProcess, a) == 1);
  proc = nth(vpiProcess, a, 0);
  CHECK(vpi_get(vpiType, proc) == vpiAnalog && attr(proc, "proc_attr", 0) == 2);
  blk = vpi_handle(vpiStmt, proc);
  CHECK(vpi_get(vpiType, blk) == vpiBegin && count(vpiStmt, blk) == 3);
  st = nth(vpiStmt, blk, 0);
  CHECK(vpi_get(vpiType, st) == vpiSysTaskCall && !strcmp(vpi_get_str(vpiName, st), "$strobe") && vpi_get(vpiUserDefn, st) == 0);
  CHECK(count(vpiArgument, st) == 2);
  st = nth(vpiStmt, blk, 1);
  CHECK(vpi_get(vpiType, st) == vpiAssignment && attr(st, "stmt_attr", 0) == 3);
  c = nth(vpiStmt, blk, 2);
  CHECK(vpi_get(vpiType, c) == vpiContrib && vpi_get(vpiDirect, c) == 1 && vpi_get(vpiFlow, c) == 1);
  br = vpi_handle_by_name("analog_model.a.b", NULL);
  CHECK(br && vpi_compare_objects(vpi_handle(vpiBranch, c), br));
  rhs = vpi_handle(vpiRhs, c);
  CHECK(vpi_get(vpiType, rhs) == vpiOperation && vpi_get(vpiOpType, rhs) == vpiDivOp && count(vpiOperand, rhs) == 2);
  v.format = vpiRealVal;
  vpi_get_value(nth(vpiOperand, rhs, 1), &v);
  CHECK(v.value.real == 2000.0);
  acc = nth(vpiArgument, nth(vpiStmt, blk, 0), 1);
  CHECK(vpi_get(vpiType, acc) == vpiAccessFunc && vpi_compare_objects(vpi_handle(vpiBranch, acc), br));
  CHECK(!strcmp(vpi_get_str(vpiName, vpi_handle(vpiDiscipline, acc)), "electrical"));
  CHECK(vpi_handle(vpiLhs, c) == NULL);
  ERROR();
  /* natures and disciplines (11.6.2), ports and nodes (11.6.4, 11.6.5) */
  {
    vpiHandle elec = vpi_handle(vpiDiscipline, acc), pn = vpi_handle_by_name("analog_model.a.t", NULL), node;
    CHECK(!strcmp(vpi_get_str(vpiName, vpi_handle(vpiPotentialNature, elec)), "Voltage"));
    CHECK(!strcmp(vpi_get_str(vpiName, vpi_handle(vpiFlowNature, elec)), "Current"));
    CHECK(count(vpiNature, NULL) > 2 && count(vpiDiscipline, NULL) > 2);
    CHECK(pn && vpi_get(vpiType, pn) == vpiPort);
    node = vpi_handle(vpiNode, pn);
    CHECK(node && vpi_get(vpiType, node) == vpiNode && !strcmp(vpi_get_str(vpiName, vpi_handle(vpiDiscipline, node)), "electrical"));
    CHECK(vpi_get_str(vpiName, vpi_handle(vpiPotential, br)) == NULL);   /* a quantity has no name */
    ERROR();
    CHECK(vpi_iterate(vpiPort, vpi_handle_by_name("analog_model.p", NULL)) == NULL);   /* 11.6.8: no port: an empty iteration */
    NO_ERROR();
  }
  done("analog_model");
  return 0;
}
static void startup(void) {
  s_cb_data cb;
  memset(&cb, 0, sizeof cb);
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
