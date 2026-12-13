uint32_t hle_thunk(const char *dll, const char *name, uint16_t ordinal)
{
    if (!dll) dll = "?";
    if (!strcasecmp(dll, "MSVCR120.dll")) dll = "MSVCR80.dll";

    if (name && !strcasecmp(dll, "MSVCR80.dll")) {
        if (!strcmp(name, "_acmdln")) return g_cmdline_cell;
        if (!strcmp(name, "_p__fmode") || !strcmp(name, "_fmode")) return g_fmode_cell;
        if (!strcmp(name, "_p__commode") || !strcmp(name, "_commode")) return g_commode_cell;
        if (!strcmp(name, "_adjust_fdiv")) return g_adjust_fdiv_cell;
        if (!strcmp(name, "_HUGE")) {
            static uint32_t huge;
            if (!huge) {
                huge = hle_alloc0(8);
                wr32g(huge + 4, 0x7FF00000u);
            }
            return huge;
        }
    }

    HleEnt *e = find_ent(dll, name, ordinal);
    if (!e) {
        e = reg_ent(dll, name, ordinal, NULL, decorated_argc(name), 0);
        if (e->argc == 0 && name) e->argc = decorated_argc(name);
    }
    return GUEST_HLE_BASE + (uint32_t)(e - g_hle) * HLE_STRIDE;
}

/* The fast HLE path bypasses hle_call(), so the crash handler would otherwise
 * lose the guest register file on a fault that follows an import. */
void hle_android_note_cpu(CPU *c)
{
    g_last_cpu = c;
}

void hle_call(uint32_t thunk, CPU *c)
{
    unsigned idx = (unsigned)((thunk - GUEST_HLE_BASE) / HLE_STRIDE);
    if (idx >= g_hle_count) {
        fprintf(stderr, "[hle] bad thunk %08X\n", thunk);
        abort();
    }
    HleEnt *e = &g_hle[idx];
    e->calls++;
    g_last_cpu = c;

    /* The ring is debug evidence.  Release does not pay its stores on every
     * import and leaves the ring empty; a missing import still reads ra for
     * the one-shot diagnostic below. */
    uint32_t ra = 0;
#if WC3_DEBUG
    ra = rd32g(c->esp);
    g_ring[g_ring_pos].ra = ra;
    g_ring[g_ring_pos].name = e->name[0] ? e->name : e->dll;
    g_ring[g_ring_pos].esp = c->esp;
    g_ring_pos = (g_ring_pos + 1) % HLE_RING;
    if (g_ring_len < HLE_RING) g_ring_len++;
#endif

    if (e->fn == hle_stub) {
        note_missing(e);
        if (!ra) ra = rd32g(c->esp);
        if (e->calls <= 3) {
            fprintf(stderr, "[hle] missing %s!%s ord=%u ra=%08X argc=%u"
                            " stk=%08X %08X %08X %08X %08X %08X -> 0\n",
                    e->dll, e->name[0] ? e->name : "?", (unsigned)e->ord, ra,
                    e->argc, rd32g(c->esp + 4), rd32g(c->esp + 8),
                    rd32g(c->esp + 12), rd32g(c->esp + 16),
                    rd32g(c->esp + 20), rd32g(c->esp + 24));
        }
    }
#if WC3_DEBUG
    else if (g_trace) {
        /* "game" restricts the trace to calls made from game.dll (6F......):
         * the boot path spends its first 20 000 imports inside Storm and the
         * CRT, which is exactly the noise that hides the interesting tail. */
        int want = !strcmp(g_trace, "all") ||
                   (!strcmp(g_trace, "game") && ra >= 0x6F000000u && ra < 0x70000000u) ||
                   strstr(g_trace, e->name) != NULL;
        if (want && g_trace_budget) {
            g_trace_budget--;
            fprintf(stderr, "[hle] %s!%s ra=%08X a=%08X %08X %08X %08X\n",
                    e->dll, e->name, ra, arg32(c, 0), arg32(c, 1),
                    arg32(c, 2), arg32(c, 3));
        }
    }
#endif

    c->eip = thunk;
    uint32_t sbx = c->ebx, ssi = c->esi, sdi = c->edi, sbp = c->ebp;
    uint32_t esp_in = c->esp;
    e->fn(c);
    c->ebx = sbx; c->esi = ssi; c->edi = sdi; c->ebp = sbp;

    /* The cleanup below is a *promise* about the handler, not about the guest:
     * a handler may push onto the guest stack to call back into lifted code,
     * and if it does not restore esp the whole caller chain runs one frame
     * low.  The symptom is never here - it is a `__security_check_cookie`
     * failure thousands of imports later that names nothing - so check the
     * promise at the only place that can still attribute it. */
    uint32_t want = e->cdecl_abi ? 4u : 4u + (uint32_t)e->argc * 4u;
    if (c->esp != esp_in) {
        static unsigned reported;
        if (reported < 24) {
            reported++;
            fprintf(stderr, "[hle] STACK %s!%s argc=%u cdecl=%u moved=%+d\n",
                    e->dll, e->name[0] ? e->name : "?", e->argc, e->cdecl_abi,
                    (int)(c->esp - esp_in));
        }
    }
    /* Forced rather than incremented: a handler that leaves esp moved has
     * already broken the guest's frame, and adding the cleanup on top of the
     * wrong base compounds it. */
    c->esp = esp_in + want;
}

const char *hle_describe(uint32_t thunk)
{
    unsigned idx = (unsigned)((thunk - GUEST_HLE_BASE) / HLE_STRIDE);
    if (idx >= g_hle_count) return "";
    HleEnt *e = &g_hle[idx];
    return e->name[0] ? e->name : e->dll;
}

int hle_missing_count(void) { return g_miss_count; }
const char *hle_missing_at(int i)
{
    return (i >= 0 && i < g_miss_count) ? g_miss[i] : "";
}
unsigned hle_missing_calls(int i)
{
    return (i >= 0 && i < g_miss_count) ? g_miss_calls[i] : 0;
}
void hle_stop_on_game_dll(int on) { g_stop_game_dll = on; }
int hle_reached_game_dll(void) { return g_reached_game_dll; }

/* ------------------------------------------------------------------ */
/* report + crash handling                                             */
/* ------------------------------------------------------------------ */

static char g_report[8192];

static void report_begin(void)
{
    if (g_in_report) return;
    g_in_report = 1;
}

static void report_end(void)
{
    ssize_t ignored = write(2, g_report, strlen(g_report));
    (void)ignored;
    g_in_report = 0;
}

void hle_android_report(void)
{
    report_begin();
    size_t o = 0;
#define OUT(...) do { if (o < sizeof g_report - 1) \
        o += (size_t)snprintf(g_report + o, sizeof g_report - o, __VA_ARGS__); } while (0)
    OUT("\n===== android hle report =====\n");
    OUT("imports bound: %u   guest heap live=%u peak=%u\n",
        g_hle_count, wc3_guest_heap_live(), wc3_guest_heap_peak());
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    OUT("guest heap calls: alloc=%llu free=%llu steps/alloc=%.1f\n",
        wc3_guest_heap_alloc_calls(), wc3_guest_heap_free_calls(),
        wc3_guest_heap_alloc_calls()
            ? (double)wc3_guest_heap_alloc_steps() /
                  (double)wc3_guest_heap_alloc_calls()
            : 0.0);
#endif
    OUT("last calls (oldest first):\n");
    for (unsigned i = 0; i < g_ring_len; i++) {
        unsigned p = (g_ring_pos + HLE_RING - g_ring_len + i) % HLE_RING;
        OUT("  %s ra=%08X esp=%08X\n", g_ring[p].name, g_ring[p].ra, g_ring[p].esp);
    }
#if WC3_DEBUG
    /* The ring holds the newest 64; printing from index 0 printed the *oldest*
     * 48 of them, i.e. everything except the tail that explains the crash. */
    {
        unsigned want = g_disp_len < 48 ? g_disp_len : 48;
        OUT("last %u dispatch targets (oldest first):\n", want);
        for (unsigned i = g_disp_len - want; i < g_disp_len; i++) {
            unsigned p = (g_disp_pos + 64 - g_disp_len + i) % 64;
            OUT("  %08X\n", g_disp_ring[p]);
        }
    }
#endif
    OUT("unimplemented imports: %d distinct\n", g_miss_count);
    for (int i = 0; i < g_miss_count && i < 32; i++)
        OUT("  %-40s calls=%u\n", g_miss[i], g_miss_calls[i]);
    OUT("busiest imports:\n");
    for (int k = 0; k < 40; k++) {
        HleEnt *best = NULL;
        for (unsigned i = 0; i < g_hle_count; i++) {
            HleEnt *e = &g_hle[i];
            if (!e->calls) continue;
            if (!best || e->calls > best->calls) best = e;
        }
        if (!best) break;
        OUT("  %-24s %-34s %u\n", best->dll, best->name, best->calls);
        best->calls = 0;
    }
    OUT("==============================\n");
#undef OUT
    report_end();
}

/* guest_ok() validates a pointer against the layout, but the VirtualAlloc
 * arenas are mapped on demand: a range inside arena 2 is not readable until a
 * live block covers it.  Dereferencing an unmapped arena address inside the
 * crash handler killed the handler itself and truncated the report, so every
 * diagnostic read asks the live-block table first. */
