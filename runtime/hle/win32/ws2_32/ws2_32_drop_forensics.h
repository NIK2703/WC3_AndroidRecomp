/* §12 drop forensics: name the zero, not the symptom.
 *
 * The 2026-12-14 LAN runs proved that the network-down flag is not the only
 * way the send path can fail, and that the previous counter set could not
 * separate the remaining causes.  The corpus gives an exact, closed list of
 * the places that return 0 on the path
 *
 *     pump 6F09D730 -> 6F0A22C0 -> 6F998B20 -> 6F998B7B -> 6F998BB8
 *                                                          -> 6F998DEC -> 0
 *
 *   Z1  6F0A2300  the connection has no dispatch hook ([conn+0x3C] == 0)
 *   Z2  6F998B20  the network-down flag [0x6FCFC9FC] is set
 *   Z3  6F998BB8  the key in [conn+0x40] is not in the registry 0x6FD77BD8
 *   Z4  6F998BB8  the sink 6F99B870 returned something other than 2
 *                 (it returns 0 immediately when [node+0x54] != 0)
 *
 * Three of the four are reached by a rewritten tail that publishes a host
 * pointer, and the other two by an indirect call/jump that keeps its guest VA,
 * so both probe paths already exist and nothing here needs a probe on ordinary
 * dispatch().  Z1 is the exception and is diagnosed from the teardown record:
 * 6F0A2300 is entered with WC3_DIRECT_TAIL_BARE, which publishes nothing (see
 * the verdict in ws2_drop_report).
 *
 * Where Z4 is read matters.  6F998BB8 removes the node from the registry
 * (6F99DF30) *before* it jumps to 6F998DEC, so a read of [node+0x54] taken at
 * DEC or at print time reads an object that is already gone: the 2026-12-14
 * run7 reported abort=49407845, and the same record's op=0/olen=0 cannot both
 * be true of a live message (the sink dispatches opcodes 0x1D..0x4C and the
 * failing send carried 9 bytes).  Z4 is therefore sampled at the sink entry
 * 6F99B870, the last instant the object is alive and unmodified, and the sample
 * is copied into globals there -- the report prints the copy, not a re-read.
 * Those reads are no less safe than the guest's own next two instructions: the
 * sink's first act is to dereference [arg1] and [obj+0x54], so a probe that
 * does the same cannot fault where the guest would not.
 *
 * Everything else that could fault (the node and connection objects are heap
 * pointers) is read at print time, under the HLE lock, through the page map --
 * never in the dispatcher.
 *
 * Output is bounded to WS2_DROP_EVENTS records plus one summary line; the
 * dispatcher takes no host lock and touches no stdio.
 * ------------------------------------------------------------------ */
#ifndef WC3_HLE_WS2_32_DROP_FORENSICS_H
#define WC3_HLE_WS2_32_DROP_FORENSICS_H

/* Repeated even though every include site is already inside a WC3_DEBUG_NET
 * block: the release-hygiene scan judges each stderr site by its lexical
 * guard, and a header that only looks gated at the include site is a hole. */
#if WC3_DEBUG && WC3_DEBUG_NET

#if defined(__GNUC__) || defined(__clang__)
#define WS2_DROP_WEAK __attribute__((weak))
#else
#define WS2_DROP_WEAK
#endif

/* Weak for the same reason as the ladder: the T0 ws2_32_hle test links this
 * translation unit without the corpus, and there every pointer is 0. */
WS2_DROP_WEAK void L_6F0A2300(CPU *c);
WS2_DROP_WEAK void L_6F998B20(CPU *c);
WS2_DROP_WEAK void L_6F998B7B(CPU *c);
WS2_DROP_WEAK void L_6F998BB8(CPU *c);
WS2_DROP_WEAK void L_6F998DEC(CPU *c);
WS2_DROP_WEAK void L_6F99B870(CPU *c);
WS2_DROP_WEAK void L_6F09D7B3(CPU *c);
WS2_DROP_WEAK void L_6F09D000(CPU *c);

/* Registry 0x6FD77BD8: [0x6FD77BCC] is the id counter, [0x6FD77C10] the list
 * head, and a node is {next at +8, key at +0xC}. */
#define WS2_DROP_REG_COUNT 0x6FD77BCCu
#define WS2_DROP_REG_HEAD  0x6FD77C10u

enum {
    WS2_DROP_SEND = 1,   /* Z1 exit, L_6F0A2300 */
    WS2_DROP_DEC,        /* result, L_6F998DEC */
    WS2_DROP_SINK,       /* message guard, L_6F99B870 */
    WS2_DROP_TEAR,       /* teardown request, L_6F09D7B3 */
    WS2_DROP_CLOSE,      /* closesocket, L_6F09D000 */
    WS2_DROP_STATE,      /* observed change of the bound objects */
};

