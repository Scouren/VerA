/* The analog object diagrams of Verilog-AMS 11.6 (module, nature and discipline, ports,
 * nodes, branches, quantities, nets, variables, parameters, contribs), relation by relation
 * and property by property, on tests/vpi/analog_objects.va:
 *! analysis op
 *! print none
 */
#include "check.h"
#include <math.h>

static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static int is(const char *got, const char *want) { return got && !strcmp(got, want); }
static int str(PLI_INT32 prop, vpiHandle h, const char *want) { return h && is(vpi_get_str(prop, h), want); }
static int same(vpiHandle a, vpiHandle b) { return a && b && vpi_compare_objects(a, b); }
static int near(double a, double b) { return fabs(a - b) < 1e-9; }
/* The members of an iteration, by name, separated by spaces. */
static char *names(PLI_INT32 type, vpiHandle ref) {
  static char buf[512];
  vpiHandle it = vpi_iterate(type, ref), h;
  buf[0] = 0;
  while (it && (h = vpi_scan(it))) {
    char *s = vpi_get_str(vpiName, h);
    if (buf[0]) strcat(buf, " ");
    strcat(buf, s ? s : "?");
  }
  return buf;
}
static int count(PLI_INT32 type, vpiHandle ref) {
  vpiHandle it = vpi_iterate(type, ref);
  int n = 0;
  while (it && vpi_scan(it)) n++;
  return n;
}
static vpiHandle nth(PLI_INT32 type, vpiHandle ref, int k) {
  vpiHandle it = vpi_iterate(type, ref), h = NULL;
  while (it && k-- >= 0 && (h = vpi_scan(it))) {}
  if (h) vpi_free_object(it);
  return h;
}
static double real(vpiHandle h) {
  s_vpi_value v = {vpiRealVal};
  v.value.real = -99;
  if (h) vpi_get_value(h, &v);
  return v.value.real;
}
static int integer(vpiHandle h) {
  s_vpi_value v = {vpiIntVal};
  v.value.integer = -99;
  if (h) vpi_get_value(h, &v);
  return v.value.integer;
}
static char *text(vpiHandle h, PLI_INT32 format) {
  s_vpi_value v = {vpiStringVal};
  v.format = format;
  v.value.str = NULL;
  if (h) vpi_get_value(h, &v);
  return v.value.str;
}
static double quantity(vpiHandle q) {
  s_vpi_analog_value v;
  v.format = vpiRealVal;
  v.real.real = -99;
  if (q) vpi_get_analog_value(q, &v);
  return v.real.real;
}

static void modules(void) {   /* 11.6.1 */
  vpiHandle top = by("objects"), u1 = by("objects.u1");
  CHECK(vpi_get(vpiType, top) == vpiModule && vpi_get(vpiTopModule, top) == 1 && vpi_get(vpiTopModule, u1) == 0);
  CHECK(str(vpiDefName, u1, "leaf"));
  CHECK(str(vpiName, u1, "u1") && str(vpiFullName, u1, "objects.u1"));
  CHECK(vpi_get(vpiDefLineNo, u1) == 25 && vpi_get(vpiLineNo, u1) == 14);
  CHECK(strstr(vpi_get_str(vpiDefFile, u1), "analog_objects.va") && strstr(vpi_get_str(vpiFile, u1), "analog_objects.va"));
  CHECK(vpi_get(vpiCellInstance, u1) == 0 && vpi_get(vpiProtected, u1) == 0);
  CHECK(is(names(vpiModule, top), "u1 u2 u3"));
  CHECK(is(names(vpiNode, top), "a b gnd bus"));
  CHECK(is(names(vpiNet, u1), "p m") && is(names(vpiNode, by("objects.u3")), "q s x"));
  CHECK(is(names(vpiPort, u1), "p m") && is(names(vpiIODecl, u1), "p m"));
  CHECK(is(names(vpiVariables, u1), "v hist count name") && count(vpiVariables, top) == 0);
  CHECK(is(names(vpiParameter, top), "gain n mode") && is(names(vpiParameter, u1), "R"));
  CHECK(is(names(vpiBranch, top), "ab bb "));   /* declared ones in order, then the unnamed (a, gnd) */
  CHECK(count(vpiReg, top) == 0 && count(vpiMemory, top) == 0 && count(vpiPrimitive, top) == 0);
  NO_ERROR();
  CHECK(same(vpi_handle(vpiModule, u1), top) && vpi_handle(vpiModule, top) == NULL);
}

