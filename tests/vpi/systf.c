#include "check.h"

static char cookie[] = "cookie";
static int compiles, sizes, shows;

static int int_arg(vpiHandle a) {
  s_vpi_value v;
  v.format = vpiIntVal;
  vpi_get_value(a, &v);
  return v.value.integer;
}

static PLI_INT32 compile_show(PLI_BYTE8 *ud) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL);
  CHECK(ud == cookie);
  CHECK(call != NULL && vpi_get(vpiType, call) == vpiSysTaskCall);
  CHECK(vpi_get_userdata(call) == NULL && vpi_put_userdata(call, &compiles) == 1 && vpi_get_userdata(call) == &compiles);
  ++compiles;
  return 0;
}
static PLI_INT32 show(PLI_BYTE8 *ud) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it, a, scope;
  s_vpi_value v;
  int k = 0;
  CHECK(ud == cookie);
  scope = vpi_handle(vpiScope, call);
  printf("$show #%d in %s:", ++shows, vpi_get_str(vpiFullName, scope));
  CHECK(vpi_get(vpiUserDefn, call) == 1);
  it = vpi_iterate(vpiArgument, call);
  while ((a = vpi_scan(it)) != NULL) {
    ++k;
    if (vpi_get(vpiType, a) == vpiOperation && vpi_get(vpiOpType, a) == vpiNullOp) {
      printf(" (empty)");
      continue;
    }
    v.format = vpiObjTypeVal;
    vpi_get_value(a, &v);
    printf(" %s", vpi_get_str(vpiType, a));
    if (vpi_get(vpiType, a) == vpiConstant) printf("/%d", (int)vpi_get(vpiConstType, a));
    if (v.format == vpiRealVal) printf("=%g", v.value.real);
    else {
      v.format = vpiDecStrVal;
      vpi_get_value(a, &v);
      printf("=%s", v.value.str);
    }
  }
  printf("\n");
  return 0;
}
static PLI_INT32 sum(PLI_BYTE8 *ud) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it = vpi_iterate(vpiArgument, call), a;
  s_vpi_value v;
  int total = 0;
  (void)ud;
  CHECK(vpi_get(vpiType, call) == vpiSysFuncCall);
  CHECK(vpi_get(vpiSysFuncType, call) == vpiIntFunc);
  CHECK(strcmp(vpi_get_str(vpiName, call), "$sum") == 0);
  while ((a = vpi_scan(it)) != NULL) total += int_arg(a);
  v.format = vpiIntVal;
  v.value.integer = total;
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  NO_ERROR();
  return 0;
}
static PLI_INT32 half(PLI_BYTE8 *ud) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it = vpi_iterate(vpiArgument, call);
  s_vpi_value v;
  (void)ud;
  v.format = vpiRealVal;
  v.value.real = int_arg(vpi_scan(it)) / 2.0;
  vpi_free_object(it);
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  return 0;
}
static PLI_INT32 size40(PLI_BYTE8 *ud) {
  CHECK(ud == cookie);
  ++sizes;
  return 40;
}
static PLI_INT32 over(PLI_BYTE8 *ud) {
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it = vpi_iterate(vpiArgument, call);
  s_vpi_value v;
  (void)ud;
  CHECK(vpi_get(vpiSize, call) == 40);
  CHECK(vpi_get(vpiSize, vpi_scan(it)) == 1);
  v.format = vpiHexStrVal;
  v.value.str = (PLI_BYTE8 *)"8000000001";
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  NO_ERROR();
  return 0;
}
static PLI_INT32 first(PLI_BYTE8 *ud) {
  /* only the first argument is read: the second, a call with a side effect, never runs */
  vpiHandle call = vpi_handle(vpiSysTfCall, NULL), it = vpi_iterate(vpiArgument, call);
  s_vpi_value v;
  (void)ud;
  v.format = vpiIntVal;
  v.value.integer = int_arg(vpi_scan(it));
  vpi_put_value(call, &v, NULL, vpiNoDelay);
  return 0;
}
static PLI_INT32 end(p_cb_data d) {
  (void)d;
  CHECK(compiles == 4); /* $show: two calls in systf (one in a loop), one in each instance of sub */
  CHECK(sizes == 1);
  done("systf");
  return 0;
}

static void startup(void) {
  s_vpi_systf_data tf;
  s_cb_data cb = {0};
  vpiHandle hd;
  memset(&tf, 0, sizeof tf);
  tf.type = vpiSysTask;
  tf.tfname = (PLI_BYTE8 *)"$show";
  tf.calltf = show;
  tf.compiletf = compile_show;
  tf.user_data = cookie;
  hd = vpi_register_systf(&tf);
  CHECK(hd != NULL);
  {
    s_vpi_systf_data back;
    vpi_get_systf_info(hd, &back);
    CHECK(back.type == vpiSysTask && back.calltf == show && back.user_data == cookie && strcmp(back.tfname, "$show") == 0);
  }
  CHECK(vpi_register_systf(&tf) == NULL); /* the same name twice */
  ERROR();
  tf.tfname = (PLI_BYTE8 *)"show";
  CHECK(vpi_register_systf(&tf) == NULL); /* no `$` */
  ERROR();
  tf.tfname = (PLI_BYTE8 *)"$bad";
  tf.type = 77;
  CHECK(vpi_register_systf(&tf) == NULL);
  ERROR();
  memset(&tf, 0, sizeof tf);
  tf.type = vpiSysFunc;
  tf.sysfunctype = vpiIntFunc;
  tf.tfname = (PLI_BYTE8 *)"$sum";
  tf.calltf = sum;
  CHECK(vpi_register_systf(&tf) != NULL);
  tf.sysfunctype = vpiRealFunc;
  tf.tfname = (PLI_BYTE8 *)"$half";
  tf.calltf = half;
  CHECK(vpi_register_systf(&tf) != NULL);
  tf.sysfunctype = vpiSizedFunc;
  tf.tfname = (PLI_BYTE8 *)"$unsigned";
  tf.calltf = over;
  tf.sizetf = size40;
  tf.user_data = cookie;
  CHECK(vpi_register_systf(&tf) != NULL);
  tf.sysfunctype = vpiIntFunc;
  tf.tfname = (PLI_BYTE8 *)"$first";
  tf.calltf = first;
  tf.sizetf = NULL;
  CHECK(vpi_register_systf(&tf) != NULL);
  cb.reason = cbEndOfSimulation;
  cb.cb_rtn = end;
  vpi_register_cb(&cb);
}
void (*vlog_startup_routines[])(void) = {startup, 0};
