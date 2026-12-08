/*
 * a64_bridge.c - C core of the M1 host entry (ADR-040, ADR-041).
 *
 * The A64 wrapper saves the guest working copy, calls this function, then
 * reloads it.  This core is deliberately plain C: no host locks are held,
 * no guest memory is touched, and the only call out is the registered HLE
 * hook.  stack cleanup belongs to hle_call (kHostAll); the bridge must not
 * adjust esp a second time.
 */
#include "a64_bridge.h"
#include "a64_module.h"
#include "guest_host.h"

#include <string.h>

static Wc3A64HleCall g_hle_call;
static Wc3A64HleX87Call g_hle_uses_x87;

static uint32_t flag_bit(uint32_t value, unsigned bit);
static void a64_xmm_load_from_cpu(Wc3A64Context *ctx, const CPU *cpu);
static void a64_xmm_store_to_cpu(CPU *cpu, const Wc3A64Context *ctx);
static void a64_x87_load_from_cpu(Wc3A64X87State *st, const CPU *cpu);
static void a64_x87_store_to_cpu(CPU *cpu, const Wc3A64X87State *st);

void wc3_a64_bridge_set_hle_call(Wc3A64HleCall fn)
{
    g_hle_call = fn;
}

void wc3_a64_bridge_set_hle_x87(Wc3A64HleX87Call fn)
{
    g_hle_uses_x87 = fn;
}

#if defined(__aarch64__)
int wc3_a64_bridge_publish_entry(void)
{
    /* The slot is an 8-byte host pointer in the mapped VA4 page.  Writing it
     * once before the first import is the whole publication contract. */
    *(volatile uint64_t *)guest_host_ptr(GUEST_AOT_SLOT_BASE) =
        (uint64_t)(uintptr_t)&wc3_a64_host_entry;
    return 0;
}

/* The trampoline is the file-scope asm in a64_host_entry.c.  That file stays
 * header-free, so the C wrapper and its payload validation live here. */
void wc3_a64_call_guest_asm(Wc3A64Context *ctx, Wc3A64GuestCall *call);

int wc3_a64_call_guest(Wc3A64Context *ctx, Wc3A64GuestCall *call)
{
    if (ctx == NULL || call == NULL || call->entry == 0u) {
        return -1;
    }
    wc3_a64_call_guest_asm(ctx, call);
    return 0;
}

/* Product dispatch table.  Installed once at bootstrap and read-only after
 * that: no host lock is taken on the dispatch path. */
static Wc3A64Entry g_dispatch[WC3_A64_DISPATCH_MAX];
static size_t g_dispatch_count;

int wc3_a64_dispatch_set_entries(const Wc3A64Entry *entries, size_t count)
{
    if (count > WC3_A64_DISPATCH_MAX || (entries == NULL && count != 0u)) {
        return -1;
    }
    for (size_t i = 0; i < count; ++i) {
        if (entries[i].va == 0u || entries[i].fn == NULL) {
            return -1;
        }
    }
    for (size_t i = 0; i < count; ++i) {
        g_dispatch[i] = entries[i];
    }
    g_dispatch_count = count;
    return 0;
}

static const Wc3A64Entry *dispatch_lookup(uint32_t va)
{
    /* Product path: the immutable full-corpus module table.  The small slice
     * table below exists only for the emitter unit tests; it is never
     * installed by the product bootstrap. */
    const Wc3A64Entry *entry = wc3_a64_module_lookup(va);
    if (entry != NULL) {
        return entry;
    }
    for (size_t i = 0; i < g_dispatch_count; ++i) {
        if (g_dispatch[i].va == va) {
            return &g_dispatch[i];
        }
    }
    return NULL;
}

/* One hidden-state context per host thread.  Guest threads are real host
 * threads, so this is the same ownership the CPU and dispatcher already have;
 * no lock is taken and no other thread can observe the block.  The context is
 * initialised on the first A64 dispatch and reused for the thread lifetime,
 * which keeps tsc/rng/selector continuity across A64 calls. */
static _Thread_local Wc3A64Context g_a64_dispatch_ctx;
static _Thread_local unsigned char g_a64_dispatch_ctx_ready;

