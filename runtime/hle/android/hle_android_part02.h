static void mutex_unref(GMutex *mx)
{
    pthread_mutex_t *lk =
        sync_shard(g_mutex_locks, (uint32_t)(mx - g_mutexes));
    M5_MUTEX_LOCK(lk);
    if (--mx->refs == 0 && mx->closing) {
        pthread_mutex_destroy(&mx->m);
        pthread_cond_destroy(&mx->cv);
        mx->owner_valid = 0;
        mx->count = 0;
        mx->closing = 0;
        mx->mono = 0;
        mx->refs = 0;
        __atomic_store_n(&mx->used, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(lk);
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Temporary WC3_SYNC_TRACE probe.  Semaphore and thread handles share the
 * stateless range, so remember which allocation produced each handle; a wait
 * on an unknown stateless handle is exactly the defect this probe must expose.
 * This tag exists only for the HLE synchronization case; graphics tracing is
 * compiled under WC3_DEBUG_GRAPHICS and the two must not share a guard. */
#define SYNC_TRACE_SLOTS ((SYNC_MID - SYNC_BASE) / 4u)
#define SYNC_TRACE_LIMIT 4000u
#define SYNC_TID ((unsigned long)pthread_self())
enum {
    SYNC_TRACE_UNKNOWN,
    SYNC_TRACE_SEMAPHORE,
    SYNC_TRACE_THREAD,
    SYNC_TRACE_IOCP
};
static int g_sync_trace;
static unsigned g_sync_trace_log;
static unsigned char g_sync_trace_kind[SYNC_TRACE_SLOTS];
static uint32_t g_sync_trace_gid[SYNC_TRACE_SLOTS];

static void sync_trace_mark(uint32_t h, int kind, uint32_t gid)
{
    if (h < SYNC_BASE || h >= SYNC_MID) return;
    uint32_t i = (h - SYNC_BASE) / 4u;
    if (i < SYNC_TRACE_SLOTS) {
        g_sync_trace_kind[i] = (unsigned char)kind;
        g_sync_trace_gid[i] = gid;
    }
}

static uint32_t sync_trace_gid(uint32_t h)
{
    if (h < SYNC_BASE || h >= SYNC_MID) return 0;
    uint32_t i = (h - SYNC_BASE) / 4u;
    return i < SYNC_TRACE_SLOTS ? g_sync_trace_gid[i] : 0;
}

static const char *sync_trace_kind(uint32_t h)
{
    if (mutex_get(h)) return "mutex";
    if (ev_get(h)) return "event";
    if (h >= SYNC_BASE && h < SYNC_MID) {
        uint32_t i = (h - SYNC_BASE) / 4u;
        if (i < SYNC_TRACE_SLOTS) {
            switch (g_sync_trace_kind[i]) {
            case SYNC_TRACE_SEMAPHORE: return "semaphore";
            case SYNC_TRACE_THREAD:    return "thread";
            case SYNC_TRACE_IOCP:      return "iocp";
            }
        }
        return "stateless";
    }
    return "other";
}

#define SYNC_TRACE(...) do { \
    if (g_sync_trace && g_sync_trace_log < SYNC_TRACE_LIMIT) { \
        g_sync_trace_log++; \
        fprintf(stderr, "[sync] " __VA_ARGS__); \
    } \
} while (0)

static void sync_trace_wait1(uint32_t h, int32_t ms, uint32_t ra, uint32_t result)
{
    const char *kind = sync_trace_kind(h);
    /* Events and mutexes are the normal path and would flood the budget before
     * the credits screen.  Only semaphore/thread/unknown handles are evidence
     * for the case this probe exists to test. */
    if (!strcmp(kind, "event") || !strcmp(kind, "mutex")) return;
    SYNC_TRACE("WaitForSingleObject(h=%08X kind=%s gid=%u ms=%d ra=%08X) "
               "-> %08X tid=%lu\n",
               h, kind, sync_trace_gid(h), (int)ms, ra, result, SYNC_TID);
}
#endif

static uint32_t mutex_new(int initial_owner)
{
    sync_shards_ready();
    for (uint32_t i = 0; i < MUTEX_MAX; i++) {
        if (__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE)) continue;
        pthread_mutex_t *lk = sync_shard(g_mutex_locks, i);
        M5_MUTEX_LOCK(lk);
        GMutex *mx = &g_mutexes[i];
        if (__atomic_load_n(&mx->used, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(lk);
            continue;           /* another creator claimed this slot */
        }
        pthread_mutex_init(&mx->m, NULL);
        mx->mono = hle_wait_cond_init(&mx->cv) > 0;
        mx->closing = 0;
        mx->refs = 0;
        mx->count = 0;
        mx->owner_valid = 0;
        if (initial_owner) {
            mx->owner = pthread_self();
            mx->owner_valid = 1;
            mx->count = 1;
        }
        __atomic_store_n(&mx->used, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(lk);
        return MUTEX_BASE + i * 4u;
    }
    fprintf(stderr, "[hle] mutex table exhausted (max %u)\n", MUTEX_MAX);
    return GH_INVALID;
}

static int mutex_close(uint32_t h)
{
    GMutex *mx = mutex_ref(h);
    if (!mx) return 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_sync_close_log++ < 64)
        fprintf(stderr, "[hle] CloseHandle mutex h=%08X refs=%d owner=%d closing=%d\n",
                h, mx->refs, mx->owner_valid, mx->closing);
#endif
    pthread_mutex_lock(&mx->m);
    mx->closing = 1;
    pthread_cond_broadcast(&mx->cv);
    pthread_mutex_unlock(&mx->m);
    mutex_unref(mx);
    return 1;
}

static void h_create_event(CPU *c)
{
    c->eax = ev_new(arg32(c, 1) != 0, arg32(c, 2) != 0);
}
static void h_set_event(CPU *c)
{
    GEvent *e = ev_ref(arg32(c, 0));
    if (e) {
        pthread_mutex_lock(&e->m);
        e->signalled = 1;
        pthread_cond_broadcast(&e->cv);
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
    }
    c->eax = 1;
}
static void h_reset_event(CPU *c)
{
    GEvent *e = ev_ref(arg32(c, 0));
    if (e) {
        pthread_mutex_lock(&e->m);
        e->signalled = 0;
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
    }
    c->eax = 1;
}
/* WAIT_OBJECT_0 = 0, WAIT_TIMEOUT = 258, WAIT_FAILED = 0xFFFFFFFF.
 *
 * INFINITE is capped: a worker that never signals must not hang the boot, so
 * the wait gives up after WAIT_CAP_MS and the timeout is counted.  After a few
 * of those the cap collapses to zero, which restores the old pass-through
 * behaviour for guests that use events only as decoration. */
#define WAIT_CAP_MS 3000
static uint32_t hle_now_ms(void);

/* Guest thread handles are real joinable host threads.  The object itself is
 * declared with the thread arena below; these forward declarations let the
 * wait paths distinguish a thread handle from an unmodelled handle before the
 * thread implementation is visible. */
struct GThread;
static struct GThread *guest_thread_get(uint32_t h);
static int guest_thread_is_done(struct GThread *t);
static int guest_thread_wait(struct GThread *t, int32_t ms);

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
/* Case-specific probe for Sleep(0), SwitchToThread and the INFINITE wait cap.
 * It is deliberately separate from WC3_DEBUG_HLE_SYNC: the two cases answer
 * different questions and must not share an umbrella tag.  Everything here is
 * absent unless WC3_DEBUG_HLE_SLEEP is defined, and printing is off unless
 * WC3_SLEEP_TRACE is set at runtime. */
#define SLEEP_TID ((unsigned long)pthread_self())
static int g_sleep_trace_ready;
static int g_sleep_trace;
static unsigned g_sleep_log;
static unsigned g_wait_cap_log;
static unsigned g_sleep_summary;
static unsigned long long g_sleep_calls;
static unsigned g_sleep_zero_calls;

static void sleep_trace_state(void)
{
    if (!g_sleep_trace_ready) {
        g_sleep_trace = getenv("WC3_SLEEP_TRACE") != NULL;
        g_sleep_trace_ready = 1;
    }
}

static void sleep_trace_wait_cap(const char *who, uint32_t h, int32_t ms,
                                 uint32_t ra, uint32_t esp)
{
    sleep_trace_state();
    if (!g_sleep_trace) return;
    if (ms < 0 || ms > WAIT_CAP_MS) {
        if (g_wait_cap_log++ < 8)
            fprintf(stderr, "[sleep] cap-call %s h=%08X ms=%d ra=%08X esp=%08X "
                            "tid=%lu\n", who, h, (int)ms, ra, esp, SLEEP_TID);
    }
}

#endif

#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_HLE_SYNC || WC3_DEBUG_HLE_SLEEP)
static uint32_t wait_retaddr(CPU *c)
{
    return guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
}
#endif

static void h_wait_mutex(CPU *c, GMutex *mx, int32_t ms)
{
    pthread_t self = pthread_self();

#if WC3_DEBUG
    if (ms == 0 || g_wait_no_block) {
#else
    if (ms == 0) {
#endif
        pthread_mutex_lock(&mx->m);
        if (mx->closing) {
            pthread_mutex_unlock(&mx->m);
            c->eax = 0;
            return;
        }
        if (!mx->owner_valid) {
            mx->owner = self;
            mx->owner_valid = 1;
            mx->count = 1;
            c->eax = 0;
        } else if (pthread_equal(mx->owner, self)) {
            mx->count++;
            c->eax = 0;
        } else {
            c->eax = 258;
        }
        pthread_mutex_unlock(&mx->m);
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_wait_cap("mutex",
        MUTEX_BASE + (uint32_t)(mx - g_mutexes) * 4u, ms,
        wait_retaddr(c), c->esp);
#endif
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;

    struct timespec end;
    hle_wait_deadline(mx->mono, (uint32_t)ms, &end);

    pthread_mutex_lock(&mx->m);
    while (mx->owner_valid && !pthread_equal(mx->owner, self)) {
        if (mx->closing) break;
        int rc = pthread_cond_timedwait(&mx->cv, &mx->m, &end);
        if (mx->closing) break;
        if (rc == ETIMEDOUT && mx->owner_valid &&
            !pthread_equal(mx->owner, self)) {
            pthread_mutex_unlock(&mx->m);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
            if (g_wait_timeouts++ < 8)
                fprintf(stderr, "[hle] WaitForSingleObject(mutex %08X) timed out "
                                "after %d ms ra=%08X esp=%08X\n",
                        MUTEX_BASE + (uint32_t)(mx - g_mutexes) * 4u,
                        (int)ms, wait_retaddr(c), c->esp);
#endif
            c->eax = 258;
            return;
        }
    }
    if (mx->closing) {
        pthread_mutex_unlock(&mx->m);
        c->eax = 0;
        return;
    }
    if (!mx->owner_valid) {
        mx->owner = self;
        mx->owner_valid = 1;
        mx->count = 1;
    } else {
        mx->count++;
    }
    pthread_mutex_unlock(&mx->m);
    c->eax = 0;
}

static void h_wait_one(CPU *c)
{
    uint32_t h = arg32(c, 0);
    int32_t  ms = (int32_t)arg32(c, 1);
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_HLE_SYNC || WC3_DEBUG_HLE_SLEEP)
    uint32_t ra = wait_retaddr(c);
#endif
    WC3_TRACE_SCOPE("wc3.wait.one");
#if WC3_DEBUG && WC3_DEBUG_HLE
    watch_note_wait(ra, h, 0, 1);
#endif
    GMutex *mx = mutex_ref(h);
    if (mx) {
        h_wait_mutex(c, mx, ms);
        mutex_unref(mx);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    GEvent *e = ev_ref(h);
    if (!e) {
        /* A thread handle becomes signalled when the guest thread returns.
         * Returning WAIT_OBJECT_0 for every unknown handle made the save path
         * believe its worker had finished, so it released a mutex the worker
         * still owned and spun forever (the pause-menu freeze). */
        struct GThread *gt = guest_thread_get(h);
        if (gt) {
            int done = guest_thread_wait(gt, ms);
            c->eax = done ? 0u : 258u;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
            sync_trace_wait1(h, ms, ra, c->eax);
#endif
            return;
        }
        /* Unknown thread/semaphore handle: nothing to wait on. */
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, 0);
#endif
        c->eax = 0;
        return;
    }

#if WC3_DEBUG
    if (ms == 0 || g_wait_no_block) {
#else
    if (ms == 0) {
#endif
        pthread_mutex_lock(&e->m);
        int closed = e->closing;
        int sig = e->signalled;
        if (sig && !e->manual) e->signalled = 0;
        pthread_mutex_unlock(&e->m);
        ev_unref(e);
        c->eax = closed ? 0u : (sig ? 0u : 258u);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }

#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_wait_cap("event", h, ms, ra, c->esp);
#endif
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;

    struct timespec deadline;
    hle_wait_deadline(e->mono, (uint32_t)ms, &deadline);
    uint64_t end_ms = (uint64_t)hle_now_ms() + (uint32_t)ms;

    int sig = 0;
    int closed = 0;
    pthread_mutex_lock(&e->m);
    for (;;) {
        if (e->closing) { closed = 1; break; }
        if (e->signalled) break;

        struct timespec slice;
        if (e->mono) {
            slice = deadline;
        } else {
            /* Realtime condvar: re-arm in 10 ms slices so a stepped wall clock
             * cannot stretch the wait.  Platforms with
             * pthread_condattr_setclock() never take this branch. */
            uint64_t now_ms = hle_now_ms();
            if (now_ms >= end_ms) break;
            uint64_t left = end_ms - now_ms;
            if (left > 10u) left = 10u;
            hle_wait_deadline(0, (uint32_t)left, &slice);
        }
        int rc = pthread_cond_timedwait(&e->cv, &e->m, &slice);
        if (rc == ETIMEDOUT && e->mono) break;   /* the absolute deadline */
        if (e->closing) { closed = 1; break; }
        if (e->signalled) break;
    }
    if (!closed) {
        sig = e->signalled;
        if (sig && !e->manual) e->signalled = 0;
    }
    pthread_mutex_unlock(&e->m);
    ev_unref(e);

    if (closed) {
        /* The guest closed the handle while this thread was waiting.  Win32
         * leaves this undefined; returning WAIT_OBJECT_0 lets the audio thread
         * leave the mixer loop instead of touching the destroyed object. */
        c->eax = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    if (!sig) {
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        if (g_wait_timeouts++ < 8)
            fprintf(stderr, "[hle] WaitForSingleObject(%08X) timed out after %d ms "
                            "ra=%08X esp=%08X\n",
                    h, (int)ms, ra, c->esp);
#endif
        /* A timeout is a *result*, not a failure: the guest is expected to
         * handle it.  This used to flip every later wait to pass-through after
         * the third one, which is what turned Storm's read-ahead thread into a
         * use-after-free - the cache teardown no longer waited for the reader
         * that still owned the block (SIGSEGV at 0x120A0000, "arena ...
         * FREED").  WC3_WAIT_NOBLOCK=1 still forces the old behaviour. */
        c->eax = 258;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        sync_trace_wait1(h, ms, ra, c->eax);
#endif
        return;
    }
    c->eax = 0;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_wait1(h, ms, ra, c->eax);
#endif
}
/* WaitForMultipleObjects: Miles' digital-driver output thread waits on
 * [shutdown/manual-reset event, mixer mutex] with bWaitAll = FALSE.  A stub
 * that returns 0 pretends the event is signalled, which is the thread's exit
 * condition, so the mixer never runs and no PCM is queued.  Track both object
 * kinds for real here.
 *
 * WAIT_OBJECT_0 + index is returned for the first signalled object; a mutex is
 * actually acquired (recursively, like Win32) before it is reported, because
 * the guest releases it after mixing.  Guest thread handles are signalled once
 * the worker has returned; other unsupported handles stay "always signalled",
 * matching h_wait_one's pass-through. */
enum { WK_EVENT, WK_MUTEX, WK_THREAD, WK_OTHER };

typedef struct {
    uint32_t h;
    int kind;
    GEvent *e;
    GMutex *mx;
    struct GThread *t;
} WaitItem;

static int wait_item_acquire(WaitItem *w)
{
    if (w->kind == WK_EVENT) {
        int sig;
        pthread_mutex_lock(&w->e->m);
        if (w->e->closing) {
            pthread_mutex_unlock(&w->e->m);
            return 1;          /* closed handle: report it as signalled */
        }
        sig = w->e->signalled;
        if (sig && !w->e->manual) w->e->signalled = 0;
        pthread_mutex_unlock(&w->e->m);
        return sig;
    }
    if (w->kind == WK_MUTEX) {
        int sig;
        pthread_mutex_lock(&w->mx->m);
        if (w->mx->closing) {
            pthread_mutex_unlock(&w->mx->m);
            return 1;          /* closed handle: let the waiter leave */
        }
        sig = !w->mx->owner_valid ||
              pthread_equal(w->mx->owner, pthread_self());
        if (sig) {
            w->mx->owner = pthread_self();
            w->mx->owner_valid = 1;
            w->mx->count++;
        }
        pthread_mutex_unlock(&w->mx->m);
        return sig;
    }
    if (w->kind == WK_THREAD)
        return guest_thread_is_done(w->t);
    return 1;
}

/* Undo a partial WaitAll acquisition.  Auto-reset events are reposted; mutex
 * recursion is unwound the same way ReleaseMutex does it. */
static void wait_item_release(WaitItem *w)
{
    if (w->kind == WK_EVENT) {
        pthread_mutex_lock(&w->e->m);
        if (!w->e->closing && !w->e->manual) w->e->signalled = 1;
        pthread_mutex_unlock(&w->e->m);
    } else if (w->kind == WK_MUTEX) {
        pthread_mutex_lock(&w->mx->m);
        if (!w->mx->closing && w->mx->owner_valid &&
            pthread_equal(w->mx->owner, pthread_self()) &&
            w->mx->count > 0) {
            if (--w->mx->count == 0) {
                w->mx->owner_valid = 0;
                pthread_cond_broadcast(&w->mx->cv);
            }
        }
        pthread_mutex_unlock(&w->mx->m);
    }
}

static void wait_items_unref(WaitItem *it, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        if (it[i].e) ev_unref(it[i].e);
        if (it[i].mx) mutex_unref(it[i].mx);
    }
}

static void h_wait_many(CPU *c)
{
    uint32_t n = arg32(c, 0);
    uint32_t hp = arg32(c, 1);
    int wait_all = arg32(c, 2) != 0;
    int32_t ms = (int32_t)arg32(c, 3);
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_HLE_SYNC)
    uint32_t ra = wait_retaddr(c);
#endif
    WC3_TRACE_SCOPE("wc3.wait.many");

    if (n == 0 || n > 64u || !guest_ok(hp, n * 4u)) {
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
        if (g_wait_many_log++ < 16)
            fprintf(stderr, "[hle] WaitForMultipleObjects bad args n=%u "
                            "handles=%08X all=%d ra=%08X\n",
                    n, hp, wait_all, ra);
#endif
        c->eax = 0xFFFFFFFFu;      /* WAIT_FAILED */
        return;
    }

    WaitItem it[64];
    for (uint32_t i = 0; i < n; i++) {
        uint32_t h = rd32g(hp + i * 4u);
        it[i].h = h;
        it[i].e = ev_ref(h);
        it[i].mx = it[i].e ? NULL : mutex_ref(h);
        it[i].t = (it[i].e || it[i].mx) ? NULL : guest_thread_get(h);
        it[i].kind = it[i].e ? WK_EVENT :
                     (it[i].mx ? WK_MUTEX :
                      (it[i].t ? WK_THREAD : WK_OTHER));
    }

#if WC3_DEBUG && WC3_DEBUG_HLE
    watch_note_wait(ra, n > 0 ? it[0].h : 0, n > 1 ? it[1].h : 0, 1);
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    if (g_sync_trace && g_sync_trace_log < SYNC_TRACE_LIMIT) {
        int interesting = 0;
        for (uint32_t i = 0; i < n; i++) {
            const char *kind = sync_trace_kind(it[i].h);
            if (strcmp(kind, "event") && strcmp(kind, "mutex")) {
                interesting = 1;
                break;
            }
        }
        if (interesting) {
            g_sync_trace_log++;
            fprintf(stderr, "[sync] WaitForMultipleObjects n=%u all=%d ms=%d "
                            "ra=%08X tid=%lu", n, wait_all, (int)ms, ra, SYNC_TID);
            for (uint32_t i = 0; i < n; i++)
                fprintf(stderr, " h%u=%08X(kind=%s gid=%u)", i, it[i].h,
                        sync_trace_kind(it[i].h), sync_trace_gid(it[i].h));
            fputc('\n', stderr);
        }
    }
#endif

#if WC3_DEBUG
    int no_block = (ms == 0) || g_wait_no_block;
#else
    int no_block = (ms == 0);
#endif
    uint64_t deadline = 0;
    if (!no_block && ms > 0)
        deadline = (uint64_t)hle_now_ms() + (uint32_t)ms;

    /* Completed poll passes; the first few poll at 1 ms, later ones widen to
     * 4 ms (see the sleep at the bottom of the loop). */
    uint32_t passes = 0;

    for (;;) {
        if (!wait_all) {
            for (uint32_t i = 0; i < n; i++) {
                if (wait_item_acquire(&it[i])) {
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
                    if (g_wait_many_log++ < 16)
                        fprintf(stderr, "[hle] WaitForMultipleObjects n=%u "
                                        "all=0 -> %u h0=%08X h1=%08X ra=%08X\n",
                                n, i, n > 0 ? it[0].h : 0,
                                n > 1 ? it[1].h : 0, ra);
#endif
                    wait_items_unref(it, n);
                    c->eax = i;    /* WAIT_OBJECT_0 + index */
                    return;
                }
            }
        } else {
            uint32_t got = 0;
            while (got < n && wait_item_acquire(&it[got])) got++;
            if (got == n) {
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
                if (g_wait_many_log++ < 16)
                    fprintf(stderr, "[hle] WaitForMultipleObjects n=%u "
                                    "all=1 -> 0 ra=%08X\n", n, ra);
#endif
                wait_items_unref(it, n);
                c->eax = 0;        /* WAIT_OBJECT_0 */
                return;
            }
            while (got > 0) wait_item_release(&it[--got]);
        }

        if (no_block) {
            wait_items_unref(it, n);
            c->eax = 258;          /* WAIT_TIMEOUT */
            return;
        }

        if (deadline && (uint64_t)hle_now_ms() >= deadline) {
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
            if (g_wait_many_timeouts++ < 8)
                fprintf(stderr, "[hle] WaitForMultipleObjects n=%u all=%d "
                                "timed out after %d ms ra=%08X esp=%08X\n",
                        n, wait_all, (int)ms, ra, c->esp);
#endif
            wait_items_unref(it, n);
            c->eax = 258;
            return;
        }

        /* The service triple runs at the top of the next iteration, before
         * the wait is rechecked.  Running it here as well is redundant: it
         * adds up to three extra passes per sleep without changing the
         * completion -> timer -> completion order.
         *
         * The first passes stay at 1 ms so a signal that lands with the frame
         * is seen immediately.  A wait with a finite guest timeout then polls
         * at 4 ms: Mss32 asks for 250 ms and the save path for up to ~570 ms,
         * which otherwise costs hundreds of wakeups per call, and 4 ms is
         * still below Win32's own 15.6 ms timer resolution, so the guest
         * cannot observe it any more than it observes 1 ms.  An INFINITE wait
         * keeps 1 ms: there the guest asked for no deadline, and widening
         * would add latency to the signalling edge itself, not just to a
         * timeout the guest already requested.  The loop rechecks every
         * object and the deadline after each sleep, so this changes only the
         * sampling interval, never the result. */
        usleep(passes < 4u || !deadline ? 1000 : 4000);
        passes++;
    }
}
static void h_dup_handle(CPU *c)
{
    uint32_t out = arg32(c, 3);
    if (out && guest_ok(out, 4)) wr32g(out, arg32(c, 1));
    c->eax = 1;
}
static void h_release_sem(CPU *c)
{
    (void)c;
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    uint32_t h = arg32(c, 0);
    SYNC_TRACE("ReleaseSemaphore(h=%08X kind=%s count=%u prev=%08X) "
               "-> 1 (stub) tid=%lu\n",
               h, sync_trace_kind(h), arg32(c, 1), arg32(c, 2), SYNC_TID);
#endif
    c->eax = 1;
}
static void h_create_mutex(CPU *c)
{
    c->eax = mutex_new(arg32(c, 1) != 0);
}
static void h_open_mutex(CPU *c)
{
    (void)c;
    c->eax = mutex_new(0);
}
static void h_release_mutex(CPU *c)
{
    GMutex *mx = mutex_ref(arg32(c, 0));
    if (!mx) { c->eax = 0; return; }
    pthread_mutex_lock(&mx->m);
    if (!mx->closing && mx->owner_valid &&
        pthread_equal(mx->owner, pthread_self())) {
        if (--mx->count == 0) {
            mx->owner_valid = 0;
            pthread_cond_broadcast(&mx->cv);
        }
        c->eax = 1;
    } else {
        c->eax = 0;
    }
    pthread_mutex_unlock(&mx->m);
    mutex_unref(mx);
}
static void h_create_semaphore(CPU *c)
{
    uint32_t h = gh_new_sync();
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_mark(h, SYNC_TRACE_SEMAPHORE, 0);
    SYNC_TRACE("CreateSemaphoreA(init=%d max=%d name=%08X) -> h=%08X "
               "tid=%lu\n", (int)arg32(c, 1), (int)arg32(c, 2), arg32(c, 3),
               h, SYNC_TID);
#endif
    c->eax = h;
}
/* Windows Sleep() runs the full interval and is not interrupted by signals.
 * usleep() takes 32 bits of microseconds, so any Sleep above ~71 minutes
 * wrapped and slept an arbitrary shorter interval; sleep from a timespec that
 * cannot wrap instead.  Sleep(0) is a different call: Windows yields the rest
 * of the slice to an equal-priority ready thread, while usleep(0) returns
 * without yielding.  kernel32's SleepEx already yields on zero
 * (win32/kernel32/process/process_hle.c); the two paths answer the same guest
 * behaviour and must agree. */
static void hle_sleep_ms(uint32_t ms)
{
    struct timespec req, rem;
    req.tv_sec  = (time_t)(ms / 1000u);
    req.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&req, &rem) != 0) {
        if (errno != EINTR) return;   /* Sleep has no failure return value */
        req = rem;
    }
}

static void h_sleep(CPU *c)
{
    uint32_t ms = arg32(c, 0);
    WC3_TRACE_SCOPE("wc3.sleep");
#if WC3_DEBUG && WC3_DEBUG_HLE_SLEEP
    sleep_trace_state();
    if (g_sleep_trace) {
        uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
        g_sleep_calls++;
        if (ms == 0) {
            g_sleep_zero_calls++;
            if (g_sleep_log++ < 256)
                fprintf(stderr, "[sleep] zero ra=%08X esp=%08X tid=%lu\n",
                        ra, c->esp, SLEEP_TID);
        }
        if ((g_sleep_calls & 4095u) == 0 && g_sleep_summary++ < 16)
            fprintf(stderr, "[sleep] calls=%llu zero=%u tid=%lu\n",
                    g_sleep_calls, g_sleep_zero_calls, SLEEP_TID);
    }
#endif
    if (ms == 0) {
        /* Sleep(0): give the rest of the slice to another ready thread. */
        sched_yield();
        return;
    }
    if (ms == 0xFFFFFFFFu) {
        /* INFINITE: with no APC queue this can only end when the process is
         * torn down.  Chunk it like SleepEx so no single timestep spans
         * centuries. */
        for (;;) hle_sleep_ms(3600u * 1000u);
    }
    hle_sleep_ms(ms);
}

static uint32_t hle_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                      (uint64_t)ts.tv_nsec / 1000000u);
}

