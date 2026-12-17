static void h_create_file_mapping(CPU *c)
{
    /* Win32 order: hFile, lpAttributes, flProtect, sizeHigh, sizeLow, lpName.
     * The old code read arg5 (lpName, usually NULL) as the file handle and
     * arg3 (sizeHigh, usually 0) as the length, so every mapping failed. */
    uint32_t hfile = arg32(c, 0);
    uint32_t prot = arg32(c, 2);
    uint32_t size_hi = arg32(c, 3), size_lo = arg32(c, 4);
    (void)prot;                     /* used by the BATTLE_NET trace only */
    GHandle *g = gh_get(hfile);
    if (!g || g->fd < 0) { c->hle_last_error = 6; c->eax = 0; return; }
    struct stat st;
    if (fstat(g->fd, &st) != 0) { c->eax = 0; return; }
    if (size_hi) { c->hle_last_error = 87; c->eax = 0; return; }
    uint32_t size = size_lo ? size_lo : (uint32_t)st.st_size;
    uint32_t h = gh_new(4);
    GHandle *m = gh_get(h);
    if (!m) { c->eax = 0; return; }
    /* The mapping outlives the file handle the guest passed in. */
    m->fd = dup(g->fd);
    if (m->fd < 0) { memset(m, 0, sizeof *m); c->eax = 0; return; }
    m->state = size;                /* mapping length, in bytes */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[file] CreateFileMapping h=%08X size=%u prot=%08X -> %08X\n",
            hfile, size, prot, h);
#endif
    c->eax = h;
}

static void h_map_view_of_file(CPU *c)
{
    GHandle *m = gh_get(arg32(c, 0));
    if (!m || m->kind != 4 || m->fd < 0) { c->hle_last_error = 6; c->eax = 0; return; }
    if (m->file_map_base) { c->eax = m->file_map_base; return; }   /* one view */
    uint32_t off_hi = arg32(c, 2), off_lo = arg32(c, 3), want = arg32(c, 4);
    if (off_hi) { c->hle_last_error = 87; c->eax = 0; return; }
    if (!want) {
        if (off_lo >= m->state) { c->hle_last_error = 87; c->eax = 0; return; }
        want = m->state - off_lo;
    }
    /* Take the lock only for the allocation itself: pread() below is I/O and
     * must not run under it.  The block is live between the two locked
     * sections, so no other allocation can claim it. */
    pthread_mutex_lock(&g_va_lock);
    uint32_t base = va_alloc(want);
    pthread_mutex_unlock(&g_va_lock);
    if (!base) { c->eax = 0; return; }
    ssize_t r = pread(m->fd, (void *)(uintptr_t)guest_host_ptr(base), want, (off_t)off_lo);
    if (r < 0) {
        pthread_mutex_lock(&g_va_lock);
        uint32_t n = va_live_take(base);
        if (!n) n = va_round(want);
        guest_unmap(base, n);
        va_release(base, n);
        pthread_mutex_unlock(&g_va_lock);
        c->eax = 0;
        return;
    }
    if ((uint32_t)r < want)
        memset((void *)(uintptr_t)guest_host_ptr(base + (uint32_t)r), 0, want - (uint32_t)r);
    m->file_map_base = base;
    m->file_map_size = want;
#if WC3_DEBUG
    if (g_va_trace)
        fprintf(stderr, "[va] map view %08X+%X off=%X\n", base, want, off_lo);
#endif
    c->eax = base;
}

static void h_unmap_view_of_file(CPU *c)
{
    file_view_release(file_map_by_base(arg32(c, 0)));
    c->eax = 1;
}

/* ---- IO completion: never used before the renderer ---- */
/* ---- I/O completion ports ----
 *
 * The engine runs its stream worker on a port.  `0x6F09FCC0(this, -1)` is that
 * worker's `wait()`: it calls GetQueuedCompletionStatus with INFINITE and then
 * uses the completion key **without re-checking the BOOL**, which is correct
 * Win32 behaviour only because the call really blocks until a packet arrives.
 * A stub that returns FALSE immediately therefore hands the worker an
 * uninitialised key, and it dereferences it (`mov eax, [ecx]` with ecx == -1).
 *
 * So the queue has to be real.  Our file I/O is synchronous, so the completion
 * is posted by ReadFile/WriteFile the moment the bytes are in the guest buffer,
 * which is exactly the packet an overlapped read would have produced.
 */
#define IOCP_MAX 8
#define IOCP_Q   1024

typedef struct { uint32_t bytes, key, ov; } IocpItem;

typedef struct {
    int used;
    int initialized;
    int closing;
    int refs;
    uint32_t handle;
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t cv;
    IocpItem q[IOCP_Q];
    unsigned head, tail, n;
} Iocp;

static Iocp g_iocp[IOCP_MAX];
static pthread_mutex_t g_iocp_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_iocp_handle_bloom;

/* A lock-free summary of live port handles.  It is rebuilt under g_iocp_lock
 * when a slot is created or reused and read with acquire before taking the
 * lock: CloseHandle calls iocp_close on every non-sync handle and a bad port
 * must not take the global lock or scan eight slots.  A hash collision falls
 * through to the exact lookup under the lock. */
static uint32_t iocp_handle_hash(uint32_t handle)
{
    uint32_t h = handle * 0x9E3779B1u;
    h ^= h >> 15;
    return h;
}

static void iocp_handle_bloom_rebuild_locked(void)
{
    uint64_t bits = 0;
    for (int i = 0; i < IOCP_MAX; i++) {
        uint32_t handle = g_iocp[i].used ? g_iocp[i].handle : 0u;
        if (!handle) continue;
        uint32_t h = iocp_handle_hash(handle);
        bits |= (UINT64_C(1) << (h & 63u)) |
                (UINT64_C(1) << ((h >> 6) & 63u));
    }
    __atomic_store_n(&g_iocp_handle_bloom, bits, __ATOMIC_RELEASE);
}

static int iocp_handle_possible(uint32_t handle)
{
    if (!handle) return 0;
    uint32_t h = iocp_handle_hash(handle);
    uint64_t bits = __atomic_load_n(&g_iocp_handle_bloom, __ATOMIC_ACQUIRE);
    return ((bits >> (h & 63u)) & UINT64_C(1)) != 0u &&
           ((bits >> ((h >> 6) & 63u)) & UINT64_C(1)) != 0u;
}

/* File handle -> port binding lives on the GHandle.  A side table keyed by the
 * guest handle value goes stale when the handle is closed and its slot is
 * reused: the completion then carries the previous file's key and the stream
 * worker dereferences a released object.  Keeping the association on the
 * handle also removes the 32-association ceiling.  With the old table full,
 * CreateIoCompletionPort still reported success, no completion was posted, and
 * the worker's Sleep(INFINITE) on the port never returned.
 *
 * A port outlives its guest handle while a worker is still inside
 * GetQueuedCompletionStatus.  The table lock protects lookup and the reference
 * count; the per-port mutex protects the queue.  CloseHandle marks the port
 * closing and broadcasts, but the slot is not reused until the last waiter has
 * dropped its reference. */
static Iocp *iocp_get(uint32_t handle)
{
    if (!iocp_handle_possible(handle)) return NULL;
    Iocp *found = NULL;
    Iocp *closing = NULL;
    pthread_mutex_lock(&g_iocp_lock);
    for (int i = 0; i < IOCP_MAX; i++) {
        Iocp *p = &g_iocp[i];
        if (!p->used || p->handle != handle) continue;
        if (!p->closing) { found = p; break; }
        if (!closing) closing = p;
    }
    if (!found) found = closing;
    if (found) found->refs++;
    pthread_mutex_unlock(&g_iocp_lock);
    return found;
}

static void iocp_put(Iocp *p)
{
    if (!p) return;
    pthread_mutex_lock(&g_iocp_lock);
    if (p->refs > 0) p->refs--;
    pthread_mutex_unlock(&g_iocp_lock);
}

/* Returns 1 when queued, 0 when the port is closing, -1 when the ring is full.
 * A completion is never silently dropped: the caller reports the full queue
 * and the stream worker's shutdown packet remains visible in the log. */
static int iocp_push(Iocp *p, uint32_t bytes, uint32_t key, uint32_t ov)
{
    int rc = 1;
    pthread_mutex_lock(&p->m);
    if (p->closing) {
        rc = 0;
    } else if (p->n >= IOCP_Q) {
        rc = -1;
    } else {
        p->q[p->tail].bytes = bytes;
        p->q[p->tail].key = key;
        p->q[p->tail].ov = ov;
        p->tail = (p->tail + 1) % IOCP_Q;
        p->n++;
        pthread_cond_signal(&p->cv);
    }
    pthread_mutex_unlock(&p->m);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (rc < 0) {
        static unsigned full_trace;
        if (full_trace++ < 16)
            fprintf(stderr, "[iocp] queue full port=%08X\n", p->handle);
    }
#endif
    return rc;
}

/* Called from ReadFile/WriteFile: complete the overlapped operation the way an
 * associated port expects, if this handle is bound to one. */
