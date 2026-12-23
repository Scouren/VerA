/* Verilog-AMS clause 12 on the design of tests/vpi/analog_routines.va: a transient, then
 * an ac analysis at 0, f0 and 2 f0 with f0 = 1 / (2 pi R C).
 *! analysis tran 0 3m 1m
 *! analysis ac 0 318.3098861837907 3
 *! print none
 */
#include "check.h"
#include <math.h>

static int is(const char *got, const char *want) { return got && !strcmp(got, want); }
static int near(double a, double b) { return fabs(a - b) < 1e-9 * (1 + fabs(b)); }
static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static int complex_is(const char *branch, PLI_INT32 what, double re, double im) {
  s_vpi_analog_value v;
  v.format = vpiRealVal;
  vpi_get_analog_value(vpi_handle(what, by(branch)), &v);
  if (near(v.real.real, re) && near(v.imaginary.real, im)) return 1;
  printf("%s: %.12g %.12g, not %.12g %.12g\n", branch, v.real.real, v.imaginary.real, re, im);
  return 0;
}
static vpiHandle reg(PLI_INT32 reason, PLI_INT32 (*f)(p_cb_data), double at, char *data) {
  static s_vpi_time t;
  s_cb_data cb = {0};
  t.type = vpiAnalogTime;
  t.real = at;
  cb.reason = reason;
  cb.cb_rtn = f;
  cb.time = at < 0 ? NULL : &t;
  cb.user_data = data;
  return vpi_register_cb(&cb);
}

/* ---- the functions: $square(x, g) = g x^2, $length(text, n) = strlen(text) + n, $twice(i) = 2 i */
static double arg_real(int k) {
  s_vpi_value v = {vpiRealVal};
  vpi_get_value(vpi_handle_by_index(vpi_handle(vpiSysTfCall, NULL), k), &v);
  return v.value.real;
}
static void put(vpiHandle h, double x) {
  s_vpi_value v = {vpiRealVal};
  v.value.real = x;
  vpi_put_value(h, &v, NULL, vpiNoDelay);
}
static p_vpi_stf_partials square_derivtf(p_cb_data d) {
  static PLI_INT32 of[] = {0}, wrt[] = {1};
  static s_vpi_stf_partials p = {1, of, wrt};
  CHECK(is(d->user_data, "square data"));
  return &p;
}
static PLI_INT32 square_calltf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL);
  double x = arg_real(1), g = arg_real(2);
  if (!is(d->user_data, "square data")) CHECK(0);
  put(call, g * x * x);
  put(vpi_handle_multi(vpiDerivative, call, vpi_handle_by_index(call, 1)), 2 * g * x);
  return 0;
}
static int length_compiled;
static PLI_INT32 length_compiletf(p_cb_data d) {
  vpiHandle a = vpi_handle_by_index(vpi_handle(vpiSysTfCall, NULL), 1);
  s_vpi_value v = {vpiStringVal};
  (void)d;
  ++length_compiled;
  CHECK(vpi_get(vpiType, a) == vpiConstant && vpi_get(vpiConstType, a) == vpiStringConst && vpi_get(vpiSize, a) == 48);
  vpi_get_value(a, &v);
  CHECK(is(v.value.str, "analog"));
  return 0;
}
static PLI_INT32 length_calltf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL);
  s_vpi_value v = {vpiStringVal};
  size_t n;
  (void)d;
  vpi_get_value(vpi_handle_by_index(call, 1), &v);
  n = v.value.str ? strlen(v.value.str) : 0;
  put(call, (double)n + arg_real(2));
  return 0;
}
static PLI_INT32 twice_calltf(p_cb_data d) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL);
  s_vpi_value v = {vpiIntVal};
  (void)d;
  vpi_get_value(vpi_handle_by_index(call, 1), &v);
  v.value.integer *= 2;
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  return 0;
}

static PLI_INT32 hello_calltf(p_cb_data d) {
  vpiHandle a = vpi_handle_by_index(vpi_handle(vpiSysTfCall, NULL), 1);
  s_vpi_value v = {vpiStringVal};
  (void)d;
  v.value.str = "hello";
  vpi_put_value(a, &v, NULL, vpiNoDelay);
  if (vpi_get(vpiType, a) != vpiStringVar || !is(vpi_get_str(vpiName, a), "msg")) CHECK(0);
  return 0;
}