Wc3A64Context *wc3_a64_context_for(CPU *cpu)
{
    if (cpu == NULL) {
        return NULL;
    }
    if (!g_a64_dispatch_ctx_ready) {
        wc3_a64_context_init(&g_a64_dispatch_ctx, cpu,
                             0x9E3779B97F4A7C15ull);
        g_a64_dispatch_ctx_ready = 1u;
    } else {
        /* A host thread can run a copied CPU (parallel_raycast workers), so
         * bind the persistent context to the CPU that is dispatching now. */
        g_a64_dispatch_ctx.cpu = cpu;
    }
    return &g_a64_dispatch_ctx;
}

int wc3_a64_dispatch_contains(uint32_t target)
{
    return dispatch_lookup(target) != NULL;
}

/* The generated <slice>_table.c supplies the strong definition.  A build with
 * no slice links this one and stays on the C corpus path. */
__attribute__((weak)) int wc3_a64_slice_install(void)
{
    return 0;
}

int wc3_a64_try_dispatch(Wc3A64Context *ctx, uint32_t target)
{
    if (ctx == NULL || ctx->cpu == NULL) {
        return -1;
    }
    const Wc3A64Entry *entry = dispatch_lookup(target);
    if (entry == NULL) {
        return 0;
    }

    CPU *cpu = ctx->cpu;

    /* The hidden thread state, not only the call payload, is the canonical
     * source for imports and rdtsc inside the emitted function. */
    ctx->ts.tsc = cpu->tsc;
    ctx->ts.selector[0] = cpu->cs;
    ctx->ts.selector[1] = cpu->ds;
    ctx->ts.selector[2] = cpu->es;
    ctx->ts.selector[3] = cpu->fs;
    ctx->ts.selector[4] = cpu->gs;
    ctx->ts.selector[5] = cpu->ss;
    ctx->ts.fs_base = cpu->fs_base;
    ctx->ts.gs_base = 0u; /* CPU has no gs_base */

    Wc3A64GuestCall call;
    memset(&call, 0, sizeof call);
    call.entry = (uint64_t)(uintptr_t)entry->fn;
    call.gpr[0] = cpu->eax;
    call.gpr[1] = cpu->ecx;
    call.gpr[2] = cpu->edx;
    call.gpr[3] = cpu->ebx;
    call.gpr[4] = cpu->esp;
    call.gpr[5] = cpu->ebp;
    call.gpr[6] = cpu->esi;
    call.gpr[7] = cpu->edi;
    call.flags = (cpu->cf & 1u) | ((cpu->pf & 1u) << 1) |
                 ((cpu->af & 1u) << 2);
    call.nzcv = ((cpu->sf & 1u) << 31) | ((cpu->zf & 1u) << 30) |
                ((cpu->of & 1u) << 28);
    call.fs_base = ctx->ts.fs_base;
    call.gs_base = ctx->ts.gs_base;
    /* The emitted code addresses guest memory as [x27 + uxtw(va)].  On
     * Android the guest lives in a 4 GiB-aligned host window, so x27 must be
     * that window base, not the historical identity zero.  Emitted code does
     * not use the shadow stack; x15 stays zero. */
    call.guest_base = (uint64_t)g_guest_host_base;
    call.shadow_top = 0u;

    /* XMM state is bit-identical to CPU.xmm in the 32-bit model, so this is a
     * plain copy.  x87 stays in the A64 representation and is narrowed only
     * around an HLE row that declares an x87 ABI (see bridge_enter). */
    a64_xmm_load_from_cpu(ctx, cpu);

    if (wc3_a64_call_guest(ctx, &call) != 0) {
        return -1;
    }

    a64_xmm_store_to_cpu(cpu, ctx);

    cpu->eax = call.gpr[0];
    cpu->ecx = call.gpr[1];
    cpu->edx = call.gpr[2];
    cpu->ebx = call.gpr[3];
    cpu->esp = call.gpr[4];
    cpu->ebp = call.gpr[5];
    cpu->esi = call.gpr[6];
    cpu->edi = call.gpr[7];
    cpu->cf = flag_bit(call.flags, 0);
    cpu->pf = flag_bit(call.flags, 1);
    cpu->af = flag_bit(call.flags, 2);
    cpu->sf = flag_bit(call.nzcv, 31);
    cpu->zf = flag_bit(call.nzcv, 30);
    cpu->of = flag_bit(call.nzcv, 28);

    ctx->ts.fs_base = call.fs_base;
    ctx->ts.gs_base = call.gs_base;
    cpu->fs_base = call.fs_base;
    cpu->tsc = ctx->ts.tsc;
    cpu->cs = ctx->ts.selector[0];
    cpu->ds = ctx->ts.selector[1];
    cpu->es = ctx->ts.selector[2];
    cpu->fs = ctx->ts.selector[3];
    cpu->gs = ctx->ts.selector[4];
    cpu->ss = ctx->ts.selector[5];
    return 1;
}