static int crash_readable(uint32_t a, uint32_t n)
{
    uint64_t lo = a, hi = (uint64_t)a + n;
    if (hi > 0x100000000ull || !guest_ok(a, n)) return 0;
    static const struct { uint32_t lo, hi; } va[] = {
        { GUEST_VA_BASE,  GUEST_VA_BASE  + GUEST_VA_SIZE  },
        { GUEST_VA2_BASE, GUEST_VA2_BASE + GUEST_VA2_SIZE },
        { GUEST_VA3_BASE, GUEST_VA3_BASE + GUEST_VA3_SIZE },
        { GUEST_VA4_BASE, GUEST_VA4_BASE + GUEST_VA4_SIZE },
        { GUEST_VA5_BASE, GUEST_VA5_BASE + GUEST_VA5_SIZE },
        { GUEST_VA6_BASE, GUEST_VA6_BASE + GUEST_VA6_SIZE },
        { GUEST_VA7_BASE, GUEST_VA7_BASE + GUEST_VA7_SIZE },
    };
    for (unsigned i = 0; i < sizeof va / sizeof va[0]; i++) {
        if (lo < va[i].lo || hi > va[i].hi) continue;
        for (unsigned j = 0; j < g_va_live_n; j++) {
            uint64_t elo = g_va_live[j].addr;
            uint64_t ehi = elo + g_va_live[j].size;
            if (elo && lo >= elo && hi <= ehi) return 1;
        }
        return 0;
    }
    return 1;
}

/* A guest object whose [0] is zero is this port's dominant failure: the guest
 * either stored an HLE return value where it expected a vtable, or a
 * constructor never ran.  Eight dwords are enough to tell those apart, and the
 * crash handler runs before anything can move the object. */
static void crash_dump(const char *tag, uint32_t a, int ndw)
{
    char buf[256];
    if (!a || !crash_readable(a, (uint32_t)ndw * 4)) return;
    int n = snprintf(buf, sizeof buf, "[crash] %s %08X:", tag, a);
    ssize_t ig = write(2, buf, (size_t)n);
    (void)ig;
    for (int i = 0; i < ndw; i++) {
        n = snprintf(buf, sizeof buf, " %08X", rd32g(a + (uint32_t)i * 4));
        ig = write(2, buf, (size_t)n);
    }
    ig = write(2, "\n", 1);
    (void)ig;
}

/* Name a host address.  Every lifted function is an exported symbol
 * (`L_<guest VA>`), so one line says both "where" and "which guest function".
 * `off` is from the symbol when there is one, else from the image base, so a
 * host-side `llvm-nm` binary search can always finish the job. */
static void crash_sym(const char *tag, uintptr_t a)
{
    char buf[256];
    Dl_info di;
    const char *sym = "?";
    uintptr_t off = 0, base = 0;
    if (a && dladdr((void *)a, &di)) {
        base = (uintptr_t)di.dli_fbase;
        if (di.dli_sname && di.dli_saddr) {
            sym = di.dli_sname;
            off = a - (uintptr_t)di.dli_saddr;
        } else {
            off = a - base;
        }
    }
    int n = snprintf(buf, sizeof buf, "[crash] %s %llX %s+%llX base=%llX\n", tag,
                     (unsigned long long)a, sym, (unsigned long long)off,
                     (unsigned long long)base);
    ssize_t ig = write(2, buf, (size_t)n);
    (void)ig;
}

typedef struct {
    void **frames;
    int   count;
    int   max;
} BtState;

static _Unwind_Reason_Code bt_cb(struct _Unwind_Context *ctx, void *arg)
{
    BtState *s = (BtState *)arg;
    uintptr_t ip = (uintptr_t)_Unwind_GetIP(ctx);
    if (ip && s->count < s->max)
        s->frames[s->count++] = (void *)ip;
    return _URC_NO_REASON;
}

static void crash_handler(int sig, siginfo_t *si, void *ucv)
{
    char buf[2048];
    int n = snprintf(buf, sizeof buf,
                     "\n[crash] signal %d at %p (code %d)\n",
                     sig, si ? si->si_addr : 0, si ? si->si_code : 0);
    ssize_t ignored = write(2, buf, (size_t)n);
    (void)ignored;

    /* SIGABRT comes from libc's FORTIFY check, not from a bad guest address.
     * The native stack is the only way to see which DXVK lock was touched
     * after it had been destroyed. */
    if (sig == SIGABRT || sig == SIGSEGV || sig == SIGBUS) {
        void *frames[48];
        BtState st = { frames, 0, 48 };
        _Unwind_Backtrace(bt_cb, &st);
        for (int i = 0; i < st.count; i++) {
            n = snprintf(buf, sizeof buf, "[crash] bt %d %p\n",
                         i, frames[i]);
            ignored = write(2, buf, (size_t)n);
            crash_sym("  bt", (uintptr_t)frames[i]);
        }
    }

    /* The arm64 `pc` in the ucontext is the only address that names the
     * faulting instruction.  c->eip below is *not* it: hle_call() leaves it on
     * the last import thunk, so for a crash inside a lifted function that
     * happened after an import returned, c->eip points into our own HLE code.
     * LR is the return address of the function that was executing, which for a
     * fault inside a `static inline` helper (wr32, push32, ...) names the
     * *caller* - exactly the lifted function the guest address belongs to. */
    if (ucv) {
        const ucontext_t *uc = (const ucontext_t *)ucv;
#if defined(__aarch64__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.pc;
        uintptr_t lr = (uintptr_t)uc->uc_mcontext.regs[30];
#elif defined(__arm__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.arm_pc;
        uintptr_t lr = (uintptr_t)uc->uc_mcontext.arm_lr;
#elif defined(__x86_64__)
        uintptr_t pc = (uintptr_t)uc->uc_mcontext.gregs[REG_RIP];
        uintptr_t lr = 0;
#else
        uintptr_t pc = 0, lr = 0;
#endif
        crash_sym("host pc", pc);
        if (lr) crash_sym("host lr", lr);
#if WC3_DEBUG && WC3_DEBUG_HLE
        /* wc3_watch_dispatch() saves the CPU state at every dispatch entry,
         * including the pending VA target that dispatch_jmp() chains into.
         * Unlike the CPU struct itself these fields are not touched while the
         * lifted body runs, so they name the exact entry frame. */
        if (g_self_thread) {
            n = snprintf(buf, sizeof buf,
                         "[crash] dispatch entry target=%08X eip=%08X esp=%08X ebp=%08X\n",
                         g_self_thread->last_target, g_self_thread->last_eip,
                         g_self_thread->last_esp, g_self_thread->last_ebp);
            ignored = write(2, buf, (size_t)n);
        }
#endif
#if WC3_DEBUG
#if defined(__aarch64__)
        /* A lifted function keeps the per-thread CPU pointer in x0 while it
         * executes an inlined wr32/wrss: the helper reads its base from x0.
         * g_last_cpu is refreshed only at dispatch/import entry, so after a
         * long lifted body its fields are stale.  x0 is safe to dereference
         * exactly when it still names the same CPU struct as g_last_cpu. */
        {
            uintptr_t x0 = (uintptr_t)uc->uc_mcontext.regs[0];
            if (x0 && x0 == (uintptr_t)g_last_cpu) {
                CPU *exact = (CPU *)x0;
                n = snprintf(buf, sizeof buf,
                             "[crash] exact eip=%08X esp=%08X ebp=%08X eax=%08X "
                             "ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                             exact->eip, exact->esp, exact->ebp, exact->eax,
                             exact->ebx, exact->ecx, exact->edx, exact->esi,
                             exact->edi);
                ignored = write(2, buf, (size_t)n);
                uint32_t fp = exact->ebp;
                if (fp && crash_readable(fp, 0x20)) {
                    n = snprintf(buf, sizeof buf,
                                 "[crash] exact frame [%08X..]:", fp);
                    ignored = write(2, buf, (size_t)n);
                    for (int i = 0; i < 8; i++) {
                        n = snprintf(buf, sizeof buf, " %08X", rd32g(fp + (uint32_t)i * 4));
                        ignored = write(2, buf, (size_t)n);
                    }
                    ignored = write(2, "\n", 1);
                }
            }
        }
#endif
        /* g_last_cpu is a pointer to the live per-thread CPU and is refreshed
         * on every dispatch and import, so its general registers are the ones
         * at the fault.  arm64 x0 is *not* a reliable CPU pointer here: at an
         * arbitrary instruction inside a lifted function the compiler may
         * have reused it.  Reading the thread-local pointer avoids a second
         * fault inside the handler. */
        CPU *live = g_last_cpu;
        Dl_info di;
        if (live && dladdr((void *)pc, &di) && di.dli_sname &&
            di.dli_sname[0] == 'L') {
            n = snprintf(buf, sizeof buf,
                         "[crash] live eip=%08X esp=%08X ebp=%08X eax=%08X "
                         "ebx=%08X ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                         live->eip, live->esp, live->ebp, live->eax,
                         live->ebx, live->ecx, live->edx, live->esi, live->edi);
            ignored = write(2, buf, (size_t)n);
            if (live->ebx && crash_readable(live->ebx, 24)) {
                n = snprintf(buf, sizeof buf, "[crash] live slot %08X:", live->ebx);
                ignored = write(2, buf, (size_t)n);
                for (int i = 0; i < 6; i++) {
                    n = snprintf(buf, sizeof buf, " %08X", rd32g(live->ebx + (uint32_t)i * 4));
                    ignored = write(2, buf, (size_t)n);
                }
                ignored = write(2, "\n", 1);
            }
        }
#endif
    }

    /* The fault address alone is not actionable: a guest read at base-0x1C can
     * come from a hundred places.  The last CPU that entered an import is the
     * one that was running, and its esp/ebp identify the frame. */
    CPU *c = g_last_cpu;
    if (c) {
        n = snprintf(buf, sizeof buf,
                     "[crash] eip=%08X esp=%08X ebp=%08X eax=%08X ebx=%08X "
                     "ecx=%08X edx=%08X esi=%08X edi=%08X\n",
                     c->eip, c->esp, c->ebp, c->eax, c->ebx,
                     c->ecx, c->edx, c->esi, c->edi);
        ignored = write(2, buf, (size_t)n);

        uint32_t sp = c->esp & ~3u;
        if (crash_readable(sp, 4 * 20)) {
            n = snprintf(buf, sizeof buf, "[crash] stack:");
            ignored = write(2, buf, (size_t)n);
            for (int i = 0; i < 20; i++) {
                n = snprintf(buf, sizeof buf, " %08X", rd32g(sp + i * 4));
                ignored = write(2, buf, (size_t)n);
            }
            ignored = write(2, "\n", 1);
        }
#if WC3_DEBUG
        n = snprintf(buf, sizeof buf, "[crash] last dispatch %08X\n",
                     g_disp_len ? g_disp_ring[(g_disp_pos + 63) % 64] : 0);
        ignored = write(2, buf, (size_t)n);
#endif

        /* The guest EBP chain is the only call stack the crash has: the host
         * stack is C frames of the interpreter, not the guest's.  Every lifted
         * function keeps ebp as the guest does, so [ebp] -> caller's ebp and
         * [ebp+4] -> the return address into the caller. */
        {
            uint32_t fp = c->ebp;
            for (int i = 0; i < 12 && fp && guest_ok(fp, 8); i++) {
                uint32_t next = rd32g(fp), ra = rd32g(fp + 4);
                n = snprintf(buf, sizeof buf, "[crash] frame %d ebp=%08X ra=%08X\n",
                             i, fp, ra);
                ignored = write(2, buf, (size_t)n);
                if (next <= fp) break;
                fp = next;
            }
        }

        /* A `__security_check_cookie` failure has two very different causes and
         * the frame alone cannot tell them apart: the per-frame copy at
         * [ebp-4] can be clobbered (a bad write or a wrong ebp), or the global
         * cookie itself can be (a wild write anywhere earlier).  WC3_COOKIE
         * names the global so the report can compare the two. */
        {
            const char *cv = getenv("WC3_COOKIE");
            if (cv && *cv) {
                uint32_t ga = (uint32_t)strtoul(cv, NULL, 16);
                uint32_t gv = guest_ok(ga, 4) ? rd32g(ga) : 0;
                uint32_t fv = (c->ebp && guest_ok(c->ebp - 4, 4)) ? rd32g(c->ebp - 4) : 0;
                n = snprintf(buf, sizeof buf,
                             "[crash] cookie global[%08X]=%08X frame[ebp-4]=%08X\n",
                             ga, gv, fv);
                ignored = write(2, buf, (size_t)n);
            }
        }

#if WC3_DEBUG
        /* The last dispatches, newest last.  A stack cookie failure is
         * diagnosed by the call path, and this ring is the only record of it
         * that survives: the guest EBP chain above is already walking a frame
         * that may be the corrupt one. */
        {
            unsigned cnt = g_disp_len < 64 ? g_disp_len : 64;
            n = snprintf(buf, sizeof buf, "[crash] dispatch:");
            ignored = write(2, buf, (size_t)n);
            for (unsigned i = cnt; i > 0; i--) {
                uint32_t t = g_disp_ring[(g_disp_pos - i) & 63];
                n = snprintf(buf, sizeof buf, " %08X", t);
                ignored = write(2, buf, (size_t)n);
            }
            ignored = write(2, "\n", 1);
        }
#endif

        /* hle_call() sets c->eip to the thunk before running the handler and
         * never restores it, so an eip inside the thunk window means only that
         * an import was the last thing *entered* - it is the faulting import
         * while a handler is still running, and a stale address for a crash in
         * a lifted function that happens after one returned.  Hence "last". */
        if (c->eip >= GUEST_HLE_BASE &&
            c->eip < GUEST_HLE_BASE + (uint32_t)HLE_MAX * HLE_STRIDE) {
            unsigned i = (unsigned)((c->eip - GUEST_HLE_BASE) / HLE_STRIDE);
            if (i < g_hle_count) {
                n = snprintf(buf, sizeof buf, "[crash] last import %s!%s argc=%u\n",
                             g_hle[i].dll, g_hle[i].name[0] ? g_hle[i].name : "?",
                             g_hle[i].argc);
                ignored = write(2, buf, (size_t)n);
            }
        }

        /* The object the guest was about to call through.  `eax == ecx == this`
         * is the shape of a __thiscall that just returned `this` (AddRef), so
         * dumping both is free and usually names the culprit outright. */
        crash_dump("eax obj", c->eax, 8);
        if (c->ecx != c->eax) crash_dump("ecx obj", c->ecx, 8);
    }

    /* A fault inside one of the VirtualAlloc arenas is either the guest
     * touching a block it already released, or us handing out a range we
     * never mapped.  The tables say which. */
    if (si && guest_host_contains(si->si_addr)) {
        uint32_t a = guest_host_va(si->si_addr);
        if (a >= GUEST_VA_BASE) {
            char d[64];
            va_describe(a, d, sizeof d);
            n = snprintf(buf, sizeof buf, "[crash] arena %08X: %s\n", a, d);
            ignored = write(2, buf, (size_t)n);
        }
    }

    {
        const char *od = getenv("WC3_OBJ_DUMP");
        if (od && *od) crash_dump("WC3_OBJ_DUMP", (uint32_t)strtoul(od, NULL, 16), 16);
    }

    hle_android_report();
    fflush(NULL);
    wc3_crash_emit("signal", 139, NULL, 1);
    _exit(139);
}

