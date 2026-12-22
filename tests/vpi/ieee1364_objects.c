/* Every expectation is IEEE 1364-2005's: the subclause is beside it. */
#include "check.h"

static vpiHandle top;
static vpiHandle by(const char *n) { return vpi_handle_by_name((PLI_BYTE8 *)n, NULL); }
static vpiHandle rel(PLI_INT32 t, vpiHandle h) { return vpi_handle(t, h); }
static const char *name(vpiHandle h) { return h ? vpi_get_str(vpiName, h) : "(null)"; }
static const char *full(vpiHandle h) { return h ? vpi_get_str(vpiFullName, h) : "(null)"; }
static const char *dec(vpiHandle h) { return h ? vpi_get_str(vpiDecompile, h) : "(null)"; }
static int count(PLI_INT32 t, vpiHandle h) {
  vpiHandle it = vpi_iterate(t, h);
  int n = 0;
  if (it) while (vpi_scan(it)) ++n;
  return n;
}
static vpiHandle nth(PLI_INT32 t, vpiHandle h, int n) {
  vpiHandle it = vpi_iterate(t, h), x = NULL;
  if (!it) return NULL;
  while ((x = vpi_scan(it)) && n--) ;
  if (x) vpi_free_object(it);
  return x;
}
static int val(vpiHandle h) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(h, &v);
  return v.value.integer;
}
/* how many objects of type `t` iterate(rel, h) gives */
static int kinds(PLI_INT32 r, vpiHandle h, PLI_INT32 t) {
  vpiHandle it = vpi_iterate(r, h), x;
  int n = 0;
  if (it) while ((x = vpi_scan(it))) n += vpi_get(vpiType, x) == t;
  return n;
}
static int is(const char *a, const char *b) {
  if (a && !strcmp(a, b)) return 1;
  printf("  got \"%s\"\n", a ? a : "(null)");
  return 0;
}

static void modules(void) {   /* 26.6.1 */
  vpiHandle u = by("top.u");
  CHECK(vpi_get(vpiCellInstance, u) == 1);
  CHECK(vpi_get(vpiCellInstance, top) == 0);
  CHECK(vpi_get(vpiDefNetType, u) == vpiTri);
  CHECK(vpi_get(vpiDefNetType, top) == vpiWire);
  CHECK(vpi_get(vpiTimeUnit, u) == -9 && vpi_get(vpiTimePrecision, u) == -10);
  CHECK(count(vpiIODecl, u) == 5);   /* 26.6.4: a, b1, b0, c, q */
  {
    vpiHandle c = nth(vpiIODecl, u, 3), d = nth(vpiIODecl, u, 4);
    CHECK(is(name(c), "c") && vpi_get(vpiSize, c) == 3 && vpi_get(vpiDirection, c) == vpiOutput && vpi_get(vpiVector, c) == 1);
    CHECK(val(rel(vpiLeftRange, c)) == 2 && val(rel(vpiRightRange, c)) == 0);
    CHECK(vpi_get(vpiType, rel(vpiExpr, c)) == vpiNet && vpi_get(vpiType, rel(vpiExpr, d)) == vpiReg);
    CHECK(rel(vpiLeftRange, d) == NULL);
  }
}

static void ports(void) {   /* 26.6.5 */
  vpiHandle u = by("top.u"), a = nth(vpiPort, u, 0), b = nth(vpiPort, u, 1), null = nth(vpiPort, u, 2), c = nth(vpiPort, u, 3), q = nth(vpiPort, u, 4), bit;
  CHECK(count(vpiPort, u) == 5);
  CHECK(is(name(a), "a") && vpi_get(vpiSize, a) == 4 && vpi_get(vpiExplicitName, a) == 0 && vpi_get(vpiConnByName, a) == 1);
  CHECK(is(name(b), "b") && vpi_get(vpiSize, b) == 2 && vpi_get(vpiExplicitName, b) == 1 && vpi_get(vpiDirection, b) == vpiInput);
  CHECK(is(name(c), "c") && vpi_get(vpiSize, c) == 2 && vpi_get(vpiDirection, c) == vpiOutput && vpi_get(vpiVector, c) == 1);
  CHECK(vpi_get(vpiSize, null) == 0 && rel(vpiLowConn, null) == NULL && vpi_get_str(vpiName, null) == NULL);   /* g, h, e */
  CHECK(vpi_get(vpiPortIndex, q) == 4);
  CHECK(is(dec(rel(vpiLowConn, b)), "{b1, b0}"));
  CHECK(is(dec(rel(vpiLowConn, c)), "c[2:1]"));
  CHECK(is(dec(rel(vpiHighConn, b)), "{x1, r}"));
  CHECK(count(vpiBit, b) == 2);
  bit = nth(vpiBit, b, 0);   /* the most significant */
  CHECK(vpi_compare_objects(rel(vpiParent, bit), b));
  CHECK(is(full(rel(vpiHighConn, bit)), "top.x1") && is(full(rel(vpiLowConn, bit)), "top.u.b1"));
  bit = vpi_handle_by_index(a, 2);
  CHECK(is(full(rel(vpiHighConn, bit)), "top.sum[2]") && is(full(rel(vpiLowConn, bit)), "top.u.a[2]"));
}