typedef struct {
    uint32_t t;          /* millisecond stamp, written last with release */
    uint32_t kind;
    uint32_t a, b, c, d, e, f, g, h;
    uint32_t ch[3];      /* logical callers, from CPU.disp_chain */
} Ws2DropEvt;

#define WS2_DROP_EVENTS 24u
#define WS2_DROP_STATES 12u

static Ws2DropEvt g_drop_ev[WS2_DROP_EVENTS];
static _Atomic unsigned g_drop_ev_pos;
static _Atomic uint32_t g_drop_c_send, g_drop_c_b20, g_drop_c_b7b,
    g_drop_c_bb8, g_drop_c_dec, g_drop_c_dec0, g_drop_c_tear,
    g_drop_c_close, g_drop_c_sink, g_drop_c_sink_guard;
static _Atomic uint32_t g_drop_conn_hint, g_drop_node_hint;
static _Atomic uint32_t g_drop_dec_fail_seq;

typedef struct {
    uint32_t va;
    void (*fn)(CPU *);
    uint8_t kind;        /* 0 = count only, otherwise WS2_DROP_* */
    uint8_t which;       /* counter index for count-only sites */
} Ws2DropSite;

enum { WS2_DROP_CNT_B20 = 0, WS2_DROP_CNT_B7B, WS2_DROP_CNT_BB8 };

static const Ws2DropSite g_drop_sites[] = {
    { 0x6F998B20u, L_6F998B20, 0, WS2_DROP_CNT_B20 },
    { 0x6F998B7Bu, L_6F998B7B, 0, WS2_DROP_CNT_B7B },
    { 0x6F998BB8u, L_6F998BB8, 0, WS2_DROP_CNT_BB8 },
    { 0x6F0A2300u, L_6F0A2300, WS2_DROP_SEND, 0 },
    { 0x6F998DECu, L_6F998DEC, WS2_DROP_DEC, 0 },
    { 0x6F99B870u, L_6F99B870, WS2_DROP_SINK, 0 },
    { 0x6F09D7B3u, L_6F09D7B3, WS2_DROP_TEAR, 0 },
    { 0x6F09D000u, L_6F09D000, WS2_DROP_CLOSE, 0 },
};
#define WS2_DROP_SITES (sizeof g_drop_sites / sizeof g_drop_sites[0])

/* Lock-free push.  The stamp goes in last so a reader never prints a record
 * that is still being filled; a slot whose stamp is 0 is skipped. */