void hle_install_crash_handler(void)
{
    static char altstack[65536];
    stack_t ss;
    ss.ss_sp = altstack;
    ss.ss_size = sizeof altstack;
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    /* The generated dispatcher calls abort() on an unknown guest target; the
     * report has to survive that or the run says nothing about what led to
     * it.  SIGABRT is not a memory fault, so it needs its own registration. */
    sigaction(SIGABRT, &sa, NULL);
}

/* ------------------------------------------------------------------ */
/* dispatcher diagnostics required by the generated table              */
/* ------------------------------------------------------------------ */

#if WC3_DEBUG
/* Argument trace for the handful of guest functions that decide a question the
 * HLE cannot answer from its own side.  Called from the generated dispatcher
 * for *every* dispatch, so the gate has to be a few compares.
 *
 * The archive check (docs/ANDROID.md) is decided by Storm #289.  Its result is
 * in eax, which no host hook can see - but `dispatch_jmp` to L_1501F84B is how
 * the callee reports success, and that *is* a dispatch, so a window over the
 * call tree names the branch that was taken. */
static unsigned g_watch_n;
static int g_tree_left;
/* Set while a watched callee is running: `esp` is the value at its entry, so
 * any later dispatch with a *higher* esp means the call has returned and eax
 * still holds its result (the caller only runs test/branch before the next
 * call).  This is the one way a host hook can read a guest return value. */
static int g_rw_on;
static uint32_t g_rw_esp;
static unsigned g_lf_n;
static unsigned g_open_n;
static unsigned g_err_n;
/* Only the thread that entered the watched call is interesting.  Storm runs an
 * async-I/O thread that polls GetTickCount/WaitForSingleObject in a tight loop
 * (0x1501EB20 -> 0x1501F050 -> ...); left unfiltered it consumes the whole
 * window in a few microseconds and the trace says nothing about the caller.
 * Every guest thread gets its own stack out of GUEST_THREAD_STACK_BASE and the
 * main thread keeps GUEST_STACK_BASE, so the stack address identifies which
 * one is running. */
static uint32_t g_tree_stack;

/* WC3_OBJ_WATCH=1 dumps every object that the generic `IUnknown::AddRef`
 * (0x6F06C390) hands back.  The round-3 crash was a `this` with [0] == 0 - an
 * object that exists and is reference counted but has no vtable - and the only
 * thing that can say *who* produced it is the AddRef's return address.  A zero
 * vtable is printed every time (capped), a healthy one only a few times. */
static unsigned g_obj_watch_zero;
static unsigned g_obj_watch_ok;
#endif