/* Win32's InterlockedCompareExchange(dest, exchange, comparand): the second
 * stack argument is the value to store, the third is the value to compare.
 * CDataRecycler's lock-free lists depend on this exact order; swapping the
 * two makes its push a silent no-op and sends Free into an endless growth
 * loop.  Use real atomics because the guest runs more than one thread. */
static void h_interlocked_xchg(CPU *c)
{
    uint32_t p = arg32(c, 0), v = arg32(c, 1);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_exchange_n((uint32_t *)(uintptr_t)guest_host_ptr(p), v, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}
static void h_interlocked_cmp(CPU *c)
{
    uint32_t p = arg32(c, 0), x = arg32(c, 1), cmp = arg32(c, 2);
    if (p && guest_ok(p, 4)) {
        uint32_t old = __atomic_load_n((uint32_t *)(uintptr_t)guest_host_ptr(p), __ATOMIC_SEQ_CST);
        while (old == cmp) {
            if (__atomic_compare_exchange_n((uint32_t *)(uintptr_t)guest_host_ptr(p), &old, x, 0,
                                            __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
                break;
        }
        c->eax = old;
    } else c->eax = 0;
}
static void h_interlocked_inc(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_add_fetch((uint32_t *)(uintptr_t)guest_host_ptr(p), 1, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}
static void h_interlocked_dec(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 4))
        c->eax = __atomic_sub_fetch((uint32_t *)(uintptr_t)guest_host_ptr(p), 1, __ATOMIC_SEQ_CST);
    else c->eax = 0;
}

/* ---- time ---- */
static void h_get_tick_count(CPU *c)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    c->eax = (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
#if WC3_DEBUG
    {
        static int tick_n;
        if (tick_n++ < 24) {
            uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
            fprintf(stderr, "[hle] tick n=%d val=%u ra=%08X\n",
                    tick_n, c->eax, ra);
        }
    }
#endif
}
static void h_time_get_time(CPU *c) { h_get_tick_count(c); }
/* Both QPC entry points take an out pointer.  Returning the value only in
 * edx:eax is not the Win32 contract: Miles stores the frequency with
 * QueryPerformanceFrequency(&g_freq) and then divides by that cell, so leaving
 * it zero makes L_351020D0 compute 0 ms on every call and the timer queue
 * never advances. */
static void h_query_perf_counter(CPU *c)
{
    uint32_t p = arg32(c, 0);
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t v = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)v);
        wr32g(p + 4, (uint32_t)(v >> 32));
    }
    c->eax = 1;
    c->edx = 0;