static void ws2_drop_push(uint32_t kind, uint32_t a, uint32_t b, uint32_t c,
                          uint32_t d, uint32_t e, uint32_t f, uint32_t g,
                          const CPU *cpu, uint32_t esp_value)
{
    unsigned pos = atomic_fetch_add_explicit(&g_drop_ev_pos, 1u,
                                             memory_order_relaxed);
    Ws2DropEvt *ev = &g_drop_ev[pos % WS2_DROP_EVENTS];
    ev->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ev->kind = kind;
    ev->a = a; ev->b = b; ev->c = c; ev->d = d;
    ev->e = e; ev->f = f; ev->g = g;
    /* The tail shares the caller's frame, so esp still points at the return
     * address of the call that entered the whole chain. */
    ev->h = esp_value;
    unsigned depth = cpu ? (unsigned)cpu->disp_depth : 0u;
    unsigned slot = depth % WS2_GCALL_DEPTH;
    for (unsigned i = 0; i < 3u; i++)
        ev->ch[i] = cpu ? cpu->disp_chain[(slot + WS2_GCALL_DEPTH - 1u - i) %
                                          WS2_GCALL_DEPTH] : 0u;
    __atomic_store_n(&ev->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

/* Z1: the connection had no hook, so the guest never reached the sink. */
static void ws2_drop_send(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_send, 1u, memory_order_relaxed);
    uint32_t len = 0u, pbuf = 0u;
    if (ws2_trace_in_stack(c->ebp + 0x18u) && !(c->ebp & 3u)) {
        pbuf = wc3_legacy_rd32g(c->ebp + 0x08u);
        len = wc3_legacy_rd32g(c->ebp + 0x0Cu);
    }
    ws2_drop_push(WS2_DROP_SEND, c->esi, len, pbuf, 0u, 0u, 0u, 0u, c,
                  c->esp);
}

/* Defined with the sink probe below; the failing DEC latches that sample. */
static void ws2_drop_sink_latch(uint32_t conn);

/* Result of the send hook.  `[ebp+0x14]` holds the registry node on a hit and
 * 0 on a miss (6F998BB8 overwrites its own argument), `esi` the sink result.
 * The node has already been removed from the registry by the time this frame
 * runs, so nothing here may use it as an object -- only its address. */
static void ws2_drop_dec(CPU *c)
{
    uint32_t dec_no = atomic_fetch_add_explicit(&g_drop_c_dec, 1u,
                                                memory_order_relaxed) + 1u;
    if (c->ebx == 0u) {
        atomic_fetch_add_explicit(&g_drop_c_dec0, 1u, memory_order_relaxed);
        atomic_store_explicit(&g_drop_dec_fail_seq, dec_no,
                              memory_order_release);
    }
    uint32_t node = 0u, len = 0u, conn = 0u, pbuf = 0u;
    if (ws2_trace_in_stack(c->ebp + 0x24u) && !(c->ebp & 3u)) {
        conn = wc3_legacy_rd32g(c->ebp + 0x08u);
        node = wc3_legacy_rd32g(c->ebp + 0x14u);
        pbuf = wc3_legacy_rd32g(c->ebp + 0x18u);
        len = wc3_legacy_rd32g(c->ebp + 0x1Cu);
    }
    if (c->ebx == 0u) ws2_drop_sink_latch(conn);
    if (conn)
        atomic_store_explicit(&g_drop_conn_hint, conn, memory_order_relaxed);
    if (node)
        atomic_store_explicit(&g_drop_node_hint, node, memory_order_relaxed);
    ws2_drop_push(WS2_DROP_DEC, c->ebx, c->esi, node, len, conn, pbuf, 0u,
                  c, c->esp);
}

/* The pump took the "send failed" branch and is about to call [conn+vt+0x24]
 * (6F09CE90) and then close.  `esi` still holds the connection here and `ebp`
 * is still the pump's frame, so its arguments -- the buffer and the byte count
 * it wanted to send -- are readable: that is the send that failed. */
static void ws2_drop_tear(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_tear, 1u, memory_order_relaxed);
    uint32_t buf = 0u, want = 0u;
    if (ws2_trace_in_stack(c->ebp + 0x14u) && !(c->ebp & 3u)) {
        buf = wc3_legacy_rd32g(c->ebp + 0x08u);
        want = wc3_legacy_rd32g(c->ebp + 0x0Cu);
    }
    ws2_drop_push(WS2_DROP_TEAR, c->esi, buf, want, 0u, 0u, 0u, 0u, c,
                  c->esp);
}

/* Z4, sampled where it is still true.  The sink is entered by `call [ebp+0x18]`
 * from 6F96EEC0, so at probe time the frame is still the helper's: the return
 * address is at [esp] and the sink's five arguments follow it, exactly as the
 * callee will read them once it has pushed ebp.  arg1 is the slot that holds
 * the message; the sink itself reads [arg1] and then [msg+0x54], so both reads
 * here are the guest's own next two instructions. */
typedef struct {
    uint32_t ms, obj, vt, f54, f58, op, len, argop, arglen, conn, ch[3];
    uint32_t seq;
} Ws2DropSinkSnap;

/* Last sink call of any connection, and the one that belongs to the send
 * whose [net:dec] returned 0.  Two connections carry traffic in a LAN game,
 * so the last call globally is not necessarily the failing one: the DEC
 * latches the sample whose connection matches its own. */
static Ws2DropSinkSnap g_drop_sink_last, g_drop_sink_fatal;
static _Atomic uint32_t g_drop_sink_fatal_valid;
static _Atomic uint32_t g_drop_guard_seq;
static uint32_t g_drop_guard_f54;