static void iocp_complete_file(uint32_t file, uint32_t bytes, uint32_t ov)
{
    GHandle *g = gh_get(file);
    if (!g || !g->iocp_port) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        static unsigned no_port;
        if (g && g->save_trace && no_port++ < 32)
            fprintf(stderr, "[save] iocp complete file=%08X bytes=%u ov=%08X "
                            "-> no port\n", file, bytes, ov);
#endif
        return;
    }
    Iocp *p = iocp_get(g->iocp_port);
    if (!p) return;
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned push_trace;
    if (push_trace++ < 128)
        fprintf(stderr, "[iocp] push port=%08X key=%08X bytes=%u ov=%08X "
                        "save=%d\n", g->iocp_port, g->iocp_key, bytes, ov,
                g->save_trace);
#endif
    iocp_push(p, bytes, g->iocp_key, ov);
    iocp_put(p);
}

/* CloseHandle on a port wakes every blocked GetQueuedCompletionStatus so the
 * stream worker can leave its wait before the object that owns it is freed. */
static int iocp_close(uint32_t handle)
{
    Iocp *p = iocp_get(handle);
    if (!p) return 0;
    pthread_mutex_lock(&g_iocp_lock);
    pthread_mutex_lock(&p->m);
    p->closing = 1;
    pthread_cond_broadcast(&p->cv);
#if WC3_DEBUG && WC3_DEBUG_HLE
    unsigned pending = p->n;
#endif
    pthread_mutex_unlock(&p->m);
    pthread_mutex_unlock(&g_iocp_lock);
    iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned close_trace;
    if (close_trace++ < 16)
        fprintf(stderr, "[iocp] close port=%08X pending=%u\n", handle, pending);
#endif
    return 1;
}

static void h_create_iocp(CPU *c)
{
    uint32_t file = arg32(c, 0), port = arg32(c, 1), key = arg32(c, 2);
    if (file && port) {                     /* associate a file with a port */
        GHandle *g = gh_get(file);
        if (!g || g->kind != 1) {
            c->hle_last_error = 6;               /* ERROR_INVALID_HANDLE */
            c->eax = 0;
            return;
        }
        g->iocp_port = port;
        g->iocp_key = key;
        c->hle_last_error = 0;
        c->eax = port;
#if WC3_DEBUG && WC3_DEBUG_HLE
        static unsigned assoc_trace;
        if (assoc_trace++ < 128)
            fprintf(stderr, "[iocp] assoc file=%08X port=%08X key=%08X\n",
                    file, port, key);
#endif
        return;
    }

    pthread_mutex_lock(&g_iocp_lock);
    Iocp *p = NULL;
    for (int i = 0; i < IOCP_MAX; i++) {
        Iocp *q = &g_iocp[i];
        if (!q->used || (q->closing && q->refs == 0)) { p = q; break; }
    }
    if (!p) {
        pthread_mutex_unlock(&g_iocp_lock);
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }
    if (!p->initialized) {
        pthread_mutex_init(&p->m, NULL);
        p->mono = hle_wait_cond_init(&p->cv) > 0;
        p->initialized = 1;
    } else {
        /* The old handle was closed and no waiter holds a reference. */
        p->head = p->tail = p->n = 0;
    }
    p->used = 1;
    p->closing = 0;
    p->refs = 0;
    p->handle = gh_new_sync();
    iocp_handle_bloom_rebuild_locked();
    pthread_mutex_unlock(&g_iocp_lock);
    c->hle_last_error = 0;
    c->eax = p->handle;
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned create_trace;
    if (create_trace++ < 16)
        fprintf(stderr, "[iocp] create port=%08X slot=%d\n",
                p->handle, (int)(p - g_iocp));
#endif
}

/* The engine's stream worker calls GetQueuedCompletionStatus with a finite
 * timeout and then tests both the BOOL and the overlapped output.  Win32 leaves
 * the output slots unchanged on a timeout, but the guest stack slots holding
 * them are not initialised by the caller, so a stale overlapped pointer is
 * dereferenced when the call simply times out.  Zero the three outputs before
 * the wait: the success path overwrites them, and every FALSE return then
 * carries a safe value. */
static void iocp_clear_out(uint32_t pb, uint32_t pk, uint32_t pov)
{
    if (pb && guest_ok(pb, 4)) wr32g(pb, 0);
    if (pk && guest_ok(pk, 4)) wr32g(pk, 0);
    if (pov && guest_ok(pov, 4)) wr32g(pov, 0);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
/* One bounded line per failed wait is enough to tell the three FALSE returns
 * apart: a bad/closed port, a zero timeout, and a timed wait that expired. */
static void iocp_trace_false(uint32_t h, uint32_t ms, const char *why)
{
    static unsigned n;
    if (n++ < 24)
        fprintf(stderr, "[iocp] get port=%08X ms=%u -> FALSE (%s)\n", h, ms, why);
}
#endif

static void h_get_queued(CPU *c)
{
    uint32_t h = arg32(c, 0), pb = arg32(c, 1), pk = arg32(c, 2),
             pov = arg32(c, 3), ms = arg32(c, 4);
    iocp_clear_out(pb, pk, pov);
    Iocp *p = iocp_get(h);
    if (!p) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        iocp_trace_false(h, ms, "invalid");
#endif
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }

    pthread_mutex_lock(&p->m);
    while (p->n == 0 && !p->closing) {
        if (ms == 0) {
            pthread_mutex_unlock(&p->m);
            iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
            iocp_trace_false(h, ms, "timeout");
#endif
            c->hle_last_error = 258;             /* WAIT_TIMEOUT */
            c->eax = 0;
            return;
        }
        if (ms == 0xFFFFFFFFu) {            /* INFINITE: block, do not fake it */
            pthread_cond_wait(&p->cv, &p->m);
        } else {
            struct timespec ts;
            hle_wait_deadline(p->mono, ms, &ts);
            if (pthread_cond_timedwait(&p->cv, &p->m, &ts) == ETIMEDOUT && p->n == 0) {
                pthread_mutex_unlock(&p->m);
                iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
                iocp_trace_false(h, ms, "timeout");
#endif
                c->hle_last_error = 258;
                c->eax = 0;
                return;
            }
        }
    }
    if (p->closing) {
        pthread_mutex_unlock(&p->m);
        iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
        iocp_trace_false(h, ms, "closing");
#endif
        c->hle_last_error = 6;
        c->eax = 0;
        return;
    }
    IocpItem it = p->q[p->head];
    p->head = (p->head + 1) % IOCP_Q;
    p->n--;
    pthread_mutex_unlock(&p->m);
    iocp_put(p);
#if WC3_DEBUG && WC3_DEBUG_HLE
    {
        static unsigned gets;
        if (gets++ < 256)
            fprintf(stderr, "[iocp] get ok port=%08X key=%08X bytes=%u ov=%08X "
                            "ms=%u\n", h, it.key, it.bytes, it.ov, ms);
    }
#endif

    if (pb && guest_ok(pb, 4)) wr32g(pb, it.bytes);
    if (pk && guest_ok(pk, 4)) wr32g(pk, it.key);
    if (pov && guest_ok(pov, 4)) wr32g(pov, it.ov);
    c->hle_last_error = 0;
    c->eax = 1;
}

static void h_post_queued(CPU *c)
{
    Iocp *p = iocp_get(arg32(c, 0));
    if (!p) { c->hle_last_error = 6; c->eax = 0; return; }
    int rc = iocp_push(p, arg32(c, 1), arg32(c, 2), arg32(c, 3));
    iocp_put(p);
    if (rc == 1) {
        c->hle_last_error = 0;
        c->eax = 1;
    } else {
        c->hle_last_error = rc == 0 ? 6 : 8;     /* invalid handle / no memory */
        c->eax = 0;
    }
}

/* ------------------------------------------------------------------ */
/* MSVCR80                                                             */
/* ------------------------------------------------------------------ */

static void cr_fprintf(CPU *c)
{
    /* fprintf(stream, fmt, ...) - only ever used for diagnostics by the
     * launcher's CRT; format the first string argument and stop. */
#if WC3_DEBUG
    uint32_t fmt = arg32(c, 1);
    fprintf(stderr, "[crt] fprintf(\"%s\")\n", gstr(fmt));
#endif
    c->eax = 0;
}

/* A host FILE* is 64 bits wide on aarch64, so it cannot travel through a guest
 * register: the low half alone is not a valid pointer.  Every guest stream is
 * a 32-byte record in guest memory holding a magic value and a slot index, and
 * the slot table keeps the real stream - the same scheme the Windows host uses.
 * The record itself is opaque to the guest; it only ever hands it back. */
#define CR_FILE_MAGIC 0x47465354u      /* 'GFST' */
#define CR_FILE_SLOTS 64
static FILE *g_cr_file[CR_FILE_SLOTS];
static pthread_mutex_t g_cr_file_lock = PTHREAD_MUTEX_INITIALIZER;

static FILE *cr_file(uint32_t rec)
{
    if (!rec || !guest_ok(rec, 8) || rd32g(rec) != CR_FILE_MAGIC) return NULL;
    unsigned slot = rd32g(rec + 4);
    return slot < CR_FILE_SLOTS ? g_cr_file[slot] : NULL;
}

