#include "check.h"

static int count(PLI_INT32 type, vpiHandle h) {
  vpiHandle it = vpi_iterate(type, h);
  int n = 0;
  while (it && vpi_scan(it)) ++n;
  return n;
}
static vpiHandle nth(PLI_INT32 type, vpiHandle h, int k) {
  vpiHandle it = vpi_iterate(type, h), x = NULL;
  while (it && k-- >= 0) x = vpi_scan(it);
  return x;
}
static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle m = vpi_handle_by_name("rel", NULL), g = nth(vpiPrimitive, m, 0), ca = nth(vpiContAssign, m, 0), f, io, dl, body, s, x;
  (void)d;
  dl = vpi_handle(vpiDelay, g);
  CHECK(vpi_get(vpiType, dl) == vpiOperation && vpi_get(vpiOpType, dl) == vpiListOp && count(vpiOperand, dl) == 2);
  CHECK(vpi_get(vpiType, vpi_handle(vpiDelay, ca)) == vpiConstant);
  CHECK(vpi_get(vpiSize, g) == 2);   /* the inputs */
  f = vpi_handle_by_name("rel.twice", NULL);
  io = nth(vpiIODecl, f, 0);
  CHECK(io && vpi_get(vpiDirection, io) == vpiInput && vpi_get(vpiSize, io) == 4 && strcmp(vpi_get_str(vpiName, io), "v") == 0);
  CHECK(vpi_compare_objects(vpi_handle(vpiExpr, io), vpi_handle_by_name("rel.twice.v", NULL)));
  body = vpi_handle(vpiStmt, nth(vpiProcess, m, 0));
  s = nth(vpiStmt, body, 0);
  printf("%s\n", vpi_get_str(vpiDecompile, vpi_handle(vpiRhs, s)));
  s = nth(vpiStmt, body, 1);
  CHECK(vpi_get(vpiType, s) == vpiCase && count(vpiExpr, nth(vpiCaseItem, s, 0)) == 2 && count(vpiExpr, nth(vpiCaseItem, s, 1)) == 0);
  x = vpi_handle(vpiRhs, nth(vpiStmt, body, 2));
  CHECK(vpi_get(vpiOpType, x) == vpiMultiConcatOp && count(vpiOperand, x) == 2 && vpi_get(vpiType, nth(vpiOperand, x, 1)) == vpiPartSelect);
  printf("%s\n", vpi_get_str(vpiDecompile, x));
  x = vpi_handle(vpiRhs, nth(vpiStmt, body, 3));
  CHECK(vpi_compare_objects(vpi_handle(vpiFunction, x), f) && count(vpiArgument, x) == 1 && vpi_get(vpiFuncType, x) == vpiIntFunc);
  s = nth(vpiStmt, body, 4);
  CHECK(vpi_get(vpiType, s) == vpiEventStmt && vpi_compare_objects(vpi_handle(vpiNamedEvent, s), vpi_handle_by_name("rel.go", NULL)));
  CHECK(vpi_handle(vpiParent, vpi_handle_by_name("rel.a", NULL)) == NULL);
  ERROR();
  done("relations");
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