static void nets(void) {   /* 26.6.6, 26.6.22 */
  vpiHandle sum = by("top.sum"), s0 = by("top.sum[0]"), s2 = by("top.sum[2]"), nd = by("top.nd"), inp = by("top.inp"), ua = nth(vpiNet, by("top.u"), 0), h;
  CHECK(vpi_get(vpiExplicitVectored, by("top.vec")) == 1 && vpi_get(vpiExpanded, by("top.vec")) == 0);
  CHECK(vpi_get(vpiExplicitScalared, by("top.sca")) == 1 && vpi_get(vpiExpanded, by("top.sca")) == 1);
  CHECK(vpi_get(vpiNetDeclAssign, nd) == 1 && vpi_get(vpiStrength0, nd) == vpiPullDrive && vpi_get(vpiStrength1, nd) == vpiWeakDrive);
  /* sum is driven by the assignment and by the three gates (bit 0) */
  CHECK(kinds(vpiDriver, sum, vpiContAssign) == 1 && kinds(vpiDriver, sum, vpiPrimTerm) == 3 && count(vpiDriver, sum) == 4);
  CHECK(kinds(vpiDriver, s0, vpiContAssignBit) == 1 && kinds(vpiDriver, s0, vpiPrimTerm) == 3);
  CHECK(count(vpiDriver, s2) == 1);
  h = nth(vpiDriver, s2, 0);
  CHECK(vpi_get(vpiType, h) == vpiContAssignBit && vpi_get(vpiOffset, h) == 2 && vpi_get(vpiSize, h) == 1 && vpi_get(vpiType, rel(vpiParent, h)) == vpiContAssign);
  /* sum's local loads: the port a of u */
  CHECK(count(vpiLocalLoad, sum) == 1 && vpi_get(vpiType, nth(vpiLocalLoad, sum, 0)) == vpiPort);
  h = nth(vpiLocalLoad, s2, 0);
  CHECK(vpi_get(vpiType, h) == vpiPortBit);
  /* a, inside u: its local driver is its own port; the assignment through the hierarchy */
  CHECK(is(name(ua), "a"));
  CHECK(count(vpiLocalDriver, ua) == 1 && vpi_get(vpiType, nth(vpiLocalDriver, ua, 0)) == vpiPort);
  CHECK(vpi_get(vpiType, rel(vpiSimNet, ua)) == vpiNet);   /* o */
  /* inp: driven by an assignment, read by one (three of its bits) */
  CHECK(count(vpiDriver, inp) == 1 && kinds(vpiLoad, inp, vpiContAssign) == 1);
  CHECK(count(vpiLoad, by("top.inp[0]")) == 0 && kinds(vpiLoad, by("top.inp[3]"), vpiContAssignBit) == 1);
  /* k: qb is driven by a port whose inside is a reg */
  h = nth(vpiDriver, by("top.qb"), 0);
  CHECK(vpi_get(vpiType, h) == vpiPort && is(name(h), "q"));
  /* c, d: assignments and terminals only from scalars and bits */
  CHECK(vpi_iterate(vpiContAssign, sum) == NULL);
  ERROR();
  CHECK(count(vpiContAssign, s0) == 1 && count(vpiPrimTerm, s0) == 3);
  CHECK(count(vpiPortInst, sum) == 1 && vpi_get(vpiType, nth(vpiPortInst, s2, 0)) == vpiPortBit);
  h = nth(vpiPortInst, by("top.x1"), 0);   /* a scalar: the port bit {x1, r}[1] */
  CHECK(vpi_get(vpiType, h) == vpiPortBit && is(name(rel(vpiParent, h)), "b"));
  CHECK(count(vpiDelay, nd) == 0);
}