/* Takes ownership of `f` on success and on failure alike. */
static uint32_t cr_file_new(FILE *f)
{
    if (!f) return 0;
    pthread_mutex_lock(&g_cr_file_lock);
    for (unsigned i = 3; i < CR_FILE_SLOTS; i++) {
        if (g_cr_file[i]) continue;
        uint32_t rec = hle_alloc0(0x20);
        if (!rec) break;
        wr32g(rec, CR_FILE_MAGIC);
        wr32g(rec + 4, i);
        g_cr_file[i] = f;
        pthread_mutex_unlock(&g_cr_file_lock);
        return rec;
    }
    pthread_mutex_unlock(&g_cr_file_lock);
    fclose(f);
    return 0;
}

static void cr_file_release(uint32_t rec, unsigned slot)
{
    pthread_mutex_lock(&g_cr_file_lock);
    if (slot < CR_FILE_SLOTS && g_cr_file[slot]) g_cr_file[slot] = NULL;
    pthread_mutex_unlock(&g_cr_file_lock);
    wr32g(rec, 0);
}

static void cr_fopen(CPU *c)
{
    const char *name = gstr(arg32(c, 0)), *mode = gstr(arg32(c, 1));
    char host[512];
    win_path(name, host, sizeof host);
    FILE *f = fopen(host, mode);
    uint32_t rec = cr_file_new(f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fopen(\"%s\", \"%s\") -> %s rec=%08X\n", name, mode,
            f ? "ok" : "null", rec);
#endif
    c->eax = rec;
}

static void cr_fclose(CPU *c)
{
    uint32_t rec = arg32(c, 0);
    FILE *f = cr_file(rec);
    if (!f) { c->eax = 0xFFFFFFFFu; return; }
    unsigned slot = rd32g(rec + 4);
    int r = fclose(f);
    cr_file_release(rec, slot);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fclose(%08X) -> %d\n", rec, r);
#endif
    c->eax = (uint32_t)r;
}

static void cr_fwrite(CPU *c)
{
    uint32_t buf = arg32(c, 0), size = arg32(c, 1), nmemb = arg32(c, 2);
    FILE *f = cr_file(arg32(c, 3));
    uint64_t total = (uint64_t)size * nmemb;
    size_t r = 0;
    if (f && size && nmemb && total <= 0x7FFFFFFFu && guest_ok(buf, (uint32_t)total))
        r = fwrite((const void *)(uintptr_t)guest_host_ptr(buf), size, nmemb, f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fwrite(buf=%08X size=%u n=%u rec=%08X) -> %u\n",
            buf, size, nmemb, arg32(c, 3), (unsigned)r);
#endif
    c->eax = (uint32_t)r;
}

static void cr_fread(CPU *c)
{
    uint32_t buf = arg32(c, 0), size = arg32(c, 1), nmemb = arg32(c, 2);
    FILE *f = cr_file(arg32(c, 3));
    uint64_t total = (uint64_t)size * nmemb;
    size_t r = 0;
    if (f && size && nmemb && total <= 0x7FFFFFFFu && guest_ok(buf, (uint32_t)total))
        r = fread((void *)(uintptr_t)guest_host_ptr(buf), size, nmemb, f);
    c->eax = (uint32_t)r;
}

static void cr_fseek(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)fseek(f, (long)(int32_t)arg32(c, 1), (int)arg32(c, 2))
               : 0xFFFFFFFFu;
}

static void cr_ftell(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)ftell(f) : 0xFFFFFFFFu;
}

static void cr_fflush(CPU *c)
{
    uint32_t rec = arg32(c, 0);
    if (!rec) { c->eax = (uint32_t)fflush(NULL); return; }
    FILE *f = cr_file(rec);
    c->eax = f ? (uint32_t)fflush(f) : 0xFFFFFFFFu;
}

static void cr_feof(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)feof(f) : 0;
}

static void cr_ferror(CPU *c)
{
    FILE *f = cr_file(arg32(c, 0));
    c->eax = f ? (uint32_t)ferror(f) : 0;
}

/* fopen_s(FILE **pp, const char *name, const char *mode): same open, but the
 * result goes through an out-pointer and the return is an errno_t.  It also
 * has to be *bound*: an unknown import gets argc 0, so hle_call pops 4 bytes
 * instead of 16 and the caller's stack drifts on every call. */
static void cr_fopen_s(CPU *c)
{
    uint32_t pp = arg32(c, 0);
    const char *name = gstr(arg32(c, 1)), *mode = gstr(arg32(c, 2));
    char host[512];
    win_path(name, host, sizeof host);
    errno = 0;
    FILE *f = fopen(host, mode);
    int err = errno ? errno : 2;      /* 2 = ENOENT */
    uint32_t rec = cr_file_new(f);
#if WC3_DEBUG
    fprintf(stderr, "[crt] fopen_s(\"%s\", \"%s\") -> %s rec=%08X\n", name, mode,
            f ? "ok" : "null", rec);
#endif
    if (pp && guest_ok(pp, 4)) wr32g(pp, rec);
    c->eax = rec ? 0u : (uint32_t)err;
}

static void cr_setvbuf(CPU *c) { (void)c; c->eax = 0; }

/* _strupr(char *s): upper-cases in place and returns s.  Storm uses it on every
 * MPQ name it resolves, so an unbound import here (argc 0) leaks four bytes of
 * guest stack per call and the next epilogue returns into garbage. */
static void cr_strupr(CPU *c)
{
    uint32_t a = arg32(c, 0);
    uint32_t n = a ? guest_clamp(a, 0x100000u) : 0;
    for (uint32_t i = 0; i < n; i++) {
        char *p = (char *)(uintptr_t)guest_host_ptr(a + i);
        if (!*p) break;
        *p = (char)toupper((unsigned char)*p);
    }
    c->eax = a;
}

static void cr_strlwr(CPU *c)
{
    uint32_t a = arg32(c, 0);
    uint32_t n = a ? guest_clamp(a, 0x100000u) : 0;
    for (uint32_t i = 0; i < n; i++) {
        char *p = (char *)(uintptr_t)guest_host_ptr(a + i);
        if (!*p) break;
        *p = (char)tolower((unsigned char)*p);
    }
    c->eax = a;
}

/* strnlen(s, n): length of s, at most n.  The credits path measures a fixed
 * 0x104-byte map path with it; an unbound import returns 0, so the engine
 * treats every path as empty and the map never opens. */
static void cr_strnlen(CPU *c)
{
    uint32_t a = arg32(c, 0), max = arg32(c, 1), n = 0;
    uint32_t lim = a ? guest_clamp(a, max) : 0;
    for (; n < lim; n++) {
        const char *p = (const char *)(uintptr_t)guest_host_ptr(a + n);
        if (!*p) break;
    }
    c->eax = n;
}

/* The character classifiers return a non-zero flag, not the character, and the
 * guest compares against zero - so the exact value does not matter, but it
 * must not be 0 for a matching byte. */
static void cr_isdigit(CPU *c) { c->eax = isdigit((unsigned char)arg32(c, 0)) ? 1 : 0; }
static void cr_isalpha(CPU *c) { c->eax = isalpha((unsigned char)arg32(c, 0)) ? 1 : 0; }
static void cr_isspace(CPU *c) { c->eax = isspace((unsigned char)arg32(c, 0)) ? 1 : 0; }
/* iswspace takes a wide character (an int, not a byte).  The generic stub
 * answers 0, which reads as "this is not whitespace" for every input - a
 * plausible answer, and the wrong one exactly when the character is a space.
 * Reached from game.dll at 0x6F12C8C8 while it parses glue-screen text. */
static void cr_iswspace(CPU *c)
{
    uint32_t ch = arg32(c, 0);
    c->eax = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' ||
              ch == '\f' || ch == '\r') ? 1u : 0u;
}
static void cr_toupper(CPU *c) { c->eax = (uint32_t)toupper((int)(unsigned char)arg32(c, 0)); }
static void cr_tolower(CPU *c) { c->eax = (uint32_t)tolower((int)(unsigned char)arg32(c, 0)); }

/* Numeric conversions must not silently answer 0: the game uses atol on values
 * it just read from a file, and a 0 there turns into a bad index far away. */
static void cr_atol(CPU *c) { c->eax = (uint32_t)(int32_t)strtol(gstr(arg32(c, 0)), NULL, 10); }
/* MSVCR80's rand(), not the host's.  game.dll uses srand/rand as a
 * deterministic key generator, not as a random source: L_6F3325C0 does
 * srand(0x150B) and fills a 20-byte buffer with rand()-derived characters, and
 * L_6F332630/L_6F332A90 decode the file header with exactly that buffer.  The
 * two halves only agree if both see the same sequence, so bionic's rand()
 * (a completely different generator) makes the decoder reject every font file.
 * MSVC's is the classic LCG below; srand(1); rand() == 41. */
static uint32_t g_rand_state = 1;
static void cr_srand(CPU *c)
{
    g_rand_state = arg32(c, 0);
    c->eax = 0;
}
static void cr_rand(CPU *c)
{
    g_rand_state = g_rand_state * 214013u + 2531011u;
    c->eax = (g_rand_state >> 16) & 0x7FFFu;
}
static void cr_strtol(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    uint32_t endp = arg32(c, 1);
    int base = (int)arg32(c, 2);
    char *end = NULL;
    long v = strtol(s, &end, base ? base : 10);
    if (endp && guest_ok(endp, 4)) wr32g(endp, guest_host_va(end));
    c->eax = (uint32_t)(int32_t)v;
}