static void ws2_drop_sink(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_sink, 1u, memory_order_relaxed);
    if (!c->esp || (c->esp & 3u) || !ws2_trace_in_stack(c->esp + 0x14u))
        return;
    uint32_t slot = wc3_legacy_rd32g(c->esp + 0x04u);
    uint32_t obj = slot ? wc3_legacy_rd32g(slot) : 0u;
    if (!obj) return;                 /* a null message skips the guard too */
    Ws2DropSinkSnap *s = &g_drop_sink_last;
    s->ms = ws2_trace_now_ms();
    s->obj = obj;
    s->vt = wc3_legacy_rd32g(obj);
    s->f54 = wc3_legacy_rd32g(obj + 0x54u);
    s->f58 = wc3_legacy_rd32g(obj + 0x58u);
    s->op = wc3_legacy_rd32g(obj + 0x21u) & 0xFFu;
    s->len = wc3_legacy_rd32g(obj + 0x22u) & 0xFFFFu;
    s->argop = wc3_legacy_rd32g(c->esp + 0x08u) & 0xFFu;
    s->arglen = wc3_legacy_rd32g(c->esp + 0x10u);
    s->conn = c->ecx;
    unsigned depth = (unsigned)c->disp_depth;
    unsigned slotd = depth % WS2_GCALL_DEPTH;
    for (unsigned i = 0; i < 3u; i++)
        s->ch[i] = c->disp_chain[(slotd + WS2_GCALL_DEPTH - 1u - i) %
                                 WS2_GCALL_DEPTH];
    /* The DEC for this send has not run yet, so it will be number dec+1. */
    s->seq = atomic_load_explicit(&g_drop_c_dec, memory_order_relaxed) + 1u;
    /* A guard on any connection is worth reporting: the corpus says the sink
     * cannot return 0 without one. */
    if (s->f54) {
        atomic_fetch_add_explicit(&g_drop_c_sink_guard, 1u,
                                  memory_order_relaxed);
        g_drop_guard_f54 = s->f54;
        atomic_store_explicit(&g_drop_guard_seq, s->seq, memory_order_release);
    }
}

/* Called from the failing DEC, before the report runs.  The connection is the
 * only key both sides share, and it is exactly what the report binds on. */
static void ws2_drop_sink_latch(uint32_t conn)
{
    if (!conn || g_drop_sink_last.conn != conn) return;
    g_drop_sink_fatal = g_drop_sink_last;
    atomic_store_explicit(&g_drop_sink_fatal_valid, 1u, memory_order_release);
}

static void ws2_drop_close(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_close, 1u, memory_order_relaxed);
    ws2_drop_push(WS2_DROP_CLOSE, c->ecx, 0u, 0u, 0u, 0u, 0u, 0u, c,
                  c->esp);
}

static void ws2_drop_site(CPU *c, uint32_t va, void (*fn)(CPU *), int by_fn)
{
    for (unsigned i = 0; i < WS2_DROP_SITES; i++) {
        const Ws2DropSite *s = &g_drop_sites[i];
        if (by_fn ? (s->fn != fn) : (s->va != va)) continue;
        if (s->kind == 0u) {
            _Atomic uint32_t *ctr = s->which == WS2_DROP_CNT_B20
                                        ? &g_drop_c_b20
                                        : s->which == WS2_DROP_CNT_B7B
                                              ? &g_drop_c_b7b
                                              : &g_drop_c_bb8;
            atomic_fetch_add_explicit(ctr, 1u, memory_order_relaxed);
            return;
        }
        switch (s->kind) {
        case WS2_DROP_SEND:  ws2_drop_send(c);  break;
        case WS2_DROP_DEC:   ws2_drop_dec(c);   break;
        case WS2_DROP_SINK:  ws2_drop_sink(c);  break;
        case WS2_DROP_TEAR:  ws2_drop_tear(c);  break;
        case WS2_DROP_CLOSE: ws2_drop_close(c); break;
        default: break;
        }
        return;
    }
}

static void ws2_drop_probe_va(CPU *c, uint32_t va)
{
    if (va) ws2_drop_site(c, va, NULL, 0);
}

static void ws2_drop_probe_fn(CPU *c, void (*fn)(CPU *))
{
    if (fn) ws2_drop_site(c, 0u, fn, 1);
}

/* ---- state timeline ------------------------------------------------------
 * A point record says which zero was returned; it does not say when the
 * condition was created.  The objects are bound from the send path itself
 * (the pair the probe saw), not from the HLE handle: the handle check
 * [obj+4]==handle can bind an object the guest's send path never uses.
 *
 * Sampling runs on the HLE side, where a host lock and a page-map walk are
 * allowed.  Six words plus one bounded list walk; a line is printed only when
 * one of them changes. */
static unsigned g_drop_ev_printed;
static uint32_t g_drop_b_conn, g_drop_b_node;
static uint32_t g_drop_p_seq, g_drop_p_hook, g_drop_p_key, g_drop_p_abort;
static uint32_t g_drop_p_cnt, g_drop_p_head;
static int g_drop_p_key2;
static int g_drop_state_ok;
static unsigned g_drop_state_lines;
static uint32_t g_drop_valid_ms;

static uint32_t ws2_drop_reg_key2_present(uint32_t head, uint32_t key)
{
    for (unsigned i = 0; i < 8u && head; i++) {
        if (!ws2_guest_readable(head, 0x10u)) return 0;
        if (wc3_legacy_rd32g(head + 0x0Cu) == key) return 1;
        uint32_t next = wc3_legacy_rd32g(head + 0x08u);
        if (next == head) break;
        head = next;
    }
    return 0;
}