#if WC3_DEBUG
static void watch_dispatch(uint32_t target, uint32_t esp, uint32_t ebp)
{
    if (g_tree_left > 0 && (esp & 0xFF000000u) == g_tree_stack) {
        const char *nm = target >= 0x7F000000u && target < 0x7F100000u
                       ? hle_describe(target) : NULL;
        /* toupper is called once per character per hash pass - 300+ lines of
         * noise that says nothing.  Everything else stays. */
        if (!nm || strcmp(nm, "toupper") != 0) {
            g_tree_left--;
            if (nm)
                fprintf(stderr, "[tree] %08X %-28s ra=%08X stk=%08X %08X %08X\n",
                        target, nm, rd32g(esp), rd32g(esp + 4), rd32g(esp + 8),
                        rd32g(esp + 12));
            else
                fprintf(stderr, "[tree] %08X ra=%08X stk=%08X %08X %08X\n", target,
                        rd32g(esp), rd32g(esp + 4), rd32g(esp + 8), rd32g(esp + 12));
        }
    }
    if (g_watch_n >= 80) return;
    switch (target) {
    case 0x15022170u:      /* Storm #289: SFileOpenArchive(name, priority, flags) */
        g_watch_n++;
        g_tree_left = 700;
        g_tree_stack = esp & 0xFF000000u;
        fprintf(stderr, "[disp] #289(hArc=%08X, \"%s\", scope=%u) ra=%08X\n",
                rd32g(esp + 4), gstr(rd32g(esp + 8)), rd32g(esp + 12),
                rd32g(esp));
        break;
    case 0x6F330AB0u:      /* font table loader: ecx/edx carry the vector and buffer */
        g_watch_n++;
        g_tree_left = 900;
        g_tree_stack = esp & 0xFF000000u;
        fprintf(stderr, "[disp] fontlist(out=%08X) ra=%08X\n",
                rd32g(esp + 4), rd32g(esp));
        break;
    /* Storm #279, the "read a whole file into a malloc'd buffer" helper that
     * 0x6F330C40 uses for font\font.gid.  It returns 0 for font.gid, which is
     * the whole reason the font list is empty and the game shows "unable to
     * initialize".  Arm the tree window here so the trace shows the branch it
     * takes inside. */
    case 0x150224E0u: {    /* Storm #279: read a whole file into a buffer */
        const char *nm = gstr(rd32g(esp + 4));
        if (g_lf_n++ < 24)
            fprintf(stderr, "[disp] LoadFile(\"%s\") &buf=%08X &size=%08X ra=%08X\n",
                    nm, rd32g(esp + 8), rd32g(esp + 12), rd32g(esp));
        if (strstr(nm, "font.")) {
            g_watch_n++;
            g_tree_left = 4000;
            g_tree_stack = esp & 0xFF000000u;
            fprintf(stderr, "[disp]   ^ arming tree window\n");
        }
        break;
    }
    /* The open-by-name step inside LoadFile.  Its name argument is the only
     * thing that decides whether the MPQ hash probe can hit at all. */
    case 0x15022BA0u:
        if (g_open_n++ < 12)
            fprintf(stderr, "[disp]   open(\"%s\", scope=%u) ra=%08X\n",
                    gstr(rd32g(esp + 8)), rd32g(esp + 12), rd32g(esp));
        break;
    /* 0x6F046CF0's loop calls #289 through this thunk, and its frame is intact
     * at that moment: [ebp-0x60] is the count 0x6F330AB0 produced, [ebp-0x64]
     * the entry array.  Reading it here is the only way to see the value - it
     * is a stack local of a function that has already returned by the time the
     * dialog is up. */
    case 0x6F07C792u:
        g_watch_n++;
        fprintf(stderr, "[disp] check-loop: count=%u array=%08X vec.count=%u\n",
                rd32g(ebp - 0x60), rd32g(ebp - 0x64), rd32g(ebp - 0x68));
        break;
    /* The two tails of the MPQ open path: 0x1501F84B is "the hash probe found
     * a block", 0x1501F817 is "the path resolved to a file on disk".  Printing
     * them unconditionally answers "did the lookup succeed" for every name,
     * even when the tree window has already been used up. */
    case 0x1501F84Bu:
        g_watch_n++;
        fprintf(stderr, "[disp]   hash HIT\n");
        break;
    case 0x1501F817u:
        g_watch_n++;
        fprintf(stderr, "[disp]   disk FOUND\n");
        break;
    default:
        break;
    }
}
#endif

#if WC3_DEBUG
void wc3_trace_dispatch(uint32_t target, uint32_t esp, uint32_t ebp){
    g_disp_ring[g_disp_pos++ & 63] = target;
    if (g_disp_len < 64) g_disp_len++;

#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_self_thread) {
        g_self_thread->last_target = target;
        g_self_thread->last_esp = esp;
        g_self_thread->last_ebp = ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_last_target = target;
        g_main_last_esp = esp;
        g_main_last_ebp = ebp;
        g_main_dispatch_count++;
    }
#endif

#if WC3_DEBUG
    /* Temporary stream-start diagnostics.  The game's sound object methods are
     * 0x6F0AD5A0 (open) and 0x6F0AFEF0 (play).  Watching them together with the
     * Mss32 exports tells us which object owns which handle and whether the
     * MP3 open succeeded. */
    if (target == 0x6F0AD5A0u || target == 0x6F0AFEF0u ||
        target == 0x3510B340u || target == 0x3510AD60u ||
        target == 0x3510AE30u || target == 0x3510A9F0u ||
        target == 0x3511CDD0u)
        g_dispatch_diag = 1;
#endif

#if WC3_DEBUG
    /* Temporary sound-path trace: these are the Mss32 exports the game must
     * call to load and start a sample or stream.  Seeing which ones never
     * arrive separates "the game never asked for music" from "Miles failed to
     * decode/mix it".  Keep the count small; this runs on every dispatch. */
    {
        static unsigned mss_api_log;
        if (mss_api_log < 512) {
            uint32_t a0 = guest_ok(esp + 4, 4) ? rd32g(esp + 4) : 0;
            uint32_t a1 = guest_ok(esp + 8, 4) ? rd32g(esp + 8) : 0;
            uint32_t a2 = guest_ok(esp + 12, 4) ? rd32g(esp + 12) : 0;
            uint32_t a3 = guest_ok(esp + 16, 4) ? rd32g(esp + 16) : 0;
            uint32_t a4 = guest_ok(esp + 20, 4) ? rd32g(esp + 20) : 0;
            int hit = 1;
#define MSS_WATCH_RET(name_) do { \
                g_mss_ret_watch = guest_ok(esp, 4) ? rd32g(esp) : 0; \
                g_mss_ret_name = (name_); \
                g_dispatch_diag = 1; \
            } while (0)
            switch (target) {
            case 0x35102A80u:
                fprintf(stderr, "[mss-api] set_preference(%u, %d)\n",
                        a0, (int32_t)a1); break;
            case 0x351041D0u:
                fprintf(stderr, "[mss-api] allocate_sample_handle(dig=%08X)\n", a0); break;
            case 0x351043E0u:
                fprintf(stderr, "[mss-api] release_sample_handle(%08X)\n", a0); break;
            case 0x351044B0u:
                fprintf(stderr, "[mss-api] init_sample(%08X)\n", a0); break;
            case 0x35104580u:
                fprintf(stderr, "[mss-api] set_sample_file(%08X image=%08X block=%u)\n",
                        a0, a1, a2); MSS_WATCH_RET("set_sample_file"); break;
            case 0x35104690u:
                fprintf(stderr, "[mss-api] set_named_sample_file(%08X \"%s\" image=%08X size=%u block=%u)\n",
                        a0, gstr(a1), a2, a3, a4); MSS_WATCH_RET("set_named_sample_file"); break;
            case 0x35104E80u:
                fprintf(stderr, "[mss-api] start_sample(%08X)\n", a0);
                MSS_WATCH_RET("start_sample"); break;
            case 0x351050F0u:
                fprintf(stderr, "[mss-api] end_sample(%08X)\n", a0); break;
            case 0x3510A9F0u: {
                uint32_t cb0 = rd32g(0x3514E504u), cb1 = rd32g(0x3514E508u);
                uint32_t cb2 = rd32g(0x3514E50Cu), cb3 = rd32g(0x3514E510u);
                fprintf(stderr, "[mss-api] open_stream(dig=%08X \"%s\" mem=%u) "
                                "ra=%08X callbacks=%08X/%08X/%08X/%08X\n",
                        a0, gstr(a1), a2,
                        guest_ok(esp, 4) ? rd32g(esp) : 0, cb0, cb1, cb2, cb3);
                MSS_WATCH_RET("open_stream");
                break;
            }
            case 0x3511B670u:
                fprintf(stderr, "[mss-api] set_file_callbacks(%08X,%08X,%08X,%08X)\n",
                        a0, a1, a2, a3); break;
            case 0x3511B5A0u:
                fprintf(stderr, "[mss-api] set_file_async_callbacks(%08X,%08X,%08X,%08X,%08X)\n",
                        a0, a1, a2, a3, a4); break;
            case 0x3510AB00u:
                fprintf(stderr, "[mss-api] close_stream(%08X)\n", a0); break;
            case 0x3510AC90u:
                fprintf(stderr, "[mss-api] start_stream(%08X) ra=%08X\n", a0,
                        guest_ok(esp, 4) ? rd32g(esp) : 0);
                MSS_WATCH_RET("start_stream"); break;
            case 0x3510AD60u:
                fprintf(stderr, "[mss-api] pause_stream(%08X onoff=%d)\n",
                        a0, (int32_t)a1);
                g_dispatch_diag = 1; break;
            case 0x3510B340u:
                fprintf(stderr, "[mss-api] set_stream_loop_count(%08X loop=%d)\n",
                        a0, (int32_t)a1);
                g_dispatch_diag = 1; break;
            case 0x3510AE30u:
                fprintf(stderr, "[mss-api] set_stream_volume(%08X vol=%d) ra=%08X\n",
                        a0, (int32_t)a1,
                        guest_ok(esp, 4) ? rd32g(esp) : 0);
                g_dispatch_diag = 1; break;
            case 0x3510D020u:
                fprintf(stderr, "[mss-api] primary_digital_driver(flags=%08X)\n", a0); break;
            case 0x35102C30u:
                fprintf(stderr, "[mss-api] set_error(\"%s\")\n", gstr(a0)); break;
            case 0x3511CDD0u:
                fprintf(stderr, "[mss-api] stream_init\n"); break;
            case 0x351047B0u:
                fprintf(stderr, "[mss-api] set_sample_processor(sample=%08X index=%u provider=%08X)\n",
                        a0, a1, a2); break;
            case 0x35125C40u:
                fprintf(stderr, "[mss-api] RIB_register_interface(%08X)\n", a0); break;
            case 0x35126360u:
                fprintf(stderr, "[mss-api] RIB_unregister_interface(%08X)\n", a0); break;
            case 0x6F080E80u:
                fprintf(stderr, "[mss-file] open(\"%s\")\n", gstr(a0)); break;
            case 0x6F07E940u:
                fprintf(stderr, "[mss-file] close(handle=%08X)\n", a0); break;
            case 0x6F081580u:
                fprintf(stderr, "[mss-file] seek(handle=%08X off=%d whence=%u)\n",
                        a0, (int32_t)a1, a2); break;
            case 0x6F0810C0u:
                fprintf(stderr, "[mss-file] read(handle=%08X buf=%08X len=%u)\n",
                        a0, a1, a2); break;
            default:
                hit = 0;
                break;
            }
            if (hit) mss_api_log++;
        }
    }

    if (g_trace_mssfast_open &&
        target >= GUEST_IMAGE_MSSFAST &&
        target < GUEST_IMAGE_MSSFAST + 0x00020000u)
        fprintf(stderr, "[mss] mssfast dispatch %08X esp=%08X\n",
                target, esp);