/* UTF-16 guest string -> host UTF-8.  %S and %ls carry wide strings and the
 * game builds resource paths with them; treating one as narrow reads every
 * other byte as NUL and yields a one-character name. */
static size_t fmt_wide(char *out, size_t cap, uint32_t p)
{
    size_t o = 0;
    unsigned i = 0;
    if (cap) out[0] = 0;
    if (!p) return 0;
    while (i < 4096u) {
        const uint32_t at = p + i * 2u;
        uint32_t units = guest_validate_window(at, 64u) / 2u;
        const uint32_t remaining = 4096u - i;
        if (units > remaining) units = remaining;
        const int bulk = units && guest_ok(at, units * 2u);
        const uint32_t step = units ? units : 1u;
        int stop = 0;
        for (uint32_t j = 0; j < step; j++) {
            const uint32_t unit_at = at + j * 2u;
            if (!bulk && !guest_ok(unit_at, 2)) { stop = 1; break; }
            uint32_t ch = rd16g(unit_at);
            if (!ch) { stop = 1; break; }
            char tmp[4];
            size_t n;
            if (ch < 0x80) { tmp[0] = (char)ch; n = 1; }
            else if (ch < 0x800) {
                tmp[0] = (char)(0xC0 | (ch >> 6));
                tmp[1] = (char)(0x80 | (ch & 0x3F));
                n = 2;
            } else {
                tmp[0] = (char)(0xE0 | (ch >> 12));
                tmp[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
                tmp[2] = (char)(0x80 | (ch & 0x3F));
                n = 3;
            }
            if (o + n + 1 >= cap) { stop = 1; break; }
            memcpy(out + o, tmp, n);
            o += n;
        }
        if (stop) break;
        i += step;
    }
    if (cap) out[o] = 0;
    return o;
}

/* The one formatter behind sprintf / _vsnprintf / vsprintf / _snprintf.
 *
 * The varargs live on the guest stack (or behind a guest va_list) and %s
 * carries a *guest* pointer, so the host vsnprintf cannot be called with the
 * guest's list directly.  Guest memory is mapped 1:1, so only the *position*
 * of each argument has to be walked; the conversion itself is still the
 * host's.  `ap` is the guest address of the first vararg and is advanced as
 * arguments are consumed.
 *
 * Returns the length the whole string needs (snprintf semantics) and always
 * NUL-terminates when cap is non-zero.
 *
 * _vsnprintf used to copy the format string verbatim on the theory that "the
 * boot path only formats literals".  It does not: Storm's SStrPrintf is
 * MSVCR120!_vsnprintf with a va_list, so game.dll's team-colour table ended
 * up looked up under the literal name "%s%02u", the lookup returned NULL and
 * the caller dereferenced it (6F3537FD, `mov ecx, [eax]` with eax == 0). */
static size_t guest_format(char *out, size_t cap, const char *fmt, uint32_t ap)
{
    size_t o = 0;
    if (cap) out[0] = 0;

    for (const char *p = fmt; *p; p++) {
        if (*p != '%') { if (o + 1 < cap) out[o] = *p; o++; continue; }
        p++;
        if (*p == '%') { if (o + 1 < cap) out[o] = '%'; o++; continue; }

        char spec[28];
        size_t s = 0;
        int wide = 0, i64 = 0;
        spec[s++] = '%';
        while (*p && strchr("-+ #0", *p) && s < 10) spec[s++] = *p++;
        while (*p && isdigit((unsigned char)*p) && s < 14) spec[s++] = *p++;
        if (*p == '.') {
            spec[s++] = *p++;
            while (*p && isdigit((unsigned char)*p) && s < 18) spec[s++] = *p++;
        }
        /* Length modifiers.  `I64`/`L` take an 8-byte argument; `ll` is left
         * on the 4-byte path it has always used, because every caller that
         * relies on it is formatting a 32-bit value anyway. */
        for (;;) {
            if (*p == 'l') { wide = 1; p++; if (*p == 'l') p++; }
            else if (*p == 'h') { p++; if (*p == 'h') p++; }
            else if (*p == 'L') { i64 = 1; p++; }
            else if (*p == 'I' && p[1] == '6' && p[2] == '4') { i64 = 1; p += 3; }
            else if (*p == 'I' && p[1] == '3' && p[2] == '2') { p += 3; }
            else if (*p == 'z' || *p == 'I') { p++; }
            else break;
        }
        char conv = *p;
        if (!conv) break;
        if (conv == 'S') { conv = 's'; wide = 1; }

        char tmp[1024];
        tmp[0] = 0;
        switch (conv) {
        case 's':
            if (wide) {
                fmt_wide(tmp, sizeof tmp, rd32g(ap));
            } else {
                spec[s] = 's'; spec[s + 1] = 0;
                snprintf(tmp, sizeof tmp, spec, gstr(rd32g(ap)));
            }
            ap += 4;
            break;
        case 'c':
            spec[s] = 'c'; spec[s + 1] = 0;
            snprintf(tmp, sizeof tmp, spec, (int)rd32g(ap));
            ap += 4;
            break;
        case 'd': case 'i':
            spec[s] = 'l'; spec[s + 1] = 'l'; spec[s + 2] = 'd'; spec[s + 3] = 0;
            if (i64) {
                uint64_t v = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
                snprintf(tmp, sizeof tmp, spec, (long long)(int64_t)v);
                ap += 8;
            } else {
                snprintf(tmp, sizeof tmp, spec, (long long)(int32_t)rd32g(ap));
                ap += 4;
            }
            break;
        case 'u': case 'x': case 'X': case 'o':
            spec[s] = 'l'; spec[s + 1] = 'l'; spec[s + 2] = conv; spec[s + 3] = 0;
            if (i64) {
                uint64_t v = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
                snprintf(tmp, sizeof tmp, spec, (unsigned long long)v);
                ap += 8;
            } else {
                snprintf(tmp, sizeof tmp, spec, (unsigned long long)rd32g(ap));
                ap += 4;
            }
            break;
        case 'p':
            snprintf(tmp, sizeof tmp, "%08X", rd32g(ap));
            ap += 4;
            break;
        case 'f': case 'g': case 'e': case 'E': case 'G': {
            uint64_t bits = (uint64_t)rd32g(ap) | ((uint64_t)rd32g(ap + 4) << 32);
            double d;
            memcpy(&d, &bits, sizeof d);
            ap += 8;
            spec[s] = conv; spec[s + 1] = 0;
            snprintf(tmp, sizeof tmp, spec, d);
            break;
        }
        case 'n':
            ap += 4;
            continue;
        default:
            continue;
        }
        size_t tl = strlen(tmp);
        if (cap) {
            size_t room = (o + tl < cap) ? tl : (o < cap - 1 ? cap - 1 - o : 0);
            memcpy(out + o, tmp, room);
        }
        o += tl;
    }
    if (cap) out[o < cap ? o : cap - 1] = 0;
    return o;
}

/* sprintf(char *dst, const char *fmt, ...).  cdecl, so the varargs start at
 * esp+12: return address, dst, fmt.  Without a real formatter the launcher's
 * own error text is empty and a failure reads as MessageBoxA(""). */
static void cr_sprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0);
    const char *fmt = gstr(arg32(c, 1));
    if (!dst || !fmt[0] || !guest_ok(dst, 1)) { c->eax = 0; return; }

    char out[4096];
    size_t n = guest_format(out, sizeof out, fmt, c->esp + 12);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

static void cr_strrchr(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    int ch = (int)arg32(c, 1);
    const char *p = strrchr(s, ch);
    c->eax = p ? guest_host_va(p) : 0;
}

static void cr_strstr(CPU *c)
{
    const char *hay = gstr(arg32(c, 0)), *needle = gstr(arg32(c, 1));
    if (!hay[0]) { c->eax = 0; return; }
    const char *p = strstr(hay, needle);
    c->eax = p ? guest_host_va(p) : 0;
}

/* strpbrk(s, accept).  Storm uses it to split a path on "\\/:" while it
 * formats a diagnostic (0x1501C28A).  An unimplemented import returned 0,
 * Storm stored that as the "next separator" and then read through it, which
 * is the `signal 11 at 0x21` crash - a NULL result here is not "no match" to
 * the caller, it is a pointer it will dereference. */
static void cr_strpbrk(CPU *c)
{
    const char *s = gstr(arg32(c, 0)), *accept = gstr(arg32(c, 1));
    if (!s[0] || !accept[0]) { c->eax = 0; return; }
    const char *p = strpbrk(s, accept);
    c->eax = p ? guest_host_va(p) : 0;
}

static void cr_strspn(CPU *c)
{
    c->eax = (uint32_t)strspn(gstr(arg32(c, 0)), gstr(arg32(c, 1)));
}

static void cr_strcspn(CPU *c)
{
    c->eax = (uint32_t)strcspn(gstr(arg32(c, 0)), gstr(arg32(c, 1)));
}