#if WC3_DEBUG
    {
        static int qpc_n;
        static uint64_t qpc_last;
        if (qpc_n++ < 24) {
            uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
            fprintf(stderr, "[hle] qpc n=%d p=%08X lo=%08X hi=%08X d=%llu ra=%08X\n",
                    qpc_n, p, (uint32_t)v, (uint32_t)(v >> 32),
                    (unsigned long long)(v - qpc_last), ra);
            qpc_last = v;
        }
    }
#endif
}
static void h_query_perf_freq(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 8)) {
        wr32g(p, 1000000000u);
        wr32g(p + 4, 0);
    }
    c->eax = 1;
    c->edx = 0;
}

static void h_get_system_time_as_file_time(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 8)) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        wr_filetime(p, ((uint64_t)ts.tv_sec + 11644473600ull) * 10000000ull +
                       (uint64_t)(ts.tv_nsec / 100));
    }
    c->eax = 0;
}

static void sys_time_from_tm(uint32_t p, const struct tm *tm)
{
    if (!p || !guest_ok(p, 16)) return;
    wr16g(p + 0, (uint16_t)(tm->tm_year + 1900));
    wr16g(p + 2, (uint16_t)(tm->tm_mon + 1));
    wr16g(p + 4, (uint16_t)tm->tm_mday);
    wr16g(p + 6, (uint16_t)tm->tm_hour);
    wr16g(p + 8, (uint16_t)tm->tm_min);
    wr16g(p + 10, (uint16_t)tm->tm_sec);
    wr16g(p + 12, (uint16_t)tm->tm_wday);
    wr16g(p + 14, (uint16_t)tm->tm_yday);
}

