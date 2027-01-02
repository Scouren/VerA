/* The beginning and the end of what lld links without a C compiler (src/backend/link.cpp, withoutDriver), in place of the C
 * library's crt1.o, crti.o and crtn.o and of GCC's crtbeginS.o and crtendS.o.
 *
 * glibc 2.34 and later run the constructors and destructors of a program themselves, so its first instructions only hand
 * __libc_start_main the arguments, as the processor's ABI has them on the stack. A library begins
 * nowhere (--entry=0), so --gc-sections drops _start there, and with it the one mention of main.
 *
 * (Exceptions need nothing here: the unwinder finds the tables of a program or a library by --eh-frame-hdr.) */
#if defined(__x86_64__)
__asm__(
    ".section .text._start,\"ax\",@progbits\n"
    ".globl _start\n.hidden _start\n.type _start, @function\n"
    "_start:\n"
    "  .cfi_startproc\n  .cfi_undefined rip\n" /* the outermost frame */
    "  xor %ebp, %ebp\n"
    "  mov %rdx, %r9\n"  /* what the loader wants run at the end */
    "  pop %rsi\n"       /* argc */
    "  mov %rsp, %rdx\n" /* argv */
    "  and $-16, %rsp\n"
    "  push %rax\n"
    "  push %rsp\n" /* the end of the stack */
    "  xor %r8d, %r8d\n  xor %ecx, %ecx\n"
    "  mov main@GOTPCREL(%rip), %rdi\n"
    "  call *__libc_start_main@GOTPCREL(%rip)\n"
    "  hlt\n"
    "  .cfi_endproc\n.size _start, .-_start\n.previous\n");
#elif defined(__aarch64__)
__asm__(
    ".section .text._start,\"ax\",%progbits\n"
    ".globl _start\n.hidden _start\n.type _start, %function\n"
    "_start:\n"
    "  .cfi_startproc\n  .cfi_undefined x30\n"
    "  mov x29, #0\n  mov x30, #0\n"
    "  mov x5, x0\n"
    "  ldr x1, [sp]\n"
    "  add x2, sp, #8\n"
    "  mov x6, sp\n"
    "  adrp x0, :got:main\n  ldr x0, [x0, #:got_lo12:main]\n"
    "  mov x3, #0\n  mov x4, #0\n"
    "  bl __libc_start_main\n"
    "  bl abort\n"
    "  .cfi_endproc\n.size _start, .-_start\n.previous\n");
#endif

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