#endif

#if WC3_DEBUG
    {
        static unsigned asi_log;
        if (target == 0x3510A9F0u) asi_log = 0;
        if (target >= GUEST_IMAGE_MP3DEC &&
            target < GUEST_IMAGE_MP3DEC + 0x0002A000u &&
            asi_log < 600) {
            uint32_t a0 = guest_ok(esp + 4, 4) ? rd32g(esp + 4) : 0;
            uint32_t a1 = guest_ok(esp + 8, 4) ? rd32g(esp + 8) : 0;
            uint32_t a2 = guest_ok(esp + 12, 4) ? rd32g(esp + 12) : 0;
            uint32_t a3 = guest_ok(esp + 16, 4) ? rd32g(esp + 16) : 0;
            fprintf(stderr, "[asi] %08X a0=%08X a1=%08X a2=%08X a3=%08X\n",
                    target, a0, a1, a2, a3);
            asi_log++;
        }
    }
#endif

#if WC3_DEBUG
    if (target >= GUEST_IMAGE_STORM) watch_dispatch(target, esp, ebp);
#endif
}
#endif

#if WC3_DEBUG
void wc3_host_stack_guard(uint32_t target, uint32_t esp)
{
    (void)target; (void)esp;
}
#endif

#if WC3_DEBUG
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* Battle.net login flow probes.  The generated dispatcher calls this hook
 * before every lifted block, so the guest EAX at a target is still the return
 * value of the preceding call.  That is the only host-visible way to read
 * SFileOpenArchive/SFileAuthenticateArchive results: Storm and Game.dll are
 * lifted guest code, not HLE.
 *
 * Keep the switch to exact addresses and exact block entries.  A match prints
 * one line; the caps stop a failed login from filling the log every frame. */
static unsigned g_bnet_probe_n;
static unsigned g_bnet_prepatch_n;
static uint32_t g_bnet_last_conn;
static uint32_t g_bnet_last_state = 0xFFFFFFFFu;

/* Warden module-cache probes.  The login crash reads a module pointer from
 * `connection + 0x10 + 0x20` (the two-slot cache) and dereferences it.  Print
 * the connection, the index and both slot pointers at the three points where
 * that cache is entered, so a garbage index and a garbage slot value can be
 * told apart without guessing from the fault address. */
static unsigned g_warden_probe_n;

static void warden_dispatch_probe(CPU *c, uint32_t target)
{
    if (g_warden_probe_n >= 200u) return;

    switch (target) {
    case 0x6F9AEA60u:
        fprintf(stderr,
                "[warden] enqueue this=%08X a1=%08X a2=%08X a3=%08X\n",
                c->ecx,
                crash_readable(c->esp + 4u, 4) ? rd32g(c->esp + 4u) : 0,
                crash_readable(c->esp + 8u, 4) ? rd32g(c->esp + 8u) : 0,
                crash_readable(c->esp + 12u, 4) ? rd32g(c->esp + 12u) : 0);
        g_warden_probe_n++;
        break;
    case 0x6F8E3FA0u: {
        uint32_t conn = c->ecx;
        uint32_t idx = crash_readable(conn + 0x30u, 4) ? rd32g(conn + 0x30u)
                                                 : 0xFFFFFFFFu;
        fprintf(stderr, "[warden] send conn=%08X idx=%08X s0=%08X s1=%08X\n",
                conn, idx,
                crash_readable(conn + 0x18u, 4) ? rd32g(conn + 0x18u) : 0,
                crash_readable(conn + 0x24u, 4) ? rd32g(conn + 0x24u) : 0);
        g_warden_probe_n++;
        break;
    }
    case 0x6F9AEAFEu: {
        uint32_t thisp = crash_readable(c->ebp - 0x114u, 4)
                       ? rd32g(c->ebp - 0x114u) : 0;
        uint32_t idx = (thisp && crash_readable(thisp + 0x20u, 4))
                     ? rd32g(thisp + 0x20u) : 0xFFFFFFFFu;
        fprintf(stderr,
                "[warden] build this=%08X idx=%08X s0=%08X s1=%08X ebp=%08X\n",
                thisp, idx,
                (thisp && crash_readable(thisp + 0x8u, 4))
                    ? rd32g(thisp + 0x8u) : 0,
                (thisp && crash_readable(thisp + 0x14u, 4))
                    ? rd32g(thisp + 0x14u) : 0,
                c->ebp);
        g_warden_probe_n++;
        break;
    }
    case 0x6F9AEFD0u: {
        uint32_t thisp = crash_readable(c->ebp - 0x114u, 4)
                       ? rd32g(c->ebp - 0x114u) : 0;
        uint32_t idx = (thisp && crash_readable(thisp + 0x20u, 4))
                     ? rd32g(thisp + 0x20u) : 0xFFFFFFFFu;
        fprintf(stderr,
                "[warden] lookup this=%08X idx=%08X ebx=%08X "
                "s0=%08X s1=%08X\n",
                thisp, idx, c->ebx,
                (thisp && crash_readable(thisp + 0x8u, 4))
                    ? rd32g(thisp + 0x8u) : 0,
                (thisp && crash_readable(thisp + 0x14u, 4))
                    ? rd32g(thisp + 0x14u) : 0);
        g_warden_probe_n++;
        break;
    }
    default:
        break;
    }
}

static uint32_t bnet_login_conn(CPU *c)
{
    if (!guest_ok(c->edi + 0x5F8u, 4)) return 0;
    return rd32g(c->edi + 0x5F8u);
}

static uint32_t bnet_login_state(uint32_t conn)
{
    if (!conn || !guest_ok(conn + 0x16Cu, 4)) return 0xFFFFFFFFu;
    return rd32g(conn + 0x16Cu);
}

