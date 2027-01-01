#include "check.h"

static int is_str(const char *a, const char *b) { return a && strcmp(a, b) == 0; }
static int file_is(const char *path, const char *want) {
  char buf[64];
  size_t n;
  FILE *f = fopen(path, "rb");
  if (!f) return 0;
  n = fread(buf, 1, sizeof buf - 1, f);
  fclose(f);
  buf[n] = '\0';
  return strcmp(buf, want) == 0;
}
static int int_of(const char *name) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(vpi_handle_by_name((PLI_BYTE8 *)name, NULL), &v);
  return v.value.integer;
}

static PLI_INT32 finish(p_cb_data d) {
  (void)d;
  vpi_printf("finishing at 5\n");
  vpi_control(vpiFinish, 0);
  return 0;
}

static PLI_INT32 at_one(p_cb_data d) {
  PLI_UINT32 a, b, hm, hf;
  s_vpi_vlog_info info;
  s_vpi_time t = {vpiSimTime, 0, 4, 0.0};
  s_cb_data cb = {0};
  char buf[8];
  int i, plus = 0;
  (void)d;
  hm = (PLI_UINT32)int_of("utilities.hm");
  hf = (PLI_UINT32)int_of("utilities.hf");
  CHECK(hm != 0 && (hm & 7u) == 0); /* $fopen leaves stdout, stderr and the log alone */
  CHECK(vpi_printf((PLI_BYTE8 *)"printf %d %s\n", 7, "ok") == 12);
  a = vpi_mcd_open((PLI_BYTE8 *)"a.log");
  b = vpi_mcd_open((PLI_BYTE8 *)"b.log");
  CHECK(a && b && a != b && !(a & 7u) && !(b & 7u));
  CHECK(vpi_mcd_open((PLI_BYTE8 *)"a.log") == a);
  CHECK(vpi_mcd_open((PLI_BYTE8 *)"hdl.log") == hm);
  CHECK(vpi_mcd_open(NULL) == 0);
  ERROR();
  CHECK(vpi_mcd_printf(a, (PLI_BYTE8 *)"alpha\n") == 6);
  vpi_mcd_printf(a | b, (PLI_BYTE8 *)"both\n");
  CHECK(vpi_mcd_printf(hm, (PLI_BYTE8 *)"hdl\n") == 4);
  CHECK(vpi_mcd_printf(1, (PLI_BYTE8 *)"mcd %d\n", 1) == 6);
  CHECK(vpi_mcd_printf(hf, (PLI_BYTE8 *)"no\n") == EOF); /* an fd is no mcd */
  ERROR();
  CHECK(vpi_mcd_flush(1u << 29) != 0); /* never opened */
  ERROR();
  CHECK(is_str(vpi_mcd_name(a), "a.log"));
  CHECK(is_str(vpi_mcd_name(hf), "fd.log"));
  CHECK(vpi_mcd_name(a | b) == NULL);
  CHECK(is_str(vpi_mcd_name(1), "stdout") && is_str(vpi_mcd_name(2), "stderr"));
  CHECK(vpi_mcd_name(4) != NULL);
  CHECK(vpi_mcd_close(a | b) == 0);
  CHECK(file_is("a.log", "alpha\nboth\n") && file_is("b.log", "both\n"));
  CHECK(vpi_mcd_close(1) == 1 && vpi_mcd_close(2) == 2 && vpi_mcd_close(a) == a);
  CHECK(vpi_mcd_close(hm) == 0 && file_is("hdl.log", "hdl\n"));
  CHECK(vpi_mcd_close(hf) == 0 && vpi_mcd_name(hf) == NULL);
  vpi_flush();
  /* vlog_info */
  CHECK(vpi_get_vlog_info(&info) == 1 && info.argc >= 2 && info.product != NULL);
  for (i = 0; i < info.argc; ++i) plus += strcmp(info.argv[i], "+mode=fast") == 0;
  CHECK(plus == 1);
  /* user data belongs to system task and function calls; saved data to save and restart */
  CHECK(vpi_put_userdata(vpi_handle_by_name((PLI_BYTE8 *)"utilities.hm", NULL), (void *)buf) == 0);
  ERROR();
  CHECK(vpi_get_userdata(vpi_handle_by_name((PLI_BYTE8 *)"utilities.hm", NULL)) == NULL);
  CHECK(vpi_put_data(1, (PLI_BYTE8 *)"abc", 3) == 0);
  ERROR();
  CHECK(vpi_get_data(1, buf, 3) == 0);
  CHECK(vpi_control(9999) == 0);
  ERROR();
  /* vpi_chk_error leaves the status alone; the next routine resets it */
  vpi_handle_by_name((PLI_BYTE8 *)"no.such", NULL);
  {
    s_vpi_error_info e;
    CHECK(vpi_chk_error(&e) == vpiError && e.state == vpiPLI && e.code && e.code[0] && e.message);
    CHECK(vpi_chk_error(NULL) == vpiError);
  }
  vpi_get(vpiType, vpi_handle_by_name((PLI_BYTE8 *)"utilities", NULL));
  NO_ERROR();
  cb.reason = cbAfterDelay;
  cb.cb_rtn = finish;
  cb.time = &t;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  s_vpi_time now = {vpiSimTime};
  (void)d;
  vpi_get_time(NULL, &now);
  CHECK(now.low == 5);
  done("utilities");
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = NULL;
  CHECK(vpi_register_cb(&cb) == NULL); /* no routine */
  ERROR();
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  vpi_register_cb(&cb);
  CHECK(vpi_printf((PLI_BYTE8 *)"startup\n") == 8);
}
static PLI_INT32 sos(p_cb_data d) {
  s_vpi_time t = {vpiSimTime, 0, 1, 0.0};
  s_cb_data cb = {0};
  (void)d;
  cb.reason = cbReadWriteSynch;
  cb.cb_rtn = at_one;
  cb.time = &t;
  vpi_register_cb(&cb);
  return 0;
}
static void startup2(void) {
  s_cb_data cb = {0};
  cb.reason = cbStartOfSimulation;
  cb.cb_rtn = sos;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, startup2, 0};
