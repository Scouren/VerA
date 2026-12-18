#include "check.h"

static int forces, releases, assigns, deassigns, disables, violations;
static s_vpi_time da[18];
static s_vpi_delay dl;

static int scan(vpiHandle it, vpiHandle* out, int max) {
  int n = 0;
  vpiHandle h;
  while (it && (h = vpi_scan(it)) != NULL) {
    if (n < max) out[n] = h;
    ++n;
  }
  return n;
}
static void delays(int n, int mtm, int pulse) {
  dl.da = da;
  dl.no_of_delays = n;
  dl.time_type = vpiScaledRealTime;
  dl.mtm_flag = mtm;
  dl.pulsere_flag = pulse;
}
static PLI_INT32 action(p_cb_data d) {
  switch (d->reason) {
    case cbForce: ++forces; CHECK(d->value && d->value->value.integer == 0); break;
    case cbRelease: ++releases; break;
    case cbAssign: ++assigns; CHECK(vpi_get(vpiType, d->obj) == vpiAssignStmt && d->value->value.integer == 1); break;
    case cbDeassign: ++deassigns; break;
    case cbDisable: ++disables; break;
    case cbTchkViolation:
      ++violations;
      CHECK(vpi_get(vpiType, d->obj) == vpiTchk && vpi_get(vpiTchkType, d->obj) == vpiSetup);
      printf("violation at %u\n", d->time->low);
      break;
  }
  return 0;
}
static void on(PLI_INT32 reason, vpiHandle obj) {
  static s_vpi_time t = {vpiSimTime};
  static s_vpi_value v = {vpiIntVal};
  s_cb_data cb = {0};
  cb.reason = reason;
  cb.cb_rtn = action;
  cb.obj = obj;
  cb.time = &t;
  cb.value = &v;
  CHECK(vpi_register_cb(&cb) != NULL);
}
static PLI_INT32 compiled(p_cb_data d) {
  vpiHandle u = vpi_handle_by_name("top.u1", NULL), paths[4], tchks[4], terms[4], ports[8], t, ip;
  int k;
  (void)d;
  CHECK(scan(vpi_iterate(vpiModPath, u), paths, 4) == 3);
  CHECK(scan(vpi_iterate(vpiTchk, u), tchks, 4) == 2);
  CHECK(vpi_get(vpiPathType, paths[0]) == vpiPathParallel && vpi_get(vpiPathType, paths[1]) == vpiPathFull);
  CHECK(vpi_handle(vpiCondition, paths[0]) == NULL && vpi_handle(vpiCondition, paths[1]) != NULL);
  CHECK(scan(vpi_iterate(vpiModPathIn, paths[2]), terms, 4) == 1 && vpi_get(vpiEdge, terms[0]) == vpiPosedge);
  CHECK(strcmp(vpi_get_str(vpiName, vpi_handle(vpiExpr, terms[0])), "clk") == 0);
  CHECK(vpi_handle(vpiModDataPathIn, paths[2]) != NULL);
  delays(6, 0, 0);
  vpi_get_delays(paths[0], &dl);
  NO_ERROR();
  printf("(a => y) as 6:");
  for (k = 0; k < 6; ++k) printf(" %g", da[k].real);
  printf("\n");
  delays(12, 0, 0);
  vpi_get_delays(paths[2], &dl);
  printf("(posedge clk => (q : d)) as 12:");
  for (k = 0; k < 12; ++k) printf(" %g", da[k].real);
  printf("\n");
  /* a put of 3, read back; mtm and pulsere layouts */
  delays(3, 0, 0);
  da[0].real = 5, da[1].real = 6, da[2].real = 7;
  vpi_put_delays(paths[0], &dl);
  NO_ERROR();
  da[0].real = da[1].real = da[2].real = -1;
  vpi_get_delays(paths[0], &dl);
  CHECK(da[0].real == 5 && da[1].real == 6 && da[2].real == 7);
  delays(2, 1, 1);
  for (k = 0; k < 18; ++k) da[k].type = vpiScaledRealTime, da[k].real = k < 9 ? (k < 3 ? 8 : k < 6 ? 2 : 3) : (k < 12 ? 10 : k < 15 ? 4 : 5);
  vpi_put_delays(paths[0], &dl);
  NO_ERROR();
  for (k = 0; k < 18; ++k) da[k].real = -1;
  vpi_get_delays(paths[0], &dl);
  CHECK(da[0].real == 8 && da[3].real == 2 && da[6].real == 3 && da[9].real == 10 && da[12].real == 4 && da[17].real == 5);
  delays(4, 0, 0);
  vpi_get_delays(paths[0], &dl);
  ERROR();
  /* timing checks */
  t = vpi_handle(vpiTchkRefTerm, tchks[0]);
  CHECK(vpi_get(vpiEdge, t) == vpiPosedge && strcmp(vpi_get_str(vpiName, vpi_handle(vpiExpr, t)), "clk") == 0);
  CHECK(strcmp(vpi_get_str(vpiName, vpi_handle(vpiExpr, vpi_handle(vpiTchkDataTerm, tchks[0]))), "d") == 0);
  CHECK(strcmp(vpi_get_str(vpiName, vpi_handle(vpiTchkNotifier, tchks[0])), "notif") == 0);
  CHECK(vpi_handle(vpiTchkDataTerm, tchks[1]) == NULL);
  CHECK(scan(vpi_iterate(vpiExpr, tchks[0]), terms, 4) == 4);
  delays(1, 0, 0);
  vpi_get_delays(tchks[1], &dl);
  CHECK(da[0].real == 10);
  delays(2, 0, 0);
  vpi_get_delays(tchks[0], &dl);
  ERROR();
  /* inter-module path: u1.y (output) to u2.a (input), joined by y */
  scan(vpi_iterate(vpiPort, u), ports, 8);
  {
    vpiHandle u2p[8];
    scan(vpi_iterate(vpiPort, vpi_handle_by_name("top.u2", NULL)), u2p, 8);
    ip = vpi_handle_multi(vpiInterModPath, ports[4], u2p[0]);
    CHECK(ip != NULL && vpi_get(vpiType, ip) == vpiInterModPath);
    CHECK(vpi_handle_multi(vpiInterModPath, ports[0], ports[4]) == NULL);
    ERROR();
    delays(2, 0, 0);
    da[0].real = 1, da[1].real = 2;
    vpi_put_delays(ip, &dl);
    delays(3, 0, 0);
    vpi_get_delays(ip, &dl);
    CHECK(da[0].real == 1 && da[1].real == 2 && da[2].real == 1);
  }
  on(cbForce, NULL);
  on(cbRelease, vpi_handle_by_name("top.r", NULL));
  on(cbAssign, vpi_handle_by_name("top.r", NULL));
  on(cbDeassign, NULL);
  on(cbDisable, vpi_handle_by_name("top.inner", NULL));
  on(cbTchkViolation, NULL);
  /* callbacks reached from an object and from NULL */
  CHECK(scan(vpi_iterate(vpiCallback, vpi_handle_by_name("top.r", NULL)), terms, 4) == 2);
  CHECK(vpi_iterate(vpiCallback, (vpiHandle)(size_t)1) == NULL);
  ERROR();
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  printf("forces %d releases %d assigns %d deassigns %d disables %d violations %d\n", forces, releases, assigns, deassigns, disables, violations);
  CHECK(forces == 1 && releases == 1 && assigns == 1 && deassigns == 1 && disables == 1 && violations == 2);   /* u1 and u2 share clk and d */
  done("specify");
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