static void battle_net_dispatch_probe(CPU *c, uint32_t target)
{
    warden_dispatch_probe(c, target);
    if (g_bnet_probe_n >= 400u) return;

    switch (target) {
    case 0x6F0942D0u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F094308u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check body path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094364u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check archive-open path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094780u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F094807u: {
        uint32_t status = guest_ok(c->ebp - 0x12Cu, 4)
                        ? rd32g(c->ebp - 0x12Cu) : 0xFFFFFFFFu;
        uint32_t archive = guest_ok(c->ebp - 0x10Cu, 4)
                        ? rd32g(c->ebp - 0x10Cu) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] checkrev auth status=%08X archive=%08X "
                    "path=\"%s\"\n", status, archive, gstr(c->ebx));
        break;
    }
    case 0x6F09483Bu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev extract path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F0948ECu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] checkrev cleanup result=%u\n", c->esi);
        break;
    case 0x6F094930u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork entry path=\"%s\"\n",
                    gstr(c->ecx));
        break;
    case 0x6F09497Fu: {
        uint32_t status = guest_ok(c->ebp - 0x114u, 4)
                        ? rd32g(c->ebp - 0x114u) : 0xFFFFFFFFu;
        uint32_t archive = guest_ok(c->ebp - 0x10Cu, 4)
                        ? rd32g(c->ebp - 0x10Cu) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] extrawork auth status=%08X archive=%08X "
                    "path=\"%s\"\n", status, archive, gstr(c->ebx));
        break;
    }
    case 0x6F0949B3u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork extract path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F094A50u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] extrawork cleanup result=%u\n", c->esi);
        break;
    case 0x6F07C6A2u: {
        uint32_t ra = rd32g(c->esp);
        if (ra != 0x6F094375u && ra != 0x6F0947EDu &&
            ra != 0x6F094967u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileOpenArchive path=\"%s\" ra=%08X\n",
                    gstr(rd32g(c->esp + 4u)), ra);
        break;
    }
    case 0x6F8B5DAEu: {
        uint32_t ra = rd32g(c->esp);
        if (ra != 0x6F09438Fu && ra != 0x6F094822u &&
            ra != 0x6F09499Au) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileAuthenticateArchive archive=%08X "
                    "status_out=%08X ra=%08X\n",
                    rd32g(c->esp + 4u), rd32g(c->esp + 8u), ra);
        break;
    }
    case 0x6F07C6BAu: {
        uint32_t ra = rd32g(c->esp);
        if ((ra & 0xFFFFF000u) != 0x6F094000u) break;
        if (g_bnet_prepatch_n++ >= 24u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] call SFileOpenFileEx archive=%08X name=\"%s\" "
                    "ra=%08X\n",
                    rd32g(c->esp + 4u), gstr(rd32g(c->esp + 8u)), ra);
        break;
    }
    case 0x6F07C684u:
        if ((rd32g(c->esp) & 0xFFFFF000u) != 0x6F094000u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] call SFileCloseArchive archive=%08X ra=%08X\n",
                    rd32g(c->esp + 4u), rd32g(c->esp));
        break;
    case 0x6F094739u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check AUTH-REJECT status=%08X path=\"%s\"\n",
                    c->eax, gstr(c->ebx));
        break;
    case 0x6F094744u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check ARCHIVE-OPEN-FAILED eax=%08X path=\"%s\"\n",
                    c->eax, gstr(c->ebx));
        break;
    case 0x6F094641u: {
        if (g_bnet_prepatch_n++ >= 12u) break;
        uint32_t archive = guest_ok(c->ebp - 0x710u, 4)
                         ? rd32g(c->ebp - 0x710u) : 0;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check NO-PREPATCH archive=%08X path=\"%s\"\n",
                    archive, gstr(c->ebx));
        break;
    }
    case 0x6F09475Au:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check BNUPDATE-FAILED path=\"%s\"\n",
                    gstr(c->ebx));
        break;
    case 0x6F2EBAB0u: {
        uint32_t conn = c->ecx;
        uint32_t state = bnet_login_state(conn);
        if (conn != g_bnet_last_conn || state != g_bnet_last_state) {
            g_bnet_last_conn = conn;
            g_bnet_last_state = state;
            if (++g_bnet_probe_n <= 400u)
                fprintf(stderr, "[bnet] state tick conn=%08X state=%u\n",
                        conn, state);
        }
        break;
    }
    case 0x6F2EBB4Au: {
        uint32_t conn = bnet_login_conn(c);
        uint32_t cached = guest_ok(0x6FCD52F0u, 4)
                        ? rd32g(GVA(0x6FCD52F0u)) : 0xFFFFFFFFu;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] state 2 patch-check conn=%08X state=%u cached=%08X\n",
                    conn, bnet_login_state(conn), cached);
        break;
    }
    case 0x6F8BE5A0u:
        if (rd32g(c->esp) != 0x6F2EBBC2u) break;
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check query path=\"%s\" key=%08X\n",
                    gstr(c->edx), c->ecx);
        break;
    case 0x6F2EBB6Fu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check dispatch eax=%08X (cached result/flag)\n",
                    c->eax);
        break;
    case 0x6F2EBBF3u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] patch-check mapped result 0x26 (success)\n");
        break;
    case 0x6F2EBBE7u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check mapped result 0x27 "
                    "(ERROR_ID_UPGRADEFAILED)\n");
        break;
    case 0x6F2EBBFDu:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] patch-check mapped result 5 "
                    "(ERROR_ID_NOTINITIALIZED)\n");
        break;
    case 0x6F2EBC14u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] state 1 cleanup\n");
        break;
    case 0x6F2EBC26u: {
        uint32_t conn = bnet_login_conn(c);
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr,
                    "[bnet] cleanup conn=%08X state=%u eax=%08X ebx=%08X\n",
                    conn, bnet_login_state(conn), c->eax, c->ebx);
        break;
    }
    case 0x6F2EBC97u:
        if (++g_bnet_probe_n <= 400u)
            fprintf(stderr, "[bnet] return success eax=%08X\n", c->eax);
        break;
    default:
        break;
    }
}
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
void wc3_battle_net_dispatch(CPU *c, uint32_t target)
{
    battle_net_dispatch_probe(c, target);
}
#endif

void wc3_dispatch_watch(CPU *c, uint32_t target)
{
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    battle_net_dispatch_probe(c, target);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_self_thread) {
        g_self_thread->last_target = target;
        g_self_thread->last_eip = c->eip;
        g_self_thread->last_esp = c->esp;
        g_self_thread->last_ebp = c->ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_last_target = target;
        g_main_last_eip = c->eip;
        g_main_last_esp = c->esp;
        g_main_last_ebp = c->ebp;
        g_main_dispatch_count++;
    }
#endif
#if WC3_DEBUG
    if (g_mss_ret_watch && target == g_mss_ret_watch) {
        fprintf(stderr, "[mss-api] %s returned eax=%08X\n",
                g_mss_ret_name ? g_mss_ret_name : "?", c->eax);
        g_mss_ret_watch = 0;
        g_mss_ret_name = NULL;
    }

#if WC3_DEBUG
    if (target == 0x6F0AD5A0u || target == 0x6F0AFEF0u) {
        uint32_t obj = c->ecx;
        uint32_t pathp = guest_ok(obj + 0x34, 4) ? rd32g(obj + 0x34) : 0;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] %s obj=%08X handle=%08X path=\"%s\"\n",
                target == 0x6F0AD5A0u ? "open" : "play", obj, h,
                pathp ? gstr(pathp) : "?");
    }
    if (target == 0x3510A9F0u) {
        uint32_t obj = c->esi;
        uint32_t pathp = guest_ok(obj + 0x34, 4) ? rd32g(obj + 0x34) : 0;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] open_stream-entry obj=%08X oldhandle=%08X path=\"%s\"\n",
                obj, h, pathp ? gstr(pathp) : "?");
    }
    if (target == 0x3510B340u || target == 0x3510AD60u) {
        uint32_t obj = c->esi;
        uint32_t h = guest_ok(obj + 0x164, 4) ? rd32g(obj + 0x164) : 0;
        fprintf(stderr, "[mss-obj] %s-entry obj=%08X handle=%08X eax=%08X\n",
                target == 0x3510B340u ? "loop" : "pause", obj, h, c->eax);
        if (target == 0x3510B340u) {
            uint32_t list = guest_ok(0x3515483Cu, 4) ? rd32g(0x3515483Cu) : 0;
            unsigned n;
            for (n = 0; n < 8 && list; n++) {
                uint32_t next = guest_ok(list + 0x104u, 4) ? rd32g(list + 0x104u) : 0;
                uint32_t state = guest_ok(list + 0x108u, 4) ? rd32g(list + 0x108u) : 0;
                uint32_t vol = guest_ok(list + 0x64u, 4) ? rd32g(list + 0x64u) : 0;
                uint32_t inner = guest_ok(list + 0xCu, 4) ? rd32g(list + 0xCu) : 0;
                fprintf(stderr, "[mss-list] node=%08X inner=%08X state=%u vol=%d next=%08X\n",
                        list, inner, state, (int32_t)vol, next);
                list = next;
            }
        }
    }
    if (target == 0x6F0AC120u) {
        uint32_t obj = c->esi;
        int32_t in = (int32_t)c->ecx;
        uint32_t flag = guest_ok(0x6FD463FCu, 4) ? rd32g(GVA(0x6FD463FCu)) : 0xFFFFFFFFu;
        uint32_t idx = (uint32_t)in > 127u ? 127u : (uint32_t)in;
        uint32_t tbl = guest_ok(0x6FD461E8u + idx * 4u, 4)
            ? rd32g(GVA(0x6FD461E8u) + idx * 4u) : 0;
        int32_t f15c = guest_ok(obj + 0x15Cu, 4) ? (int32_t)rd32g(obj + 0x15Cu) : 0;
        int32_t f178 = guest_ok(obj + 0x178u, 4) ? (int32_t)rd32g(obj + 0x178u) : 0;
        int32_t f174 = guest_ok(obj + 0x174u, 4) ? (int32_t)rd32g(obj + 0x174u) : 0;
        uint32_t h164 = guest_ok(obj + 0x164u, 4) ? rd32g(obj + 0x164u) : 0;
        uint32_t h168 = guest_ok(obj + 0x168u, 4) ? rd32g(obj + 0x168u) : 0;
        uint32_t maxb = guest_ok(obj + 0x1BCu, 4) ? rd32g(obj + 0x1BCu) : 0;
        float maxd, spos[3], lpos[3];
        memcpy(&maxd, &maxb, 4);
        for (unsigned i = 0; i < 3; i++) {
            uint32_t s = guest_ok(obj + 0x1C4u + i * 4u, 4)
                ? rd32g(obj + 0x1C4u + i * 4u) : 0;
            uint32_t l = guest_ok(0x6FD3D310u + i * 4u, 4)
                ? rd32g(GVA(0x6FD3D310u) + i * 4u) : 0;
            memcpy(&spos[i], &s, 4);
            memcpy(&lpos[i], &l, 4);
        }
        fprintf(stderr, "[mss-3d] in=%d flag=%u idx=%u tbl=%d esi=%08X f15C=%d f178=%d f174=%d h164=%08X h168=%08X max=%g spos=(%g,%g,%g) lpos=(%g,%g,%g)\n",
                in, flag, idx, (int32_t)tbl, obj, f15c, f178, f174, h164, h168,
                maxd, spos[0], spos[1], spos[2], lpos[0], lpos[1], lpos[2]);
        static int table_dumped;
        if (!table_dumped) {
            static const unsigned picks[] = {0,1,2,4,8,16,24,32,48,64,80,96,112,120,126,127};
            table_dumped = 1;
            fprintf(stderr, "[mss-3d] table");
            for (unsigned k = 0; k < sizeof picks / sizeof picks[0]; k++) {
                uint32_t a = 0x6FD461E8u + picks[k] * 4u;
                fprintf(stderr, " %u=%d", picks[k],
                        guest_ok(a, 4) ? (int32_t)rd32g(GVA(a)) : 0);
            }
            fprintf(stderr, "\n");
        }
    }
    if (target == 0x3510AE30u) {
        uint32_t flag = guest_ok(0x6FD463FCu, 4) ? rd32g(GVA(0x6FD463FCu)) : 0xFFFFFFFFu;
        int32_t vol = (int32_t)(guest_ok(c->esp + 8, 4) ? rd32g(c->esp + 8) : 0);
        int32_t idx = vol < 0 ? 0 : (vol > 127 ? 127 : vol);
        uint32_t curve = guest_ok(0x6FD461E8u + (uint32_t)idx * 4, 4)
            ? rd32g(GVA(0x6FD461E8u) + (uint32_t)idx * 4) : 0;
        fprintf(stderr, "[mss-vol] raw=%d bypass=%u idx=%d curve=%d delta=%08X\n",
                vol, flag, idx, (int32_t)curve, g_image_delta);
    }
    if (target == 0x6F0AD5CDu) {
        uint32_t h = guest_ok(c->esi + 0x164u, 4) ? rd32g(c->esi + 0x164u) : 0;
        fprintf(stderr, "[mss-game] open_stream ret eax=%08X obj=%08X handle=%08X\n",
                c->eax, c->esi, h);
    }
    if (target == 0x6F0AFEF8u) {
        fprintf(stderr, "[mss-game] play open ret eax=%08X obj=%08X handle=%08X\n",
                c->eax, c->esi,
                guest_ok(c->esi + 0x164u, 4) ? rd32g(c->esi + 0x164u) : 0);
    }
    if (target == 0x6F0AFEFCu)
        fprintf(stderr, "[mss-game] play early-return 5 obj=%08X\n", c->esi);
    if (target == 0x6F0AFF03u)
        fprintf(stderr, "[mss-game] play continue obj=%08X\n", c->esi);
    if (target == 0x3511D154u) {
        uint32_t fsz = guest_ok(c->esi + 0xB4u, 4) ? rd32g(c->esi + 0xB4u) : 0;
        uint32_t pay = guest_ok(c->esi + 0x94u, 4) ? rd32g(c->esi + 0x94u) : 0;
        fprintf(stderr, "[mss-str] provider read path file_size=%u payload=%u\n", fsz, pay);
    }
    if (target == 0x3511D08Du)
        fprintf(stderr, "[mss-str] id3 fallback path\n");
    if (target == 0x3511D194u)
        fprintf(stderr, "[mss-str] set_sample_address ret eax=%08X\n", c->eax);
    if (target == 0x3511D1A0u) {
        uint32_t smp = guest_ok(c->esi + 0x0Cu, 4) ? rd32g(c->esi + 0x0Cu) : 0;
        uint32_t st = guest_ok(smp + 0x1A8u, 4) ? rd32g(smp + 0x1A8u) : 0;
        fprintf(stderr, "[mss-str] set_sample_processor ret eax=%08X sample=%08X state=%08X\n",
                c->eax, smp, st);
    }
    if (target == 0x3511D1BEu)
        fprintf(stderr, "[mss-str] query +0x40 ret eax=%08X\n", c->eax);
    if (target == 0x3511D2ADu)
        fprintf(stderr, "[mss-str] processor-empty fallback marker=%u\n",
                (unsigned)(guest_ok(c->ebp - 0x10u, 4) ? rd32g(c->ebp - 0x10u) : 0));
    if (target == 0x3511D2B8u)
        fprintf(stderr, "[mss-str] stream_init FAIL\n");
