/* What generated kernels call of the device's library besides the analog operators (vams_sim.h) and $limit
 * (vams_limit.c): sets of cache cells, integer powers and strings, system tasks and functions with their arguments put
 * together, and the environment of a kernel that was given none. */
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vams_device.h"
#include "vams_pool.h"

/* ---- cells of the set-up cache ---- */
void vams_dev_clear_cells(double* cache, const uint32_t* cells, uint32_t n) {
  for (uint32_t k = 0; k < n; ++k) cache[cells[k]] = 0.0;
}
uint32_t vams_dev_same_cells(const double* a, const double* b, const uint32_t* cells, uint32_t n) {
  uint32_t same = 1;
  for (uint32_t k = 0; k < n; ++k) same &= memcmp(&a[cells[k]], &b[cells[k]], sizeof *a) == 0;
  return same;
}
uint32_t vams_dev_narrow(const double* cache, const vams_dev_set_op* ops, uint32_t num_ops, const uint64_t* sets) {
  uint64_t* v = (uint64_t*)malloc(8u * (size_t)num_ops);
  if (!v || !num_ops) return free(v), 0;
  for (uint32_t k = 0; k < num_ops; ++k) {
    const uint32_t b = ops[k].b;
    uint64_t word = 0;
    if (ops[k].what == VAMS_SET_IS) {
      v[k] = sets[ops[k].a];
      continue;
    }
    const uint64_t a = v[ops[k].a];
    switch (ops[k].what) {
      case VAMS_SET_OR: v[k] = a | v[b]; break;
      case VAMS_SET_AND: v[k] = a & v[b]; break;
      case VAMS_SET_UNLESS_ZERO: v[k] = cache[b] == 0.0 ? 0 : a; break;
      default:
        memcpy(&word, &cache[b / 64], sizeof word);
        v[k] = ((word >> (b % 64) & 1) != 0) == (ops[k].what == VAMS_SET_IF) ? a : 0;
    }
  }
  const uint32_t narrow = v[num_ops - 1] == 0;
  free(v);
  return narrow;
}

/* A kernel that needs the run-time library and is called with env == NULL (vams_model.h
 * allows it for callers that only want numbers) uses this one: a static DC point at
 * t = 0, no accepted history, a context of its own, fresh operator states. One per
 * thread, freed when the thread ends (a pthread key) or the library is unloaded (the
 * library's destructor, which also deletes the key: a thread that ends later must not
 * call into an unloaded library). */
typedef struct scratch_env {
  vams_env env;
  vams_step step;
  vams_op_state *acc, *next;
  uint32_t cap;
  struct scratch_env *prev_live, *next_live;
} scratch_env;
static struct {
  atomic_flag lock;
  pthread_once_t once;
  pthread_key_t key;
  int have_key;
  scratch_env* live;
} scratch = {ATOMIC_FLAG_INIT, PTHREAD_ONCE_INIT, 0, 0, NULL};
static void scratch_lock(void) {
  while (atomic_flag_test_and_set_explicit(&scratch.lock, memory_order_acquire)) vams_pool_relax();
}
static void scratch_unlock(void) {
  atomic_flag_clear_explicit(&scratch.lock, memory_order_release);
}
static void scratch_release(scratch_env* s) { /* with the lock held */
  if (s->prev_live)
    s->prev_live->next_live = s->next_live;
  else
    scratch.live = s->next_live;
  if (s->next_live) s->next_live->prev_live = s->prev_live;
  for (uint32_t k = 0; k < s->cap; ++k) vams_op_state_free(&s->acc[k]), vams_op_state_free(&s->next[k]);
  free(s->acc);
  free(s->next);
  if (s->env.ctx) vams_ctx_free(s->env.ctx);
  free(s);
}
static void scratch_thread_end(void* p) {
  scratch_lock();
  scratch_release((scratch_env*)p);
  scratch_unlock();
}
static void scratch_make_key(void) {
  scratch.have_key = pthread_key_create(&scratch.key, scratch_thread_end) == 0;
}
__attribute__((destructor)) static void scratch_unload(void) {
  scratch_lock();
  if (scratch.have_key) pthread_key_delete(scratch.key), scratch.have_key = 0;
  while (scratch.live) scratch_release(scratch.live);
  scratch_unlock();
}