static void regs(void) {   /* 26.6.7, 26.6.8 */
  vpiHandle v = by("top.v"), r = by("top.r"), mem = by("top.mem"), ints = by("top.ints");
  CHECK(is(dec(rel(vpiExpr, v)), "8'h3c") && rel(vpiExpr, r) == NULL);   /* k */
  CHECK(rel(vpiLeftRange, by("top.ints[5]")) == NULL);
  CHECK(val(rel(vpiLeftRange, ints)) == 4 && val(rel(vpiRightRange, ints)) == 7);
  CHECK(count(vpiRange, mem) == 2 && val(rel(vpiLeftRange, nth(vpiRange, mem, 1))) == 0 && vpi_get(vpiSize, mem) == 6);
  CHECK(kinds(vpiLoad, r, vpiPrimTerm) == 3 + 1 + 1 + 1);   /* nand x 3, inv, dff's clock, the control of sw[0] */
  CHECK(kinds(vpiLoad, r, vpiContAssign) == 2);             /* sum's and nd's */
  CHECK(count(vpiPathTerm, rel(vpiLowConn, by("top.sp1.i"))) == 1 && count(vpiTchkTerm, rel(vpiLowConn, by("top.sp1.i"))) == 1 && count(vpiTchkTerm, rel(vpiLowConn, by("top.sp1.d"))) == 1 && count(vpiPathTerm, r) == 0);
  CHECK(count(vpiPorts, nth(vpiReg, by("top.u"), 0)) == 1);   /* q is a port */
}

static void primitives(void) {   /* 26.6.2, 26.6.13 */
  vpiHandle g = by("top.g"), g1 = by("top.g[1]"), sw = by("top.sw"), s0 = by("top.sw[0]"), h;
  CHECK(vpi_get(vpiType, g) == vpiGateArray && vpi_get(vpiSize, g) == 3 && is(full(g), "top.g"));
  CHECK(val(rel(vpiLeftRange, g)) == 2 && val(rel(vpiRightRange, g)) == 0);
  CHECK(vpi_get(vpiType, g1) == vpiGate && vpi_get(vpiArray, g1) == 1 && val(rel(vpiIndex, g1)) == 1 && is(name(g1), "g[1]"));
  CHECK(vpi_compare_objects(vpi_handle_by_index(g, 1), g1) && vpi_handle_by_index(g, 3) == NULL);
  CHECK(is(full(rel(vpiExpr, nth(vpiPrimTerm, g1, 1))), "top.v[1]") || is(dec(rel(vpiExpr, nth(vpiPrimTerm, g1, 1))), "v[2:0]"));
  h = rel(vpiExpr, g);   /* the list of connections */
  CHECK(vpi_get(vpiType, h) == vpiOperation && vpi_get(vpiOpType, h) == vpiListOp && count(vpiOperand, h) == 3);
  CHECK(vpi_get(vpiOpType, rel(vpiDelay, g)) == vpiListOp && count(vpiOperand, rel(vpiDelay, g)) == 2);
  CHECK(vpi_get(vpiType, sw) == vpiSwitchArray && vpi_get(vpiPrimType, s0) == vpiTranif1Prim && is(vpi_get_str(vpiPrimType, s0), "vpiTranif1Prim") && is(vpi_get_str(vpiDefName, s0), "tranif1"));
  CHECK(count(vpiPrimTerm, s0) == 3 && vpi_get(vpiDirection, nth(vpiPrimTerm, s0, 0)) == vpiInout && vpi_get(vpiDirection, nth(vpiPrimTerm, s0, 2)) == vpiInput);
  CHECK(is(full(rel(vpiExpr, nth(vpiPrimTerm, s0, 0))), "top.x1"));
  CHECK(count(vpiPrimitive, top) == 3 + 2 + 1 + 1 && count(vpiPrimitiveArray, top) == 2 && count(vpiGateArray, top) == 1 && count(vpiSwitch, top) == 2);
  CHECK(vpi_get(vpiPrimType, by("top.i1")) == vpiCombPrim && vpi_get(vpiPrimType, by("top.d1")) == vpiSeqPrim);
  CHECK(vpi_get(vpiArray, by("top.i1")) == 0 && rel(vpiIndex, by("top.i1")) == NULL);
  CHECK(is(full(rel(vpiPrimitiveArray, g1)), "top.g") && rel(vpiPrimitiveArray, by("top.i1")) == NULL);
}

