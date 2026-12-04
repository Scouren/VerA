/* The variadic half of the VPI ABI: §12.28 vpi_printf, §12.27
 * vpi_mcd_printf, IEEE 1364-2005 §27.3/§27.37 vpi_control, vpi_sim_control,
 * vpi_vprintf and vpi_mcd_vprintf.
 *
 * In C because Zig refuses `@cVaStart` where LLVM miscompiles it. The text
 * is libc's vsnprintf (C99 7.19.6.12), into a 4 KiB stack buffer, retried on
 * the heap at the length it returned; `print.zig`'s `vera_vpi_emit` writes
 * it. A format holding `%n` is refused before it is expanded: it would write
 * through an argument. vpi_control's arguments depend on the operation, so
 * `run.zig` reads them through `va.zig`'s accessors below. */

#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "include/vpi_user.h"

int vera_vpi_emit(unsigned mcd, const char *text, size_t len);
int vera_vpi_emit_refused(unsigned mcd, int why);
int vera_vpi_emit_nomem(void);
int vera_vpi_control(int operation, va_list *ap);
/* Nonzero when IEEE 1364-2005 26.2.4 refuses the routine (startup). */
int vera_vpi_refused(int which);

/* Whether `f` holds a `%n` conversion: past each `%`, the flags, width,
 * precision and length characters, then the conversion. */
static int has_percent_n(const char *f) {
  for (; *f; f++) {
    if (*f != '%') continue;
    f++;
    while (*f && strchr("-+ #0'123456789.*hlLqjzt", *f)) f++;
    if (*f == 'n') return 1;
    if (!*f) return 0;
  }
  return 0;
}

static int emit(unsigned mcd, const char *format, va_list *ap) {
  char buf[4096];
  va_list again;
  int n;
  if (format == NULL) return vera_vpi_emit_refused(mcd, 0);
  if (has_percent_n(format)) return vera_vpi_emit_refused(mcd, 1);
  va_copy(again, *ap);
  n = vsnprintf(buf, sizeof buf, format, *ap);
  if (n < 0) {
    va_end(again);
    return vera_vpi_emit_nomem();
  }
  if ((size_t)n < sizeof buf) {
    va_end(again);
    return vera_vpi_emit(mcd, buf, (size_t)n);
  }
  {
    char *heap = malloc((size_t)n + 1);
    int r;
    if (heap == NULL) {
      va_end(again);
      return vera_vpi_emit_nomem();
    }
    vsnprintf(heap, (size_t)n + 1, format, again);
    va_end(again);
    r = vera_vpi_emit(mcd, heap, (size_t)n);
    free(heap);
    return r;
  }
}

PLI_INT32 vpi_printf(const PLI_BYTE8 *format, ...) {
  va_list ap;
  int r;
  if (vera_vpi_refused(0)) return -1;
  va_start(ap, format);
  r = emit(1 | 4, format, &ap);
  va_end(ap);
  return r;
}

PLI_INT32 vpi_mcd_printf(PLI_UINT32 mcd, PLI_BYTE8 *format, ...) {
  va_list ap;
  int r;
  if (vera_vpi_refused(1)) return -1;
  va_start(ap, format);
  r = emit(mcd, format, &ap);
  va_end(ap);
  return r;
}

/* A va_list parameter of array type has decayed to a pointer, so `&ap` is
 * not a `va_list *`: copy it into one that is. */
PLI_INT32 vpi_vprintf(PLI_BYTE8 *format, va_list ap) {
  va_list cp;
  int r;
  if (vera_vpi_refused(2)) return -1;
  va_copy(cp, ap);
  r = emit(1 | 4, format, &cp);
  va_end(cp);
  return r;
}

PLI_INT32 vpi_mcd_vprintf(PLI_UINT32 mcd, PLI_BYTE8 *format, va_list ap) {
  va_list cp;
  int r;
  if (vera_vpi_refused(3)) return -1;
  va_copy(cp, ap);
  r = emit(mcd, format, &cp);
  va_end(cp);
  return r;
}

PLI_INT32 vpi_sim_control(PLI_INT32 operation, ...) {
  va_list ap;
  int r;
  if (vera_vpi_refused(4)) return 0;
  va_start(ap, operation);
  r = vera_vpi_control(operation, &ap);
  va_end(ap);
  return r;
}

PLI_INT32 vpi_control(PLI_INT32 operation, ...) {
  va_list ap;
  int r;
  if (vera_vpi_refused(4)) return 0;
  va_start(ap, operation);
  r = vera_vpi_control(operation, &ap);
  va_end(ap);
  return r;
}

int vera_va_int(va_list *ap) { return va_arg(*ap, int); }
long vera_va_long(va_list *ap) { return va_arg(*ap, long); }
long long vera_va_longlong(va_list *ap) { return va_arg(*ap, long long); }
size_t vera_va_size(va_list *ap) { return va_arg(*ap, size_t); }
double vera_va_double(va_list *ap) { return va_arg(*ap, double); }
void *vera_va_ptr(va_list *ap) { return va_arg(*ap, void *); }
