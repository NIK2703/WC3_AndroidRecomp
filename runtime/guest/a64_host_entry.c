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

/* Guest indirect-transfer resolver.  The text backend can be told to route
 * every indirect call/tail transfer through this symbol instead of a
 * per-image compare chain.  The target VA is in w10 on entry; x0/x1/x2 hold
 * the context and the x87/XMM state pointers, x15 is the shadow-stack top and
 * x30 is the continuation.  A C resolver is called to turn the VA into an
 * emitted entry, an HLE marker, or a miss; every caller-saved register that
 * belongs to the guest working copy is saved around that call.
 *
 * The resolver returns the emitted function address, 1 for an HLE thunk, or
 * 0 for an unknown target.  Guest transfers branch (not call) to the emitted
 * function so a normal indirect call still returns to the instruction after
 * its `bl`.  An HLE target branches to the host entry, which owns the guest
 * frame and returns directly to the same continuation. */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl wc3_a64_guest_dispatch\n"
    ".type wc3_a64_guest_dispatch, %function\n"
    "wc3_a64_guest_dispatch:\n"
    "    sub     sp, sp, #80\n"
    "    stp     x0, x1, [sp, #0]\n"        /* ctx, x87 */
    "    stp     x2, x9, [sp, #16]\n"       /* xmm, parity base */
    "    stp     x15, x29, [sp, #32]\n"     /* shadow top, frame pointer */
    "    str     x30, [sp, #48]\n"          /* continuation */
    "    mrs     x12, nzcv\n"
    "    str     x12, [sp, #56]\n"
    "    str     w14, [sp, #64]\n"          /* packed guest flags */
    "    str     w10, [sp, #68]\n"          /* target VA */
    "    mov     w0, w10\n"
    "    bl      wc3_a64_resolve_target\n"
    "    mov     x16, x0\n"
    "    ldp     x0, x1, [sp, #0]\n"
    "    ldp     x2, x9, [sp, #16]\n"
    "    ldp     x15, x29, [sp, #32]\n"
    "    ldr     x30, [sp, #48]\n"
    "    ldr     x12, [sp, #56]\n"
    "    msr     nzcv, x12\n"
    "    ldr     w14, [sp, #64]\n"
    "    ldr     w10, [sp, #68]\n"
    "    add     sp, sp, #80\n"
    "    cmp     x16, #1\n"
    "    b.ne    .Lwc3_a64_dispatch_guest\n"
    "    b       wc3_a64_host_entry\n"
    ".Lwc3_a64_dispatch_guest:\n"
    "    cbz     x16, .Lwc3_a64_dispatch_miss\n"
    "    br      x16\n"
    ".Lwc3_a64_dispatch_miss:\n"
    "    brk     #0x0D0D\n"
    ".size wc3_a64_guest_dispatch, .-wc3_a64_guest_dispatch\n");

/* Host->guest call shell trampoline.  The C wrapper lives in a64_bridge.c;
 * this file stays header-free so the T0 ELF compile needs no sysroot.  The
 * trampoline owns the working-copy registers, because they are not C
 * arguments.  x0 stays the context pointer and x1 is the payload; the
 * payload pointer is parked on the host stack because the guest may clobber
 * every caller-saved register. */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl wc3_a64_call_guest_asm\n"
    ".type wc3_a64_call_guest_asm, %function\n"
    "wc3_a64_call_guest_asm:\n"
    "    sub     sp, sp, #128\n"
    "    stp     x19, x20, [sp, #0]\n"
    "    stp     x21, x22, [sp, #16]\n"
    "    stp     x23, x24, [sp, #32]\n"
    "    stp     x25, x26, [sp, #48]\n"
    "    stp     x27, x28, [sp, #64]\n"
    "    stp     x29, x30, [sp, #80]\n"
    "    str     x1, [sp, #96]\n"          /* payload */
    "    ldp     w19, w20, [x1, #8]\n"     /* eax, ecx */
    "    ldp     w21, w22, [x1, #16]\n"    /* edx, ebx */
    "    ldp     w23, w24, [x1, #24]\n"    /* esp, ebp */
    "    ldp     w25, w26, [x1, #32]\n"    /* esi, edi */
    "    ldr     w14, [x1, #40]\n"         /* CF/PF/AF/DF */
    "    ldr     w9,  [x1, #44]\n"
    "    msr     nzcv, x9\n"               /* SF/ZF/OF */
    "    ldr     w28, [x1, #48]\n"         /* fs_base */
    "    ldr     w29, [x1, #52]\n"         /* gs_base */
    "    ldr     x27, [x1, #64]\n"         /* guest base */
    "    ldr     x15, [x1, #72]\n"         /* shadow stack top */
    "    ldr     x8,  [x1, #0]\n"          /* emitted function */
    "    add     x1, x0, #80\n"            /* ctx->x87 */
    "    add     x2, x0, #176\n"           /* ctx->xmm */
    "    blr     x8\n"
    "    ldr     x9, [sp, #96]\n"
    "    stp     w19, w20, [x9, #8]\n"
    "    stp     w21, w22, [x9, #16]\n"
    "    stp     w23, w24, [x9, #24]\n"
    "    stp     w25, w26, [x9, #32]\n"
    "    str     w14, [x9, #40]\n"
    "    mrs     x8, nzcv\n"
    "    str     w8, [x9, #44]\n"
    "    str     w28, [x9, #48]\n"
    "    str     w29, [x9, #52]\n"
    "    ldp     x19, x20, [sp, #0]\n"
    "    ldp     x21, x22, [sp, #16]\n"
    "    ldp     x23, x24, [sp, #32]\n"
    "    ldp     x25, x26, [sp, #48]\n"
    "    ldp     x27, x28, [sp, #64]\n"
    "    ldp     x29, x30, [sp, #80]\n"
    "    add     sp, sp, #128\n"
    "    ret\n"
    ".size wc3_a64_call_guest_asm, .-wc3_a64_call_guest_asm\n");

#else

/* Keep the translation unit non-empty on the headless x86-64 host. */
typedef int wc3_a64_host_entry_not_aarch64;

#endif /* __aarch64__ */
