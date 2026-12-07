/*
 * a64_bridge.h - host-side context and frame for the A64 host entry.
 *
 * Implements the M1 contract from docs/MIGRATION_X86AOT_M1.md (ADR-040,
 * ADR-041): the A64 backend keeps guest state in CPU and treats x19..x26,
 * w14 and NZCV as a working copy that is synchronised only at a boundary.
 * The bridge is that boundary.  It is host code and is not guest-visible.
 *
 * The A64 wrapper calls wc3_a64_bridge_enter(ctx, frame).  The C core calls
 * the registered hle_call hook; runtime bootstrap installs the real HLE
 * dispatcher, and T0 installs a fake.  A missing hook fails closed.
 */
#ifndef WC3_A64_BRIDGE_H
#define WC3_A64_BRIDGE_H

#include <stddef.h>
#include <stdint.h>

#include "cpu.h"
#include "guest_layout.h"

/* Hidden thread-state block addressed by x0 on host entry.  The first 72
 * bytes are the contract: tsc/tcs-step/aux/rng, selector[6], fs/gs base,
 * GDT and memory size.  x87_reserved in Wc3A64Context follows it. */
typedef struct Wc3A64ThreadState {
    uint64_t tsc;       /* CPU.tsc, synchronised on every boundary */
    uint64_t tsc_step;  /* 1000, matching do_rdtsc in cpu.h */
    uint32_t tsc_aux;   /* RDTSCP aux; the C corpus does not model it */
    uint32_t reserved0;
    uint64_t rng_state; /* fixed per-thread seed, never host entropy */
    uint16_t selector[6]; /* cs, ds, es, fs, gs, ss */
    uint16_t reserved1;
    uint32_t fs_base;
    uint32_t gs_base;   /* 0: CPU has no gs_base */
    uint32_t gdt_base;  /* 0: flat ring-3 */
    uint16_t gdt_limit;
    uint16_t reserved2;
    uint32_t memory_size; /* 0xFFFFFFFF: exclusive bound */
    uint32_t padding;
} Wc3A64ThreadState;

_Static_assert(sizeof(Wc3A64ThreadState) == 72,
               "A64 thread state must stay 72 bytes");
_Static_assert(offsetof(Wc3A64ThreadState, selector) == 32,
               "A64 selector block moved");
_Static_assert(offsetof(Wc3A64ThreadState, fs_base) == 48,
               "A64 fs_base offset moved");
_Static_assert(offsetof(Wc3A64ThreadState, gs_base) == 52,
               "A64 gs_base offset moved");
_Static_assert(offsetof(Wc3A64ThreadState, memory_size) == 64,
               "A64 memory_size offset moved");

/* Per-guest-thread context.  x87_reserved is an untyped M1 reserve for
 * X87ThreadState (M2, ADR-042); the C core does not initialise or read it. */
typedef struct Wc3A64Context {
    Wc3A64ThreadState ts;
    CPU *cpu;
    uint64_t x87_reserved[31];
} Wc3A64Context;

_Static_assert(sizeof(void *) == 8,
               "the A64 bridge contract assumes a 64-bit host");
/* x0 at host entry is &ctx->ts; ts must therefore be the first member so the
 * wrapper can pass x0 straight through as the context pointer. */
_Static_assert(offsetof(Wc3A64Context, ts) == 0,
               "x0 at host entry must be the context base");
_Static_assert(offsetof(Wc3A64Context, cpu) == 72,
               "A64 context CPU pointer must sit at offset 72");
_Static_assert(offsetof(Wc3A64Context, x87_reserved) == 80,
               "A64 x87 reserve must sit at offset 80");
_Static_assert(sizeof(Wc3A64Context) == 328,
               "A64 context must stay 328 bytes");

/* Frame shared with the A64 wrapper.  gpr maps to x19..x26 in order
 * eax, ecx, edx, ebx, esp, ebp, esi, edi.  flags carries the packed
 * CF/PF/AF/DF image from w14 (bits 0..3).  nzcv carries N/Z/C/V. */
typedef struct Wc3A64HostFrame {
    uint32_t gpr[8];
    uint32_t flags;
    uint32_t nzcv;
    uint32_t thunk;   /* w10: import id / HLE thunk */
    uint32_t fs_base; /* w28 working copy */
    uint32_t gs_base; /* w29 working copy */
    uint32_t reserved0;
} Wc3A64HostFrame;

_Static_assert(offsetof(Wc3A64HostFrame, flags) == 32,
               "A64 frame flags offset moved");
_Static_assert(offsetof(Wc3A64HostFrame, thunk) == 40,
               "A64 frame thunk offset moved");
_Static_assert(sizeof(Wc3A64HostFrame) == 56,
               "A64 frame size is part of the asm wrapper layout");

/* Host->guest call shell (M2).  It carries the same working copy the import
 * wrapper sees, plus the emitted function's host address.  x27 gets
 * guest_base and x15 gets shadow_top; zero shadow_top means the emitted code
 * does not use the shadow stack.  The entry must return with `ret`. */