static void h_get_system_time(CPU *c)
{
    time_t t = time(NULL);
    struct tm tm;
    gmtime_r(&t, &tm);
    sys_time_from_tm(arg32(c, 0), &tm);
    c->eax = 0;
}
static void h_get_local_time(CPU *c)
{
    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);
    sys_time_from_tm(arg32(c, 0), &tm);
    c->eax = 0;
}
static void h_get_time_zone_information(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 172)) memset((void *)(uintptr_t)guest_host_ptr(p), 0, 172);
    c->eax = 0;
}
static void h_filetime_to_system_time(CPU *c)
{
    uint32_t ft = arg32(c, 0), st = arg32(c, 1);
    if (!ft || !guest_ok(ft, 8)) { c->eax = 0; return; }
    uint64_t v = ((uint64_t)rd32g(ft + 4) << 32) | rd32g(ft);
    time_t t = (time_t)(v / 10000000ull) - 11644473600ll;
    struct tm tm;
    gmtime_r(&t, &tm);
    sys_time_from_tm(st, &tm);
    c->eax = 1;
}
static void h_filetime_to_local(CPU *c)
{
    uint32_t in = arg32(c, 0), out = arg32(c, 1);
    if (in && out && guest_ok(in, 8) && guest_ok(out, 8)) {
        wr32g(out, rd32g(in));
        wr32g(out + 4, rd32g(in + 4));
    }
    c->eax = 1;
}
static void h_systemtime_to_filetime(CPU *c)
{
    uint32_t st = arg32(c, 0), ft = arg32(c, 1);
    if (!st || !ft || !guest_ok(st, 16) || !guest_ok(ft, 8)) { c->eax = 0; return; }
    struct tm tm;
    memset(&tm, 0, sizeof tm);
    tm.tm_year = rd16g(st + 0) - 1900;
    tm.tm_mon = rd16g(st + 2) - 1;
    tm.tm_mday = rd16g(st + 4);
    tm.tm_hour = rd16g(st + 6);
    tm.tm_min = rd16g(st + 8);
    tm.tm_sec = rd16g(st + 10);
    time_t t = timegm(&tm);
    wr_filetime(ft, filetime_from_time_t(t));
    c->eax = 1;
}
static void h_compare_filetime(CPU *c)
{
    uint32_t a = arg32(c, 0), b = arg32(c, 1);
    uint64_t va = ((uint64_t)rd32g(a + 4) << 32) | rd32g(a);
    uint64_t vb = ((uint64_t)rd32g(b + 4) << 32) | rd32g(b);
    c->eax = va < vb ? (uint32_t)-1 : (va > vb ? 1u : 0u);
}
static void h_get_date_format(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5);
    const char *s = "MM/dd/yyyy";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}
