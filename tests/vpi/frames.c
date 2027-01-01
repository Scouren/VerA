#include "check.h"

static vpiHandle kept[2];

static int scan(vpiHandle it, vpiHandle* out, int max) {
  int n = 0;
  vpiHandle h;
  while (it && (h = vpi_scan(it)) != NULL) {
    if (n < max) out[n] = h;
    ++n;
  }
  return n;
}
static int value(vpiHandle h) {
  s_vpi_value v = {vpiIntVal};
  CHECK(h != NULL);
  vpi_get_value(h, &v);
  return v.value.integer;
}
static void put(vpiHandle h, int x) {
  s_vpi_value v = {vpiIntVal};
  v.value.integer = x;
  vpi_put_value(h, &v, NULL, vpiNoDelay);
}
static vpiHandle in(vpiHandle frame, const char* name) { return vpi_handle_by_name((PLI_BYTE8*)name, frame); }

static PLI_INT32 deepest(PLI_BYTE8* u) {
  vpiHandle f = vpi_handle(vpiFrame, NULL), all[8], vars[8], outer;
  int k;
  (void)u;
  CHECK(f != NULL && vpi_get(vpiType, f) == vpiFrame);
  CHECK(vpi_get(vpiActive, f) == 1 && vpi_get(vpiValid, f) == vpiValidTrue);
  CHECK(vpi_get(vpiType, vpi_handle(vpiScope, f)) == vpiTask);
  CHECK(strcmp(vpi_get_str(vpiFullName, vpi_handle(vpiScope, f)), "top.fact") == 0);
  CHECK(vpi_compare_objects(vpi_handle(vpiStmt, f), vpi_handle(vpiSysTfCall, NULL)));
  CHECK(scan(vpi_iterate(vpiFrame, vpi_handle(vpiScope, f)), all, 8) == 3);
  CHECK(vpi_compare_objects(all[0], f));
  for (k = 1; f; f = vpi_handle(vpiParent, f), ++k) {   /* n = 1, 2, 3 */
    CHECK(value(in(f, "n")) == k && value(in(f, "below")) == -k);
    CHECK(vpi_get(vpiActive, f) == (k == 1) && vpi_get(vpiValid, f) == vpiValidTrue);
    CHECK(vpi_compare_objects(vpi_handle(vpiFrame, in(f, "n")), f));
    outer = f;
  }
  CHECK(k == 4);
  NO_ERROR();
  CHECK(scan(vpi_iterate(vpiVariables, outer), vars, 8) == 3);   /* n, r, below */
  put(in(outer, "n"), 5);
  CHECK(value(in(outer, "n")) == 5 && value(in(all[0], "n")) == 1 && value(in(all[1], "n")) == 2);
  CHECK(!vpi_compare_objects(in(outer, "n"), in(all[0], "n")));
  NO_ERROR();
  CHECK(vpi_handle(vpiStmt, outer) == NULL);
  ERROR();
  return 0;
}
static PLI_INT32 nested(PLI_BYTE8* u) {   /* all five activations of a function, though the newest are all it needs */
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), all[8];
  int k, n = scan(vpi_iterate(vpiFrame, vpi_handle_by_name("top.sum", NULL)), all, 8);
  (void)u;
  CHECK(n == 5);
  for (k = 0; k < n && k < 8; ++k) CHECK(value(in(all[k], "n")) == k);
  put(call, 1000);
  NO_ERROR();
  return 0;
}
static PLI_INT32 in_static(PLI_BYTE8* u) {   /* called from an automatic task, but not one itself */
  vpiHandle all[8];
  (void)u;
  CHECK(vpi_handle(vpiFrame, NULL) == NULL);
  CHECK(scan(vpi_iterate(vpiFrame, vpi_handle_by_name("top.outer", NULL)), all, 8) == 1);
  CHECK(vpi_get(vpiActive, all[0]) == 0 && vpi_get(vpiValid, all[0]) == vpiValidTrue);
  CHECK(vpi_iterate(vpiFrame, vpi_handle_by_name("top.plain", NULL)) == NULL);
  NO_ERROR();
  return 0;
}
static PLI_INT32 between(PLI_BYTE8* u) {   /* both wait: neither is active */
  int k;
  (void)u;
  CHECK(vpi_handle(vpiFrame, NULL) == NULL);
  CHECK(scan(vpi_iterate(vpiFrame, vpi_handle_by_name("top.pause", NULL)), kept, 2) == 2);
  if (value(in(kept[0], "id")) == 2) {
    vpiHandle first = kept[1];
    kept[1] = kept[0], kept[0] = first;
  }
  for (k = 0; k < 2; ++k) {
    CHECK(value(in(kept[k], "id")) == k + 1 && value(in(kept[k], "left")) == 100 * (k + 1));
    CHECK(vpi_get(vpiValid, kept[k]) == vpiValidTrue && !vpi_get(vpiActive, kept[k]));
  }
  put(in(kept[1], "left"), 300);
  NO_ERROR();
  return 0;
}
static PLI_INT32 last(PLI_BYTE8* u) {
  (void)u;
  CHECK(vpi_compare_objects(vpi_handle(vpiFrame, NULL), kept[1]));
  CHECK(vpi_get(vpiValid, kept[0]) == vpiValidFalse && vpi_get(vpiValid, kept[1]) == vpiValidTrue);
  return 0;
}
static PLI_INT32 after(PLI_BYTE8* u) {   /* 26.6.20 detail 4: a handle keeps its frame until it is freed */
  vpiHandle left = in(kept[1], "left");
  (void)u;
  CHECK(vpi_get(vpiValid, kept[1]) == vpiValidFalse);
  CHECK(value(in(kept[0], "left")) == 101 && value(left) == 301);
  CHECK(vpi_iterate(vpiFrame, vpi_handle_by_name("top.pause", NULL)) == NULL);
  NO_ERROR();
  CHECK(vpi_free_object(kept[1]) == 1);
  value(left);
  ERROR();
  CHECK(vpi_iterate(vpiFrame, vpi_handle_by_name("top", NULL)) == NULL);
  ERROR();
  done("frames");
  return 0;
}
static PLI_INT32 size32(PLI_BYTE8* u) {
  (void)u;
  return 32;
}
static void startup(void) {
  static PLI_INT32 (*const rtn[])(PLI_BYTE8*) = {deepest, in_static, between, last, after, nested};
  static const char* const names[] = {"$deepest", "$static", "$between", "$last", "$after", "$nested"};
  int i;
  for (i = 0; i < 6; ++i) {
    s_vpi_systf_data t;
    memset(&t, 0, sizeof t);
    t.type = i == 5 ? vpiSysFunc : vpiSysTask;
    t.sysfunctype = vpiIntFunc;
    t.tfname = (PLI_BYTE8*)names[i];
    t.calltf = rtn[i];
    t.sizetf = i == 5 ? size32 : NULL;
    vpi_register_systf(&t);
  }
}
void (*vlog_startup_routines[])(void) = {startup, 0};