static void natures(void) {   /* 11.6.2 */
  vpiHandle d = vpi_handle(vpiDiscipline, by("objects.a")), v = vpi_handle(vpiPotentialNature, d), p;
  CHECK(str(vpiName, d, "electrical") && str(vpiName, v, "Voltage") && str(vpiName, vpi_handle(vpiFlowNature, d), "Current"));
  CHECK(vpi_handle(vpiParent, v) == NULL && count(vpiChild, v) == 0);
  CHECK(count(vpiParamAssign, v) == 4);     /* units, access, idt_nature, abstol */
  p = nth(vpiParamAssign, v, 0);
  CHECK(str(vpiName, vpi_handle(vpiLhs, p), "units") && is(text(vpi_handle(vpiRhs, p), vpiStringVal), "V"));
  CHECK(count(vpiParamAssign, d) == 0);
}

static void ports(void) {   /* 11.6.4 */
  vpiHandle p = by("objects.u2.p"), m = by("objects.u2.m"), q = by("objects.u3.q"), bit;
  CHECK(vpi_get(vpiType, p) == vpiPort && vpi_get(vpiPortIndex, p) == 0 && vpi_get(vpiPortIndex, m) == 1);
  CHECK(vpi_get(vpiDirection, p) == vpiInout && vpi_get(vpiDirection, m) == vpiInput);
  CHECK(vpi_get(vpiConnByName, p) == 1 && vpi_get(vpiConnByName, by("objects.u1.p")) == 0);
  CHECK(vpi_get(vpiExplicitName, p) == 0 && vpi_get(vpiLineNo, p) == 25 && strstr(vpi_get_str(vpiFile, p), "analog_objects.va"));
  CHECK(vpi_get(vpiScalar, p) == 1 && vpi_get(vpiVector, p) == 0 && vpi_get(vpiSize, p) == 1);
  CHECK(str(vpiFullName, vpi_handle(vpiHighConn, p), "objects.b") && str(vpiFullName, vpi_handle(vpiLowConn, p), "objects.u2.p"));
  CHECK(vpi_get(vpiType, vpi_handle(vpiLowConn, p)) == vpiNet && str(vpiFullName, vpi_handle(vpiHighConn, m), "objects.gnd"));
  CHECK(str(vpiFullName, vpi_handle(vpiNode, p), "objects.u2.p") && same(vpi_handle(vpiModule, p), by("objects.u2")));
  CHECK(vpi_get(vpiScalar, q) == 0 && vpi_get(vpiVector, q) == 1 && vpi_get(vpiSize, q) == 3 && count(vpiBit, q) == 3);
  bit = nth(vpiBit, q, 0);
  CHECK(vpi_get(vpiType, bit) == vpiPortBit && vpi_get(vpiSize, bit) == 1 && same(vpi_handle(vpiParent, bit), q));
  CHECK(str(vpiFullName, vpi_handle(vpiLowConn, bit), "objects.u3.q[0]") && str(vpiFullName, vpi_handle(vpiHighConn, bit), "objects.bus[2]"));
  NO_ERROR();
  CHECK(vpi_get_str(vpiName, bit) == NULL);   /* NOTE 4 */
  ERROR();
  CHECK(vpi_get(vpiPortIndex, bit) == vpiUndefined);
  ERROR();
}