static void ws2_drop_state_line(uint32_t now, uint32_t seq, uint32_t hook,
                                uint32_t key, uint32_t abort, uint32_t cnt,
                                uint32_t head, int key2, const CPU *c)
{
    if (g_drop_state_lines >= WS2_DROP_STATES) return;
    g_drop_state_lines++;
    char line[288];
    int k;
    if (c) {
        unsigned depth = (unsigned)c->disp_depth;
        unsigned slot = depth % WS2_GCALL_DEPTH;
        k = snprintf(line, sizeof line,
                     "[net:state] t=%u seq=%u>%u hook=%08X>%08X key=%u>%u "
                     "abort=%u>%u cnt=%u>%u key2=%d>%d nd=%08X "
                     "chain=%08X,%08X,%08X\n",
                     (unsigned)now, (unsigned)g_drop_p_seq, (unsigned)seq,
                     (unsigned)g_drop_p_hook, (unsigned)hook,
                     (unsigned)g_drop_p_key, (unsigned)key,
                     (unsigned)g_drop_p_abort, (unsigned)abort,
                     (unsigned)g_drop_p_cnt, (unsigned)cnt,
                     g_drop_p_key2, key2, (unsigned)g_drop_b_node,
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 1u) %
                                             WS2_GCALL_DEPTH],
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 2u) %
                                             WS2_GCALL_DEPTH],
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 3u) %
                                             WS2_GCALL_DEPTH]);
    } else {
        k = snprintf(line, sizeof line,
                     "[net:state] t=%u seq=%u>%u hook=%08X>%08X key=%u>%u "
                     "abort=%u>%u cnt=%u>%u key2=%d>%d nd=%08X chain=-\n",
                     (unsigned)now, (unsigned)g_drop_p_seq, (unsigned)seq,
                     (unsigned)g_drop_p_hook, (unsigned)hook,
                     (unsigned)g_drop_p_key, (unsigned)key,
                     (unsigned)g_drop_p_abort, (unsigned)abort,
                     (unsigned)g_drop_p_cnt, (unsigned)cnt,
                     g_drop_p_key2, key2, (unsigned)g_drop_b_node);
    }
    if (k > 0) fwrite(line, 1, (size_t)k < sizeof line ? (size_t)k
                                                       : sizeof line - 1u,
                      stderr);
    ws2_drop_push(WS2_DROP_STATE, (uint32_t)key2, seq, hook, abort, cnt,
                  head & 0xFFFFu, 0u, c, 0u);
}

/* Called from wc3_net_ws2_call with the trace lock held. */
static void ws2_drop_sample(const CPU *c)
{
    uint32_t conn = atomic_load_explicit(&g_drop_conn_hint,
                                         memory_order_relaxed);
    uint32_t node = atomic_load_explicit(&g_drop_node_hint,
                                         memory_order_relaxed);
    /* A registry miss never publishes a node, and that is exactly the run the
     * timeline is needed for, so only the connection is required here. */
    if (!conn) return;
    uint32_t now = ws2_trace_now_ms();
    /* Before the verdict a 100 ms revalidation is enough for a live socket;
     * after it the object is being torn down and may be unmapped, so every
     * sample revalidates -- a stale read is acceptable, a fault is not. */
    int forced = atomic_load_explicit(&g_ws2_gcall_stop, memory_order_relaxed);
    if (conn != g_drop_b_conn || node != g_drop_b_node || forced ||
        now - g_drop_valid_ms > 100u) {
        g_drop_valid_ms = now;
        if (!ws2_guest_readable(conn, 0x44u)) { g_drop_state_ok = 0; return; }
        if (node && !ws2_guest_readable(node, 0x58u)) {
            g_drop_state_ok = 0;
            return;
        }
        g_drop_state_ok = 1;
        if (conn != g_drop_b_conn || node != g_drop_b_node) {
            g_drop_b_conn = conn;
            g_drop_b_node = node;
            g_drop_p_seq = wc3_legacy_rd32g(conn + 0x38u);
            g_drop_p_hook = wc3_legacy_rd32g(conn + 0x3Cu);
            g_drop_p_key = wc3_legacy_rd32g(conn + 0x40u);
            g_drop_p_abort = node ? wc3_legacy_rd32g(node + 0x54u) : 0u;
            g_drop_p_cnt = wc3_legacy_rd32g(WS2_DROP_REG_COUNT);
            g_drop_p_head = wc3_legacy_rd32g(WS2_DROP_REG_HEAD);
            g_drop_p_key2 = ws2_drop_reg_key2_present(g_drop_p_head,
                                                      g_drop_p_key);
            fprintf(stderr, "[net:bind] t=%u conn=%08X node=%08X\n",
                    (unsigned)now, (unsigned)conn, (unsigned)node);
            return;
        }
    }
    if (!g_drop_state_ok) return;
    uint32_t seq = wc3_legacy_rd32g(conn + 0x38u);
    uint32_t hook = wc3_legacy_rd32g(conn + 0x3Cu);
    uint32_t key = wc3_legacy_rd32g(conn + 0x40u);
    uint32_t abort = node ? wc3_legacy_rd32g(node + 0x54u) : 0u;
    uint32_t cnt = wc3_legacy_rd32g(WS2_DROP_REG_COUNT);
    uint32_t head = wc3_legacy_rd32g(WS2_DROP_REG_HEAD);
    int key2 = ws2_drop_reg_key2_present(head, key);
    if (seq == g_drop_p_seq && hook == g_drop_p_hook && key == g_drop_p_key &&
        abort == g_drop_p_abort && cnt == g_drop_p_cnt &&
        head == g_drop_p_head && key2 == g_drop_p_key2)
        return;
    ws2_drop_state_line(now, seq, hook, key, abort, cnt, head, key2, c);
    g_drop_p_seq = seq;
    g_drop_p_hook = hook;
    g_drop_p_key = key;
    g_drop_p_abort = abort;
    g_drop_p_cnt = cnt;
    g_drop_p_head = head;
    g_drop_p_key2 = key2;
}

