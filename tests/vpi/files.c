#include "check.h"

static void place(const char *name) {
  vpiHandle h = vpi_handle_by_name((PLI_BYTE8 *)name, NULL);
  const char *file;
  CHECK(h != NULL);
  if (!h) return;
  file = vpi_get_str(vpiFile, h);
  printf("%s: %s", name, file ? (strrchr(file, '/') ? strrchr(file, '/') + 1 : file) : "(none)");
  printf(":%d\n", (int)vpi_get(vpiLineNo, h));
}
static PLI_INT32 places(PLI_BYTE8 *u) {
  vpiHandle m;
  (void)u;
  place("files.a");
  place("files.here");
  place("files.u.y");
  m = vpi_handle_by_name((PLI_BYTE8 *)"files.u", NULL);
  printf("%s of ", vpi_get_str(vpiDefName, m)); /* (each call may use the last one's memory) */
  printf("%s\n", strrchr(vpi_get_str(vpiDefFile, m), '/') + 1);
  done("files");
  return 0;
}
static void start(void) {
  s_vpi_systf_data d = {vpiSysTask, 0, (PLI_BYTE8 *)"$places", places, NULL, NULL, NULL};
  vpi_register_systf(&d);
}
void (*vlog_startup_routines[])(void) = {start, NULL};