vams_env* vams_dev_scratch_env(uint32_t num_op_sites) {
  pthread_once(&scratch.once, scratch_make_key);
  scratch_env* s = scratch.have_key ? (scratch_env*)pthread_getspecific(scratch.key) : NULL;
  if (!s) {
    s = (scratch_env*)calloc(1, sizeof *s);
    if (!s) {
      fputs("vams_dev_scratch_env: out of memory\n", stderr);
      abort();
    }
    scratch_lock();
    s->next_live = scratch.live;
    if (scratch.live) scratch.live->prev_live = s;
    scratch.live = s;
    scratch_unlock();
    if (scratch.have_key) pthread_setspecific(scratch.key, s);
  }
  if (num_op_sites > s->cap) {
    vams_op_state* a = (vams_op_state*)realloc(s->acc, sizeof(vams_op_state) * num_op_sites);
    if (a) s->acc = a;
    vams_op_state* n = a ? (vams_op_state*)realloc(s->next, sizeof(vams_op_state) * num_op_sites) : NULL;
    if (n) s->next = n;
    if (a && n) {
      memset(s->acc + s->cap, 0, sizeof(vams_op_state) * (num_op_sites - s->cap));
      memset(s->next + s->cap, 0, sizeof(vams_op_state) * (num_op_sites - s->cap));
      s->cap = num_op_sites;
    }
  }
  for (uint32_t k = 0; k < s->cap; ++k) {
    vams_op_state_free(&s->acc[k]);
    vams_op_state_free(&s->next[k]);
    memset(&s->acc[k], 0, sizeof s->acc[k]);
    memset(&s->next[k], 0, sizeof s->next[k]);
  }
  memset(&s->step, 0, sizeof s->step);
  s->step.temperature = 300.15;
  s->step.analysis = VAMS_ANALYSIS_DC;
  s->step.initial_step = 1;
  s->step.iteration = 1;
  vams_ctx* ctx = s->env.ctx ? s->env.ctx : vams_ctx_new();
  if (ctx) vams_ctx_reset(ctx);
  memset(&s->env, 0, sizeof s->env);
  s->env.step = &s->step;
  s->env.ctx = ctx;
  s->env.op_acc = s->acc;
  s->env.op_next = s->next;
  s->env.ctx_used = 1;
  return &s->env;
}

/* Integer `**` (base/int_semantics.h powInt32): a negative exponent gives 0 except for a
 * base of 1 or -1; the result wraps to 32 bits. */
double vams_dev_pow_int32(double xd, double yd) {
  int64_t x = (int64_t)xd, y = (int64_t)yd;
  if (y < 0) {
    if (x == 1) return 1.0;
    if (x == -1) return (y % 2) ? -1.0 : 1.0;
    return 0.0;
  }
  uint32_t result = 1, base = (uint32_t)(uint64_t)x;
  for (uint64_t e = (uint64_t)y; e != 0; e >>= 1) {
    if (e & 1) result *= base;
    base *= base;
  }
  return (double)(int32_t)result;
}
/* Strings by their characters, as std::string_view::compare: <0, 0, >0. */
int vams_dev_strcmp(const char* a, uint64_t la, const char* b, uint64_t lb) {
  size_t n = la < lb ? (size_t)la : (size_t)lb;
  int r = n ? memcmp(a, b, n) : 0;
  if (r != 0) return r < 0 ? -1 : 1;
  return la < lb ? -1 : la > lb ? 1 : 0;
}

/* System tasks and functions with an effect, called by the kernels (src/backend/kernel/
 * argCells): the cells of the call are a constant template; a template cell's `reserved`
 * says where its value is computed: 1 a number in num[k], 2 a string in str[k], 3 the bits of a
 * 64-bit integer in num[k]. */