/* ---- report -------------------------------------------------------------
 * Runs from ws2_trace_end_locked, i.e. on the HLE side with the trace lock
 * held, so the heap objects can be validated before they are read. */
static uint32_t ws2_drop_rd_safe(uint32_t va, uint32_t n, int *ok)
{
    if (!*ok || !va) return 0u;
    if (!ws2_guest_readable(va, n)) { *ok = 0; return 0u; }
    return wc3_legacy_rd32g(va);
}

static void ws2_drop_print_events(void)
{
    unsigned pos = atomic_load_explicit(&g_drop_ev_pos, memory_order_relaxed);
    /* The ring keeps the last WS2_DROP_EVENTS records; a consumer that fell
     * further behind than that can only start at the oldest one still there,
     * and says so instead of printing a stale slot as if it were current. */
    if (pos - g_drop_ev_printed > WS2_DROP_EVENTS) {
        unsigned lost = pos - g_drop_ev_printed - WS2_DROP_EVENTS;
        fprintf(stderr, "[net:drop] ring lost %u records\n", (unsigned)lost);
        g_drop_ev_printed = pos - WS2_DROP_EVENTS;
    }
    for (unsigned i = g_drop_ev_printed; i < pos; i++) {
        Ws2DropEvt *e = &g_drop_ev[i % WS2_DROP_EVENTS];
        uint32_t t = __atomic_load_n(&e->t, __ATOMIC_ACQUIRE);
        /* Advance even past an empty slot: a record whose writer died between
         * the slot claim and the stamp would otherwise freeze the cursor and
         * hide every later record. */
        g_drop_ev_printed = i + 1u;
        if (!t) continue;
        /* 725 sends happen before the one that fails: only the zero results
         * are worth a line, and the ring already keeps the newest records. */
        if (e->kind == WS2_DROP_DEC && e->a != 0u) continue;
        switch (e->kind) {
        case WS2_DROP_SEND: {
            uint32_t ra = 0u;
            if (ws2_trace_in_stack(e->h) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->h);
            fprintf(stderr,
                    "[net:drop] t=%u z1-hook-cleared conn=%08X buf=%08X "
                    "len=%u ra=%08X chain=%08X,%08X,%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)e->b,
                    (unsigned)e->c, (unsigned)ra,
                    (unsigned)e->ch[0], (unsigned)e->ch[1],
                    (unsigned)e->ch[2]);
            break;
        }
        case WS2_DROP_DEC: {
            int ok = 1;
            uint32_t node = e->c, conn = e->e;
            uint32_t hook = 0u, hkey = 0u, handle = 0u;
            /* node is an address by now, not an object: 6F998BB8 removed it
             * from the registry before jumping here.  The message's own fields
             * come from the sink sample instead. */
            if (conn) {
                hook = ws2_drop_rd_safe(conn + 0x3Cu, 4u, &ok);
                hkey = ws2_drop_rd_safe(conn + 0x40u, 4u, &ok);
                handle = ws2_drop_rd_safe(conn + 0x04u, 4u, &ok);
            }
            fprintf(stderr,
                    "[net:dec] t=%u ret=%u sink=%u node=%08X len=%u "
                    "conn=%08X h=%08X hook=%08X/%u "
                    "chain=%08X,%08X,%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)e->b,
                    (unsigned)node, (unsigned)e->d, (unsigned)conn,
                    (unsigned)handle, (unsigned)hook, (unsigned)hkey,
                    (unsigned)e->ch[0], (unsigned)e->ch[1],
                    (unsigned)e->ch[2]);
            break;
        }
        case WS2_DROP_TEAR: {
            int ok = 1;
            uint32_t ra = 0u, vt = 0u, close_fn = 0u, handle = 0u,
                     unsent = 0u, hook = 0u;
            if (ws2_trace_in_stack(e->h) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->h);
            vt = ws2_drop_rd_safe(e->a, 4u, &ok);
            if (ok) close_fn = ws2_drop_rd_safe(vt + 0x24u, 4u, &ok);
            handle = ws2_drop_rd_safe(e->a + 0x04u, 4u, &ok);
            unsent = ws2_drop_rd_safe(e->a + 0x74u, 4u, &ok);
            hook = ws2_drop_rd_safe(e->a + 0x3Cu, 4u, &ok);
            fprintf(stderr,
                    "[net:teardown] t=%u conn=%08X vt=%08X close=%08X "
                    "h=%08X unsent=%u hook=%08X buf=%08X want=%u ra=%08X "
                    "chain=%08X,%08X,%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)vt,
                    (unsigned)close_fn, (unsigned)handle, (unsigned)unsent,
                    (unsigned)hook, (unsigned)e->b, (unsigned)e->c,
                    (unsigned)ra, (unsigned)e->ch[0],
                    (unsigned)e->ch[1], (unsigned)e->ch[2]);
            break;
        }
        case WS2_DROP_CLOSE: {
            int ok = 1;
            uint32_t ra = 0u, handle = ws2_drop_rd_safe(e->a + 0x04u, 4u, &ok);
            if (ws2_trace_in_stack(e->h) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->h);
            fprintf(stderr,
                    "[net:closesock] t=%u conn=%08X h=%08X ra=%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)handle,
                    (unsigned)ra);
            break;
        }
        default:
            break;
        }
    }
}