/* ---- the transient */
static int analysis, points, elapsed, removed_ran, rejected, tested;
static double last, forced[4];
static PLI_INT32 on_elapsed(p_cb_data d) {   /* 0.25 ms after the point it was registered at */
  CHECK(d->time->type == vpiAnalogTime && near(d->time->real, vpi_get_analog_time()));
  if (elapsed < 4) forced[elapsed] = d->time->real;
  if (++elapsed < 3) CHECK(reg(acbElapsedTime, on_elapsed, 0.25e-3, NULL) != NULL);
  return 0;
}
static PLI_INT32 never(p_cb_data d) {
  (void)d;
  ++removed_ran;
  return 0;
}
static PLI_INT32 on_test(p_cb_data d) {   /* the first solution at 2 ms is rejected: a point before it comes first */
  (void)d;
  ++tested;
  if (analysis == 1 && !rejected && near(vpi_get_analog_time(), 2e-3)) {
    CHECK(vpi_sim_control(vpiRejectTransientStep, vpi_get_analog_delta()) == 1);
    rejected = 1;
  }
  return 0;
}
static double between;
static PLI_INT32 on_point(p_cb_data d) {
  double t = vpi_get_analog_time(), f = vpi_get_analog_freq();
  s_vpi_time a = {vpiAnalogTime}, s = {vpiScaledRealTime};
  (void)d;
  vpi_get_time(NULL, &a);
  CHECK(near(a.real, t));
  if (analysis == 1) {
    CHECK(f == 0 && near(vpi_get_analog_delta(), t - last));
    if (rejected && last < 2e-3 && t < 2e-3 && t > 1e-3) between = t;
    last = t;
    ++points;
    complex_is("routines.cap", vpiPotential, 1, 0);
    vpi_get_time(by("routines"), &s);
    CHECK(near(s.real, t));                 /* no `timescale: 1 s */
    return 0;
  }
  CHECK(t == 0 && vpi_get_analog_delta() == 0);   /* 12.7, 12.9: 0 out of a transient */
  if (points == 0) {
    CHECK(f == 0);
    CHECK(vpi_get_real(vpiStartFrequency, NULL) == 0 && near(vpi_get_real(vpiEndFrequency, NULL), 318.3098861837907));
  } else {                                         /* H = 1 / (1 + j f/f0), I = (1 - H) / R */
    double w = f / 159.15494309189535, m = 1 + w * w, k = (sqrt(5) - 1) / 2;
    CHECK(near(w, points - 1));
    CHECK(complex_is("routines.cap", vpiPotential, 1 / m, -w / m));
    CHECK(complex_is("routines.res", vpiPotential, 1 - 1 / m, w / m));
    CHECK(complex_is("routines.res", vpiFlow, (1 - 1 / m) / 1e3, w / m / 1e3));
    CHECK(complex_is("routines.cap", vpiFlow, (1 - 1 / m) / 1e3, w / m / 1e3));
    {                                              /* $square: V(k) = 1 / (1 + 2 k), the partial the application gave */
      vpiHandle it = vpi_iterate(vpiBranch, by("routines")), b;
      s_vpi_analog_value v;
      int seen = 0;
      v.format = vpiRealVal;
      while ((b = vpi_scan(it))) {
        if (!is(vpi_get_str(vpiName, vpi_handle(vpiPosNode, b)), "k")) continue;
        vpi_get_analog_value(vpi_handle(vpiPotential, b), &v);
        CHECK(near(v.real.real, 1 / (1 + 2 * k)) && near(v.imaginary.real, 0));
        vpi_get_analog_value(vpi_handle(vpiFlow, b), &v);
        CHECK(near(v.real.real, 2e-3 * k / (1 + 2 * k)));
        ++seen;
      }
      CHECK(seen == 1);
    }
  }
  ++points;
  return 0;
}
static PLI_INT32 on_initial(p_cb_data d) {
  s_vpi_value v = {vpiIntVal};
  s_cb_data info;
  vpiHandle h;
  (void)d;
  ++analysis;
  last = 0;
  points = 0;
  CHECK(vpi_get_analog_time() == 0 && vpi_get_analog_delta() == 0);
  if (analysis > 1) return 0;                      /* its accepted points: the operating point, then the frequencies */
  CHECK(near(vpi_get_real(vpiStartTime, NULL), 0) && near(vpi_get_real(vpiEndTime, NULL), 3e-3) && near(vpi_get_real(vpiTransientMaxStep, NULL), 1e-3));
  NO_ERROR();
  CHECK(vpi_get_real(vpiStartFrequency, NULL) == vpiUndefined);   /* 12.18: of ac analysis */
  ERROR();
  vpi_get_value(by("routines.ticks"), &v);
  CHECK(v.value.integer == 1);
  CHECK(reg(acbElapsedTime, on_elapsed, 0.25e-3, NULL) != NULL);
  h = reg(acbAbsTime, never, 1.5e-3, "mine");
  vpi_get_cb_info(h, &info);
  CHECK(info.reason == acbAbsTime && info.cb_rtn == never && is(info.user_data, "mine") && near(info.time->real, 1.5e-3));
  CHECK(vpi_remove_cb(h) == 1);
  CHECK(reg(acbElapsedTime, never, -1, NULL) == NULL);            /* no time */
  ERROR();
  CHECK(vpi_sim_control(vpiRejectTransientStep, 0.0) == 0);       /* nothing awaits acceptance */
  ERROR();
  return 0;
}
static double potential(const char *node) {   /* of the (node, gnd) branch */
  vpiHandle it = vpi_iterate(vpiBranch, by("routines")), b;
  s_vpi_analog_value v;
  v.format = vpiRealVal;
  v.real.real = -99;
  while ((b = vpi_scan(it)))
    if (is(vpi_get_str(vpiName, vpi_handle(vpiPosNode, b)), node)) vpi_get_analog_value(vpi_handle(vpiPotential, b), &v);
  return v.real.real;
}
static PLI_INT32 on_final(p_cb_data d) {
  s_vpi_value v = {vpiIntVal};
  (void)d;
  if (analysis != 1) return 0;
  vpi_get_value(by("routines.ticks"), &v);
  CHECK(v.value.integer == 4);                     /* at 0, 1, 2 and 3 ms */
  CHECK(near(vpi_get_analog_time(), 3e-3));
  v.format = vpiStringVal;
  vpi_get_value(by("routines.msg"), &v);
  CHECK(is(v.value.str, "hello") && potential("s") == 15);
  CHECK(elapsed == 3 && near(forced[0], 0.25e-3) && near(forced[1], 0.5e-3) && near(forced[2], 0.75e-3));
  CHECK(removed_ran == 0 && rejected == 1 && between > 1e-3 && between < 2e-3);
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  (void)d;
  CHECK(length_compiled == 1);
  CHECK(reg(acbInitialStep, on_initial, -1, NULL) != NULL);
  CHECK(reg(acbAcceptedPoint, on_point, -1, NULL) != NULL);
  CHECK(reg(acbConvergenceTest, on_test, -1, NULL) != NULL);
  CHECK(reg(acbFinalStep, on_final, -1, NULL) != NULL);
  return 0;
}
static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  CHECK(analysis == 2 && points == 4 && tested > 0);
  done("analog_routines");
  return 0;
}
static void startup(void) {
  static s_vpi_analog_systf_data square = {vpiAnalogSysFunc, vpiRealFunc, "$square", square_calltf, NULL, NULL, square_derivtf, "square data"};
  static s_vpi_analog_systf_data length = {vpiAnalogSysFunc, vpiRealFunc, "$length", length_calltf, length_compiletf, NULL, NULL, NULL};
  static s_vpi_analog_systf_data twice = {vpiAnalogSysFunc, vpiIntFunc, "$twice", twice_calltf, NULL, NULL, NULL, NULL};
  static s_vpi_analog_systf_data hello = {vpiAnalogSysTask, 0, "$hello", hello_calltf, NULL, NULL, NULL, NULL};
  s_vpi_analog_systf_data back;
  vpiHandle h = vpi_register_analog_systf(&square);
  s_cb_data cb = {0};
  vpi_get_analog_systf_info(h, &back);
  CHECK(back.type == vpiAnalogSysFunc && back.sysfunctype == vpiRealFunc && is(back.tfname, "$square") && back.calltf == square_calltf && back.derivtf == square_derivtf && is(back.user_data, "square data"));
  CHECK(vpi_register_analog_systf(&length) != NULL && vpi_register_analog_systf(&twice) != NULL && vpi_register_analog_systf(&hello) != NULL);
  NO_ERROR();
  CHECK(vpi_register_analog_systf(&square) == NULL);              /* 12.32: a name is unique in its domain */
  ERROR();
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = ended;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