#endif

    /* 0x6F046CF0 re-enters the #289 thunk once per archive, and between two
     * entries it only runs `test eax,eax` and a compare - neither touches eax.
     * So at the second entry, eax still holds the previous #289 result.  This
     * is the only place the value is reachable: the lifted callee returns into
     * the caller's C frame, not through anything the dispatcher sees.
     *
     * WC3_TREE=1 arms this; without it g_dispatch_diag stays 0 and the
     * dispatcher never calls here. */
    if (target == 0x6F07C792u)
        fprintf(stderr, "[disp] check-loop entry: previous #289 eax=%08X\n", c->eax);

    /* WC3_FN entry probes.  Placed first so a probe fires even for a target
     * that the tree window or the object watch would otherwise swallow. */
    for (unsigned i = 0; i < g_fn_probe_n; i++) {
        if (target != g_fn_probe[i]) continue;
        if (g_fn_hits[i]++ < 48) {
            uint32_t sp = c->esp;
            int ok = guest_ok(sp, 16);
            fprintf(stderr, "[fn] %08X eax=%08X ecx=%08X edx=%08X esp=%08X "
                            "stk=%08X %08X %08X %08X\n",
                    target, c->eax, c->ecx, c->edx, sp,
                    ok ? rd32g(sp) : 0, ok ? rd32g(sp + 4) : 0,
                    ok ? rd32g(sp + 8) : 0, ok ? rd32g(sp + 12) : 0);
        }
        break;
    }

    if (g_tex_trace) {
        /* The decoder returns into L_6F8E9660 at 6F8E96A5, which then calls
         * 0x6F092F70 at 6F8E96A7 with nothing in between: at *that* dispatch
         * eax is still the decoder's result, and it is also what getMip will
         * hand back.  Waiting for the exact target matters - 6F8E8C10 is a
         * lifted function that dispatches internally, so "the next dispatch"
         * would be one of its own callees, not the return site. */
        if (g_tex_mip && target == 0x6F092F70u) {
            uint32_t buf = c->eax;
            unsigned mw = g_tex_mip_w >> (g_tex_mip_idx & 31u);
            unsigned mh = g_tex_mip_h >> (g_tex_mip_idx & 31u);
            if (!mw) mw = 1;
            if (!mh) mh = 1;
            uint32_t bytes = mw * mh * 4u;
            if (g_tex_alpha_reports < 64 && g_tex_mip_w >= 64 && g_tex_mip_h >= 64 &&
                buf && guest_ok(buf, bytes)) {
                unsigned a0 = 0, a255 = 0, nz = 0, amin = 255, amax = 0;
                unsigned long long sum = 0;
                unsigned n = mw * mh;
                for (unsigned i = 0; i < n; i++) {
                    unsigned a = rd8g(buf + i * 4u + 3u);
                    if (a == 0) a0++;
                    if (a == 255) a255++;
                    if (a) nz++;
                    if (a < amin) amin = a;
                    if (a > amax) amax = a;
                    sum += a;
                }
                fprintf(stderr,
                        "[texa] this=%08X mip=%u %ux%u comp=%u buf=%08X "
                        "a0=%u a255=%u nz=%u amin=%u amax=%u mean=%u px0=%08X\n",
                        g_tex_mip_this, g_tex_mip_idx, mw, mh, g_tex_mip_comp,
                        buf, a0, a255, nz, amin, amax,
                        (unsigned)(sum / (n ? n : 1)), rd32g(buf));
                g_tex_alpha_reports++;
            }
            fprintf(stderr, "[tex]       decode -> eax=%08X (getMip returns this)\n",
                    c->eax);
            g_tex_mip = 0;
        }
        /* The resolver's arguments are all strings or structs we can name. */
        if (target == 0x6F70DD90u) {
            fprintf(stderr, "[tex] resolve \"%s\"\n", gstr(c->ecx));
        } else if (target == 0x6F70D9B0u) {
            fprintf(stderr, "[tex]   try \"%s\" out=%08X/%08X\n", gstr(c->ecx),
                    rd32g(c->esp + 4), rd32g(c->esp + 8));
        } else if (target == 0x6F0B3CB0u) {
            fprintf(stderr, "[tex]   open \"%s\"\n", gstr(rd32g(c->esp + 4)));
        } else if (target == 0x6F0B3B80u) {
            fprintf(stderr, "[tex]     tga-open -> eax=%08X\n", c->eax);
        } else if (target == 0x6F8E9790u) {
            fprintf(stderr, "[tex]   blp-open \"%s\"\n", gstr(rd32g(c->esp + 4)));
        } else if (target == 0x6F8E9660u) {
            /* getMip(this=ecx, arg1=[esp+4], mip=[esp+8], &a, &b).  It fails
             * for exactly two reasons - `[this+0x20] == 0 && mip != 0`, or
             * `mip >= [this+0x4b8]` - and otherwise returns whatever the
             * decoder returned.  Printing the object fields separates the
             * three: a mip count of 0 means the header copy or the mip-count
             * helper is wrong, a mip count of 4 with a zero decoder result
             * means the pixel path is. */
            uint32_t th = c->ecx, ok = guest_ok(th, 0x4C0) ? 1u : 0u;
            fprintf(stderr, "[tex]     getMip this=%08X arg1=%u mip=%u "
                            "psub=%u mips=%u base=%08X w=%u h=%u comp=%u\n",
                    th, rd32g(c->esp + 4), rd32g(c->esp + 8),
                    ok ? rd32g(th + 0x20) : 0xDEADu, ok ? rd32g(th + 0x4B8) : 0xDEADu,
                    ok ? rd32g(th + 0x4A4) : 0xDEADu, ok ? rd32g(th + 0x14) : 0xDEADu,
                    ok ? rd32g(th + 0x18) : 0xDEADu, ok ? rd32g(th + 0xC) : 0xDEADu);
            g_tex_mip_this = th;
            g_tex_mip_w = ok ? rd32g(th + 0x14) : 0;
            g_tex_mip_h = ok ? rd32g(th + 0x18) : 0;
            g_tex_mip_comp = ok ? rd32g(th + 0xC) : 0;
            g_tex_mip_idx = rd32g(c->esp + 8);
            g_tex_mip = 1;
        } else if (target == 0x6F8E8C10u) {
            if (g_tex_mip) {
                /* Six arguments, pushed at 6F8E968C..6F8E969B:
                 *   a6 [ebp+0x14]          a5 [this+0x4A4] + [this+mip*4+0x24]
                 *   a4 [ecx+mip*4+0x64]    a3 [ebp+0x10]
                 *   a2 edx (the mip)       a1 2 (a format selector, cmp'd with 2)
                 * so with the return address at esp, a1 is esp+4 and the fields
                 * are one slot *later* than a naive reading suggests.  The old
                 * labels were shifted by one, which made an 8x8 mip print
                 * "size=813690660" - that value is a3, and the real size is a4.
                 * Verified against the file: TeamColor00.blp mip 0 is 47 bytes
                 * at offset 0x49C, and this prints size=47 with
                 * src = 11285DF8 + 0x49C.  a3's meaning is not established, so
                 * it is printed under its slot number rather than a guess. */
                fprintf(stderr, "[tex]       decode mip=%u size=%u src=%08X a3=%08X\n",
                        rd32g(c->esp + 8), rd32g(c->esp + 16),
                        rd32g(c->esp + 20), rd32g(c->esp + 12));
                g_tex_mip = 2;
            }
        } else if (target == 0x6F133E40u) {
            /* CArray::SetSize(this=ecx, n=[esp+4]): capacity, count, data.
             * A zero size here returns without allocating, which is exactly
             * how the out-struct ends up with a NULL pixel pointer. */
            uint32_t n = guest_ok(c->esp, 8) ? rd32g(c->esp + 4) : 0;
            uint32_t cap = guest_ok(c->ecx, 12) ? rd32g(c->ecx) : 0;
            uint32_t cnt = guest_ok(c->ecx, 12) ? rd32g(c->ecx + 4) : 0;
            uint32_t dat = guest_ok(c->ecx, 12) ? rd32g(c->ecx + 8) : 0;
            fprintf(stderr, "[tex]     set-size this=%08X n=%u cap=%u cnt=%u data=%08X\n",
                    c->ecx, n, cap, cnt, dat);
        }
    }
    if (g_obj_watch && target == 0x6F06C390u) {
        uint32_t obj = c->ecx;
        uint32_t v0 = (obj && guest_ok(obj, 4)) ? rd32g(obj) : 0;
        if (!v0) {
            if (g_obj_watch_zero++ < 24)
                fprintf(stderr, "[obj] AddRef this=%08X vtbl=00000000 ra=%08X "
                                "stk=%08X %08X %08X\n",
                        obj, rd32g(c->esp), rd32g(c->esp + 4),
                        rd32g(c->esp + 8), rd32g(c->esp + 12));
        } else if (g_obj_watch_ok++ < 6) {
            fprintf(stderr, "[obj] AddRef this=%08X vtbl=%08X [4]=%08X ra=%08X\n",
                    obj, v0, guest_ok(obj, 8) ? rd32g(obj + 4) : 0, rd32g(c->esp));
        }
    }
    if (g_rw_on && target != 0x15022BA0u && c->esp > g_rw_esp) {
        g_rw_on = 0;
        fprintf(stderr, "[disp]   open -> eax=%08X (next call %08X)\n",
                c->eax, target);
    }
    /* 0x15020790 is the MPQ hash probe: ecx = SFile, edx = the name it will
     * hash, and it returns the block index or -1.  Its inputs are the whole
     * question - a name that has been prefixed with the archive's own path, or
     * an SFile whose hash table was never loaded, both produce a silent miss. */
    if (target == 0x15022BA0u) {
        g_rw_on = 1;
        g_rw_esp = c->esp;
    }
    /* 0x1502B6D0 is SErrSetLastError(err, file, line): the only place Storm
     * says *why* an open failed.  arg1 is the Win32 error, arg2 the source
     * file it was raised from, arg3 the line.  Without this the failure is
     * invisible - SFileOpenFileEx just returns 0. */
    else if (target == 0x1502B6D0u) {
        if (g_err_n++ < 40)
            fprintf(stderr, "[disp] Storm error %u at %s:%u (ra=%08X)\n",
                    rd32g(c->esp + 4), gstr(rd32g(c->esp + 8)),
                    rd32g(c->esp + 12), rd32g(c->esp));
    }
    else if (target == 0x15020790u) {
        static unsigned probes;
        uint32_t ht = guest_ok(c->ecx, 0x148) ? rd32g(c->ecx + 0x138) : 0;
        if (probes++ < 40)
            fprintf(stderr, "[disp] hash-probe arc=%08X name=\"%s\" namepath=\"%s\" "
                            "hash=%08X block=%08X count=%u\n",
                    c->ecx, gstr(c->edx), gstr(c->ecx + 0x154), ht,
                    rd32g(c->ecx + 0x140),
                    (ht && guest_ok(ht, 0x1C)) ? rd32g(ht + 0x18) : 0);
    }
    /* 0x1503F040 is the memcpy wrapper the MPQ sector path goes through
     * (SFileReadFile -> 0x15023449 -> 0x1503F040 -> memcpy).  With the event
     * stubs in place it was called with n == 0 for every file, which is what
     * "the read returned nothing" looks like from the outside.  Now that it
     * carries bytes, the interesting question is *which* bytes: SFile::LoadFile
     * returns `*(uint32_t *)buf != 0`, so a zero first dword makes it report
     * failure even though the read succeeded.  Dump small payloads. */
    if (target == 0x1503F040u) {
        static unsigned mc;
        uint32_t n = rd32g(c->esp + 12), ra = rd32g(c->esp);
        if (ra == 0x15023449u && n && n <= 512 && mc++ < 8) {
            uint32_t dst = rd32g(c->esp + 4), src = rd32g(c->esp + 8);
            fprintf(stderr, "[disp] sector memcpy(dst=%08X src=%08X n=%u)\n", dst, src, n);
            if (guest_ok(src, n)) {
                fprintf(stderr, "[disp]   src =");
                for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %02X", rd8g(src + i));
                fprintf(stderr, "\n");
            }
        }
    }
    /* 0x6F330A80 is the second gate in L_6F330C40: it is only reached when
     * Storm's LoadFile reported success, and it fails when strlen(name) does
     * not fit inside the loaded data.  Seeing it (or not) separates "the read
     * failed" from "the read worked but the content gate rejected it". */
    if (target == 0x6F330A80u) {
        fprintf(stderr, "[disp] font gate2(buf=%08X size=%08X name=\"%s\") ra=%08X\n",
                c->ecx, c->edx, gstr(rd32g(c->esp + 4)), rd32g(c->esp));
    }
    /* The fatal dialog's body is line #N of ui\startupstrings.txt:
     * L_6F0448A0 opens the file (0x6F07C74A), reads N lines with the "\n\r"
     * tokenizer (0x6F07C73E), and falls back to the built-in
     * "Warcraft III was unable to initialize." when the buffer is empty.
     * On the device the caption is right and the body is empty, so print both
     * ends of the handoff: what the file reader produced, and what
     * L_6F08EC60 (the ANSI/UTF-16 pair rebuilder) was handed. */
    if (target == 0x6F0448A0u)
        fprintf(stderr, "[disp] startup-strings line #%u\n", c->ecx);
    if (target == 0x6F07C74Au)
        fprintf(stderr, "[disp]   open \"%s\"\n", gstr(rd32g(c->esp + 4)));
    if (target == 0x6F07C73Eu) {
        static unsigned lc;
        if (lc++ < 10)
            fprintf(stderr, "[disp]   readline cur=%08X buf=%08X n=%u\n",
                    rd32g(c->esp + 4), rd32g(c->esp + 8), rd32g(c->esp + 12));
    }
    if (target == 0x6F08EC60u) {
        static unsigned sc;
        if (sc++ < 12) {
            fprintf(stderr, "[disp] setmsg src=%08X ansi=\"%s\"\n", c->ecx, gstr(c->ecx));
            if (guest_ok(c->ecx, 32)) {
                fprintf(stderr, "[disp]   raw =");
                for (unsigned i = 0; i < 32; i++) fprintf(stderr, " %02X", rd8g(c->ecx + i));
                fprintf(stderr, "\n");
            }
        }
    }
    if (target == 0x6F08B3B0u) {
        fprintf(stderr, "[disp] fatal dialog hwnd=%08X text=%08X caption=%08X\n",
                c->ecx, rd32g(c->esp + 4), rd32g(c->esp + 8));
        fprintf(stderr, "[disp]   text=\"%s\" caption=\"%s\"\n",
                gstr(rd32g(c->esp + 4)), gstr(rd32g(c->esp + 8)));
    }