int wc3_a64_dispatch_step(CPU *cpu, uint32_t target)
{
    if (!wc3_a64_dispatch_contains(target)) {
        return 0;
    }
    Wc3A64Context *ctx = wc3_a64_context_for(cpu);
    return ctx != NULL ? wc3_a64_try_dispatch(ctx, target) : -1;
}
#endif

uintptr_t wc3_a64_resolve_target(uint32_t va)
{
    const Wc3A64Entry *entry = wc3_a64_module_lookup(va);
    if (entry != NULL) {
        return (uintptr_t)entry->fn;
    }
    /* Every HLE thunk lives in the reserved window, immediately before the
     * AOT slot page.  A target in that window is an import, not guest code;
     * the dispatcher transfers it to the host entry, which validates the
     * concrete thunk through the HLE registry.  A target outside both is
     * unknown and the shim traps. */
    if (va >= GUEST_HLE_BASE &&
        (uint64_t)va < (uint64_t)GUEST_HLE_BASE +
                          (uint64_t)GUEST_HLE_MAX * GUEST_HLE_STRIDE) {
        return 1u;
    }
    return 0u;
}

/* Convert the C corpus' double-only x87 view into the 80-bit representation
 * the A64 backend addresses.  This runs once at context creation; after that
 * the A64 state is authoritative and is not round-tripped through CPU, which
 * would lose the 80-bit significand on every HLE boundary. */
static void a64_x87_from_double(uint64_t bits, uint64_t *sig, uint16_t *se)
{
    const uint64_t sign = bits >> 63;
    const uint32_t exp = (uint32_t)((bits >> 52) & 0x7FFu);
    uint64_t frac = bits & 0x000FFFFFFFFFFFFFull;

    if (exp == 0x7FFu) {
        *sig = (1ull << 63) | (frac << 11);
        *se = (uint16_t)((sign << 15) | 0x7FFFu);
        return;
    }
    if (exp == 0u) {
        if (frac == 0u) {
            *sig = 0u;
            *se = (uint16_t)(sign << 15);
            return;
        }
        unsigned shift = 0u;
        while ((frac & (1ull << 52)) == 0u) {
            frac <<= 1;
            ++shift;
        }
        frac &= 0x000FFFFFFFFFFFFFull;
        *sig = (1ull << 63) | (frac << 11);
        *se = (uint16_t)((sign << 15) |
                         (uint16_t)(16383 - 1022 - (int)shift));
        return;
    }
    *sig = (1ull << 63) | (frac << 11);
    *se = (uint16_t)((sign << 15) |
                     (uint16_t)((int)exp - 1023 + 16383));
}

static void a64_x87_load_from_cpu(Wc3A64X87State *st, const CPU *cpu)
{
    st->top = (uint8_t)(cpu->fpu_top & 7);
    /* CPU keeps the guest-visible FSW, including TOP in bits 11..13.  The A64
     * block holds TOP separately and defines status without it, so mask it or
     * every x87 HLE round trip would duplicate the stack pointer. */
    st->status = (uint16_t)(cpu->fpu_sw & 0xC7FFu);
    st->control = cpu->fpu_cw;
    for (unsigned i = 0; i < 8u; ++i) {
        uint64_t bits;
        memcpy(&bits, &cpu->st[i].v.d, sizeof bits);
        a64_x87_from_double(bits, &st->sig[i], &st->se[i]);
        st->tag[i] = (uint8_t)((cpu->fpu_tag >> (2u * i)) & 3u);
    }
}