typedef struct Wc3A64GuestCall {
    uint64_t entry;      /* host address of the emitted A64 function */
    uint32_t gpr[8];     /* eax, ecx, edx, ebx, esp, ebp, esi, edi */
    uint32_t flags;      /* CF/PF/AF/DF image from w14, bits 0..3 */
    uint32_t nzcv;       /* SF/ZF/(unused)/OF */
    uint32_t fs_base;    /* w28 */
    uint32_t gs_base;    /* w29 */
    uint32_t reserved0;
    uint64_t guest_base; /* x27: host base of guest VA 0 (0 = identity) */
    uint64_t shadow_top; /* x15: shadow stack top, 0 if unused */
} Wc3A64GuestCall;

_Static_assert(offsetof(Wc3A64GuestCall, gpr) == 8,
               "A64 call gpr offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, flags) == 40,
               "A64 call flags offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, nzcv) == 44,
               "A64 call nzcv offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, fs_base) == 48,
               "A64 call fs_base offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, gs_base) == 52,
               "A64 call gs_base offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, guest_base) == 64,
               "A64 call guest_base offset moved");
_Static_assert(offsetof(Wc3A64GuestCall, shadow_top) == 72,
               "A64 call shadow_top offset moved");
_Static_assert(sizeof(Wc3A64GuestCall) == 80,
               "A64 call payload must stay 80 bytes");

typedef enum Wc3A64Result {
    WC3_A64_OK = 0,
    WC3_A64_FATAL_NULL = 1,
    WC3_A64_FATAL_DF = 2,
    WC3_A64_FATAL_NO_HLE = 3
} Wc3A64Result;

typedef void (*Wc3A64HleCall)(uint32_t thunk, CPU *cpu);

/* Install the HLE dispatcher once per process.  NULL restores fail-closed. */
void wc3_a64_bridge_set_hle_call(Wc3A64HleCall fn);

/* Initialise ctx from a guest CPU.  The CPU must outlive the context. */
void wc3_a64_context_init(Wc3A64Context *ctx, CPU *cpu, uint64_t rng_seed);

/* Synchronise frame/ctx/CPU and call the HLE hook.  Returns WC3_A64_*.
 * A non-OK result must not resume guest execution. */
uint32_t wc3_a64_bridge_enter(Wc3A64Context *ctx, Wc3A64HostFrame *frame);

#if defined(__aarch64__)
/* Host entry implemented by the file-scope asm in a64_host_entry.c.  It uses
 * the A64 working-copy ABI, not the C PCS, so only its address is taken. */
extern void wc3_a64_host_entry(void);

/* Publish &wc3_a64_host_entry into the ADR-041 slot page.  The page must be
 * mapped and the call must happen before the first A64 import. */
int wc3_a64_bridge_publish_entry(void);

/* Run one emitted A64 guest function with the documented working copy.
 * Returns 0 on success and -1 on a null context/entry.  The shell does not
 * dispatch imports itself; they go through the published host entry. */
int wc3_a64_call_guest(Wc3A64Context *ctx, Wc3A64GuestCall *call);

/* Immutable VA -> emitted-function table for the product dispatcher.  The
 * generated slice table is installed once at bootstrap, before any guest
 * thread; lookups take no lock.  Only integer slices belong here until the
 * M2 numeric/x87 state contract (ADR-042) is resolved. */
#define WC3_A64_DISPATCH_MAX 256

typedef struct Wc3A64Entry {
    uint32_t va;
    void (*fn)(void);
} Wc3A64Entry;

/* Copy the table.  Returns 0, or -1 for NULL/zero/oversized entries. */
int wc3_a64_dispatch_set_entries(const Wc3A64Entry *entries, size_t count);

/* If target is registered, run it through the shell and synchronise CPU.
 * Returns 1 if handled, 0 if not registered, -1 if the boundary failed and
 * guest execution must not continue.  The bridge does not modify eip; the
 * caller owns eip and the next dispatch step. */
int wc3_a64_try_dispatch(Wc3A64Context *ctx, uint32_t target);

/* Per-host-thread context for the product dispatcher.  Guest threads are
 * host threads (GUEST_THREAD_MAX is one pthread each), so the C core owns one
 * context per host thread and never shares it.  The context is created on the
 * first A64 dispatch; a NULL CPU fails closed.  The RNG stream is per thread,
 * matching the hidden thread state in Wc3A64ThreadState. */
Wc3A64Context *wc3_a64_context_for(CPU *cpu);

/* True if the immutable table has this VA.  Allocates nothing, so a build
 * without a generated slice never creates a context. */
int wc3_a64_dispatch_contains(uint32_t target);

/* Generated <slice>_table.c provides the strong definition and installs the
 * table at bootstrap.  The weak default keeps a build without an A64 slice
 * inert; a negative install result is a configuration error. */
int wc3_a64_slice_install(void);

/* Product dispatcher step: 1 handled, 0 not registered, -1 fatal.  It is the
 * exact function dispatch_common() calls, so T1 covers the hook path without
 * linking the HLE dispatcher. */
int wc3_a64_dispatch_step(CPU *cpu, uint32_t target);
#endif

#endif /* WC3_A64_BRIDGE_H */
