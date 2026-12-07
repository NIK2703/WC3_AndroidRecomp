/*
 * a64_host_entry.c - AArch64 host entry for a x86aot import site (M1).
 *
 * The A64 backend enters an import with guest state in registers:
 *   x0        hidden thread-state pointer (= &ctx->ts, i.e. ctx itself)
 *   w10       import thunk / import id
 *   w19..w26  eax, ecx, edx, ebx, esp, ebp, esi, edi
 *   w14       CF/PF/AF/DF in bits 0..3
 *   NZCV      SF/ZF/(unused)/OF
 *   w28/w29   fs_base / gs_base working copies
 *   x30       continuation (set by the emitter before `ret x11`)
 *
 * This wrapper materialises Wc3A64HostFrame, calls the C core, and reloads
 * the frame.  It must not touch x27 (guest base), and x15 (shadow stack top)
 * is caller-saved in AAPCS64, so it is saved around the C call.  x9 (parity
 * base) is allowed to change at the boundary.  A non-zero result is fatal:
 * the core has already rejected the transfer, so guest execution must not
 * resume.
 *
 * The file is C with a file-scope asm block rather than a .S source: the
 * product build enables only C/CXX, and this keeps the wrapper on the same
 * compiler and ccache path as the rest of runtime/guest.  The block is
 * compiled out on non-AArch64 hosts (the headless DUT), where M1 has no A64
 * code to enter.
 *
 * Frame layout on the host stack:
 *   [sp +  0 .. 31]  Wc3A64HostFrame.gpr[8]
 *   [sp + 32]        flags
 *   [sp + 36]        nzcv
 *   [sp + 40]        thunk
 *   [sp + 44]        fs_base
 *   [sp + 48]        gs_base
 *   [sp + 52]        reserved0 (untouched)
 *   [sp + 56]        saved x0 (ctx)
 *   [sp + 64]        saved x15
 *   [sp + 72]        saved x30
 *
 * The 96-byte frame keeps sp 16-byte aligned, as AAPCS64 requires.
 */
#if defined(__aarch64__)

__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl wc3_a64_host_entry\n"
    ".type wc3_a64_host_entry, %function\n"
    "wc3_a64_host_entry:\n"
    "    sub     sp, sp, #96\n"
    "    stp     x0, x15, [sp, #56]\n"      /* ctx, shadow stack top */
    "    str     x30, [sp, #72]\n"          /* continuation */
    "\n"
    "    stp     w19, w20, [sp, #0]\n"      /* eax, ecx */
    "    stp     w21, w22, [sp, #8]\n"      /* edx, ebx */
    "    stp     w23, w24, [sp, #16]\n"     /* esp, ebp */
    "    stp     w25, w26, [sp, #24]\n"     /* esi, edi */
    "    str     w14, [sp, #32]\n"          /* CF/PF/AF/DF */
    "    mrs     x9, nzcv\n"
    "    str     w9, [sp, #36]\n"           /* SF/ZF/OF */
    "    str     w10, [sp, #40]\n"          /* thunk */
    "    str     w28, [sp, #44]\n"          /* fs_base */
    "    str     w29, [sp, #48]\n"          /* gs_base */
    "\n"
    "    add     x1, sp, #0\n"              /* x0 is already ctx */
    "    bl      wc3_a64_bridge_enter\n"
    "    cbnz    w0, .Lwc3_a64_fatal\n"
    "\n"
    "    ldp     w19, w20, [sp, #0]\n"
    "    ldp     w21, w22, [sp, #8]\n"
    "    ldp     w23, w24, [sp, #16]\n"
    "    ldp     w25, w26, [sp, #24]\n"
    "    ldr     w14, [sp, #32]\n"
    "    ldr     w9, [sp, #36]\n"
    "    msr     nzcv, x9\n"
    "    ldr     w10, [sp, #40]\n"
    "    ldr     w28, [sp, #44]\n"
    "    ldr     w29, [sp, #48]\n"
    "    ldr     x15, [sp, #64]\n"
    "    ldr     x30, [sp, #72]\n"
    "    add     sp, sp, #96\n"
    "    ret\n"
    "\n"
    ".Lwc3_a64_fatal:\n"
    "    bl      abort\n"
    "    brk     #0\n"
    ".size wc3_a64_host_entry, .-wc3_a64_host_entry\n"
);

#else

/* Keep the translation unit non-empty on the headless x86-64 host. */
typedef int wc3_a64_host_entry_not_aarch64;

#endif /* __aarch64__ */