/* A64 -> CPU, used only for an HLE row whose API is defined on the double
 * x87 view.  The narrowing is the same one the as-built HLE always made. */
static void a64_x87_store_to_cpu(CPU *cpu, const Wc3A64X87State *st)
{
    cpu->fpu_top = (int)(st->top & 7u);
    cpu->fpu_sw = (uint32_t)st->status;
    cpu->fpu_sw = (cpu->fpu_sw & ~0x3800u) |
                  ((uint32_t)(cpu->fpu_top & 7) << 11);
    cpu->fpu_cw = st->control;
    cpu->fpu_tag = 0u;
    for (unsigned i = 0; i < 8u; ++i) {
        cpu->st[i].v.d = x87_f80_to_d(st->sig[i], st->se[i]);
        cpu->fpu_tag |= (uint16_t)((uint32_t)(st->tag[i] & 3u) << (2u * i));
    }
}

static void a64_xmm_load_from_cpu(Wc3A64Context *ctx, const CPU *cpu)
{
    memcpy(ctx->xmm.reg, cpu->xmm, sizeof cpu->xmm);
}

static void a64_xmm_store_to_cpu(CPU *cpu, const Wc3A64Context *ctx)
{
    memcpy(cpu->xmm, ctx->xmm.reg, sizeof cpu->xmm);
}

void wc3_a64_context_init(Wc3A64Context *ctx, CPU *cpu, uint64_t rng_seed)
{
    if (ctx == NULL) return;
    memset(ctx, 0, sizeof *ctx);
    ctx->ts.tsc_step = 1000u;
    ctx->ts.rng_state = rng_seed != 0u ? rng_seed : 0x9E3779B97F4A7C15ull;
    ctx->ts.memory_size = 0xFFFFFFFFu;
    ctx->cpu = cpu;

    /* x87 defaults: empty tag word and the Windows/MSVC thread control word.
     * The architectural FINIT value is 0x037F, but WC3 runs on a Windows
     * process whose native entry state is double precision (0x027F); the
     * emitted code honours the precision-control field, so this is the value
     * that matches the oracle.  MXCSR starts at the reset value. */
    for (unsigned i = 0; i < 8u; ++i) ctx->x87.tag[i] = 3u;
    ctx->x87.control = 0x027Fu;
    ctx->xmm.mxcsr = 0x1F80u;

    if (cpu == NULL) return;
    ctx->ts.tsc = cpu->tsc;
    ctx->ts.selector[0] = cpu->cs;
    ctx->ts.selector[1] = cpu->ds;
    ctx->ts.selector[2] = cpu->es;
    ctx->ts.selector[3] = cpu->fs;
    ctx->ts.selector[4] = cpu->gs;
    ctx->ts.selector[5] = cpu->ss;
    ctx->ts.fs_base = cpu->fs_base;
    ctx->ts.gs_base = 0u;
    /* A zero FCW is not an architectural x87 state.  The boot CPU is
     * zero-filled and has not executed FINIT/FLDCW yet, so importing it would
     * replace the entry defaults above with single precision and unmasked
     * exceptions.  Once anything writes the x87 state (FINIT, FLDCW, or the
     * A64<->CPU mirror around an HLE row) the control word is non-zero and the
     * CPU view is authoritative. */
    if (cpu->fpu_cw != 0u) {
        a64_x87_load_from_cpu(&ctx->x87, cpu);
    }
    a64_xmm_load_from_cpu(ctx, cpu);
}

static uint32_t flag_bit(uint32_t value, unsigned bit)
{
    return (value >> bit) & 1u;
}