static void nodes(void) {   /* 11.6.5, 11.6.8 */
  vpiHandle a = nth(vpiNode, by("objects"), 0), bus = nth(vpiNode, by("objects"), 3), bit;
  CHECK(vpi_get(vpiType, a) == vpiNode && str(vpiFullName, a, "objects.a") && vpi_get(vpiImplicitDecl, a) == 0 && vpi_get(vpiLineNo, a) == 9);
  CHECK(strstr(vpi_get_str(vpiFile, a), "analog_objects.va") && same(vpi_handle(vpiModule, a), by("objects")));
  CHECK(vpi_get(vpiScalar, a) == 1 && vpi_get(vpiVector, a) == 0 && vpi_get(vpiSize, a) == 1);
  CHECK(is(names(vpiNet, a), "a p s"));             /* the nets that meet there: also u1's p and u3's s */
  CHECK(is(names(vpiBranch, a), "ab  "));          /* ab, (a, gnd), and u1's (p, m) */
  CHECK(same(vpi_handle(vpiNode, by("objects.a")), a) && vpi_get(vpiDomain, by("objects.a")) == vpiContinuous);
  CHECK(is(names(vpiPortInst, by("objects.b")), "m p") && is(names(vpiPort, vpi_handle(vpiLowConn, by("objects.u1.p"))), "p"));
  CHECK(vpi_get(vpiScalar, bus) == 0 && vpi_get(vpiVector, bus) == 1 && vpi_get(vpiSize, bus) == 3 && count(vpiBit, bus) == 3);
  CHECK(integer(vpi_handle(vpiLeftRange, bus)) == 2 && integer(vpi_handle(vpiRightRange, bus)) == 0);
  bit = vpi_handle_by_index(bus, 1);
  CHECK(str(vpiName, bit, "bus[1]") && integer(vpi_handle(vpiIndex, bit)) == 1 && same(vpi_handle(vpiParent, bit), bus) && vpi_get(vpiScalar, bit) == 1);
  CHECK(same(bit, vpi_handle(vpiNode, by("objects.bus[1]"))) && same(nth(vpiBit, bus, 1), bit));
  CHECK(is(names(vpiNet, bit), "bus[1] q[1]"));
  NO_ERROR();
  CHECK(vpi_handle_by_index(bus, 3) == NULL);
  ERROR();
}

