/* The end of a program or library that a linker makes without a C compiler, in place of GCC's crtbeginS.o and crtendS.o: in
 * libvamsstart.a beside vams_start.c, and in libvamscore.a, for a simulator may link that so.
 *
 * (Exceptions need nothing here: the unwinder finds the tables of a program or a library by --eh-frame-hdr.) */
extern int __cxa_atexit(void (*)(void*), void*, void*);
extern void __cxa_finalize(void*);
extern char __dso_handle __attribute__((visibility("hidden"))); /* the linker's: this program or library */

/* glibc has it in a static library that only its development package brings. */
__attribute__((visibility("hidden"))) int atexit(void (*f)(void)) {
  return __cxa_atexit((void (*)(void*))f, 0, &__dso_handle);
}

/* The static objects of a library go when it is closed. Nobody else sees to that, and exit() would call destructors
 * whose code is gone. 101, the lowest number that is not the compiler's: after every other destructor function. */
__attribute__((destructor(101))) static void finalize(void) {
  __cxa_finalize(&__dso_handle);
}