uint32_t wc3_a64_bridge_enter(Wc3A64Context *ctx, Wc3A64HostFrame *frame)
{
    if (ctx == NULL || frame == NULL || ctx->cpu == NULL) {
        return WC3_A64_FATAL_NULL;
    }
    /* w14 packs CF/PF/AF/DF in bits 0..3.  CPU has no DF field and the C
     * corpus/HLE assume DF=0, so a set DF at the boundary is a hard failure. */
    if (flag_bit(frame->flags, 3) != 0u) {
        return WC3_A64_FATAL_DF;
    }
    if (g_hle_call == NULL) {
        return WC3_A64_FATAL_NO_HLE;
    }

    CPU *cpu = ctx->cpu;

    /* frame -> CPU (working copy to canonical state). */
    cpu->eax = frame->gpr[0];
    cpu->ecx = frame->gpr[1];
    cpu->edx = frame->gpr[2];
    cpu->ebx = frame->gpr[3];
    cpu->esp = frame->gpr[4];
    cpu->ebp = frame->gpr[5];
    cpu->esi = frame->gpr[6];
    cpu->edi = frame->gpr[7];
    cpu->cf = flag_bit(frame->flags, 0);
    cpu->pf = flag_bit(frame->flags, 1);
    cpu->af = flag_bit(frame->flags, 2);
    cpu->sf = flag_bit(frame->nzcv, 31);
    cpu->zf = flag_bit(frame->nzcv, 30);
    cpu->of = flag_bit(frame->nzcv, 28);

    /* ctx -> CPU: tsc, selectors, fs_base. */
    cpu->tsc = ctx->ts.tsc;
    cpu->cs = ctx->ts.selector[0];
    cpu->ds = ctx->ts.selector[1];
    cpu->es = ctx->ts.selector[2];
    cpu->fs = ctx->ts.selector[3];
    cpu->gs = ctx->ts.selector[4];
    cpu->ss = ctx->ts.selector[5];
    cpu->fs_base = ctx->ts.fs_base;

    /* HLE math handlers read and write CPU.xmm, so publish the A64 register
     * file before the call and import the result back afterwards. */
    a64_xmm_store_to_cpu(cpu, ctx);

    /* Only an HLE row with an x87 ABI may narrow the authoritative A64 stack.
     * A file/kernel import in the middle of an 80-bit computation must not
     * round it; those rows keep the A64 representation untouched. */
    const int x87_abi = g_hle_uses_x87 && g_hle_uses_x87(frame->thunk);
    if (x87_abi) {
        a64_x87_store_to_cpu(cpu, &ctx->x87);
    }

    /* hle_call owns eip=thunk and the kHostAll stack cleanup. */
    g_hle_call(frame->thunk, cpu);

    if (x87_abi) {
        a64_x87_load_from_cpu(&ctx->x87, cpu);
    }
    a64_xmm_load_from_cpu(ctx, cpu);

    /* CPU -> ctx: the handler may have changed tsc, selectors or fs_base. */
    ctx->ts.tsc = cpu->tsc;
    ctx->ts.selector[0] = cpu->cs;
    ctx->ts.selector[1] = cpu->ds;
    ctx->ts.selector[2] = cpu->es;
    ctx->ts.selector[3] = cpu->fs;
    ctx->ts.selector[4] = cpu->gs;
    ctx->ts.selector[5] = cpu->ss;
    ctx->ts.fs_base = cpu->fs_base;

    /* CPU -> frame.  esp comes from CPU because hle_call cleaned the frame.
     * w28/w29 are refreshed here so the continuation cannot see an old base. */
    frame->gpr[0] = cpu->eax;
    frame->gpr[1] = cpu->ecx;
    frame->gpr[2] = cpu->edx;
    frame->gpr[3] = cpu->ebx;
    frame->gpr[4] = cpu->esp;
    frame->gpr[5] = cpu->ebp;
    frame->gpr[6] = cpu->esi;
    frame->gpr[7] = cpu->edi;
    frame->flags = (cpu->cf & 1u) | ((cpu->pf & 1u) << 1) |
                   ((cpu->af & 1u) << 2);
    frame->nzcv = ((cpu->sf & 1u) << 31) | ((cpu->zf & 1u) << 30) |
                  ((cpu->of & 1u) << 28);
    frame->fs_base = ctx->ts.fs_base;
    frame->gs_base = ctx->ts.gs_base;
    return WC3_A64_OK;
}
