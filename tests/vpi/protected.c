#include "check.h"

static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle m = vpi_handle_by_name("p", NULL), clear = vpi_handle_by_name("p.clear_r", NULL);
  vpiHandle hidden = vpi_handle_by_name("p.hidden_r", NULL), seen = vpi_handle_by_name("p.seen_r", NULL);
  s_vpi_value v;
  (void)d;
  CHECK(m && clear && hidden && seen);
  NO_ERROR();
  CHECK(vpi_get(vpiIsProtected, m) == 0);
  CHECK(vpi_get(vpiIsProtected, clear) == 0);
  CHECK(vpi_get(vpiIsProtected, hidden) == 1);
  CHECK(vpi_get(vpiIsProtected, seen) == 1);
  /* the position of protected text is its envelope's (`pragma protect begin_protected, line 11) */
  CHECK(vpi_get(vpiLineNo, seen) == 11);
  CHECK(strstr(vpi_get_str(vpiFile, seen), "protected.v") != NULL);
  /* 26.3.5: of a protected object only its type and whether it is protected; 26.6.26 c: the size */
  CHECK(vpi_get(vpiType, hidden) == vpiReg);
  NO_ERROR();
  CHECK(vpi_get(vpiLineNo, hidden) == vpiUndefined);
  ERROR();
  CHECK(vpi_get_str(vpiFullName, hidden) == NULL);
  ERROR();
  CHECK(vpi_handle(vpiModule, hidden) == NULL);
  ERROR();
  CHECK(vpi_get(vpiSize, hidden) == 1);
  NO_ERROR();
  v.format = vpiIntVal;
  vpi_get_value(clear, &v);
  NO_ERROR();
  vpi_get_value(hidden, &v);   /* no viewport: no access */
  ERROR();
  vpi_get_value(seen, &v);     /* viewport access="read" */
  NO_ERROR();
  v.value.integer = 1;
  vpi_put_value(seen, &v, NULL, vpiNoDelay);   /* read only */
  ERROR();
  done("protected");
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
