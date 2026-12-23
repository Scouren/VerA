#include "check.h"

static s_vpi_time da[36];
static s_vpi_delay dl;

static void layout(int n, int mtm, int pulse) {
  dl.da = da;
  dl.no_of_delays = n;
  dl.time_type = vpiScaledRealTime;
  dl.mtm_flag = mtm;
  dl.pulsere_flag = pulse;
  dl.append_flag = 0;
}
/* The first n values that come back for `obj`. */
static void expect(const char* what, vpiHandle obj, int delays, const double* v) {
  int k;
  layout(delays, 1, 0);
  for (k = 0; k < 36; ++k) da[k].real = -1;
  vpi_get_delays(obj, &dl);
  NO_ERROR();
  for (k = 0; k < 3 * delays; ++k) {
    ++checks_run;
    if (da[k].real != v[k]) ++checks_failed, printf("FAIL %s[%d] = %g, not %g\n", what, k, da[k].real, v[k]);
  }
}
static void put(vpiHandle obj, int delays, int mtm, const double* v) {
  int k;
  layout(delays, mtm, 0);
  for (k = 0; k < delays * (mtm ? 3 : 1); ++k) da[k].type = vpiScaledRealTime, da[k].real = v[k];
  vpi_put_delays(obj, &dl);
  NO_ERROR();
}
static PLI_INT32 look(PLI_BYTE8* u) {
  vpiHandle g = vpi_handle_by_name("top.g", NULL), cell = vpi_handle_by_name("top.u", NULL);
  vpiHandle path = vpi_scan(vpi_iterate(vpiModPath, cell)), check = vpi_scan(vpi_iterate(vpiTchk, cell));
  vpiHandle ca = vpi_scan(vpi_iterate(vpiContAssign, vpi_handle_by_name("top", NULL)));
  static const double gate[] = {1, 2, 3, 4, 5, 6, 7, 7, 7}, assign[] = {2, 4, 6}, paths[] = {1, 3, 5, 2, 4, 9};
  static const double limits[] = {2, 3, 4, 1, 1, 1}, newgate[] = {10, 11, 12, 20, 21, 22, 30, 31, 32}, one[] = {8, 9, 13};
  static const double same[] = {9, 9, 9, 9, 9, 9}, only[] = {9, 9};
  (void)u;
  expect("gate", g, 3, gate);
  expect("assign", ca, 1, assign);
  expect("path", path, 2, paths);
  expect("check", check, 2, limits);
  put(g, 3, 1, newgate);
  expect("gate put", g, 3, newgate);
  put(path, 1, 1, one);
  expect("path put", path, 1, one);
  put(path, 2, 0, only);   /* without mtm_flag the one value is all three (Table 27-1) */
  expect("path put once", path, 2, same);
  put(check, 2, 1, paths);
  expect("check put", check, 2, paths);
  done("mtm");
  return 0;
}
static void startup(void) {
  s_vpi_systf_data t;
  memset(&t, 0, sizeof t);
  t.type = vpiSysTask;
  t.tfname = "$look";
  t.calltf = look;
  vpi_register_systf(&t);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