static void h_get_time_format(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5);
    const char *s = "HH:mm:ss";
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(s);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}

/* ---- process / thread ---- */
static void h_get_current_process(CPU *c) { c->eax = 0xFFFFFFFFu; }
static void h_get_current_thread(CPU *c) { c->eax = 0xFFFFFFFEu; }
static void h_get_current_process_id(CPU *c) { c->eax = 1234; }
static void h_get_current_thread_id(CPU *c) { c->eax = 5678; }
static void h_is_debugger(CPU *c) { c->eax = 0; }

/* RaiseException(code, flags, nargs, args).
 *
 * The only raise on the audio path is the MSVC thread-naming exception
 * 0x406D1388: SetThreadName wraps it in __try/__except, so on a host without
 * a debugger the correct result is "continue after the call".  Returning
 * normally is that continuation, but the import must carry its real arity:
 * with argc=0 the stdcall cleanup popped only the return address, the SEH
 * epilogue then restored ebx/esi/edi from 16 bytes below their saves, and
 * the stream constructor returned 0 instead of its stream object. */
static void h_raise_exception(CPU *c)
{
    uint32_t code = arg32(c, 0);
#if WC3_DEBUG
    fprintf(stderr, "[hle] RaiseException code=%08X flags=%08X nargs=%u -> continue\n",
            code, arg32(c, 1), arg32(c, 2));
#endif
    (void)code;
    c->eax = 0;
}
static void h_unhandled_filter(CPU *c) { c->eax = 1; }
static void h_set_unhandled_filter(CPU *c) { c->eax = 0; }
static void h_terminate_process(CPU *c)
{
    const uint32_t code = arg32(c, 1);

    fprintf(stderr, "[hle] TerminateProcess(code=%u)\n", code);
    fflush(NULL);
    hle_android_report();
    fflush(NULL);
    wc3_crash_emit("TerminateProcess", code, NULL, 0);
    _exit(3);
}
static void h_terminate_thread(CPU *c) { (void)c; c->eax = 1; }
/* A lifted thread cannot be stopped safely at an arbitrary instruction, so
 * SuspendThread is reported as success without stopping it.  The only guest
 * that depends on this is Miles' waveOut completion callback, which uses it to
 * keep its buffer queue stable; the real guest mutex around that queue now
 * provides the actual serialisation.  Returning failure here made the callback
 * skip the queue update entirely, so Miles never got its buffers back. */
static void h_suspend_thread(CPU *c) { (void)c; c->eax = 0; }
static void h_resume_thread(CPU *c) { (void)c; c->eax = 0; }
static void h_set_thread_priority(CPU *c) { (void)c; c->eax = 1; }
static void h_get_thread_priority(CPU *c) { (void)c; c->eax = 0; }
static void h_create_process(CPU *c) { (void)c; c->hle_last_error = 2; c->eax = 0; }

/* The TLS calls carry an error-status contract the game *depends* on.
 * `0x6F096910` is the engine's own TlsGetValue wrapper and it reads:
 *
 *     esi = TlsGetValue(idx);
 *     if (GetLastError()) { report(0x57); return 0; }   // 0x57 = INVALID_PARAMETER
 *     return esi;
 *
 * so a stale non-zero last error left by *any* earlier import makes every TLS
 * lookup return 0.  The game then drops its per-thread array writes on the
 * floor (`0x6F06C1E0` is `blk = tls_get(i); if (blk) blk[i] = v;`) and later
 * dereferences a null slot.  Win32 documents the fix: these functions set
 * ERROR_SUCCESS on success and ERROR_INVALID_PARAMETER on a bad index. */
static void h_tls_alloc(CPU *c)
{
    for (int i = 0; i < 64; i++)
        if (!g_tls[i]) { g_tls[i] = 1; c->eax = (uint32_t)i; return; }
    c->hle_last_error = 259;                 /* ERROR_NO_MORE_ITEMS */
    c->eax = 0xFFFFFFFFu;
}
static void h_tls_free(CPU *c)
{
    uint32_t i = arg32(c, 0);
    if (i < 64 && g_tls[i]) { g_tls[i] = 0; c->hle_last_error = 0; c->eax = 1; return; }
    c->hle_last_error = 87;                  /* ERROR_INVALID_PARAMETER */
    c->eax = 0;
}
static void h_tls_set(CPU *c)
{
    uint32_t idx = arg32(c, 0);
    if (idx < 64 && g_tls[idx]) {
        c->hle_tls[idx] = arg32(c, 1);
        c->hle_last_error = 0;
        c->eax = 1;
        return;
    }
    c->hle_last_error = 87;
    c->eax = 0;
}
static void h_tls_get(CPU *c)
{
    uint32_t idx = arg32(c, 0);
    if (idx < 64 && g_tls[idx]) {
        c->eax = c->hle_tls[idx];
        c->hle_last_error = 0;
        return;
    }
    c->hle_last_error = 87;
    c->eax = 0;
}

/* ---- module ---- */

/* System modules the launcher resolves by name.  A pseudo-HMODULE is enough:
 * GetProcAddress turns the pair back into an HLE thunk, so a CRT that looks up
 * an optional entry point gets a real (if unimplemented) function instead of a
 * null pointer. */
static const char *const g_sys_modules[] = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll",
    "msvcrt.dll", "shell32.dll", "winmm.dll", "wsock32.dll",
    "comctl32.dll", "imm32.dll", "comdlg32.dll", "wininet.dll",
    "msvcr80.dll", "blizzard.ax", "d3d9.dll", "version.dll",
};
#define SYS_MOD_BASE 0x00080000u

static int sys_module_index(uint32_t h)
{
    if (h < SYS_MOD_BASE) return -1;
    uint32_t i = (h - SYS_MOD_BASE) / 4u;
    if (i >= sizeof g_sys_modules / sizeof g_sys_modules[0]) return -1;
    return (int)i;
}

static uint32_t sys_module_handle(const char *name)
{
    for (unsigned i = 0; i < sizeof g_sys_modules / sizeof g_sys_modules[0]; i++)
        if (!strcasecmp(name, g_sys_modules[i])) return SYS_MOD_BASE + i * 4u;
    /* LoadLibraryA("user32") without the extension is the same request as
     * LoadLibraryA("user32.dll"); the game makes both forms while it probes for
     * optional APIs, and answering only the long one logged a "not found" that
     * looked like a missing module. */
    if (!strchr(name, '.')) {
        char full[64];
        if (snprintf(full, sizeof full, "%s.dll", name) < (int)sizeof full) {
            for (unsigned i = 0; i < sizeof g_sys_modules / sizeof g_sys_modules[0]; i++)
                if (!strcasecmp(full, g_sys_modules[i])) return SYS_MOD_BASE + i * 4u;
        }
    }
    return 0;
}

/* Modules the probe mapped for real.  The PE image lives in boot_probe.c, so
 * this table only carries an opaque pointer back to it. */
#define HLE_MOD_MAX 16
typedef struct {
    char       name[32];
    char       path[512];
    uint32_t   base;
    const void *img;
} HleMod;
static HleMod g_mods[HLE_MOD_MAX];
static int    g_mod_count;
static hle_dll_loader g_dll_load;
static hle_dll_export g_dll_export;
/* Set when game.dll has been mapped and published by the Android boot probe.
 * Before that point its data addresses are not safe to write. */
static int    g_game_module_mapped;

static HleMod *mod_by_name(const char *name);

void hle_set_dll_hooks(hle_dll_loader load, hle_dll_export exp)
{
    g_dll_load = load;
    g_dll_export = exp;
}