/* One line that answers "which zero", plus the state of the objects that would
 * have to be healthy for the send to succeed.  `final` separates the report
 * taken at the verdict from the one taken after the guest teardown: the
 * teardown events arrive only after [net:end], so both are needed and the
 * second one is the authoritative verdict. */
static void ws2_drop_report(int final)
{
    static int interim_done, final_done;
    if (final ? final_done : interim_done) return;
    if (final) final_done = 1; else interim_done = 1;

    uint32_t send = atomic_load_explicit(&g_drop_c_send, memory_order_relaxed);
    uint32_t b20 = atomic_load_explicit(&g_drop_c_b20, memory_order_relaxed);
    uint32_t b7b = atomic_load_explicit(&g_drop_c_b7b, memory_order_relaxed);
    uint32_t bb8 = atomic_load_explicit(&g_drop_c_bb8, memory_order_relaxed);
    uint32_t dec = atomic_load_explicit(&g_drop_c_dec, memory_order_relaxed);
    uint32_t dec0 = atomic_load_explicit(&g_drop_c_dec0, memory_order_relaxed);
    uint32_t tear = atomic_load_explicit(&g_drop_c_tear, memory_order_relaxed);
    uint32_t close = atomic_load_explicit(&g_drop_c_close,
                                          memory_order_relaxed);
    uint32_t sink = atomic_load_explicit(&g_drop_c_sink, memory_order_relaxed);
    uint32_t guard = atomic_load_explicit(&g_drop_c_sink_guard,
                                          memory_order_relaxed);
    uint32_t guard_seq =
        atomic_load_explicit(&g_drop_guard_seq, memory_order_acquire);
    uint32_t fail_seq =
        atomic_load_explicit(&g_drop_dec_fail_seq, memory_order_acquire);
    int trip = guard_seq != 0u;
    int fatal = trip && guard_seq == fail_seq;

    ws2_drop_print_events();

    /* The sample was copied at the sink entry, so it is still valid after the
     * registry and the connection are gone.  The latched one belongs to the
     * failing send; the fallback is the last call of any connection. */
    static int sink_printed;
    if (!sink_printed && (g_drop_sink_last.seq ||
                          atomic_load_explicit(&g_drop_sink_fatal_valid,
                                               memory_order_acquire))) {
        int latched = atomic_load_explicit(&g_drop_sink_fatal_valid,
                                           memory_order_acquire) != 0u;
        const Ws2DropSinkSnap *s = latched ? &g_drop_sink_fatal
                                           : &g_drop_sink_last;
        sink_printed = 1;
        fprintf(stderr,
                "[net:sink] t=%u obj=%08X vt=%08X f54=%08X f58=%08X op=%u "
                "len=%u argop=%u arglen=%u conn=%08X seq=%u guard=%u "
                "fatal=%d latched=%d stale=%d chain=%08X,%08X,%08X\n",
                (unsigned)s->ms, (unsigned)s->obj, (unsigned)s->vt,
                (unsigned)s->f54, (unsigned)s->f58, (unsigned)s->op,
                (unsigned)s->len, (unsigned)s->argop, (unsigned)s->arglen,
                (unsigned)s->conn, (unsigned)s->seq, (unsigned)guard_seq,
                fatal, latched, latched ? 0 : 1,
                (unsigned)s->ch[0], (unsigned)s->ch[1], (unsigned)s->ch[2]);
    }

    const char *verdict = "none";
    uint32_t sink_reason = fatal ? g_drop_guard_f54 : 0u;
    /* Z1 leaves no [net:dec]: 6F0A2300 is entered with WC3_DIRECT_TAIL_BARE,
     * which publishes no pending target and therefore never reaches the
     * probe.  The teardown record is the first place that state is visible,
     * and it carries the connection, so the hook is read here. */
    int tear_hook_zero = 0;
    {
        unsigned pos = atomic_load_explicit(&g_drop_ev_pos,
                                           memory_order_relaxed);
        unsigned keep = pos < WS2_DROP_EVENTS ? pos : WS2_DROP_EVENTS;
        for (unsigned k = keep; k > 0u; k--) {
            Ws2DropEvt *e = &g_drop_ev[(pos - keep + k - 1u) % WS2_DROP_EVENTS];
            if (__atomic_load_n(&e->t, __ATOMIC_ACQUIRE) == 0u) continue;
            if (e->kind != WS2_DROP_TEAR) continue;
            int ok = 1;
            tear_hook_zero = ws2_drop_rd_safe(e->a + 0x3Cu, 4u, &ok) == 0u;
            break;
        }
    }
    if (send) {
        verdict = "hook-cleared";
    } else if (tear_hook_zero) {
        verdict = "hook-cleared";
    } else if (b20 > b7b) {
        verdict = "flag";
    } else if (fatal) {
        /* The sink ran, the guard at [msg+0x54] was set, and the zero that
         * killed the connection is that one. */
        verdict = "sink-refused";
    } else if (dec0) {
        /* No fatal guard sample: either the key was not in the registry, or
         * the sink returned 0 without the guard -- which the corpus says is
         * impossible, so it is reported as such rather than smoothed over. */
        unsigned pos = atomic_load_explicit(&g_drop_ev_pos,
                                            memory_order_relaxed);
        unsigned keep = pos < WS2_DROP_EVENTS ? pos : WS2_DROP_EVENTS;
        verdict = "sink-other";
        for (unsigned k = keep; k > 0u; k--) {
            Ws2DropEvt *e = &g_drop_ev[(pos - keep + k - 1u) % WS2_DROP_EVENTS];
            if (__atomic_load_n(&e->t, __ATOMIC_ACQUIRE) == 0u) continue;
            if (e->kind != WS2_DROP_DEC || e->a != 0u) continue;
            if (e->c == 0u) {
                verdict = "reg-miss";
            } else {
                verdict = "sink-partial";
            }
            break;
        }
    } else if (tear) {
        verdict = "teardown-only";
    }
    fprintf(stderr,
            "[net:drop] c%s t=%u send=%u b20=%u b7b=%u bb8=%u dec=%u "
            "dec0=%u tear=%u close=%u sink=%u guard=%u trip=%d "
            "bind=%08X/%08X f54=%08X verdict=%s\n",
            final ? "" : "-at-end",
            (unsigned)ws2_trace_now_ms(), (unsigned)send, (unsigned)b20,
            (unsigned)b7b, (unsigned)bb8, (unsigned)dec, (unsigned)dec0,
            (unsigned)tear, (unsigned)close, (unsigned)sink, (unsigned)guard,
            trip, (unsigned)g_drop_b_conn, (unsigned)g_drop_b_node,
            (unsigned)sink_reason, verdict);
}

#endif /* WC3_DEBUG && WC3_DEBUG_NET */

#endif /* WC3_HLE_WS2_32_DROP_FORENSICS_H */