static void branches(void) {   /* 11.6.6, 11.6.7, 11.6.20: V(a) = 2 behind 2 and 1 ohm, V(b) = 2/3 */
  vpiHandle top = by("objects"), u1 = by("objects.u1"), u3 = by("objects.u3"), ab = by("objects.ab"), bb = by("objects.bb"), h, q, c;
  CHECK(vpi_get(vpiType, ab) == vpiBranch && vpi_get(vpiLineNo, ab) == 12 && vpi_get(vpiSize, ab) == 1 && vpi_get(vpiScalar, ab) == 1);
  CHECK(str(vpiName, vpi_handle(vpiPosNode, ab), "a") && str(vpiName, vpi_handle(vpiNegNode, ab), "b"));
  CHECK(str(vpiName, vpi_handle(vpiDiscipline, ab), "electrical") && same(vpi_handle(vpiModule, ab), top));
  q = vpi_handle(vpiPotential, ab);
  CHECK(vpi_get(vpiType, q) == vpiQuantity && same(vpi_handle(vpiBranch, q), ab) && str(vpiName, vpi_handle(vpiNature, q), "Voltage"));
  CHECK(vpi_get(vpiSource, q) == 0 && vpi_get(vpiEquationTarget, q) == 0 && vpi_get(vpiImplicitDecl, q) == 0 && count(vpiContrib, q) == 0);
  CHECK(near(quantity(q), 4.0 / 3) && near(quantity(vpi_handle(vpiFlow, ab)), 0));   /* nothing contributes to ab: u1's branch is another */
  h = nth(vpiBranch, u1, 0);
  CHECK(str(vpiName, h, "") && str(vpiFullName, vpi_handle(vpiPosNode, h), "objects.u1.p") && vpi_get(vpiLineNo, h) == 38);
  q = vpi_handle(vpiFlow, h);
  CHECK(near(quantity(q), 2.0 / 3) && str(vpiName, vpi_handle(vpiNature, q), "Current"));
  CHECK(vpi_get(vpiSource, q) == 1 && vpi_get(vpiSource, vpi_handle(vpiPotential, h)) == 0 && vpi_get(vpiImplicitDecl, q) == 1);
  CHECK(count(vpiContrib, q) == 1 && count(vpiContrib, h) == 1);
  c = nth(vpiContrib, q, 0);
  CHECK(vpi_get(vpiType, c) == vpiContrib && vpi_get(vpiDirect, c) == 1 && vpi_get(vpiFlow, c) == 1 && same(vpi_handle(vpiBranch, c), h));
  CHECK(near(real(c), 2.0 / 3) && vpi_get(vpiType, vpi_handle(vpiRhs, c)) == vpiOperation);
  /* the vector */
  CHECK(vpi_get(vpiSize, bb) == 3 && vpi_get(vpiVector, bb) == 1 && vpi_get(vpiScalar, bb) == 0 && count(vpiBit, bb) == 3);
  CHECK(str(vpiName, bb, "bb") && str(vpiName, vpi_handle(vpiPosNode, bb), "bus") && str(vpiName, vpi_handle(vpiNegNode, bb), "gnd"));
  h = vpi_handle_by_index(bb, 0);           /* bus[2]: the element 0 is the first bit */
  CHECK(str(vpiName, h, "bb[0]") && same(vpi_handle(vpiParent, h), bb) && integer(vpi_handle(vpiIndex, h)) == 0);
  q = vpi_handle(vpiPotential, bb);
  CHECK(vpi_get(vpiSize, q) == 3 && count(vpiBit, q) == 3 && same(nth(vpiBit, q, 0), vpi_handle(vpiPotential, h)));
  CHECK(same(vpi_handle(vpiParent, vpi_handle(vpiPotential, h)), q));
  CHECK(vpi_get(vpiSource, vpi_handle(vpiFlow, bb)) == 1 && count(vpiContrib, vpi_handle(vpiFlow, bb)) == 3 && count(vpiContrib, h) == 1);
  CHECK(near(quantity(vpi_handle(vpiPotential, h)), 1));   /* no other current: V(bb[k]) = k + 1 */
  NO_ERROR();
  quantity(q);                              /* a vector has no one value */
  ERROR();
  /* the indirect one: V(x): V(q[0], x) == 1; q[0] is bus[2], at 1 V, so V(x) = 0 */
  h = nth(vpiBranch, u3, 0);
  q = vpi_handle(vpiPotential, h);
  CHECK(str(vpiName, vpi_handle(vpiPosNode, h), "x") && vpi_get(vpiEquationTarget, q) == 1 && near(quantity(q), 0));
  c = nth(vpiContrib, q, 0);
  CHECK(vpi_get(vpiDirect, c) == 0 && vpi_get(vpiFlow, c) == 0 && vpi_get(vpiType, vpi_handle(vpiLhs, c)) == vpiAccessFunc && integer(vpi_handle(vpiRhs, c)) == 1);
  NO_ERROR();
}