static void specify(void) {   /* 26.6.15, 26.6.17, 26.3.4 */
  vpiHandle p = nth(vpiModPath, by("top.sp1"), 0), t = nth(vpiTchk, by("top.sp1"), 0), ref = rel(vpiTchkRefTerm, t);
  CHECK(vpi_get(vpiOpType, rel(vpiDelay, p)) == vpiListOp && count(vpiOperand, rel(vpiDelay, p)) == 2);
  CHECK(vpi_get(vpiTchkType, t) == vpiSetupHold && is(vpi_get_str(vpiTchkType, t), "vpiSetupHold"));
  CHECK(count(vpiOperand, rel(vpiDelay, t)) == 2 && val(nth(vpiOperand, rel(vpiDelay, t), 1)) == 5);
  CHECK(is(full(rel(vpiCondition, ref)), "top.sp1.en") && rel(vpiCondition, rel(vpiTchkDataTerm, t)) == NULL);
}

static void expressions(void) {   /* 26.6.18, 26.6.19, 26.6.25, 26.6.26 */
  vpiHandle f = by("top.v2"), main_ = by("top.main"), st[5], h;
  int i;
  CHECK(vpi_get(vpiSize, f) == 6 && vpi_get(vpiSigned, f) == 1 && val(rel(vpiLeftRange, f)) == 5 && val(rel(vpiRightRange, f)) == 0);
  CHECK(is(dec(rel(vpiExpr, by("top.P"))), "v2(3)") && val(by("top.P")) == 4);
  for (i = 0; i < 5; ++i) st[i] = nth(vpiStmt, main_, i);
  h = rel(vpiRhs, rel(vpiStmt, st[0]));
  CHECK(is(dec(h), "(v + 1) * 2 - v2(v[3:0])"));   /* parentheses that the precedence needs */
  CHECK(is(dec(rel(vpiCondition, st[1])), "!(r && e) || v[7:4] == 4'd3"));
  CHECK(is(vpi_get_str(vpiOpType, rel(vpiCondition, st[1])), "vpiLogOrOp"));
  h = nth(vpiOperand, nth(vpiOperand, rel(vpiCondition, st[1]), 1), 0);   /* v[7:4] */
  CHECK(vpi_get(vpiType, h) == vpiPartSelect && val(rel(vpiLeftRange, h)) == 7 && val(rel(vpiRightRange, h)) == 4 && vpi_get(vpiConstantSelect, h) == 1);
  CHECK(is(dec(st[2]), "$display"));
  h = rel(vpiRhs, st[3]);
  CHECK(is(dec(h), "{2{v[3], ~r}} ? v[r +: 2] : mem[r][1]"));
  h = nth(vpiOperand, h, 1);
  CHECK(vpi_get(vpiType, h) == vpiIndexedPartSelect && vpi_get(vpiConstantSelect, h) == 0 && is(full(rel(vpiBaseExpr, h)), "top.r"));
  h = rel(vpiLhs, st[4]);   /* ints[w] */
  CHECK(vpi_get(vpiType, h) == vpiVarSelect && is(full(rel(vpiIndex, h)), "top.main.w") && is(name(rel(vpiParent, h)), "ints") && vpi_get(vpiConstantSelect, h) == 0);
  CHECK(is(name(h), "ints[w]"));
  CHECK(count(vpiTaskCall, main_) == 1 && count(vpiTaskCall, by("top.tk")) == 1 && count(vpiFuncCall, main_) == 1 && count(vpiSysTaskCall, main_) == 1);
}

static PLI_INT32 compiled(p_cb_data d) {
  (void)d;
  top = by("top");
  modules();
  ports();
  nets();
  regs();
  primitives();
  specify();
  expressions();
  done("objects");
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