/* _malloc_crt/_calloc_crt: the CRT's own heap.  They must really allocate;
 * a null here is a null dereference inside the CRT a few instructions later. */
static void cr_malloc_crt(CPU *c)
{
    uint32_t n = arg32(c, 0);
    c->eax = hle_guest_alloc(n ? n : 1);
}

static void cr_fullpath(CPU *c)
{
    uint32_t buf = arg32(c, 0), path = arg32(c, 1), maxlen = arg32(c, 2);
    char host[512], posix[1024], full[1024];
    win_path(gstr(path), host, sizeof host);
    if (host[0] == '/') snprintf(posix, sizeof posix, "%s", host);
    else {
        char cwd[512];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        snprintf(posix, sizeof posix, "%s/%s", cwd, host);
    }
    /* Windows semantics: the result is absolute and drive-qualified, and the
     * game cuts it at the last backslash to find its data directory. */
    posix_to_win(posix, full, sizeof full);
#if WC3_DEBUG
    fprintf(stderr, "[path] _fullpath(\"%s\") -> \"%s\" ra=%08X\n", gstr(path), full,
            rd32g(c->esp));
#endif
    size_t len = strlen(full);
    if (!buf || !maxlen || len + 1 > maxlen || !guest_ok(buf, maxlen)) {
        c->eax = 0;
        return;
    }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), full, len + 1);
    c->eax = buf;
}

static void cr_strcpy_s(CPU *c)
{
    uint32_t dst = arg32(c, 0), cap = arg32(c, 1), src = arg32(c, 2);
    const char *s = gstr(src);
    size_t len = strlen(s);
    if (!dst || cap <= len || !guest_ok(dst, (uint32_t)len + 1)) { c->eax = 22; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(dst), s, len + 1);
    c->eax = 0;
}

/* A refused range must not look like a completed copy: the guest checks the
 * return value, not the memory, so a silent skip is a data loss that surfaces
 * far away as "the mesh is empty".  Bounded, so a systematic refusal names its
 * caller in the first few lines instead of flooding the log. */
static void cr_refuse(CPU *c, const char *fn, uint32_t dst, uint32_t src,
                      uint32_t n)
{
    static int reps;
    if (reps >= 8) return;
    reps++;
    fprintf(stderr, "[hle] %s refused dst=%08X src=%08X n=%u ra=%08X\n",
            fn, dst, src, n, rd32g(c->esp));
}

static void cr_memmove(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && src && n && guest_ok(dst, n) && guest_ok(src, n))
        memmove((void *)(uintptr_t)guest_host_ptr(dst), (void *)(uintptr_t)guest_host_ptr(src), n);
    else if (n)
        cr_refuse(c, "memmove", dst, src, n);
    c->eax = dst;
}

static void cr_memcpy(CPU *c)
{
    uint32_t dst = arg32(c, 0), src = arg32(c, 1), n = arg32(c, 2);
    if (dst && src && n && guest_ok(dst, n) && guest_ok(src, n))
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), (void *)(uintptr_t)guest_host_ptr(src), n);
    else if (n)
        cr_refuse(c, "memcpy", dst, src, n);
    c->eax = dst;
}

static void cr_memset(CPU *c)
{
    uint32_t dst = arg32(c, 0), v = arg32(c, 1), n = arg32(c, 2);
    if (dst && n && guest_ok(dst, n)) memset((void *)(uintptr_t)guest_host_ptr(dst), (int)v, n);
    else if (n)
        cr_refuse(c, "memset", dst, 0, n);
    c->eax = dst;
}

static void cr_qsort(CPU *c)
{
    uint32_t base = arg32(c, 0), n = arg32(c, 1), width = arg32(c, 2), cmp = arg32(c, 3);
    if (!base || n < 2 || !width || width > 256 || !guest_ok(base, n * width)) { c->eax = 0; return; }
    /* The comparator is lifted guest code, so every pointer handed to it has to
     * be a *guest* address.  `tmp` used to be a host stack array and the low 32
     * bits of its host address are not mapped in the guest: the comparator read
     * `[arg1]` and died at 0xdd482870.  One 256-byte guest scratch per thread,
     * owned by the CPU struct rather than a host TLS slot. */
    uint32_t tmp_guest = c->hle_tmp_guest;
    if (!tmp_guest) {
        tmp_guest = hle_alloc0(256);
        if (!tmp_guest) { c->eax = 0; return; }
        c->hle_tmp_guest = tmp_guest;
    }
    uint8_t *a = (uint8_t *)(uintptr_t)guest_host_ptr(base);
    uint8_t *tmp = (uint8_t *)(uintptr_t)guest_host_ptr(tmp_guest);
    for (uint32_t i = 1; i < n; i++) {
        memcpy(tmp, a + i * width, width);
        uint32_t j = i;
        while (j > 0) {
            uint32_t saved = c->esp;
            /* cdecl order: the last argument first, the return address last.
             * Pushing the filler first instead handed the comparator
             * (arg2, filler) and it dereferenced 0x7EFFFFF1 as a pointer. */
            push32(c, guest_host_va(a + (j - 1) * width));
            push32(c, tmp_guest);
            push32(c, 0x7EFFFFF1u);      /* return slot; never jumped to */
            dispatch(c, cmp);
            c->esp = saved;
            int32_t r = (int32_t)c->eax;
            if (r <= 0) break;
            memcpy(a + j * width, a + (j - 1) * width, width);
            j--;
        }
        memcpy(a + j * width, tmp, width);
    }
    c->eax = 0;
}

static void cr_atof(CPU *c) { c->eax = 0; c->edx = 0; }
static void cr_strtoul(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    uint32_t endp = arg32(c, 1);
    char *end = NULL;
    unsigned long v = strtoul(s, &end, (int)arg32(c, 2));
    if (endp && guest_ok(endp, 4)) wr32g(endp, guest_host_va(end));
    c->eax = (uint32_t)v;
}
static void cr_atoi(CPU *c) { c->eax = (uint32_t)atoi(gstr(arg32(c, 0))); }

/* _itoa(value, buffer, radix).  The old missing binding returned 0 without
 * touching the caller's buffer; the caller then strcat-ed uninitialized stack
 * over the profile name and corrupted the object the next call walked. */
static void cr_itoa(CPU *c)
{
    int32_t v = (int32_t)arg32(c, 0);
    uint32_t buf = arg32(c, 1);
    int radix = (int)arg32(c, 2);
    char tmp[40];
    if (radix < 2 || radix > 36 || !buf) { c->eax = 0; return; }
    char *p = tmp + sizeof tmp;
    *--p = 0;
    uint32_t mag = v < 0 ? (uint32_t)(-(int64_t)v) : (uint32_t)v;
    do {
        int d = (int)(mag % (uint32_t)radix);
        *--p = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        mag /= (uint32_t)radix;
    } while (mag);
    if (v < 0) *--p = '-';
    size_t n = strlen(p) + 1;
    if (!guest_ok(buf, (uint32_t)n)) { c->eax = 0; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(buf), p, n);
    c->eax = buf;
}

/* _vsnprintf(dst, cap, fmt, va).  The fourth argument is the guest address of
 * the first vararg - which is exactly what a 32-bit va_list *is* - so it can
 * be handed to guest_format() unchanged.  Storm calls this on every formatted
 * string it builds (6856 calls in one boot), so it has to be a real
 * formatter: see guest_format(). */
static void cr_vsnprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0), cap = arg32(c, 1), fmt = arg32(c, 2), va = arg32(c, 3);
    const char *f = gstr(fmt);
    if (!dst || !cap || !f[0]) { c->eax = 0; return; }

    char out[8192];
    size_t n = guest_format(out, sizeof out, f, va);
    uint32_t room = guest_clamp(dst, cap);
    if (room) {
        size_t w = (n < (size_t)room) ? n : (size_t)room - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, w);
        ((char *)(uintptr_t)guest_host_ptr(dst))[w] = 0;
    }
    /* _vsnprintf returns the length the string *needs*, and Storm's caller
     * branches on `ret < size` to decide whether it was truncated. */
    c->eax = (uint32_t)n;
}