void hle_register_module(const char *name, uint32_t base, const void *img)
{
    if (!name || !base) return;
    HleMod *m = mod_by_name(name);
    if (!m) {
        if (g_mod_count >= HLE_MOD_MAX) return;
        m = &g_mods[g_mod_count++];
        snprintf(m->name, sizeof m->name, "%s", name);
    }
    m->base = base;
    m->img = img;
    /* Keep the on-disk path alive: pe_image::path points at a caller-local
     * buffer and is gone by the time Miles asks for its own module name. */
    m->path[0] = 0;
    const pe_image *pi = (const pe_image *)img;
    if (pi && pi->path && pi->path[0]) {
        char host[1024];
        if (pi->path[0] == '/') {
            snprintf(host, sizeof host, "%s", pi->path);
        } else {
            char cwd[512];
            if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
            snprintf(host, sizeof host, "%s/%s", cwd, pi->path);
        }
        posix_to_win(host, m->path, sizeof m->path);
    }
    /* The 1.27 client-rectangle fix writes a cached rectangle inside game.dll.
     * Remember that the image is mapped so a change before LoadLibrary completes
     * cannot touch an unmapped address. */
    if (!strcasecmp(name, "game.dll"))
        g_game_module_mapped = 1;
}

static HleMod *mod_by_name(const char *name)
{
    for (int i = 0; i < g_mod_count; i++)
        if (!strcasecmp(name, g_mods[i].name)) return &g_mods[i];
    return NULL;
}

static HleMod *mod_by_base(uint32_t base)
{
    for (int i = 0; i < g_mod_count; i++)
        if (g_mods[i].base == base) return &g_mods[i];
    return NULL;
}

static const char *mod_windows_path(uint32_t base)
{
    HleMod *m = mod_by_base(base);
    return (m && m->path[0]) ? m->path : NULL;
}

static void h_get_module_handle(CPU *c)
{
    const char *n = gstr(arg32(c, 0));
    if (!n[0]) { c->eax = GUEST_IMAGE_WAR3; return; }
    HleMod *m = mod_by_name(n);
    if (m) { c->eax = m->base; return; }
    if (!strcasecmp(n, "war3.exe")) { c->eax = GUEST_IMAGE_WAR3; return; }
    uint32_t h = sys_module_handle(n);
    if (h) { c->eax = h; return; }
    c->eax = 0;
}

static void h_load_library(CPU *c)
{
    const char *n = gstr(arg32(c, 0));
#if WC3_DEBUG
    if (strstr(n, ".m3d") || strstr(n, "Mssfast"))
        fprintf(stderr, "[find] LoadLibraryA(\"%s\")\n", n);
#endif

    uint32_t h = sys_module_handle(n);
    if (h) { c->eax = h; return; }

    /* war3.exe is registered in the HLE module table but deliberately not in
     * the probe table (its image is boot-local), so do not send a request for
     * it through the PE loader just to fall back to the registry. */
    if (!strcasecmp(n, "war3.exe")) { c->eax = GUEST_IMAGE_WAR3; return; }

    /* Cheap mode: stop at the launcher's own request and report, so a
     * regression in the war3.exe boot is still a one-minute test. */
    if (!strcasecmp(n, "game.dll")) {
        g_reached_game_dll = 1;
        if (g_stop_game_dll) {
#if WC3_DEBUG
            fprintf(stderr, "[hle] LoadLibraryA(\"game.dll\") ret=%08X\n", rd32g(c->esp));
#endif
            hle_android_report();
#if WC3_DEBUG
            printf("android boot probe: reached LoadLibraryA(\"game.dll\")\n");
            fflush(stdout);
#endif
            wc3_crash_export_log();
            _exit(0);
        }
    }

    if (g_dll_load && strstr(n, ".")) {
        uint32_t base = 0;
        const void *img = NULL;
        /* Pass the importing thread's CPU: the loader runs the module's
         * DllMain on it.  Using a process-wide "main" CPU here races with the
         * main thread's render loop and corrupts its guest registers/stack. */
        if (g_dll_load(c, n, &base, &img) == 0) {
            /* The loader publishes the module before running DllMain; doing
             * it again here would race with a concurrent dynamic load. */
            c->eax = base;
            return;
        }
    }

    /* Fall back to the HLE registry for a module the probe did not map.  The
     * loader call above must come first: an image in ENTERING is already
     * named in that registry, and returning it here would bypass the waiter
     * that keeps DllMain serialized. */
    HleMod *known = mod_by_name(n);
    if (known) { c->eax = known->base; return; }

    fprintf(stderr, "[hle] LoadLibraryA(\"%s\") -> not found\n", n);
    c->hle_last_error = 126;
    c->eax = 0;
}

static void h_free_library(CPU *c) { (void)c; c->eax = 1; }

static void h_get_proc_address(CPU *c)
{
    uint32_t hmod = arg32(c, 0);
    const char *name = gstr(arg32(c, 1));

    HleMod *m = mod_by_base(hmod);
    if (m) {
        uint16_t ord = 0;
        if (((uintptr_t)arg32(c, 1) >> 16) == 0) ord = (uint16_t)arg32(c, 1);
        uint32_t va = 0;
        if (g_dll_export) va = g_dll_export(m->img, name, ord);
#if WC3_DEBUG
        if (va) {
            fprintf(stderr, "[hle] GetProcAddress(%s, \"%s\") -> %08X\n",
                    m->name, name, va);
        } else if (name[0]) {
            fprintf(stderr, "[hle] GetProcAddress(%s, \"%s\") -> not exported\n",
                    m->name, name);
        }
#endif
        c->eax = va;
        return;
    }

    int idx = sys_module_index(hmod);
    if (idx < 0 || !name[0]) { c->eax = 0; return; }
    uint32_t t = hle_thunk(g_sys_modules[idx], name, 0);
    c->eax = t;
}

/* ---- strings / locale ---- */

/* The guest's ANSI code page is 1251 (GetACP below), and the load-game menu
 * stores/reads save and map names as UTF-8.  h_widechar_to_multibyte has
 * always produced UTF-8; the old read side widened every byte on its own, so
 * a UTF-8 name such as "об" (D0 BE D0 B1) appeared as the Latin-1 mojibake
 * "Ð¾Ð±".  Decode UTF-8 for the code pages the guest actually uses and keep
 * CP1251 as the ANSI fallback for non-UTF-8 data (for example a save copied
 * from a Windows profile). */
static const uint16_t wc3_cp1251_high[128] = {
    0x0402, 0x0403, 0x201A, 0x0453, 0x201E, 0x2026, 0x2020, 0x2021,
    0x20AC, 0x2030, 0x0409, 0x2039, 0x040A, 0x040C, 0x040B, 0x040F,
    0x0452, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x0098, 0x2122, 0x0459, 0x203A, 0x045A, 0x045C, 0x045B, 0x045F,
    0x00A0, 0x040E, 0x045E, 0x0408, 0x00A4, 0x0490, 0x00A6, 0x00A7,
    0x0401, 0x00A9, 0x0404, 0x00AB, 0x00AC, 0x00AD, 0x00AE, 0x0407,
    0x00B0, 0x00B1, 0x0406, 0x0456, 0x0491, 0x00B5, 0x00B6, 0x00B7,
    0x0451, 0x2116, 0x0454, 0x00BB, 0x0458, 0x0405, 0x0455, 0x0457,
    0x0410, 0x0411, 0x0412, 0x0413, 0x0414, 0x0415, 0x0416, 0x0417,
    0x0418, 0x0419, 0x041A, 0x041B, 0x041C, 0x041D, 0x041E, 0x041F,
    0x0420, 0x0421, 0x0422, 0x0423, 0x0424, 0x0425, 0x0426, 0x0427,
    0x0428, 0x0429, 0x042A, 0x042B, 0x042C, 0x042D, 0x042E, 0x042F,
    0x0430, 0x0431, 0x0432, 0x0433, 0x0434, 0x0435, 0x0436, 0x0437,
    0x0438, 0x0439, 0x043A, 0x043B, 0x043C, 0x043D, 0x043E, 0x043F,
    0x0440, 0x0441, 0x0442, 0x0443, 0x0444, 0x0445, 0x0446, 0x0447,
    0x0448, 0x0449, 0x044A, 0x044B, 0x044C, 0x044D, 0x044E, 0x044F,
};

static const uint16_t wc3_cp1252_high[32] = {
    0x20AC, 0x0081, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x008D, 0x017D, 0x008F,
    0x0090, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x009D, 0x017E, 0x0178,
};

