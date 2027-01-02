/* The beginning of a program that lld links without a C compiler (src/backend/link.cpp, withoutDriver), in place of the C
 * library's crt1.o, crti.o and crtn.o.
 *
 * glibc 2.34 and later run the constructors and destructors of a program themselves, so its first instructions only hand
 * __libc_start_main the arguments, as the processor's ABI has them on the stack. A library begins nowhere
 * (--entry=0), so --gc-sections drops _start there, and with it the one mention of main. vams_unload.c is the other end. */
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