static void cr_getmainargs(CPU *c)
{
    uint32_t pargc = arg32(c, 0), pargv = arg32(c, 1), penvp = arg32(c, 2);
    /* The launcher reads its command line through __argv, not only through
     * GetCommandLineA.  Passing just argv[0] makes it ignore switches such as
     * -loadfile, so the map never starts. */
    const char *cl = g_cmdline_str ? gstr(g_cmdline_str) : "";
    const char *rest = cl;
    size_t exe_len = strlen(g_exe_path_win);
    if (*rest == '"') {
        /* Windows quotes an executable path that contains spaces.  Skip the
         * quoted argv[0]; otherwise the launcher's scanner stops at the space
         * in "Warcraft 3" before it reaches any switch. */
        const char *q = strchr(rest + 1, '"');
        rest = q ? q + 1 : rest + strlen(rest);
    } else if (exe_len && !strncmp(rest, g_exe_path_win, exe_len)) {
        rest += exe_len;
    } else {
        const char *sp = strchr(rest, ' ');
        rest = sp ? sp : rest + strlen(rest);
    }
    while (*rest == ' ' || *rest == '\t') rest++;

    char args[1024];
    snprintf(args, sizeof args, "%s", rest);
    char *tok[32];
    int ntok = 0;
    for (char *p = args; *p && ntok < (int)(sizeof tok / sizeof tok[0]); ) {
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
        if (!*p) break;
        char *start;
        if (*p == '"') {
            start = ++p;
            while (*p && *p != '"') p++;
        } else {
            start = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
        }
        if (*p) *p++ = 0;
        tok[ntok++] = start;
    }

    uint32_t argv = hle_alloc0((uint32_t)(ntok + 2) * 4);
    /* __argv[0] must be the Windows form too: the launcher derives its data
     * directory by cutting argv[0] at the last backslash, and a POSIX path
     * makes the whole string the "directory" ("/data/.../war3.exe/War3.mpq"). */
    wr32g(argv, hle_guest_strdup(g_exe_path_win));
    for (int i = 0; i < ntok; i++)
        wr32g(argv + (uint32_t)(i + 1) * 4, hle_guest_strdup(tok[i]));
    wr32g(argv + (uint32_t)(ntok + 1) * 4, 0);
    if (pargc && guest_ok(pargc, 4)) wr32g(pargc, (uint32_t)(ntok + 1));
    if (pargv && guest_ok(pargv, 4)) wr32g(pargv, argv);
    if (penvp && guest_ok(penvp, 4)) wr32g(penvp, 0);
#if defined(WC3_DEBUG) || defined(WC3_DEBUG_GRAPHICS)
    fprintf(stderr, "[cmdline] __getmainargs: %s (argc=%d)\n", cl, ntok + 1);
    for (int i = 0; i < ntok; i++)
        fprintf(stderr, "[cmdline] argv[%d]=%s\n", i + 1, tok[i]);
#endif
    c->eax = 0;
}

static void cr_time64(CPU *c)
{
    uint32_t p = arg32(c, 0);
    time_t t = time(NULL);
    if (p && guest_ok(p, 8)) {
        wr32g(p, (uint32_t)t);
        wr32g(p + 4, (uint32_t)((uint64_t)t >> 32));
    }
    c->eax = (uint32_t)t;
    c->edx = (uint32_t)((uint64_t)t >> 32);
}

static void cr_ctime64(CPU *c)
{
    uint32_t p = arg32(c, 0);
    time_t t = 0;
    if (p && guest_ok(p, 8)) t = (time_t)(((uint64_t)rd32g(p + 4) << 32) | rd32g(p));
    else t = time(NULL);
    char buf[32];
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(buf, sizeof buf, "%a %b %d %H:%M:%S %Y\n", &tm);
    c->eax = hle_guest_strdup(buf);
}

/* ---- guest threads -------------------------------------------------- */
/*
 * game.dll starts worker threads during GameMain, and the launcher treats a
 * NULL handle as a fatal error, so this cannot stay a stub.  Each guest thread
 * gets its own CPU, stack and TEB from the fixed arenas in host.h and runs the
 * lifted code through the same dispatcher as the main thread.
 */

typedef struct GThread {
    int          used;
    uint32_t     guest_id;
    uint32_t     handle;          /* Win32 thread handle returned by CreateThread */
    uint32_t     teb, stack_base, stack_size;
    uint32_t     start, arg;
    pthread_t    host;
    volatile int running;
    uint32_t     exit_code;
#if WC3_DEBUG && WC3_DEBUG_HLE
    CPU             *cpu;
    volatile uint32_t last_target, last_eip, last_esp, last_ebp;
    volatile uint32_t dispatch_count;
    volatile uint32_t wait_ra, wait_h0, wait_h1;
    volatile int wait_active;
#endif
} GThread;

static GThread g_threads[GUEST_THREAD_MAX];
static pthread_mutex_t g_thread_lock = PTHREAD_MUTEX_INITIALIZER;
static uint32_t g_next_thread_id = 0x1000;

/* Thread handles are looked up by the Win32 handle stored in the arena slot.
 * A slot stays reserved after the thread exits (used is never cleared), so the
 * pointer cannot be recycled underneath a waiter. */
static struct GThread *guest_thread_get(uint32_t h)
{
    struct GThread *found = NULL;
    if (!h) return NULL;
    pthread_mutex_lock(&g_thread_lock);
    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        GThread *t = &g_threads[i];
        if (t->used && __atomic_load_n(&t->handle, __ATOMIC_ACQUIRE) == h) {
            found = t;
            break;
        }
    }
    pthread_mutex_unlock(&g_thread_lock);
    return found;
}

static int guest_thread_is_done(struct GThread *t)
{
    if (!t) return 1;
    return !__atomic_load_n(&t->running, __ATOMIC_ACQUIRE);
}

/* WaitForSingleObject on a thread handle.  The handle is signalled when the
 * guest thread returns, so this must actually wait instead of reporting every
 * unknown handle as WAIT_OBJECT_0.  INFINITE is capped like the other waits.
 *
 * The wait used to poll the flag with usleep(1000), which is up to
 * WAIT_CAP_MS worth of syscalls per wait and reports completion up to 1 ms
 * late.  One condition variable broadcast by the exiting thread under the same
 * lock the waiter holds while re-checking wakes it exactly; exits are rare, so
 * a single global wake is cheaper than per-thread plumbing. */
static pthread_mutex_t g_thread_wait_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_thread_wait_cv;
static pthread_once_t  g_thread_wait_once = PTHREAD_ONCE_INIT;
static int             g_thread_wait_mono;

static void thread_wait_init(void)
{
    g_thread_wait_mono = hle_wait_cond_init(&g_thread_wait_cv) > 0;
}

/* Publish the exit and wake every waiter while holding the same lock, so a
 * waiter that already checked the flag cannot miss the transition. */
static void guest_thread_signal_exit(struct GThread *t)
{
    pthread_once(&g_thread_wait_once, thread_wait_init);
    pthread_mutex_lock(&g_thread_wait_lock);
    __atomic_store_n(&t->running, 0, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&g_thread_wait_cv);
    pthread_mutex_unlock(&g_thread_wait_lock);
}

static int guest_thread_wait(struct GThread *t, int32_t ms)
{
    if (!t) return 1;
    if (ms < 0 || ms > WAIT_CAP_MS) ms = WAIT_CAP_MS;
    if (guest_thread_is_done(t)) return 1;
    if (ms == 0) return 0;

    pthread_once(&g_thread_wait_once, thread_wait_init);
    struct timespec deadline;
    hle_wait_deadline(g_thread_wait_mono, (uint32_t)ms, &deadline);
    pthread_mutex_lock(&g_thread_wait_lock);
    while (!guest_thread_is_done(t)) {
        if (pthread_cond_timedwait(&g_thread_wait_cv, &g_thread_wait_lock,
                                   &deadline) == ETIMEDOUT)
            break;
    }
    int done = guest_thread_is_done(t);
    pthread_mutex_unlock(&g_thread_wait_lock);
    return done;
}

static void teb_init_local(CPU *c, uint32_t teb, uint32_t stack_base,
                           uint32_t stack_size, uint32_t tid)
{
    memset((void *)(uintptr_t)guest_host_ptr(teb), 0, 0x1000);
    wr32g(teb + 0x00, 0xFFFFFFFFu);              /* SEH chain end */
    wr32g(teb + 0x04, stack_base + stack_size);  /* StackBase */
    wr32g(teb + 0x08, stack_base);               /* StackLimit */
    wr32g(teb + 0x18, teb);                      /* self */
    wr32g(teb + 0x20, 1234);                     /* process id */
    wr32g(teb + 0x24, tid);                      /* thread id */
    wr32g(teb + 0x34, 0);                        /* LastErrorValue */
    c->fs_base = teb;
    c->fs = 0x53;
    c->ds = c->es = c->ss = 0x2B;
    c->cs = 0x23;
}

#if WC3_DEBUG && WC3_DEBUG_HLE
/* Live CPU state is published as plain scalars for the watchdog.  Keeping a
 * global `CPU *` here and dereferencing it from the watchdog thread would
 * break the `restrict` contract of the lifted functions. */

/* Called by the active boot dispatcher for every guest target.  Keep this
 * separate from wc3_dispatch_watch(), whose old-tree probes are far too heavy
 * to run on every dispatch. */
void wc3_watch_dispatch(CPU *c, uint32_t target)
{
    if (g_self_thread) {
        g_self_thread->cpu = c;
        /* A new dispatch means the thread left whatever HLE wait it was in;
         * the next wait will set this again. */
        g_self_thread->wait_active = 0;
        g_self_thread->last_target = target;
        g_self_thread->last_eip = c->eip;
        g_self_thread->last_esp = c->esp;
        g_self_thread->last_ebp = c->ebp;
        g_self_thread->dispatch_count++;
    } else {
        g_main_wait_active = 0;
        g_main_last_target = target;
        g_main_last_eip = c->eip;
        g_main_last_esp = c->esp;
        g_main_last_ebp = c->ebp;
        g_main_dispatch_count++;
    }
}