static void put_cell(vams_arg* c, const vams_arg* tmpl, uint32_t k, const double* num, const vams_str* str) {
  *c = tmpl[k];
  if (c->reserved == 1) {
    const double v = num[k];
    c->real = v;
    if (c->kind == VAMS_ARG_INTEGER) /* finite: the saturating conversion of fptosi.sat; else 0 */
      c->integer = !isfinite(v)                  ? 0
                   : v >= 9.2233720368547758e18  ? INT64_MAX
                   : v <= -9.2233720368547758e18 ? INT64_MIN
                                                 : (int64_t)v;
  } else if (c->reserved == 3) { /* a 64-bit integer: num[k] holds its bits */
    memcpy(&c->integer, &num[k], sizeof(int64_t));
    c->real = (double)c->integer;
  } else if (c->reserved == 2) {
    c->string = str[k];
  }
  c->reserved = 0;
}
static vams_arg* assemble(vams_arg* local, uint32_t room, const vams_arg* tmpl, uint32_t n, const double* num,
                          const vams_str* str) {
  local[0].kind = VAMS_ARG_NULL; /* a call without arguments passes the array, too */
  vams_arg* cells = n <= room ? local : (vams_arg*)malloc(sizeof(vams_arg) * n);
  if (!cells) return NULL;
  for (uint32_t k = 0; k < n; ++k) put_cell(&cells[k], tmpl, k, num, str);
  return cells;
}
void vams_dev_task(vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what, const vams_arg* tmpl, uint32_t n,
                   const double* num, const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return;
  fn(ctx, what, cells, n);
  if (cells != local) free(cells);
}
void vams_dev_task_wrapped(vams_task_wrapper* wrap, vams_sys_task_fn* fn, vams_ctx* ctx, uint32_t what,
                           const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return;
  wrap(ctx, fn, what, cells, n);
  if (cells != local) free(cells);
}
double vams_dev_call(vams_sys_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                     const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return NAN;
  double r = fn(ctx, cells, n);
  if (cells != local) free(cells);
  return r;
}
double vams_dev_table(vams_table_fn* fn, vams_ctx* ctx, const vams_step* step, const vams_op_state* acc,
                      vams_op_state* next, const vams_arg* tmpl, uint32_t n, const double* num, const vams_str* str,
                      double* partials) {
  vams_arg local[32];
  /* the cells before the data: the inputs are the last of them */
  put_cell(&local[0], tmpl, 0, num, str);
  const uint32_t before = 3u + (uint32_t)local[0].integer; /* the cells before the data: the inputs are the last */
  if (next->hist_len && before < 32 && before < n) {       /* the site has its data: they are not looked at again */
    for (uint32_t k = 1; k < before; ++k) put_cell(&local[k], tmpl, k, num, str);
    put_cell(&local[before], tmpl, n - 1, num, str);
    return fn(ctx, step, acc, next, local, before + 1, partials);
  }
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  if (!cells) return NAN;
  double r = fn(ctx, step, acc, next, cells, n, partials);
  if (cells != local) free(cells);
  return r;
}
vams_str vams_dev_call_str(vams_sys_str_fn* fn, vams_ctx* ctx, const vams_arg* tmpl, uint32_t n, const double* num,
                           const vams_str* str) {
  vams_arg local[32];
  vams_arg* cells = assemble(local, 32, tmpl, n, num, str);
  vams_str empty = {"", 0};
  if (!cells) return empty;
  vams_str r = fn(ctx, cells, n);
  if (cells != local) free(cells);
  return r;
}

void vams_dev_failed_checks(vams_env* env, uint32_t n, const uint8_t* fn, const double* failed) {
  /* operands outside the domain of each function (vams_sys_domain_error says which function it was) */
  static const double outside[][2] = {
      [VAMS_DOMAIN_SQRT] = {-1.0, 0.0}, [VAMS_DOMAIN_LN] = {-1.0, 0.0},    [VAMS_DOMAIN_LOG] = {-1.0, 0.0},
      [VAMS_DOMAIN_LN1P] = {-2.0, 0.0}, [VAMS_DOMAIN_POW] = {0.0, -1.0},   [VAMS_DOMAIN_ASIN] = {2.0, 0.0},
      [VAMS_DOMAIN_ACOS] = {2.0, 0.0},  [VAMS_DOMAIN_ACOSH] = {0.0, 0.0},  [VAMS_DOMAIN_ATANH] = {2.0, 0.0},
      [VAMS_DOMAIN_MOD] = {1.0, 0.0},   [VAMS_DOMAIN_UNKNOWN] = {0.0, 1.0}};
  if (!env || !env->ctx) return;
  if (env->ctx_used) { /* what an earlier evaluation left */
    vams_ctx_begin(env->ctx, env->step);
    env->ctx_used = 0;
  }
  if (!env->domain_errors) return;
  double any = 0.0;
  for (uint32_t k = 0; k < n; ++k) any += failed[k];
  if (any == 0.0) return;
  vams_dev_ctx_use(env);
  for (uint32_t k = 0; k < n; ++k)
    if (failed[k] != 0.0) vams_sys_domain_error(env->ctx, fn[k], outside[fn[k]][0], outside[fn[k]][1]);
  vams_ctx_end(env->ctx);
}