static uint16_t ansi_to_unicode(uint32_t cp, uint8_t b)
{
    if (b < 0x80u) return b;
    if (cp == 1252u)
        return b < 0xA0u ? wc3_cp1252_high[b - 0x80u] : b;
    if (cp == 0u || cp == 1251u)
        return wc3_cp1251_high[b - 0x80u];
    return b;
}

/* Decode one UTF-8 code point.  Returns 0 for a malformed sequence; the
 * caller decides whether that is an error or a replacement character. */
static int utf8_decode_one(const uint8_t *s, uint32_t len,
                           uint16_t out[2], uint32_t *units,
                           uint32_t *used)
{
    uint8_t b = s[0];
    uint32_t cp, need;
    if (b < 0x80u) {
        out[0] = b;
        *units = 1;
        *used = 1;
        return 1;
    }
    if (b >= 0xC2u && b <= 0xDFu) {
        need = 2;
        cp = b & 0x1Fu;
    } else if (b >= 0xE0u && b <= 0xEFu) {
        need = 3;
        cp = b & 0x0Fu;
    } else if (b >= 0xF0u && b <= 0xF4u) {
        need = 4;
        cp = b & 0x07u;
    } else {
        return 0;
    }
    if (len < need) return 0;
    for (uint32_t i = 1; i < need; i++) {
        if ((s[i] & 0xC0u) != 0x80u) return 0;
        cp = (cp << 6) | (s[i] & 0x3Fu);
    }
    if (need == 2 && cp < 0x80u) return 0;
    if (need == 3 && (cp < 0x800u ||
                      (cp >= 0xD800u && cp <= 0xDFFFu))) return 0;
    if (need == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) return 0;
    if (cp >= 0x10000u) {
        uint32_t v = cp - 0x10000u;
        out[0] = (uint16_t)(0xD800u + (v >> 10));
        out[1] = (uint16_t)(0xDC00u + (v & 0x3FFu));
        *units = 2;
    } else {
        out[0] = (uint16_t)cp;
        *units = 1;
    }
    *used = need;
    return 1;
}

static int utf8_valid(const uint8_t *s, uint32_t len)
{
    uint32_t i = 0;
    while (i < len) {
        uint16_t wc[2];
        uint32_t units, used;
        if (!utf8_decode_one(s + i, len - i, wc, &units, &used))
            return 0;
        i += used;
    }
    return 1;
}

static uint32_t mb_to_wide(uint32_t cp, uint32_t flags, const uint8_t *s,
                           uint32_t len, uint32_t dst, uint32_t cap)
{
    int utf8 = 0;
    if (cp == 65001u) {
        utf8 = 1;
        if (!utf8_valid(s, len) && (flags & 8u))
            return 0;
    } else if (cp == 0u || cp == 1251u) {
        utf8 = utf8_valid(s, len);
    }
    int write = dst != 0 && cap != 0;
    uint32_t out = 0;
    for (uint32_t i = 0; i < len; ) {
        uint16_t wc[2];
        uint32_t units = 1;
        uint32_t used = 1;
        if (utf8) {
            if (!utf8_decode_one(s + i, len - i, wc, &units, &used)) {
                wc[0] = 0xFFFDu;
                units = 1;
                used = 1;
            }
        } else {
            wc[0] = ansi_to_unicode(cp, s[i]);
        }
        if (write) {
            for (uint32_t k = 0; k < units && out < cap; k++)
                wr16g(dst + out++ * 2, wc[k]);
            if (out >= cap) break;
        } else {
            out += units;
        }
        i += used;
    }
    return out;
}

static void h_multibyte_to_widechar(CPU *c)
{
    /* MultiByteToWideChar(cp, flags, src, cbMultiByte, dst, cchWideChar).
     * The guest writes save and map names as UTF-8; read them back as UTF-8
     * instead of widening each byte.  CP1251 remains the fallback for
     * non-UTF-8 ANSI data, so a Windows save copied to the device still
     * decodes.
     *
     * cbMultiByte == -1 means the input is null-terminated and the terminator
     * is part of the conversion: the returned character count and the written
     * string both include it.  Treating it as strlen() returned one character
     * too few, so a caller that sized its buffer from the query wrote the
     * path without a terminator and RenderFile read uninitialised heap after
     * it. */
    uint32_t cp = arg32(c, 0), flags = arg32(c, 1), src = arg32(c, 2),
             n = arg32(c, 3), dst = arg32(c, 4), cap = arg32(c, 5);
    if (!src || !guest_ok(src, 1)) { c->eax = 0; return; }
    const uint8_t *s = (const uint8_t *)(uintptr_t)guest_host_ptr(src);
    size_t scan = 0;
    if (n == 0xFFFFFFFFu) {
        while (scan < 0x7FFFFFFFu) {
            const uint32_t at = src + (uint32_t)scan;
            const uint32_t remaining = (uint32_t)(0x7FFFFFFFu - scan);
            const uint32_t chunk = guest_validate_window(at, remaining);
            if (guest_ok(at, chunk)) {
                const volatile uint8_t *p =
                    (const volatile uint8_t *)(uintptr_t)guest_host_ptr(at);
                uint32_t j = 0;
                for (; j < chunk; j++) {
                    if (!p[j]) break;
                }
                scan += j;
                if (j < chunk) break;
            } else {
                uint32_t j = 0;
                for (; j < chunk; j++) {
                    const uint32_t cur = at + j;
                    if (!guest_ok(cur, 1) || !rd8g(cur)) break;
                    scan++;
                }
                if (j < chunk) break;
            }
        }
        if (scan >= 0x7FFFFFFFu || !guest_ok(src + (uint32_t)scan, 1)) {
            c->eax = 0;
            return;
        }
    }
    uint32_t len = (n == 0xFFFFFFFFu) ? (uint32_t)scan + 1u : n;
    if (!len) { c->eax = 0; return; }
    if (!guest_ok(src, len)) { c->eax = 0; return; }
    if (cap > 0x7FFFFFFFu) { c->eax = 0; return; }

    /* Query first: Windows either writes the whole converted string or
     * nothing, and never truncates a too-small destination. */
    uint32_t need = mb_to_wide(cp, flags, s, len, 0, 0);
    if (!need) { c->eax = 0; return; }
    if (dst && cap) {
        if (need > cap || !guest_ok(dst, need * 2u)) {
            c->eax = 0;
            return;
        }
        uint32_t wrote = mb_to_wide(cp, flags, s, len, dst, cap);
        c->eax = wrote == need ? need : 0;
        return;
    }
    c->eax = need;
}

static uint32_t wide_utf8_count(uint32_t src, uint32_t len)
{
    uint32_t need = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t w = rd16g(src + i * 2u);
        if (w >= 0xD800u && w <= 0xDBFFu) {
            if (i + 1u < len) {
                uint16_t low = rd16g(src + (i + 1u) * 2u);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    need += 4u;
                    i++;
                    continue;
                }
            }
            need += 3u;                       /* U+FFFD */
        } else if (w >= 0xDC00u && w <= 0xDFFFu) {
            need += 3u;                       /* lone low surrogate */
        } else if (w < 0x80u) {
            need += 1u;
        } else if (w < 0x800u) {
            need += 2u;
        } else {
            need += 3u;
        }
    }
    return need;
}