static void watch_note_wait(uint32_t ra, uint32_t h0, uint32_t h1, int active)
{
    if (g_self_thread) {
        g_self_thread->wait_ra = ra;
        g_self_thread->wait_h0 = h0;
        g_self_thread->wait_h1 = h1;
        g_self_thread->wait_active = active;
    } else {
        g_main_wait_ra = ra;
        g_main_wait_h0 = h0;
        g_main_wait_h1 = h1;
        g_main_wait_active = active;
    }
}

int wc3_watch_state_get(uint32_t gid, Wc3WatchState *out)
{
    if (!out) return 0;
    memset(out, 0, sizeof *out);
    out->gid = gid;

    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        GThread *t = &g_threads[i];
        if (!t->used || t->guest_id != gid) continue;
        out->valid = 1;
        out->running = t->running;
        out->exit_code = t->exit_code;
        out->last_target = t->last_target;
        out->last_eip = t->last_eip;
        out->last_esp = t->last_esp;
        out->last_ebp = t->last_ebp;
        out->dispatch_count = t->dispatch_count;
        out->wait_active = t->wait_active;
        out->wait_ra = t->wait_ra;
        out->wait_h0 = t->wait_h0;
        out->wait_h1 = t->wait_h1;
        return 1;
    }

    /* The main guest thread has no GThread slot; boot_probe.c assigns it TEB
     * id 5678 and the watchdog keeps its state in the g_main_* globals. */
    if (gid == 5678u) {
        out->valid = 1;
        out->main_thread = 1;
        out->running = 1;
        out->last_target = g_main_last_target;
        out->last_eip = g_main_last_eip;
        out->last_esp = g_main_last_esp;
        out->last_ebp = g_main_last_ebp;
        out->dispatch_count = g_main_dispatch_count;
        out->wait_active = g_main_wait_active;
        out->wait_ra = g_main_wait_ra;
        out->wait_h0 = g_main_wait_h0;
        out->wait_h1 = g_main_wait_h1;
        return 1;
    }
    return 0;
}

static int hang_watch_enabled(void)
{
    if (getenv("WC3_HANG_WATCH")) return 1;
    const char *dir = getenv("WC3_DATA_DIR");
    char trigger[1200];
    snprintf(trigger, sizeof trigger, "%s/hang_watch_on",
             (dir && *dir) ? dir : ".");
    return access(trigger, F_OK) == 0;
}

/* The last 64 HLE entries are a global ring, so a stall dump shows which host
 * calls the guest made immediately before it stopped dispatching.  This is
 * cheaper than hle_android_report() and does not reset the call counters. */
static void hle_dump_ring(const char *why)
{
    fprintf(stderr, "[hle] ring %s len=%u\n", why, g_ring_len);
    for (unsigned i = 0; i < g_ring_len; i++) {
        unsigned p = (g_ring_pos + HLE_RING - g_ring_len + i) % HLE_RING;
        fprintf(stderr, "[hle]   %s ra=%08X esp=%08X\n",
                g_ring[p].name, g_ring[p].ra, g_ring[p].esp);
    }
}

static void *hang_watch_proc(void *arg)
{
    (void)arg;
    /* 30 minutes at 2 s.  The previous 3-minute window expired before the
     * player reached the save dialog, leaving the hang with no state at all. */
    uint32_t prev_main_n = 0;
    int stalled = 0;
    for (int i = 0; i < 900; i++) {
        usleep(2000000);
        uint32_t mn = __atomic_load_n(&g_main_dispatch_count, __ATOMIC_RELAXED);
        if (mn == prev_main_n) stalled++; else { stalled = 0; prev_main_n = mn; }
        const char *mn_name = hle_describe(g_main_last_target);
        if (stalled == 5 && !g_main_wait_active) {
            fprintf(stderr, "[watch] STALL t=%u n=%u pc=%08X last=%08X(%s) "
                            "esp=%08X ebp=%08X\n",
                    hle_now_ms(), mn, g_main_last_eip, g_main_last_target,
                    mn_name[0] ? mn_name : "-", g_main_last_esp, g_main_last_ebp);
            hle_dump_ring("main stall");
        }
        fprintf(stderr, "[watch] t=%u main last=%08X(%s) pc=%08X eip=%08X esp=%08X "
                        "ebp=%08X n=%u wait=%d ra=%08X h0=%08X h1=%08X stall=%d\n",
                hle_now_ms(), g_main_last_target, mn_name[0] ? mn_name : "-",
                g_main_last_eip,
                g_main_last_eip, g_main_last_esp, g_main_last_ebp, mn,
                g_main_wait_active, g_main_wait_ra, g_main_wait_h0,
                g_main_wait_h1, stalled);
        for (int j = 0; j < GUEST_THREAD_MAX; j++) {
            GThread *t = &g_threads[j];
            if (!t->used) continue;
            const char *tn = hle_describe(t->last_target);
            fprintf(stderr, "[watch] gid=%u run=%d last=%08X(%s) pc=%08X eip=%08X "
                            "esp=%08X ebp=%08X n=%u wait=%d ra=%08X "
                            "h0=%08X h1=%08X\n",
                    t->guest_id, t->running, t->last_target, tn[0] ? tn : "-",
                    t->last_eip,
                    t->last_eip, t->last_esp, t->last_ebp, t->dispatch_count,
                    t->wait_active, t->wait_ra, t->wait_h0, t->wait_h1);
        }
    }
    return NULL;
}

static void hang_watch_start(void)
{
    static int started;
    if (started || !hang_watch_enabled()) return;
    started = 1;
    /* The generated dispatcher only calls wc3_dispatch_watch() when this is
     * set.  Without it the watchdog cannot see a guest EIP at all. */
    g_dispatch_diag = 1;
    pthread_t th;
    if (pthread_create(&th, NULL, hang_watch_proc, NULL) == 0)
        pthread_detach(th);
}
#endif

static void *guest_thread_proc(void *p)
{
    GThread *t = (GThread *)p;
#if WC3_DEBUG
    g_self_thread = t;
#endif
#if WC3_DEBUG && WC3_DEBUG_PERF
    /* Guest threads have no Win32 name, so the profiler would otherwise show
     * every one of them as Thread-8.  Keep the numeric guest id in the name:
     * it survives the 15-byte kernel limit and can be matched with the
     * CreateThread diagnostics when an address alone is ambiguous. */
    char trace_name[16];
    snprintf(trace_name, sizeof trace_name, "wc3-guest-%u", t->guest_id);
    WC3_TRACE_THREAD_NAME(trace_name);
#endif

    CPU c;
    memset(&c, 0, sizeof c);
    /* Lifted functions take `CPU *restrict c`.  Guest memory occupies one
     * host window; the host CPU object must stay outside it, otherwise a guest
     * write could alias the CPU state and the restrict promise would be false.
     * This is a startup invariant, not a hint. */
    if (guest_host_contains(&c)) abort();
    cpu_x87_init_thread(&c);
    c.esp = t->stack_base + t->stack_size - 0x100;
    teb_init_local(&c, t->teb, t->stack_base, t->stack_size, t->guest_id);
#if WC3_DEBUG && WC3_DEBUG_HLE
    t->cpu = &c;
#endif

    /* `call start(arg)`: the argument goes first, then the return address. */
    push32(&c, t->arg);
    push32(&c, 0x7EFFFFF0u);
    dispatch(&c, t->start);
    t->exit_code = c.eax;
    guest_thread_signal_exit(t);
#if WC3_DEBUG && WC3_DEBUG_HLE
    t->cpu = NULL;
#endif
#if WC3_DEBUG
    g_self_thread = NULL;
#endif
    return NULL;
}

/* Shared by CreateThread and _beginthreadex.  Returns a guest handle, or 0 on
 * failure, which is the Win32 failure value for both. */
static uint32_t guest_thread_spawn(uint32_t start, uint32_t arg, uint32_t flags,
                                   uint32_t thrdaddr, const char *who)
{
    (void)flags;   /* CREATE_SUSPENDED is not modelled; the thread starts now */

    GThread *t = NULL;
    pthread_mutex_lock(&g_thread_lock);
    for (int i = 0; i < GUEST_THREAD_MAX; i++) {
        if (!g_threads[i].used) {
            t = &g_threads[i];
            memset(t, 0, sizeof *t);
            t->used = 1;
            t->guest_id = g_next_thread_id;
            g_next_thread_id += 4;
            t->teb = GUEST_THREAD_TEB_BASE + (uint32_t)i * 0x1000u;
            t->stack_base = GUEST_THREAD_STACK_BASE +
                            (uint32_t)i * GUEST_THREAD_STACK_SIZE;
            t->stack_size = GUEST_THREAD_STACK_SIZE;
            t->start = start;
            t->arg = arg;
            t->exit_code = 0x103u;   /* STILL_ACTIVE */
            __atomic_store_n(&t->running, 1, __ATOMIC_RELEASE);
            break;
        }
    }
    pthread_mutex_unlock(&g_thread_lock);

    if (!t) {
        fprintf(stderr, "[hle] %s: thread arena exhausted\n", who);
        return 0;
    }
    if (!guest_map(t->teb, 0x1000) ||
        !guest_map(t->stack_base, t->stack_size)) {
        fprintf(stderr, "[hle] %s: cannot map the thread arena\n", who);
        t->used = 0;
        return 0;
    }
    if (pthread_create(&t->host, NULL, guest_thread_proc, t) != 0) {
        fprintf(stderr, "[hle] %s: pthread_create failed\n", who);
        t->used = 0;
        return 0;
    }
    if (thrdaddr && guest_ok(thrdaddr, 4)) wr32g(thrdaddr, t->guest_id);

    uint32_t h = gh_new_sync();
    __atomic_store_n(&t->handle, h, __ATOMIC_RELEASE);
#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
    sync_trace_mark(h, SYNC_TRACE_THREAD, t->guest_id);
    SYNC_TRACE("CreateThread(%s start=%08X arg=%08X) -> h=%08X gid=%u "
               "tid=%lu\n", who, start, arg, h, t->guest_id, SYNC_TID);
#endif
#if WC3_DEBUG
    fprintf(stderr, "[hle] %s(start=%08X arg=%08X) -> h=%08X gid=%u tid=%lu\n",
            who, start, arg, h, t->guest_id, (unsigned long)t->host);
#endif
    return h;
}