static void variables(void) {   /* 11.6.10 */
  vpiHandle v = by("objects.u1.v"), n = by("objects.u1.count"), s = by("objects.u1.name"), h = by("objects.u1.hist"), e;
  s_vpi_value x;
  CHECK(vpi_get(vpiType, v) == vpiRealVar && vpi_get(vpiLineNo, v) == 30 && vpi_get(vpiArray, v) == 0 && vpi_get(vpiDomain, v) == vpiContinuous);
  CHECK(near(real(v), 4.0 / 3) && near(real(by("objects.u2.v")), 2.0 / 3) && same(vpi_handle(vpiScope, v), by("objects.u1")));
  CHECK(vpi_get(vpiType, n) == vpiIntegerVar && vpi_get(vpiSize, n) == 32 && integer(n) == -7);
  CHECK(is(text(n, vpiHexStrVal), "fffffff9") && is(text(n, vpiDecStrVal), "-7") && is(text(n, vpiOctStrVal), "37777777771"));
  x.format = vpiObjTypeVal;
  vpi_get_value(n, &x);
  CHECK(x.format == vpiIntVal && x.value.integer == -7);
  CHECK(vpi_get(vpiType, s) == vpiStringVar && is(text(s, vpiStringVal), "leaf") && vpi_get(vpiSize, s) == 32);
  CHECK(vpi_get(vpiArray, h) == 1 && vpi_get(vpiSize, h) == 3 && count(vpiVarSelect, h) == 3);
  CHECK(integer(vpi_handle(vpiLeftRange, h)) == 3 && integer(vpi_handle(vpiRightRange, h)) == 1);
  e = vpi_handle_by_index(h, 2);
  CHECK(vpi_get(vpiType, e) == vpiVarSelect && str(vpiName, e, "hist[2]") && near(real(e), 8.0 / 3) && same(e, by("objects.u1.hist[2]")));
  CHECK(same(vpi_handle(vpiParent, e), h) && integer(vpi_handle(vpiIndex, e)) == 2 && near(real(by("objects.u1.hist[3]")), 0));
  x.format = vpiIntVal;
  x.value.integer = 12;
  vpi_put_value(e, &x, NULL, vpiNoDelay);
  CHECK(near(real(e), 12) && near(real(by("objects.u2.hist[2]")), 4.0 / 3));
  NO_ERROR();
  CHECK(by("objects.u1.hist[4]") == NULL);
  ERROR();
  real(h);
  ERROR();
  text(v, vpiHexStrVal);
  ERROR();
}

static void parameters(void) {   /* 11.6.12 */
  vpiHandle r = by("objects.u1.R"), m = by("objects.mode"), a;
  CHECK(vpi_get(vpiType, r) == vpiParameter && real(r) == 2.0 && real(by("objects.u2.R")) == 1.0 && real(by("objects.gain")) == 2.5);
  CHECK(vpi_get(vpiConstType, r) == vpiRealConst && vpi_get(vpiLocalParam, r) == 0 && vpi_get(vpiLineNo, r) == 29 && str(vpiFullName, r, "objects.u1.R"));
  CHECK(integer(by("objects.n")) == 3 && vpi_get(vpiConstType, by("objects.n")) == vpiDecConst);
  CHECK(is(text(m, vpiStringVal), "fast") && vpi_get(vpiLocalParam, m) == 1 && vpi_get(vpiConstType, m) == vpiStringConst && same(vpi_handle(vpiModule, m), by("objects")));
  CHECK(real(vpi_handle(vpiExpr, r)) == 1.0);   /* its declaration's expression */
  a = nth(vpiParamAssign, by("objects.u1"), 0);
  CHECK(vpi_get(vpiType, a) == vpiParamAssign && same(vpi_handle(vpiLhs, a), r) && integer(vpi_handle(vpiRhs, a)) == 2 && vpi_get(vpiLineNo, a) == 14);
  CHECK(count(vpiParamAssign, by("objects.u2")) == 0);
  NO_ERROR();
}

static PLI_INT32 ended(p_cb_data d) {
  (void)d;
  modules();
  natures();
  ports();
  nodes();
  branches();
  variables();
  parameters();
  CHECK(by("objects.nothing") == NULL);
  ERROR();
  CHECK(vpi_handle(vpiPosNode, by("objects")) == NULL);
  ERROR();
  done("analog_objects");
  return 0;
}
static PLI_INT32 compiled(p_cb_data d) {
  s_cb_data cb = {0};
  (void)d;
  cb.reason = acbFinalStep;
  cb.cb_rtn = ended;
  CHECK(vpi_register_cb(&cb) != NULL);
  return 0;
}
static void startup(void) {
  s_cb_data cb = {0};
  cb.reason = cbEndOfCompile;
  cb.cb_rtn = compiled;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