static uint32_t wide_utf8_write(uint32_t src, uint32_t len, uint32_t dst,
                                uint32_t cap)
{
    uint32_t o = 0;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t w = rd16g(src + i * 2u);
        uint32_t cp = w;
        if (w >= 0xD800u && w <= 0xDBFFu) {
            if (i + 1u < len) {
                uint16_t low = rd16g(src + (i + 1u) * 2u);
                if (low >= 0xDC00u && low <= 0xDFFFu) {
                    cp = 0x10000u + (((uint32_t)w - 0xD800u) << 10) +
                         ((uint32_t)low - 0xDC00u);
                    i++;
                } else {
                    cp = 0xFFFDu;
                }
            } else {
                cp = 0xFFFDu;
            }
        } else if (w >= 0xDC00u && w <= 0xDFFFu) {
            cp = 0xFFFDu;
        }

        uint8_t b[4];
        uint32_t need;
        if (cp < 0x80u) {
            b[0] = (uint8_t)cp;
            need = 1;
        } else if (cp < 0x800u) {
            b[0] = (uint8_t)(0xC0u | (cp >> 6));
            b[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 2;
        } else if (cp < 0x10000u) {
            b[0] = (uint8_t)(0xE0u | (cp >> 12));
            b[1] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            b[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 3;
        } else {
            b[0] = (uint8_t)(0xF0u | (cp >> 18));
            b[1] = (uint8_t)(0x80u | ((cp >> 12) & 0x3Fu));
            b[2] = (uint8_t)(0x80u | ((cp >> 6) & 0x3Fu));
            b[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
            need = 4;
        }
        if (o + need > cap) return 0;
        for (uint32_t k = 0; k < need; k++) wr8g(dst + o + k, b[k]);
        o += need;
    }
    return o;
}

static void h_widechar_to_multibyte(CPU *c)
{
    /* WideCharToMultiByte(cp, flags, src, cchWideChar, dst, cbMultiByte,
     *                     defaultChar, usedDefaultChar) - src is argument 2,
     * not 3.  Reading one slot late made src land on cchWideChar, so every
     * conversion returned 0 and wrote nothing; the launcher's fatal-error
     * dialog then displayed an empty message.
     *
     * cchWideChar == -1 includes the terminating null in both the returned
     * byte count and the output, exactly as MultiByteToWideChar does for
     * cbMultiByte == -1.  The host console and the HLE file layer are UTF-8,
     * so anything above ASCII is encoded as UTF-8 rather than mapped to '?' -
     * that keeps Cyrillic error text readable.
     *
     * Two rules the caller depends on, and the old loop broke both:
     *
     *  - a character is written when it *fits*, not when the buffer is at
     *    least four bytes bigger than what has been written.  The old guard
     *    was `o + 3 < cap`, so every buffer of 1-3 bytes produced no output at
     *    all and returned 0 - which is also the failure value.  ijl15's static
     *    CRT sizes its environment block from a one-character probe:
     *    __crtGetEnvironmentStringsA (0x600497D0) measured 1, allocated 1 and
     *    converted into 1, got 0 back, took the error branch at 0x60049889 and
     *    returned NULL.  _environ ([0x60053DF0]) stayed NULL, and the CRT's
     *    own walk of it at 0x600494E4 (`mov al, byte ptr [esi]`) faulted at
     *    address 0 - which is the whole round-7 crash.
     *  - a supplied destination is all-or-nothing.  The returned count is the
     *    number of bytes required (including the terminator for -1) and 0
     *    means failure, never "there was nothing to copy". */
    uint32_t cp = arg32(c, 0), src = arg32(c, 2), n = arg32(c, 3),
             dst = arg32(c, 4), cap = arg32(c, 5);
    (void)cp;
    if (!src || !guest_ok(src, 2)) { c->eax = 0; return; }

    uint32_t len = 0;
    if (n == 0xFFFFFFFFu) {
        while (len < 0x3FFFFFFFu) {
            const uint32_t at = src + len * 2u;
            uint32_t units = guest_validate_window(at, 64u) / 2u;
            const uint32_t remaining = 0x3FFFFFFFu - len;
            if (units > remaining) units = remaining;
            const int bulk = units && guest_ok(at, units * 2u);
            const uint32_t step = units ? units : 1u;
            int stopped = 0;
            for (uint32_t j = 0; j < step; j++) {
                const uint32_t unit_at = at + j * 2u;
                if (!bulk && !guest_ok(unit_at, 2u)) { stopped = 1; break; }
                if (!rd16g(unit_at)) { stopped = 1; break; }
                len++;
            }
            if (stopped) break;
        }
        if (len >= 0x3FFFFFFFu || !guest_ok(src + len * 2u, 2u)) {
            c->eax = 0;
            return;
        }
        len++;                                  /* include the terminator */
    } else {
        len = n;
    }
    if (!len) { c->eax = 0; return; }
    if (len > 0x3FFFFFFFu || !guest_ok(src, len * 2u)) {
        c->eax = 0;
        return;
    }

    /* Query first: Windows either writes the whole converted string or
     * nothing, and never truncates a too-small destination. */
    uint32_t need = wide_utf8_count(src, len);
    if (!need) { c->eax = 0; return; }
    if (dst && cap) {
        if (need > cap || !guest_ok(dst, need)) {
            c->eax = 0;
            return;
        }
        uint32_t wrote = wide_utf8_write(src, len, dst, cap);
        c->eax = wrote == need ? need : 0;
        return;
    }
    c->eax = need;
}

static void h_get_acp(CPU *c) { c->eax = 1251; }
static void h_get_user_default_lcid(CPU *c) { c->eax = 0x0419; }
static void h_get_system_default_langid(CPU *c) { c->eax = 0x0419; }
static void h_get_user_default_langid(CPU *c) { c->eax = 0x0419; }
/* Same LANGID as the lang-ID pair above: the desktop this recompilation is
 * checked against reports 0x0419.  The zero-arg ABI is what matters most - an
 * unbound import is treated as argc 0 and returns 0, which here is a valid
 * LANGID (neutral) and silently changes locale-dependent text. */
static void h_get_system_default_ui_language(CPU *c) { c->eax = 0x0419; }
static void h_get_user_default_ui_language(CPU *c) { c->eax = 0x0419; }

static void h_get_locale_info(CPU *c)
{
    uint32_t lcid = arg32(c, 0), type = arg32(c, 1), buf = arg32(c, 2), n = arg32(c, 3);
    (void)lcid;
    const char *s = "";
    switch (type & 0xFFFFu) {
    case 0x0002: s = "ru-RU"; break;      /* LOCALE_SLANGUAGE */
    case 0x0005: s = "Russian"; break;    /* LOCALE_SENGLANGUAGE */
    case 0x0059: s = "Russian"; break;    /* LOCALE_SNATIVELANGNAME */
    case 0x0001: s = "1251"; break;       /* LOCALE_SDECIMAL? keep simple */
    case 0x0003: s = ","; break;          /* LOCALE_SDECIMAL */
    case 0x000E: s = "."; break;          /* LOCALE_STHOUSAND */
    default: s = ""; break;
    }
    size_t len = strlen(s) + 1;
    if (buf && n && guest_ok(buf, n)) {
        size_t copy = len < n ? len : n;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, copy);
        if (copy) ((char *)(uintptr_t)guest_host_ptr(buf))[copy - 1] = 0;
    }
    c->eax = (uint32_t)len;
}

static void h_get_computer_name(CPU *c)
{
    uint32_t buf = arg32(c, 0), n = arg32(c, 1);
    const char *s = "WC3ANDROID";
    size_t len = strlen(s);
    if (buf && n && guest_ok(buf, n)) {
        size_t copy = len < n - 1 ? len : n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, copy);
        ((char *)(uintptr_t)guest_host_ptr(buf))[copy] = 0;
        if (n >= 4) wr32g(n, (uint32_t)copy);
    }
    c->eax = 1;
}

static void h_format_message(CPU *c)
{
    uint32_t buf = arg32(c, 4), n = arg32(c, 5), code = arg32(c, 0);
    char msg[128];
    snprintf(msg, sizeof msg, "error %u", code);
    if (buf && n && guest_ok(buf, n)) {
        size_t len = strlen(msg);
        if (len >= n) len = n - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), msg, len + 1);
        c->eax = (uint32_t)len;
    } else c->eax = 0;
}

/* ---- file mapping ----
 *
 * CreateFileMapping only records the file and the mapping length.  The view is
 * what owns guest VA, exactly as on Windows: MapViewOfFile allocates it (and
 * copies the requested range), UnmapViewOfFile gives it back, and CloseHandle
 * gives back a view that the guest forgot to unmap.  Both release paths go
 * through va_live_take so the recorded, page-rounded size is what is unmapped;
 * the old code either leaked the range (UnmapViewOfFile was a no-op) or
 * unmapped the bytes without returning them to the free list (CloseHandle). */
static GHandle *file_map_by_base(uint32_t base)
{
    if (!base) return NULL;
    for (int i = 0; i < GH_MAX; i++) {
        GHandle *m = &g_handles[i];
        if (m->used && m->kind == 4 && m->file_map_base == base) return m;
    }
    return NULL;
}

static void file_view_release(GHandle *m)
{
    if (!m || m->kind != 4 || !m->file_map_base) return;
    /* The view owns a VirtualAlloc block, so its release takes the same lock
     * as h_virtual_free(). */
    uint32_t n;
    pthread_mutex_lock(&g_va_lock);
    n = va_live_take(m->file_map_base);
    if (!n) n = va_round(m->file_map_size);
    if (n) {
        guest_unmap(m->file_map_base, n);
        va_release(m->file_map_base, n);
    }
    pthread_mutex_unlock(&g_va_lock);
#if WC3_DEBUG
    if (g_va_trace)
        fprintf(stderr, "[va] unmap view %08X+%X\n", m->file_map_base, n);
#endif
    m->file_map_base = 0;
    m->file_map_size = 0;
}