static void h_create_thread(CPU *c)
{
    c->eax = guest_thread_spawn(arg32(c, 2), arg32(c, 3), arg32(c, 4),
                                arg32(c, 5), "CreateThread");
}

/* ---- critical sections ---------------------------------------------- */
/*
 * With real worker threads a no-op lock lets them corrupt shared state, so the
 * guest's CRITICAL_SECTION address is mapped to a recursive pthread mutex.
 * The mapping is kept in a side table rather than in the guest's 24 bytes: the
 * guest owns that memory and writing a host pointer into it would break as
 * soon as the CRT initialises the structure itself.
 *
 * CP-3: the table itself lives in cs_table.c — direct-mapped, lock-free on the
 * lookup path, so Enter/Leave no longer take a global lock or scan.
 */
static void h_init_cs(CPU *c) { (void)wc3_cs_get(arg32(c, 0), 1); c->eax = 0; }
static void h_delete_cs(CPU *c)
{
    /* The address keeps its mutex: entries are never removed, so a racing
     * lookup cannot touch freed memory.  Windows only releases the object's
     * resources here; the next InitializeCriticalSection on the same address
     * reuses the (unlocked) mutex. */
    (void)c;
}
static void h_enter_cs(CPU *c)
{
    pthread_mutex_t *m = wc3_cs_get(arg32(c, 0), 1);
    if (m) pthread_mutex_lock(m);
}
static void h_leave_cs(CPU *c)
{
    pthread_mutex_t *m = wc3_cs_get(arg32(c, 0), 0);
    if (m) pthread_mutex_unlock(m);
}

static void cr_beginthreadex(CPU *c)
{
    c->eax = guest_thread_spawn(arg32(c, 2), arg32(c, 3), arg32(c, 4),
                                arg32(c, 5), "_beginthreadex");
}

static void cr_initterm(CPU *c)
{
    uint32_t first = arg32(c, 0), last = arg32(c, 1);
    extern void dispatch(CPU *c, uint32_t target);
#if WC3_DEBUG
    unsigned n = 0;
#endif
    for (uint32_t p = first; p < last; p += 4) {
        uint32_t fn = rd32g(p);
        if (!fn) continue;
        uint32_t saved = c->esp;
        push32(c, 0x7EFFFFF0u);
        dispatch(c, fn);
        c->esp = saved;
#if WC3_DEBUG
        n++;
#endif
    }
#if WC3_DEBUG
    fprintf(stderr, "[hle] _initterm(%08X..%08X): %u initialisers\n", first, last, n);
#endif
    c->eax = 0;
}

static void cr_exit(CPU *c)
{
    fprintf(stderr, "[hle] exit(%d)\n", (int)arg32(c, 0));
    hle_android_report();
    /* The CRT exit is the normal path after the game shuts down.  Paths that
     * call wc3_crash_emit() already include the log in their report. */
    wc3_crash_export_log();
    _exit(0);
}

static void cr_cexit(CPU *c) { (void)c; }

static void cr_xcpt_filter(CPU *c) { c->eax = 1; }
static void cr_amsg_exit(CPU *c)
{
    fprintf(stderr, "[hle] _amsg_exit(%u)\n", arg32(c, 0));
    hle_android_report();
    wc3_crash_export_log();
    _exit(4);
}
static void cr_purecall(CPU *c)
{
    fprintf(stderr, "[hle] _purecall at ra=%08X\n", rd32g(c->esp));
    abort();
}
static void cr_invoke_watson(CPU *c)
{
    fprintf(stderr, "[hle] _invoke_watson at ra=%08X\n", rd32g(c->esp));
    hle_android_report();
    wc3_crash_export_log();
    _exit(5);
}

static void cr_controlfp(CPU *c) { c->eax = 0x0008001Fu; }
static void cr_controlfp_s(CPU *c)
{
    uint32_t cur = arg32(c, 0);
    if (cur && guest_ok(cur, 4)) wr32g(cur, 0x0008001Fu);
    c->eax = 0;
}
static void cr_clearfp(CPU *c) { c->eax = 0; }

/* Pop an x87 value and view it as a host double.  The x87 slot stores the
 * native double directly. */
static double fpop_f64(CPU *c)
{
    return fpop(c);
}

static void cr_cisqrt(CPU *c)
{
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(sqrt(x)));
}
static void cr_cilog10(CPU *c)
{
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(log10(x)));
}
static void cr_cipow(CPU *c)
{
    double y = fpop_f64(c);
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(pow(x, y)));
}
/* _CIfmod is the compiler's internal fmod: both operands come off the x87
 * stack and the result goes back onto it, so a stub that only sets eax leaves
 * ST(0) holding whatever the previous calculation left there - the same
 * failure mode as ceil() at line 3071.  game.dll calls it from 0x6F1BEEBF. */
static void cr_cifmod(CPU *c)
{
    double y = fpop_f64(c);
    double x = fpop_f64(c);
    fpush(c, x87_from_f64(fmod(x, y)));
}
/* _CIatan2 is the compiler's x87 atan2, not a cdecl function: the caller
 * leaves y in ST(1) and x in ST(0), and fpatan replaces them with
 * atan2(ST(1), ST(0)).  Reading stack arguments here returns whatever the
 * caller happened to leave above the return address and leaves the two x87
 * inputs on the stack, which corrupts every later slerp that uses it. */
static void cr_ciatan2(CPU *c)
{
    double x = fpop_f64(c);
    double y = fpop_f64(c);
    fpush(c, x87_from_f64(atan2(y, x)));
}

/* MSVCR80's ordinary math functions take their arguments on the *stack*
 * (cdecl, 8 bytes each) and return the result on the x87 stack, not in eax.
 * The generic stub answers "0 in eax" and leaves ST(0) holding whatever the
 * previous calculation left there, and that is not harmless: game.dll calls
 * ceil() while formatting a movie path, and the garbage it got back made it
 * hand Storm the bare format "%sMovies\%s.mpg" as a file name. */
static double cr_arg_f64(CPU *c, unsigned n)
{
    uint64_t bits = (uint64_t)rd32g(c->esp + 4 + n * 8)
                  | ((uint64_t)rd32g(c->esp + 8 + n * 8) << 32);
    double d;
    memcpy(&d, &bits, sizeof d);
    return d;
}

#define CR_MATH1(fn, expr)                                              \
    static void cr_f64_##fn(CPU *c)                                     \
    {                                                                   \
        double x = cr_arg_f64(c, 0);                                    \
        fpush(c, x87_from_f64(expr));                                   \
    }
#define CR_MATH2(fn, expr)                                              \
    static void cr_f64_##fn(CPU *c)                                     \
    {                                                                   \
        double x = cr_arg_f64(c, 0), y = cr_arg_f64(c, 1);              \
        fpush(c, x87_from_f64(expr));                                   \
    }

CR_MATH1(ceil,  ceil(x))
CR_MATH1(floor, floor(x))
CR_MATH1(fabs,  fabs(x))
CR_MATH1(sqrt,  sqrt(x))
CR_MATH1(sin,   sin(x))
CR_MATH1(cos,   cos(x))
CR_MATH1(tan,   tan(x))
CR_MATH1(asin,  asin(x))
CR_MATH1(acos,  acos(x))
CR_MATH1(atan,  atan(x))
CR_MATH1(exp,   exp(x))
CR_MATH1(log,   log(x))
CR_MATH1(log10, log10(x))
CR_MATH2(pow,   pow(x, y))
CR_MATH2(fmod,  fmod(x, y))
CR_MATH2(atan2, atan2(x, y))

static void cr_ismbblead(CPU *c) { (void)c; c->eax = 0; }

/* --- CRT pieces reached on only a few paths, but reached hard --- */

/* malloc: 13 916 calls in one probe run, every one of them returning 0.  The
 * game's own allocator is the CRT statically linked into game.dll; only a few
 * internal paths import this one, and a null from it becomes a null
 * dereference or a "failed to allocate" dialog immediately. */
static void cr_malloc(CPU *c)
{
    uint32_t n = arg32(c, 0);
    c->eax = hle_guest_alloc(n ? n : 1);
}