#endif
}
#endif

#if WC3_DEBUG
void wc3_stack_balance(uint32_t target, uint32_t a, uint32_t b)
{
    (void)target; (void)a; (void)b;
}
#else
/* The generated dispatcher is built with its debug hooks even when the HLE
 * side is a graphics-only debug build.  These are the same no-op fallbacks the
 * Windows host supplies; without them dlopen cannot resolve the shared object
 * and the whole APK dies before the first frame. */
void wc3_trace_dispatch(uint32_t target, uint32_t esp, uint32_t ebp)
{
    (void)target; (void)esp; (void)ebp;
}
void wc3_stack_balance(uint32_t target, uint32_t a, uint32_t b)
{
    (void)target; (void)a; (void)b;
}
void wc3_host_stack_guard(uint32_t target, uint32_t esp)
{
    (void)target; (void)esp;
}
void wc3_dispatch_watch(CPU *c, uint32_t target)
{
    (void)c; (void)target;
}
#endif

void wc3_lift_todo(unsigned va, const char *text, unsigned eip, unsigned esp,
                   unsigned ebp, unsigned eax)
{
    fprintf(stderr, "[lift] UNIMPLEMENTED %08X %s eip=%08X esp=%08X ebp=%08X eax=%08X\n",
            va, text ? text : "?", eip, esp, ebp, eax);
    hle_android_report();
    wc3_crash_export_log();
    _exit(6);
}
