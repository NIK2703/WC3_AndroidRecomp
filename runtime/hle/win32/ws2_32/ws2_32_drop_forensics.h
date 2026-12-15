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
WS2_DROP_WEAK void L_6F995060(CPU *c);
WS2_DROP_WEAK void L_6F998880(CPU *c);
WS2_DROP_WEAK void L_6F99DF30(CPU *c);
WS2_DROP_WEAK void L_6F999E23(CPU *c);
/* §12.14: both entries of the pending-node enqueue are reached as drained
 * tails (6F99DA4E in the receive hook), so the drain probes them by pointer and
 * the frame is still the caller's.  They are the only two writers of the
 * pending marker [node+0x64], which is the whole reason a second connection
 * gets armed. */
WS2_DROP_WEAK void L_6F99DA70(CPU *c);
WS2_DROP_WEAK void L_6F99DA72(CPU *c);
/* §12.22: the send/queue helper 6F99A170 is a clean call, so its entry is
 * invisible to the tail probe.  Its three exits are drained tails, and they
 * carry the helper's frame: 6F99A2A6 is the shared epilogue, 6F99A28D is the
 * "no handler" branch (entered when 6F96EAE0 returns 0), and 6F99A277 is the
 * trace/slow branch.  Sampling the epilogue before it pops edi/esi shows the
 * node's pending marker and the message chain the enqueue checks at
 * 6F99DA90. */
WS2_DROP_WEAK void L_6F99A2A6(CPU *c);
WS2_DROP_WEAK void L_6F99A28D(CPU *c);
WS2_DROP_WEAK void L_6F99A277(CPU *c);
/* §12.23: the enqueue's post-check continuation and the flush's two exits.
 * 6F99DABF is the common tail of 6F99DA70/DA72 after the `[edi] == edi` check
 * and after the optional 6F999B50 call, so it shows whether the marker was
 * drained.  6F99A148 returns 0 (the flush early exit) and 6F99A11B is the
 * continuation that follows the array filter; both carry the flush frame. */
WS2_DROP_WEAK void L_6F99DABF(CPU *c);
WS2_DROP_WEAK void L_6F99A148(CPU *c);
WS2_DROP_WEAK void L_6F99A11B(CPU *c);
WS2_DROP_WEAK void L_6F99A073(CPU *c);
/* §12.16: the 0x27 handler's router.  6F99B988 calls 6F99C3E0, which resolves
 * the registry entry and tail-jumps to 6F99C445; the arm is a tail to
 * 6F99C48D reached from 6F99C476, and the other exits are tails to 6F99C4BB
 * (return 1: node != head) and 6F99C4C0 (return 2).  6F99C3E0 itself is a
 * clean call (not probed); its tails are drained and therefore visible. */
WS2_DROP_WEAK void L_6F99C445(CPU *c);
WS2_DROP_WEAK void L_6F99C48D(CPU *c);
WS2_DROP_WEAK void L_6F99C4BB(CPU *c);
WS2_DROP_WEAK void L_6F99C4C0(CPU *c);
WS2_DROP_WEAK void L_6F99C4B4(CPU *c);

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
    WS2_DROP_PRESEND,    /* frame sender entered, latch the caller counters */
    WS2_DROP_ARM,        /* deadline writer entered, capture the arm reason */
    WS2_DROP_RM,         /* registry removal, only recorded when the node is armed */
    WS2_DROP_FLUSH,      /* flush trigger identified, capture the flushed array */
    WS2_DROP_HOOK,       /* receive hook entered: registry key and mode, per key */
    WS2_DROP_ENQ,        /* pending-node enqueue entered: the marker writer */
    WS2_DROP_ROUTE,      /* §12.16: the 0x27 router, its arm branch and exits */
    WS2_DROP_A170,       /* §12.22: 6F99A170's exits, with the pending chain */
    WS2_DROP_EXQ,        /* §12.23: post-enqueue marker and flush exits */
};

typedef struct {
    uint32_t t;          /* millisecond stamp, written last with release */
    uint32_t kind;
    /* Every field is captured by the probe, while the record's object is still
     * alive.  The report must not read guest memory: measured as signal 11 in
     * ws2_drop_rd_safe, on a connection whose arena was freed between the read
     * that validated it and the read that used it. */
    uint32_t a, b, c, d, e, f, g, h, i, j;
    uint32_t esp;        /* guest esp at the probe, for the return address */
    uint32_t ch[3];      /* logical callers, from CPU.disp_chain */
} Ws2DropEvt;

#define WS2_DROP_EVENTS 24u
#define WS2_DROP_STATES 12u

static Ws2DropEvt g_drop_ev[WS2_DROP_EVENTS];
static _Atomic unsigned g_drop_ev_pos;
static _Atomic uint32_t g_drop_c_send, g_drop_c_b20, g_drop_c_b7b,
    g_drop_c_bb8, g_drop_c_dec, g_drop_c_dec0, g_drop_c_tear,
    g_drop_c_close, g_drop_c_sink, g_drop_c_sink_guard,
    g_drop_c_rm, g_drop_c_rm54, g_drop_c_flush,
    g_drop_c_enq, g_drop_c_enq_drop, g_drop_c_enq_dup;
static _Atomic uint32_t g_drop_conn_hint, g_drop_node_hint;
static _Atomic uint32_t g_drop_dec_fail_seq;
/* Set once the final report has been printed: nothing after it can change the
 * answer, and every probe from here on would read objects the guest is already
 * freeing. */
static _Atomic uint32_t g_drop_reported;

typedef struct {
    uint32_t va;
    void (*fn)(CPU *);
    uint8_t kind;        /* 0 = count only, otherwise WS2_DROP_* */
    uint8_t which;       /* counter index for count-only sites */
} Ws2DropSite;

enum { WS2_DROP_CNT_B20 = 0, WS2_DROP_CNT_B7B, WS2_DROP_CNT_BB8 };

static const Ws2DropSite g_drop_sites[] = {
    /* §12.14: upgraded from count-only.  The hook is the only place where the
     * guest names the registry key it is about to look up ([esp+0x10]) and the
     * mode that selects the path ([esp+0xC]); the aggregate answers "when was
     * this key first/last used", which the 388-message run needs. */
    { 0x6F998B20u, L_6F998B20, WS2_DROP_HOOK, 0 },
    { 0x6F998B7Bu, L_6F998B7B, 0, WS2_DROP_CNT_B7B },
    { 0x6F998BB8u, L_6F998BB8, 0, WS2_DROP_CNT_BB8 },
    { 0x6F0A2300u, L_6F0A2300, WS2_DROP_SEND, 0 },
    { 0x6F998DECu, L_6F998DEC, WS2_DROP_DEC, 0 },
    { 0x6F99B870u, L_6F99B870, WS2_DROP_SINK, 0 },
    { 0x6F09D7B3u, L_6F09D7B3, WS2_DROP_TEAR, 0 },
    { 0x6F09D000u, L_6F09D000, WS2_DROP_CLOSE, 0 },
    /* These two are fire-and-forget writers that the split corpus reaches
     * through WC3_CLEAN_CALL_GENERIC from the same translation unit, so
     * dispatch_common never runs for them and the rows stay silent even when
     * the deadline is armed (run10: guard fired, `[net:arm]` absent).  Kept
     * because a change in the split would make them live; the arm itself is
     * observed through the per-connection `[net:state] abort=` transition. */
    { 0x6F995060u, L_6F995060, WS2_DROP_PRESEND, 0 },
    { 0x6F998880u, L_6F998880, WS2_DROP_ARM, 0 },
    /* Removal runs once per hook call that found a node (643 times in run10),
     * so it is counted always and recorded only when [node+0x54] is set: that
     * is the one question the report cannot answer any other way -- an armed
     * node that leaves the registry cannot be the object the next lookup
     * finds, and an armed node that never leaves it proves the opposite. */
    { 0x6F99DF30u, L_6F99DF30, WS2_DROP_RM, 0 },
    /* §12.13.4: the flush identifies its trigger here, reached by a tail from
     * 6F999E1A inside 6F999B50.  The drain probes a tail by function pointer,
     * so the flush frame is still the current ebp and the array is readable. */
    { 0x6F999E23u, L_6F999E23, WS2_DROP_FLUSH, 0 },
    /* §12.14: the two enqueue entries.  Reached as drained tails, so the drain
     * hands the probe the function pointer and the caller's frame.  Both write
     * [node+0x64] = sentinel before calling the send/queue routine; a node
     * whose marker survives the flush is the pending-list head that arms every
     * other connection. */
    { 0u, L_6F99DA70, WS2_DROP_ENQ, 0 },
    { 0u, L_6F99DA72, WS2_DROP_ENQ, 0 },
    /* §12.16: the router that actually arms B.  `which` names the entry:
     * 1 = 6F99C445 (router entered), 2 = 6F99C48D (arm branch), 3 = 6F99C4BB
     * (return 1: node != head), 4 = 6F99C4C0 (return 2), 5 = 6F99C4B4
     * (ignored: [node+0x80] & 0x400000 or empty list). */
    { 0u, L_6F99C445, WS2_DROP_ROUTE, 1 },
    { 0u, L_6F99C48D, WS2_DROP_ROUTE, 2 },
    { 0u, L_6F99C4BB, WS2_DROP_ROUTE, 3 },
    { 0u, L_6F99C4C0, WS2_DROP_ROUTE, 4 },
    { 0u, L_6F99C4B4, WS2_DROP_ROUTE, 5 },
    /* §12.22: 6F99A170 exits.  `which` is the exit: 1 = 6F99A2A6 (shared
     * epilogue), 2 = 6F99A28D (handler lookup returned 0), 3 = 6F99A277
     * (trace/slow branch).  The epilogue is sampled before it pops edi/esi,
     * so c->edi is the node and c->esi is the manager the helper received. */
    { 0u, L_6F99A2A6, WS2_DROP_A170, 1 },
    { 0u, L_6F99A28D, WS2_DROP_A170, 2 },
    { 0u, L_6F99A277, WS2_DROP_A170, 3 },
    /* §12.23: the post-enqueue continuation and the flush exits.  `which` is
     * 1 = 6F99DABF (after the check and the optional flush), 2 = 6F99A148
     * (flush returned 0), 3 = 6F99A11B (flush continued past the filter). */
    { 0u, L_6F99DABF, WS2_DROP_EXQ, 1 },
    { 0u, L_6F99A148, WS2_DROP_EXQ, 2 },
    { 0u, L_6F99A11B, WS2_DROP_EXQ, 3 },
    /* §12.26: the send/arm tail itself.  At 6F999E23 the trigger key is
     * written to [1D8] and the selected entry key to [1E4], but the probe there
     * fires before those stores.  A073 is the WC3_DIRECT_TAIL target reached
     * after them, so its entry frame holds the exact pair the arm compares at
     * 6F99A0D7.  Site 4 reads that pair; it is not another flush exit. */
    { 0u, L_6F99A073, WS2_DROP_EXQ, 4 },
};
#define WS2_DROP_SITES (sizeof g_drop_sites / sizeof g_drop_sites[0])

/* Lock-free push.  The stamp goes in last so a reader never prints a record
 * that is still being filled; a slot whose stamp is 0 is skipped. */
static void ws2_drop_push(uint32_t kind, uint32_t a, uint32_t b, uint32_t c,
                          uint32_t d, uint32_t e, uint32_t f, uint32_t g,
                          uint32_t h, uint32_t i, uint32_t j,
                          const CPU *cpu, uint32_t esp_value)
{
    unsigned pos = atomic_fetch_add_explicit(&g_drop_ev_pos, 1u,
                                             memory_order_relaxed);
    Ws2DropEvt *ev = &g_drop_ev[pos % WS2_DROP_EVENTS];
    ev->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    ev->kind = kind;
    ev->a = a; ev->b = b; ev->c = c; ev->d = d;
    ev->e = e; ev->f = f; ev->g = g; ev->h = h; ev->i = i; ev->j = j;
    /* The tail shares the caller's frame, so esp still points at the return
     * address of the call that entered the whole chain. */
    ev->esp = esp_value;
    unsigned depth = cpu ? (unsigned)cpu->disp_depth : 0u;
    unsigned slot = depth % WS2_GCALL_DEPTH;
    for (unsigned k = 0; k < 3u; k++)
        ev->ch[k] = cpu ? cpu->disp_chain[(slot + WS2_GCALL_DEPTH - 1u - k) %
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
    ws2_drop_push(WS2_DROP_SEND, c->esi, len, pbuf, 0u, 0u, 0u, 0u, 0u, 0u,
                  0u, c, c->esp);
}

/* Defined with the sink probe below; the failing DEC latches that sample. */
static void ws2_drop_sink_latch(uint32_t conn);

/* A page-map checked read, defined below.  The probes use it because they run
 * once per event, on objects the guest may free at any time; the report uses
 * no read at all. */
static uint32_t ws2_drop_rd_safe(uint32_t va, uint32_t n, int *ok);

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
    /* The connection is still alive here; it is the teardown that frees it.
     * Capture what the report needs now, so the report reads nothing. */
    uint32_t hook = 0u, hkey = 0u, handle = 0u;
    if (conn) {
        int ok = 1;
        hook = ws2_drop_rd_safe(conn + 0x3Cu, 4u, &ok);
        hkey = ws2_drop_rd_safe(conn + 0x40u, 4u, &ok);
        handle = ws2_drop_rd_safe(conn + 0x04u, 4u, &ok);
    }
    if (c->ebx == 0u) ws2_drop_sink_latch(conn);
    if (conn)
        atomic_store_explicit(&g_drop_conn_hint, conn, memory_order_relaxed);
    if (node)
        atomic_store_explicit(&g_drop_node_hint, node, memory_order_relaxed);
    /* a=ret b=sink c=node d=len e=conn f=handle g=hook h=hkey i=pbuf */
    ws2_drop_push(WS2_DROP_DEC, c->ebx, c->esi, node, len, conn, handle, hook,
                  hkey, pbuf, 0u, c, c->esp);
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
    /* 6F09D7B3 still runs on a live connection: the close and the free come
     * after it.  vt, the vtable slot the pump is about to call, the socket and
     * the unsent byte count are all read here so the report needs no read. */
    uint32_t conn = c->esi, vt = 0u, close_fn = 0u, handle = 0u, unsent = 0u,
             hook = 0u;
    if (conn) {
        int ok = 1;
        vt = ws2_drop_rd_safe(conn, 4u, &ok);
        if (ok) close_fn = ws2_drop_rd_safe(vt + 0x24u, 4u, &ok);
        handle = ws2_drop_rd_safe(conn + 0x04u, 4u, &ok);
        unsent = ws2_drop_rd_safe(conn + 0x74u, 4u, &ok);
        hook = ws2_drop_rd_safe(conn + 0x3Cu, 4u, &ok);
    }
    /* a=conn b=buf c=want d=vt e=handle f=unsent g=hook h=close_fn */
    ws2_drop_push(WS2_DROP_TEAR, conn, buf, want, vt, handle, unsent, hook,
                  close_fn, 0u, 0u, c, c->esp);
}

/* Z4, sampled where it is still true.  The sink is entered by `call [ebp+0x18]`
 * from 6F96EEC0, so at probe time the frame is still the helper's: the return
 * address is at [esp] and the sink's five arguments follow it, exactly as the
 * callee will read them once it has pushed ebp.  arg1 is the slot that holds
 * the message; the sink itself reads [arg1] and then [msg+0x54], so both reads
 * here are the guest's own next two instructions. */
typedef struct {
    uint32_t ms, obj, vt, f50, f54, f58, op, len, argop, arglen, conn, ch[3];
    uint32_t key, back;   /* [obj+0xC] registry key, [obj+0x3C] connection */
    uint32_t seq;
    /* §12.14: the node's own send state at the instant the guard is read.
     * f64 is the pending marker (0 = nothing queued), f60 the message sequence
     * the 0x0E reply carries, f5c the tick of the last enqueue.  Together they
     * say whether this node was the one just enqueued and whether its chain is
     * still waiting, which is the difference between "armed for no reason" and
     * "armed because another node is still ahead of it". */
    uint32_t f60, f5c, f64;
    /* Frame proof: `r` must be 6F96EF8A (the return address 6F96EF87 pushed),
     * `slot` must be a guest stack word, and [obj+0x24] must be the member
     * vtable 6FA8024C of the class whose ctor is 6F981BA0.  If any of the
     * three disagrees, the object read here is not the one 6F96EF0A read and
     * no conclusion may be drawn from op/len. */
    uint32_t r, slot, o20, o24;
    /* §12.24: direction proof.  The sink is reached from 6F96EEC0, which is
     * called by both the receive pump 6F09D730 and the send path; the host
     * chain alone names the dispatcher target, while [ebp+4] names the helper's
     * caller.  Kept together with the chain so the report can print `dir=recv`
     * only when a receive-side address is actually present. */
    uint32_t frame_ebp, frame_ra, dir;
} Ws2DropSinkSnap;

/* Last sink call of any connection, and the one that belongs to the send
 * whose [net:dec] returned 0.  Two connections carry traffic in a LAN game,
 * so the last call globally is not necessarily the failing one: the DEC
 * latches the sample whose connection matches its own. */
static Ws2DropSinkSnap g_drop_sink_last, g_drop_sink_fatal, g_drop_sink_first;
static _Atomic uint32_t g_drop_sink_fatal_valid;
static _Atomic uint32_t g_drop_sink_first_valid;
static _Atomic uint32_t g_drop_guard_seq;
static uint32_t g_drop_guard_f54;

/* §12.24: every sink entry that carries opcode 0x27, not only the last one.
 * The fatal sample answers "which frame was refused"; this ring answers
 * "was it the first 0x27 after the arm, and did any earlier one pass?" — the
 * difference between a protocol that expects a quiet window and a guard that
 * simply drops the peer's periodic keepalive.  `dispatch` is 1 exactly when
 * the guard at [obj+0x54] would let the sink continue (f54 == 0). */
#define WS2_DROP_SINK27 128u
typedef struct {
    uint32_t t;          /* stamped last: 0 means "slot not ready" */
    uint32_t seq, tid, obj, conn, key;
    uint32_t f54, f60, f64, arglen, dir, dispatch;
} Ws2DropSink27;
static Ws2DropSink27 g_drop_sink27[WS2_DROP_SINK27];
static _Atomic uint32_t g_drop_sink27_pos;

static int ws2_drop_chain_has(const uint32_t *ch, unsigned n, uint32_t va)
{
    for (unsigned i = 0; i < n; i++)
        if (ch[i] == va) return 1;
    return 0;
}

static void ws2_drop_sink27_push(const Ws2DropSinkSnap *s)
{
    uint32_t n = atomic_fetch_add_explicit(&g_drop_sink27_pos, 1u,
                                           memory_order_relaxed);
    Ws2DropSink27 *r = &g_drop_sink27[n % WS2_DROP_SINK27];
    r->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->seq = s->seq;
    r->tid = (uint32_t)syscall(__NR_gettid);
    r->obj = s->obj;
    r->conn = s->conn;
    r->key = s->key;
    r->f54 = s->f54;
    r->f60 = s->f60;
    r->f64 = s->f64;
    r->arglen = s->arglen;
    r->dir = s->dir;
    r->dispatch = s->f54 == 0u ? 1u : 0u;
    __atomic_store_n(&r->t, s->ms, __ATOMIC_RELEASE);
}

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
    s->r = wc3_legacy_rd32g(c->esp);
    s->slot = slot;
    s->obj = obj;
    s->vt = wc3_legacy_rd32g(obj);
    s->f50 = wc3_legacy_rd32g(obj + 0x50u);
    s->f54 = wc3_legacy_rd32g(obj + 0x54u);
    s->f58 = wc3_legacy_rd32g(obj + 0x58u);
    s->f60 = wc3_legacy_rd32g(obj + 0x60u);
    s->f5c = wc3_legacy_rd32g(obj + 0x5Cu);
    s->f64 = wc3_legacy_rd32g(obj + 0x64u);
    s->o20 = wc3_legacy_rd32g(obj + 0x20u);
    s->o24 = wc3_legacy_rd32g(obj + 0x24u);
    s->op = (s->o20 >> 8) & 0xFFu;   /* opcode is byte [obj+0x21] */
    s->len = wc3_legacy_rd32g(obj + 0x22u) & 0xFFFFu;
    s->argop = wc3_legacy_rd32g(c->esp + 0x08u) & 0xFFu;
    s->arglen = wc3_legacy_rd32g(c->esp + 0x10u);
    s->key = wc3_legacy_rd32g(obj + 0x0Cu);
    s->back = wc3_legacy_rd32g(obj + 0x3Cu);
    s->conn = c->ecx;
    unsigned depth = (unsigned)c->disp_depth;
    unsigned slotd = depth % WS2_GCALL_DEPTH;
    for (unsigned i = 0; i < 3u; i++)
        s->ch[i] = c->disp_chain[(slotd + WS2_GCALL_DEPTH - 1u - i) %
                                 WS2_GCALL_DEPTH];
    /* §12.24: the sink is entered by `call [ebp+0x18]` from 6F96EEC0, so ebp
     * is still the helper's frame and [ebp+4] is the helper's own caller.  A
     * receive-side address there (or in the dispatcher chain) makes the
     * direction an observation, not an inference from the later DEC. */
    s->frame_ebp = c->ebp;
    s->frame_ra = (c->ebp && !(c->ebp & 3u) &&
                   ws2_trace_in_stack(c->ebp + 4u))
                      ? wc3_legacy_rd32g(c->ebp + 4u)
                      : 0u;
    s->dir = 0u;
    if (ws2_drop_chain_has(s->ch, 3u, 0x6F09D730u) ||
        s->frame_ra == 0x6F09D730u || s->frame_ra == 0x6F0A22C0u)
        s->dir = 2u;                  /* receive pump */
    else if (ws2_drop_chain_has(s->ch, 3u, 0x6F998B20u) ||
             s->frame_ra == 0x6F998B20u)
        s->dir = 1u;                  /* send path */
    /* The DEC for this send has not run yet, so it will be number dec+1. */
    s->seq = atomic_load_explicit(&g_drop_c_dec, memory_order_relaxed) + 1u;
    if (s->argop == 0x27u)
        ws2_drop_sink27_push(s);
    if (!atomic_load_explicit(&g_drop_sink_first_valid, memory_order_relaxed)) {
        g_drop_sink_first = *s;
        atomic_store_explicit(&g_drop_sink_first_valid, 1u,
                              memory_order_release);
    }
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

/* Registry removal.  6F998BB8 calls 6F99DF30(&registry, node) after the sink
 * callback returned, so a node that was sent (armed or not) normally dies
 * inside the same hook call.  Reading the deadline here, while the object is
 * still alive, is the only moment that survives: the node is freed right
 * after and the report may not touch it.  Same argument layout as the sink:
 * [esp] is the return address, [esp+4] the node. */
static void ws2_drop_rm(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_rm, 1u, memory_order_relaxed);
    if (!c->esp || (c->esp & 3u) || !ws2_trace_in_stack(c->esp + 0x08u))
        return;
    uint32_t ptr = wc3_legacy_rd32g(c->esp + 0x04u);
    if (!ptr) return;
    uint32_t f54 = wc3_legacy_rd32g(ptr + 0x54u);
    if (!f54) return;
    atomic_fetch_add_explicit(&g_drop_c_rm54, 1u, memory_order_relaxed);
    ws2_drop_push(WS2_DROP_RM, ptr, f54, wc3_legacy_rd32g(ptr + 0x0Cu),
                  wc3_legacy_rd32g(ptr + 0x3Cu), 0u, 0u, 0u, 0u, 0u, 0u,
                  c, c->esp);
}

/* §12.13.4: the flush's own operands, and therefore the arm's.
 *
 * 6F999B50(sp=edx, this=mgr) builds an array at [ebp-0x104] of {key, node}
 * pairs, stride 8, from the pending-node list at [mgr+0xD4].  The filter walk
 * (6F999C49/6F999C62/6F999C68) rewrites each surviving entry's key to the
 * ordinal it assigned, then 6F999E23 loads the key of the entry whose node is
 * the list head ([esi+0xD4]) into [ebp-0x1D8].  The send loop compares that
 * trigger key with each entry's key at 6F99A0D1 and arms 6F998880(node, 2000)
 * whenever the two differ (6F99A0E6).  The arm set therefore follows the keys
 * the guest compares, not an index: the record prints each recorded key, the
 * trigger key read from the same array slot (`tkey`), and the derived flag.
 * A flush that carries a second pending node arms it, and [node+0x54] is never
 * written back to 0 by the network module, so that node's next enqueue is
 * refused by 6F99B870 and the pump 6F09D730 treats the refusal as fatal.
 *
 * Only guest stack words are read here: the array lives in the flush frame and
 * the guest reads the same entries at 6F99A091/6F99A096.  The node is guest
 * heap and is resolved at print time, under the HLE lock, through the page
 * map.  `have` is 0 when `trig` is outside `count` (the corpus cannot do that:
 * 6F999E13 only tails to 6F999E23 on a match) or when the index would leave
 * the frame; the print then says `arm=-1`, never a guess. */

/* §12.15: the order of enqueues and flushes around the drop.  The per-node rows
 * answer "did this node ever enqueue while its marker was still set"; run13 left
 * the complementary question open, because the flush that armed B saw A as the
 * list head, so A's message had to be enqueued no later than the trigger's own.
 * A bounded ring of the last WS2_DROP_ORDER events with millisecond stamps shows
 * that interleaving directly instead of inferring it from per-node windows.
 * Lock-free and bounded like the event ring: the dispatcher still takes no host
 * lock and calls no stdio; the report prints it once, at the final stop.  It is
 * declared before the flush probe because a flush is itself an event. */
#define WS2_DROP_ORDER 512u
typedef struct {
    uint32_t t;        /* stamped last: 0 means "slot not ready" */
    uint32_t kind;     /* 1 = enqueue, 2 = flush */
    uint32_t node, key, seq, prev64, flag, caller, msg, tick;
    uint32_t a, b, c;  /* enq: conn, f54, head; flush: count, edx, head */
    uint32_t tid;      /* host thread that wrote the event (§12.22) */
} Ws2DropOrderRec;
static Ws2DropOrderRec g_drop_order[WS2_DROP_ORDER];
static _Atomic uint32_t g_drop_order_pos;

static void ws2_drop_order_push(uint32_t kind, uint32_t node, uint32_t key,
                                uint32_t seq, uint32_t prev64, uint32_t flag,
                                uint32_t caller, uint32_t msg, uint32_t tick,
                                uint32_t a, uint32_t b, uint32_t c)
{
    unsigned pos = atomic_fetch_add_explicit(&g_drop_order_pos, 1u,
                                             memory_order_relaxed);
    Ws2DropOrderRec *o = &g_drop_order[pos % WS2_DROP_ORDER];
    o->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    o->kind = kind;
    o->node = node; o->key = key; o->seq = seq; o->prev64 = prev64;
    o->flag = flag; o->caller = caller; o->msg = msg; o->tick = tick;
    o->a = a; o->b = b; o->c = c;
    /* §12.22: the enqueue and the flush it causes can run on different guest
     * threads.  Stamping both with the host tid makes the handoff visible in
     * the order ring instead of inferring it from separate [net:stk]/[thr]
     * rows. */
    o->tid = (uint32_t)syscall(__NR_gettid);
    __atomic_store_n(&o->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

#define WS2_DROP_FLUSHES 16u
#define WS2_DROP_FLUSH_ENTRIES 4u
#define WS2_DROP_LIST_NODES 6u

typedef struct {
    uint32_t key, node;
} Ws2DropFlushEntry;

/* §12.14: the pending-node list as the flush sees it, in list order.  The
 * array above is the guest's own prefix of the same list; the walk is needed
 * because the trigger index only names a position, and because the per-node
 * marker [node+0x64] says whether the entry still owns a message after the
 * filter.  Captured at the probe, not at print time: the guest frees the nodes
 * during the send loop and the teardown. */
typedef struct {
    uint32_t node, key, conn, f54, f64, seq, tick, chain;
} Ws2DropListNode;

typedef struct {
    uint32_t t;          /* stamped last, so 0 means "not ready" */
    /* §12.18: the guest return address of the flush itself, i.e. [ebp+4] of
     * the frame the probe runs in.  It separates the two paths that call
     * 6F999B50: the enqueue path (6F99DA9C) and the release/ack path
     * (6F99DC72/6F99DC80 inside 6F99DC03, entered from 6F99DBB0).  Without
     * it the report can only say "not enqueue"; it cannot name the caller. */
    uint32_t caller;
    /* §12.20: identity of the enqueue that called the flush.  In
     * L_6F99DA70/DA72 ebx is the node that is putting its message, and
     * L_6F999B50 saves the caller's ebx with `push ebx` at 6F999B71, so the
     * word at [ebp-0x204] is that node even after the flush rewrites ebx.
     * `tid` separates the guest threads (game tick vs receive pump). */
    uint32_t enode, tid;
    uint32_t seq, trig, tkey, have, count, mgr, d8, d0, edx, n;
    uint32_t cc, head, listn;
    Ws2DropFlushEntry e[WS2_DROP_FLUSH_ENTRIES];
    Ws2DropListNode list[WS2_DROP_LIST_NODES];
} Ws2DropFlush;

static Ws2DropFlush g_drop_flush[WS2_DROP_FLUSHES];

static void ws2_drop_flush(CPU *c)
{
    unsigned seq = atomic_fetch_add_explicit(&g_drop_c_flush, 1u,
                                             memory_order_relaxed) + 1u;
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    /* Both endpoints of the 0x200-byte frame are inside one contiguous guest
     * stack window, so every word between them is readable. */
    if (!c->ebp || (c->ebp & 3u) || !ws2_trace_in_stack(c->ebp) ||
        !ws2_trace_in_stack(c->ebp - 0x200u))
        return;
    Ws2DropFlush *f = &g_drop_flush[seq % WS2_DROP_FLUSHES];
    f->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    /* §12.18: 6F999B50 runs as a clean call, so the guest stack still holds
     * the return address its caller pushed (6F99DA9C for enqueue,
     * 6F99DC72/6F99DC80 for the release/ack path) at [ebp+4].  Read it while
     * the frame is current; the probe fires on a tail inside the function, so
     * ebp is still the flush's. */
    f->caller = (c->ebp && !(c->ebp & 3u) &&
                 ws2_trace_in_stack(c->ebp + 4u))
                    ? wc3_legacy_rd32g(c->ebp + 4u)
                    : 0u;
    /* §12.20: the caller's saved ebx (push ebx at 6F999B71) is the enqueuing
     * node; `tid` tells whether the flush ran on the game tick or on the
     * receive pump, which is the part the caller address alone cannot show. */
    f->enode = (c->ebp && !(c->ebp & 3u) &&
                ws2_trace_in_stack(c->ebp - 0x204u))
                   ? wc3_legacy_rd32g(c->ebp - 0x204u)
                   : 0u;
    f->tid = (uint32_t)syscall(__NR_gettid);
    f->seq = seq;
    f->trig = c->eax;
    f->count = wc3_legacy_rd32g(c->ebp - 0x1DCu);
    f->mgr = wc3_legacy_rd32g(c->ebp - 0x1E8u);
    f->d8 = wc3_legacy_rd32g(c->ebp - 0x1D8u);
    f->d0 = wc3_legacy_rd32g(c->ebp - 0x1D0u);
    f->edx = wc3_legacy_rd32g(c->ebp - 0x200u);
    uint32_t n = f->count;
    if (n > WS2_DROP_FLUSH_ENTRIES) n = WS2_DROP_FLUSH_ENTRIES;
    f->n = n;
    for (uint32_t i = 0; i < n; i++) {
        f->e[i].key = wc3_legacy_rd32g(c->ebp - 0x104u + i * 8u);
        f->e[i].node = wc3_legacy_rd32g(c->ebp - 0x100u + i * 8u);
    }
    /* The guest loads this same word at 6F999E23 (array[eax].key) and stores
     * it to [ebp-0x1D8]; the send loop compares each entry's key with it at
     * 6F99A0D1.  Read it here so the arm set follows the words the guest
     * compares, even when the 4-entry cap does not reach the trigger.  The
     * frame gives the array room for 0x104/8 = 32 entries, so `trig < 0x20`
     * bounds the read to the same frame. */
    f->tkey = 0u;
    f->have = 0u;
    if (f->trig < f->count && f->trig < 0x20u) {
        f->tkey = wc3_legacy_rd32g(c->ebp - 0x104u + f->trig * 8u);
        f->have = 1u;   /* key 0 is entry 0's ordinal, not "missing" */
    }
    /* §12.14: walk the pending list itself.  The array above is only the
     * prefix the builder collected at 6F999BC0, and it stops at the first node
     * whose [node+0x64] is zero; the walk runs from the same head so it also
     * shows whether a later node is non-empty (the builder would have stopped
     * before it) and what each node's connection and deadline are.  The link
     * is the guest's own at 6F999BE8: next = [[mgr+0xCC] + node + 4]; the
     * manager constructor stores 0 at [mgr+0xCC], so in practice it is
     * [node+4], but the bias is read rather than assumed.  Captured here
     * because the send loop frees nodes and the teardown frees the rest. */
    f->cc = f->head = 0u;
    f->listn = 0u;
    if (f->mgr) {
        int ok = 1;
        uint32_t cc = ws2_drop_rd_safe(f->mgr + 0xCCu, 4u, &ok);
        uint32_t node = ok ? ws2_drop_rd_safe(f->mgr + 0xD4u, 4u, &ok) : 0u;
        f->cc = cc;
        f->head = node;
        for (uint32_t i = 0; i < WS2_DROP_LIST_NODES; i++) {
            if (!ok || !node || node > 0xFFFF0000u) break;
            uint32_t f64 = ws2_drop_rd_safe(node + 0x64u, 4u, &ok);
            if (!ok) break;
            Ws2DropListNode *e = &f->list[i];
            e->node = node;
            e->f64 = f64;
            e->key = ws2_drop_rd_safe(node + 0x0Cu, 4u, &ok);
            e->conn = ws2_drop_rd_safe(node + 0x3Cu, 4u, &ok);
            e->f54 = ws2_drop_rd_safe(node + 0x54u, 4u, &ok);
            e->seq = ws2_drop_rd_safe(node + 0x60u, 4u, &ok);
            e->tick = ws2_drop_rd_safe(node + 0x5Cu, 4u, &ok);
            e->chain = f64 ? ws2_drop_rd_safe(f64, 4u, &ok) : 0u;
            f->listn = i + 1u;
            if (!ok) break;
            if (cc > 0xFFFFFFFFu - node - 4u) break;
            uint32_t next = ws2_drop_rd_safe(cc + node + 4u, 4u, &ok);
            if (next == node) break;
            node = next;
        }
    }
    __atomic_store_n(&f->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
    /* §12.15: mark the flush in the order ring at the same instant, so the
     * event stream shows which enqueues preceded it and which node's message
     * the builder saw first.  Entry 0 is the head; entry 1 is the node the
     * loop is about to arm. */
    ws2_drop_order_push(2u, n ? f->e[0].node : 0u, n ? f->e[0].key : 0u,
                        seq, 0u, 0u, f->caller,
                        n > 1u ? f->e[1].node : 0u, 0u,
                        f->count, f->edx, f->head);
}

/* The deadline at [node+0x54] is written by exactly one function, 6F998880, as
 * GetTickCount()+edx, and the network module never writes 0 back: 6F9980E7
 * only turns a consumed deadline into -1.  An armed deadline is therefore the
 * whole drop, and the writer is probed directly.  Every observed caller passes
 * edx=0x7D0 and the return address names the site:
 *   6F9986C0  peer tick; ebx is zeroed at entry, so this site does not arm
 *   6F99C4B4  flush-all walk; arms while the loop cursor differs from the end
 *   6F99A0EB  the sink's own opcode handler, right after 6F995060 returns, when
 *             the caller's [ebp-0x1E4] differs from [ebp-0x1D8]
 * The last one is on the failing send's own path.  dispatch() probes before the
 * callee runs, so c->ebp and the caller's words are still the ones that decide;
 * 6F995060 is latched on entry so the report can show whether the frame sender
 * changed either word.  The probe only records: stdio belongs to the HLE side. */
typedef struct {
    uint32_t t, ra, ecx, edx, e4, d8, d0, dc, e8, ec;
} Ws2DropCaller;

typedef struct {
    uint32_t t, obj, to, ra, f54, f3c, key, f50, ebx, esi, edi;
    uint32_t e4, d8, d0, dc, e8, ec;
    Ws2DropCaller pre;
} Ws2DropArm;

static Ws2DropCaller g_drop_pre;
static Ws2DropArm g_drop_arm_last, g_drop_arm_first;
static _Atomic uint32_t g_drop_c_arm, g_drop_arm_first_valid;

static void ws2_drop_caller_read(Ws2DropCaller *o, const CPU *c,
                                 uint32_t expect_ra)
{
    o->t = ws2_trace_now_ms();
    o->ra = 0u;
    if (c->esp && !(c->esp & 3u) && ws2_trace_in_stack(c->esp))
        o->ra = wc3_legacy_rd32g(c->esp);
    o->ecx = c->ecx;
    o->edx = c->edx;
    o->e4 = o->d8 = o->d0 = o->dc = o->e8 = o->ec = 0u;
    if (o->ra != expect_ra || !c->ebp || (c->ebp & 3u) ||
        !ws2_trace_in_stack(c->ebp) ||
        !ws2_trace_in_stack(c->ebp - 0x200u))
        return;
    /* The caller frame is the live guest stack of the running thread: the
     * window check is enough, and no page-map walk belongs on a per-message
     * probe.  Same read as the guest's own cmp at 6F99A0D7. */
    o->e4 = wc3_legacy_rd32g(c->ebp - 0x1E4u);
    o->d8 = wc3_legacy_rd32g(c->ebp - 0x1D8u);
    o->d0 = wc3_legacy_rd32g(c->ebp - 0x1D0u);
    o->dc = wc3_legacy_rd32g(c->ebp - 0x1DCu);
    o->e8 = wc3_legacy_rd32g(c->ebp - 0x1E8u);
    o->ec = wc3_legacy_rd32g(c->ebp - 0x1ECu);
}

/* Every dispatched message goes through 6F995060 (ecx=[owner+0x3C],
 * edx=&out).  Latched, never printed here. */
static void ws2_drop_presend(CPU *c)
{
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    ws2_drop_caller_read(&g_drop_pre, c, 0x6F99A0D1u);
}

static void ws2_drop_arm(CPU *c)
{
    Ws2DropArm *a = &g_drop_arm_last;
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    a->t = ws2_trace_now_ms();
    a->ra = 0u;
    if (c->esp && !(c->esp & 3u) && ws2_trace_in_stack(c->esp))
        a->ra = wc3_legacy_rd32g(c->esp);
    a->obj = c->ecx;
    a->to = c->edx;
    a->ebx = c->ebx;
    a->esi = c->esi;
    a->edi = c->edi;
    a->f54 = a->f3c = a->key = a->f50 = 0u;
    if (a->obj && ws2_guest_readable_fresh(a->obj, 0x58u)) {
        a->f54 = wc3_legacy_rd32g(a->obj + 0x54u);
        a->f3c = wc3_legacy_rd32g(a->obj + 0x3Cu);
        a->f50 = wc3_legacy_rd32g(a->obj + 0x50u);
        a->key = wc3_legacy_rd32g(a->obj + 0x0Cu);
    }
    a->e4 = a->d8 = a->d0 = a->dc = a->e8 = a->ec = 0u;
    if (a->ra == 0x6F99A0EBu && c->ebp && !(c->ebp & 3u) &&
        ws2_trace_in_stack(c->ebp) &&
        ws2_trace_in_stack(c->ebp - 0x200u)) {
        a->e4 = wc3_legacy_rd32g(c->ebp - 0x1E4u);
        a->d8 = wc3_legacy_rd32g(c->ebp - 0x1D8u);
        a->d0 = wc3_legacy_rd32g(c->ebp - 0x1D0u);
        a->dc = wc3_legacy_rd32g(c->ebp - 0x1DCu);
        a->e8 = wc3_legacy_rd32g(c->ebp - 0x1E8u);
        a->ec = wc3_legacy_rd32g(c->ebp - 0x1ECu);
    }
    a->pre = g_drop_pre;
    if (!atomic_load_explicit(&g_drop_arm_first_valid, memory_order_relaxed)) {
        g_drop_arm_first = *a;
        atomic_store_explicit(&g_drop_arm_first_valid, 1u,
                              memory_order_release);
    }
    atomic_fetch_add_explicit(&g_drop_c_arm, 1u, memory_order_relaxed);
}

/* ---- §12.16: the router that arms B -------------------------------------
 * Run14 and the corpus proved the flush branch is not taken at trig=0 and the
 * only other 2000 ms writer is the 0x27 handler's router:
 *   6F99B988 -> 6F99C3E0 -> 6F99C3FC -> tail 6F99C445 (ebx = processed node,
 *   ecx = registry entry) -> walks the list at [ecx+0xD4] by [esi+0xB4] ->
 *   tail 6F99C48D, which sends 0x0E to [esi+0x3C] and calls
 *   6F998880(esi, 0x7D0).  The other exits are tails to 6F99C4BB (return 1:
 *   ebx != head) and 6F99C4C0 (return 2).
 * Every exit is a drained tail, so the probe runs before the branch and sees
 * the router's own registers.  Ring of 16, printed in the final report only. */
#define WS2_DROP_ROUTES 16u
typedef struct {
    uint32_t t;          /* written last with release; 0 = empty slot */
    uint32_t site;       /* 1 entry, 2 arm, 3 return 1, 4 return 2 */
    uint32_t ra, ctx, ebx, esi, head, dl;
    uint32_t e80, eb4, e54, s80, sb4, s54;
} Ws2DropRoute;
static Ws2DropRoute g_drop_routes[WS2_DROP_ROUTES];
static _Atomic uint32_t g_drop_route_pos;

static void ws2_drop_route(CPU *c, uint32_t site)
{
    uint32_t n = atomic_fetch_add_explicit(&g_drop_route_pos, 1u,
                                           memory_order_relaxed);
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    Ws2DropRoute *r = &g_drop_routes[n % WS2_DROP_ROUTES];
    r->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->site = site;
    r->ra = 0u;
    if (c->esp && !(c->esp & 3u) && ws2_trace_in_stack(c->esp))
        r->ra = wc3_legacy_rd32g(c->esp);
    r->ctx = c->ecx;
    r->ebx = c->ebx;
    r->esi = c->esi;
    r->dl = c->edx & 0xFFu;
    r->head = r->e80 = r->eb4 = r->e54 = 0u;
    r->s80 = r->sb4 = r->s54 = 0u;
    if (r->ctx && ws2_guest_readable_fresh(r->ctx + 0xD4u, 4u))
        r->head = wc3_legacy_rd32g(r->ctx + 0xD4u);
    if (r->ebx && ws2_guest_readable_fresh(r->ebx + 0x54u, 4u)) {
        r->e80 = wc3_legacy_rd32g(r->ebx + 0x80u);
        r->eb4 = wc3_legacy_rd32g(r->ebx + 0xB4u);
        r->e54 = wc3_legacy_rd32g(r->ebx + 0x54u);
    }
    if (r->esi && r->esi != r->ebx &&
        ws2_guest_readable_fresh(r->esi + 0x54u, 4u)) {
        r->s80 = wc3_legacy_rd32g(r->esi + 0x80u);
        r->sb4 = wc3_legacy_rd32g(r->esi + 0xB4u);
        r->s54 = wc3_legacy_rd32g(r->esi + 0x54u);
    }
    __atomic_store_n(&r->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

static void ws2_drop_close(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_close, 1u, memory_order_relaxed);
    uint32_t conn = c->ecx, handle = 0u, vt = 0u;
    if (conn) {
        int ok = 1;
        handle = ws2_drop_rd_safe(conn + 0x04u, 4u, &ok);
        vt = ws2_drop_rd_safe(conn, 4u, &ok);
    }
    ws2_drop_push(WS2_DROP_CLOSE, conn, handle, vt, 0u, 0u, 0u, 0u, 0u, 0u,
                  0u, c, c->esp);
}

/* ---- §12.14: where the second pending node comes from --------------------
 * The 2026-12-14 run12 flush carried two nodes.  The head (A) was a node the
 * UDP discovery receive had created 62 s earlier, the second (B) was the TCP
 * client.  Only B was armed, and B's next inbound frame hit the guard.  The
 * open question is why A was pending at all: the flush count is 1, so A cannot
 * have been queued since 59,038 -- an earlier flush would have seen it.  A was
 * therefore enqueued in the same handler call as B, and its send/queue step did
 * not flush (6F99DA90 saw a non-empty chain).
 *
 * Two probes close that: the receive hook names the key and mode of every
 * delivery, and the two enqueue entries name the node and the marker value the
 * enqueue found.  Both are aggregate tables, not ring records, because the hook
 * runs 800 times and the enqueue ~700 times in one run.
 */
#define WS2_DROP_KEYROWS 16u
typedef struct {
    uint32_t key, conn, arg2, mode, first_mode, count, first_t, last_t;
} Ws2DropKeyRow;
static Ws2DropKeyRow g_drop_keys[WS2_DROP_KEYROWS];
static _Atomic uint32_t g_drop_c_key_overflow;

/* 6F998B20(conn, buf, mode, key).  The hook is dispatched through a stored
 * function pointer, so at probe time esp still points at the return address and
 * the four arguments follow it; the frame's own reads agree: 6F998B7B switches
 * on arg3 ([ebp+0x10]) and passes arg4 ([ebp+0x14]) to the registry lookup
 * 6F999050, so arg4 is the key.  arg1 is reported as conn: the hook is per
 * connection, but the decisive column here is `key`, which names the channel
 * the frame belongs to regardless of how arg1 is used later. */
static void ws2_drop_hook(CPU *c)
{
    atomic_fetch_add_explicit(&g_drop_c_b20, 1u, memory_order_relaxed);
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    if (!c->esp || (c->esp & 3u) || !ws2_trace_in_stack(c->esp + 0x10u))
        return;
    uint32_t conn = wc3_legacy_rd32g(c->esp + 0x04u);
    uint32_t arg2 = wc3_legacy_rd32g(c->esp + 0x08u);
    uint32_t mode = wc3_legacy_rd32g(c->esp + 0x0Cu);
    uint32_t key  = wc3_legacy_rd32g(c->esp + 0x10u);
    uint32_t now = ws2_trace_now_ms();
    Ws2DropKeyRow *r = 0;
    for (unsigned i = 0; i < WS2_DROP_KEYROWS; i++)
        if (g_drop_keys[i].count && g_drop_keys[i].key == key) {
            r = &g_drop_keys[i];
            break;
        }
    if (!r) {
        for (unsigned i = 0; i < WS2_DROP_KEYROWS; i++)
            if (!g_drop_keys[i].count) { r = &g_drop_keys[i]; break; }
        if (!r) {
            atomic_fetch_add_explicit(&g_drop_c_key_overflow, 1u,
                                      memory_order_relaxed);
            return;
        }
        r->key = key;
        r->first_t = now;
        r->arg2 = arg2;
        r->first_mode = mode;
        r->count = 0;
    }
    r->count++;
    r->last_t = now;
    r->mode = mode;
    r->conn = conn;
}

/* The two enqueue entries differ only by the branch that reaches them:
 * 6F99DA70 runs when [node+0x64] was 0, 6F99DA72 when it was already set.  The
 * probe reads the marker before either body writes it, so `prev64 == 0` names
 * 6F99DA70 and a non-zero value names 6F99DA72 without a second site flag.
 *
 * Registers at the tail: ebx is the node (the caller only reads [ebx+0x64],
 * never writes ebx, so CPU.ebx is still that node), edi is the new message
 * (its first word is the chain link), esi is the manager ([ebp+0x10] of the
 * caller).  Every heap read is page-map checked: the node and connection can
 * be freed by a concurrent teardown, exactly like the arm probe. */
#define WS2_DROP_NODEROWS 8u
typedef struct {
    uint32_t node, msg, mgr, conn, handle, key;
    uint32_t count, first_t, last_t;
    uint32_t prev64_first, prev64_last;
    uint32_t seq, tick, f54, flag, ra;
    uint32_t msg_next, m1c8, me4, head;
    uint32_t tid;        /* §12.22: host thread of the last enqueue */
} Ws2DropNodeRow;
static Ws2DropNodeRow g_drop_nodes[WS2_DROP_NODEROWS];
static _Atomic uint32_t g_drop_c_node_overflow;

static void ws2_drop_enq(CPU *c, uint32_t caller)
{
    atomic_fetch_add_explicit(&g_drop_c_enq, 1u, memory_order_relaxed);
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    uint32_t node = c->ebx, msg = c->edi, mgr = c->esi;
    if (!node) {
        atomic_fetch_add_explicit(&g_drop_c_enq_drop, 1u,
                                  memory_order_relaxed);
        return;
    }
    int ok = 1;
    uint32_t prev64 = ws2_drop_rd_safe(node + 0x64u, 4u, &ok);
    if (!ok) {
        atomic_fetch_add_explicit(&g_drop_c_enq_drop, 1u,
                                  memory_order_relaxed);
        return;
    }
    uint32_t seq  = ws2_drop_rd_safe(node + 0x60u, 4u, &ok);
    uint32_t tick = ws2_drop_rd_safe(node + 0x5Cu, 4u, &ok);
    uint32_t f54  = ws2_drop_rd_safe(node + 0x54u, 4u, &ok);
    uint32_t conn = ws2_drop_rd_safe(node + 0x3Cu, 4u, &ok);
    uint32_t key  = ws2_drop_rd_safe(node + 0x0Cu, 4u, &ok);
    uint32_t handle = conn ? ws2_drop_rd_safe(conn + 0x04u, 4u, &ok) : 0u;
    uint32_t msg_next = msg ? ws2_drop_rd_safe(msg, 4u, &ok) : 0u;
    uint32_t m1c8 = mgr ? ws2_drop_rd_safe(mgr + 0x1C8u, 4u, &ok) : 0u;
    uint32_t me4  = mgr ? ws2_drop_rd_safe(mgr + 0xE4u, 4u, &ok) : 0u;
    uint32_t head = mgr ? ws2_drop_rd_safe(mgr + 0xD4u, 4u, &ok) : 0u;
    uint32_t flag = 0u;
    if (c->ebp && !(c->ebp & 3u) && ws2_trace_in_stack(c->ebp - 0x18u))
        flag = wc3_legacy_rd32g(c->ebp - 0x18u);
    /* Two split entries tail into these targets.  6F99D870 (the send path)
     * owns ebp, so [ebp-0x18] is its flag.  L_6F99DA36 is a continuation of a
     * different frame, so the same word is only meaningful when the return
     * address below names the send path; `ra` is recorded so the report can
     * tell the entries apart instead of trusting the flag blindly. */
    uint32_t ra = 0u;
    if (c->esp && !(c->esp & 3u) && ws2_trace_in_stack(c->esp))
        ra = wc3_legacy_rd32g(c->esp);
    /* A drained tail does not push a return address, and c->esp is only synced
     * at call boundaries, so the word at [c->esp] can be host-looking garbage
     * (run13: 9A8648A1/9B864845).  The drain does know the tail caller, so that
     * value is preferred for `ra` and the order ring keeps it per event. */
    if (caller) ra = caller;
    if (prev64)
        atomic_fetch_add_explicit(&g_drop_c_enq_dup, 1u, memory_order_relaxed);
    uint32_t now = ws2_trace_now_ms();
    Ws2DropNodeRow *r = 0;
    for (unsigned i = 0; i < WS2_DROP_NODEROWS; i++)
        if (g_drop_nodes[i].count && g_drop_nodes[i].node == node) {
            r = &g_drop_nodes[i];
            break;
        }
    if (!r) {
        for (unsigned i = 0; i < WS2_DROP_NODEROWS; i++)
            if (!g_drop_nodes[i].count) { r = &g_drop_nodes[i]; break; }
        if (!r) {
            atomic_fetch_add_explicit(&g_drop_c_node_overflow, 1u,
                                      memory_order_relaxed);
            return;
        }
        r->node = node;
        r->msg = msg;
        r->first_t = now;
        r->prev64_first = prev64;
        r->count = 0;
    }
    r->count++;
    r->last_t = now;
    r->prev64_last = prev64;
    r->msg = msg;
    r->mgr = mgr;
    r->conn = conn;
    r->handle = handle;
    r->key = key;
    r->seq = seq;
    r->tick = tick;
    r->f54 = f54;
    r->flag = flag;
    r->ra = ra;
    r->msg_next = msg_next;
    r->m1c8 = m1c8;
    r->me4 = me4;
    r->head = head;
    r->tid = (uint32_t)syscall(__NR_gettid);
    /* §12.15: keep the event itself, not only the aggregate row.  `prev64` is
     * the marker the enqueue found, `flag` is the send path's [ebp-0x18] (only
     * meaningful when `caller` names the send path), and `tick` is the node's
     * own [node+0x5C] stamp; together with the flush marks this shows whether
     * A enqueued after B in the same tick or was left over from an earlier
     * one. */
    ws2_drop_order_push(1u, node, key, seq, prev64, flag, caller, msg, tick,
                        conn, f54, head);
}

/* §12.22: why the enqueue's own flush did not drain the node.
 *
 * 6F99A170 is entered by WC3_CLEAN_CALL_GENERIC from 6F99DA89, so the tail
 * probe never sees its entry.  It has three drained exits: 6F99A2A6 (shared
 * epilogue), 6F99A28D (6F96EAE0 found no handler), and 6F99A277 (slow trace
 * branch).  Sampling the epilogue before it pops edi/esi gives the node and
 * manager exactly as 6F99A170 left them.  The enqueue then checks the *new*
 * message's first word at 6F99DA90; [node+0x64] is the marker it wrote just
 * before the call, so `head`, `head0` and `head1` show whether the helper
 * replaced the marker with a second queued message during the call.
 *
 * `ra` is the clean call's return address ([ebp+4]); it must be 6F99DA8E for
 * the enqueue path and 6F99DC5C for the release path.  A row whose `ra`
 * differs is still recorded, because the same epilogue can be reached from
 * another clean caller, but it must not be read as an enqueue. */
#define WS2_DROP_A170S 32u
typedef struct {
    uint32_t t;          /* stamped last: 0 means "slot not ready" */
    uint32_t site;       /* 1 = 6F99A2A6, 2 = 6F99A28D, 3 = 6F99A277 */
    uint32_t tid;
    uint32_t mgr, node, ra;
    uint32_t head, head0, head1;   /* [node+0x64], [head], [head0] */
    uint32_t m1c8, d4, cc, e4;
    uint32_t f54, f5c, f60, f88, b4;
    uint32_t eax, ebx, ecx, edx, esp, ebp;
} Ws2DropA170;
static Ws2DropA170 g_drop_a170[WS2_DROP_A170S];
static _Atomic uint32_t g_drop_a170_pos;

static void ws2_drop_a170(CPU *c, uint32_t site)
{
    uint32_t n = atomic_fetch_add_explicit(&g_drop_a170_pos, 1u,
                                           memory_order_relaxed);
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    Ws2DropA170 *r = &g_drop_a170[n % WS2_DROP_A170S];
    r->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->site = site;
    r->tid = (uint32_t)syscall(__NR_gettid);
    r->mgr = c->esi;
    r->node = c->edi;
    r->eax = c->eax;
    r->ebx = c->ebx;
    r->ecx = c->ecx;
    r->edx = c->edx;
    r->esp = c->esp;
    r->ebp = c->ebp;
    r->ra = 0u;
    if (c->ebp && !(c->ebp & 3u) && ws2_trace_in_stack(c->ebp + 4u))
        r->ra = wc3_legacy_rd32g(c->ebp + 4u);
    int ok = 1;
    uint32_t node = r->node, mgr = r->mgr;
    r->head = node ? ws2_drop_rd_safe(node + 0x64u, 4u, &ok) : 0u;
    r->f54 = node ? ws2_drop_rd_safe(node + 0x54u, 4u, &ok) : 0u;
    r->f5c = node ? ws2_drop_rd_safe(node + 0x5Cu, 4u, &ok) : 0u;
    r->f60 = node ? ws2_drop_rd_safe(node + 0x60u, 4u, &ok) : 0u;
    r->f88 = node ? ws2_drop_rd_safe(node + 0x88u, 4u, &ok) : 0u;
    r->b4  = node ? ws2_drop_rd_safe(node + 0xB4u, 1u, &ok) : 0u;
    r->m1c8 = mgr ? ws2_drop_rd_safe(mgr + 0x1C8u, 4u, &ok) : 0u;
    r->d4 = mgr ? ws2_drop_rd_safe(mgr + 0xD4u, 4u, &ok) : 0u;
    r->cc = mgr ? ws2_drop_rd_safe(mgr + 0xCCu, 4u, &ok) : 0u;
    r->e4 = mgr ? ws2_drop_rd_safe(mgr + 0xE4u, 4u, &ok) : 0u;
    r->head0 = r->head ? ws2_drop_rd_safe(r->head, 4u, &ok) : 0u;
    r->head1 = r->head0 ? ws2_drop_rd_safe(r->head0, 4u, &ok) : 0u;
    __atomic_store_n(&r->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

/* §12.23: did the enqueue itself skip the flush, or did the flush run and
 * return without the node?  Run18 showed A pending at B's flush and no flush
 * record for A's own enqueue, but the A170 ring could not see it because
 * `[ebp-0x18] != 0` skips 6F99A170.  6F99DABF is the common tail after the
 * `[edi] == edi` check and after the optional 6F999B50 call, so its entry
 * carries both answers: `head64 == msg` means the marker survived (the flush
 * was skipped), `head64 != msg` means it was drained.  Recording `c->edi`
 * separately distinguishes a clobbered message pointer from a non-empty chain.
 *
 * The flush exits are sampled with the flush frame still live.  A148 returns 0
 * (early exit); A11B is the continuation after the array filter.  Their
 * `count`, `tkey`, `d0` and `edx` columns name the same words the report uses
 * for the final flush, so a flush that ran for A can be matched even when its
 * array was empty.  Bounded ring, lock-free, stamped last. */
#define WS2_DROP_EXQS 64u
typedef struct {
    uint32_t t;          /* stamped last: 0 means "slot not ready" */
    uint32_t site, tid;
    uint32_t ra, ebp, esp;
    uint32_t eax, ebx, ecx, edx, esi, edi;
    uint32_t node, msg, head64, msg0, flag, c1c, c20;
    uint32_t mgr, d4, f54;
    uint32_t count, tkey, d0, edx_frame, enode;
    /* §12.26: the selected-entry key read from [ebp-0x1E4] at the arm tail.
     * The arm branch at 6F99A0D7 compares it with tkey ([ebp-0x1D8]). */
    uint32_t e4;
    /* §12.24: the marker of the list head named by [mgr+0xD4].  At A148 the
     * head is the node the flush skipped; h64 == 0 proves that head is dead
     * (its message was already sent) instead of being a second pending node. */
    uint32_t h64;
} Ws2DropExq;
static Ws2DropExq g_drop_exq[WS2_DROP_EXQS];
static _Atomic uint32_t g_drop_exq_pos;

static void ws2_drop_exq(CPU *c, uint32_t site)
{
    uint32_t n = atomic_fetch_add_explicit(&g_drop_exq_pos, 1u,
                                           memory_order_relaxed);
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    Ws2DropExq *r = &g_drop_exq[n % WS2_DROP_EXQS];
    r->t = 0u;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    r->site = site;
    r->tid = (uint32_t)syscall(__NR_gettid);
    r->eax = c->eax;
    r->ebx = c->ebx;
    r->ecx = c->ecx;
    r->edx = c->edx;
    r->esi = c->esi;
    r->edi = c->edi;
    r->esp = c->esp;
    r->ebp = c->ebp;
    r->ra = 0u;
    r->flag = r->c1c = r->c20 = 0u;
    r->count = r->tkey = r->d0 = r->edx_frame = r->enode = 0u;
    r->e4 = 0u;
    int frame = c->ebp && !(c->ebp & 3u) &&
                ws2_trace_in_stack(c->ebp) &&
                ws2_trace_in_stack(c->ebp - 0x208u) &&
                ws2_trace_in_stack(c->ebp + 4u);
    if (frame) {
        r->ra = wc3_legacy_rd32g(c->ebp + 4u);
        if (site == 1u) {
            r->flag = wc3_legacy_rd32g(c->ebp - 0x18u);
            r->c1c = wc3_legacy_rd32g(c->ebp - 0x1Cu);
            r->c20 = wc3_legacy_rd32g(c->ebp - 0x20u);
        } else if (site == 4u) {
            /* A073 entry: the trigger key and the selected-entry key are
             * already stored by 6F999E2A/6F999E6C.  These are the two words
             * the arm branch compares at 6F99A0D7. */
            r->count = wc3_legacy_rd32g(c->ebp - 0x1DCu);
            r->tkey = wc3_legacy_rd32g(c->ebp - 0x1D8u);
            r->d0 = wc3_legacy_rd32g(c->ebp - 0x1D0u);
            r->e4 = wc3_legacy_rd32g(c->ebp - 0x1E4u);
            r->edx_frame = wc3_legacy_rd32g(c->ebp - 0x200u);
            r->enode = wc3_legacy_rd32g(c->ebp - 0x204u);
        } else {
            r->count = wc3_legacy_rd32g(c->ebp - 0x1DCu);
            r->tkey = wc3_legacy_rd32g(c->ebp - 0x1D8u);
            r->d0 = wc3_legacy_rd32g(c->ebp - 0x1D0u);
            r->edx_frame = wc3_legacy_rd32g(c->ebp - 0x200u);
            r->enode = wc3_legacy_rd32g(c->ebp - 0x204u);
        }
    }
    if (site == 4u) {
        /* The node the send loop is about to use is array[start].node; start
         * is the ordinal in [1D0], and the array base is [ebp-0x104]. */
        uint32_t idx = r->d0;
        r->node = (frame && idx < 0x20u)
                      ? wc3_legacy_rd32g(c->ebp - 0x100u + idx * 8u)
                      : 0u;
    } else {
        r->node = site == 1u ? c->ebx : r->enode;
    }
    r->msg = site == 1u ? c->edi : 0u;
    r->mgr = site == 1u ? c->esi : 0u;
    if (site != 1u && frame) r->mgr = wc3_legacy_rd32g(c->ebp - 0x1E8u);
    r->head64 = r->msg0 = r->d4 = r->f54 = r->h64 = 0u;
    int ok = 1;
    if (r->node) {
        r->head64 = ws2_drop_rd_safe(r->node + 0x64u, 4u, &ok);
        r->f54 = ws2_drop_rd_safe(r->node + 0x54u, 4u, &ok);
    }
    if (r->msg) r->msg0 = ws2_drop_rd_safe(r->msg, 4u, &ok);
    if (r->mgr) r->d4 = ws2_drop_rd_safe(r->mgr + 0xD4u, 4u, &ok);
    if (r->d4) r->h64 = ws2_drop_rd_safe(r->d4 + 0x64u, 4u, &ok);
    __atomic_store_n(&r->t, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

static void ws2_drop_site(CPU *c, uint32_t va, void (*fn)(CPU *), int by_fn,
                          uint32_t ctx)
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
        case WS2_DROP_PRESEND: ws2_drop_presend(c); break;
        case WS2_DROP_ARM:   ws2_drop_arm(c);   break;
        case WS2_DROP_RM:    ws2_drop_rm(c);    break;
        case WS2_DROP_FLUSH: ws2_drop_flush(c); break;
        case WS2_DROP_HOOK:  ws2_drop_hook(c);  break;
        case WS2_DROP_ENQ:   ws2_drop_enq(c, ctx); break;
        case WS2_DROP_ROUTE: ws2_drop_route(c, s->which); break;
        case WS2_DROP_A170:  ws2_drop_a170(c, s->which); break;
        case WS2_DROP_EXQ:   ws2_drop_exq(c, s->which); break;
        default: break;
        }
        return;
    }
}

static void ws2_drop_probe_va(CPU *c, uint32_t va)
{
    if (va) ws2_drop_site(c, va, NULL, 0, 0u);
}

static void ws2_drop_probe_fn(CPU *c, void (*fn)(CPU *), uint32_t tail_caller)
{
    if (fn) ws2_drop_site(c, 0u, fn, 1, tail_caller);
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
static unsigned g_drop_state_lines;

/* One slot per live connection.  A single slot rebound on every alternating
 * connection (run9: 640 `[net:bind]` lines and zero `[net:state]`), so the
 * per-connection state was never compared at all: each HLE call saw a
 * different conn/node than the previous one and only printed a bind.  A LAN
 * game has two connections; four slots also cover a reconnect race. */
#define WS2_DROP_WATCH 4u
typedef struct {
    uint32_t conn, node;
    uint32_t seq, hook, key, abort, cnt, head;
    uint32_t valid_ms;
    uint32_t birth;      /* node+0x50 at bind: node identity across events */
    int key2, ok;
} Ws2DropWatch;
static Ws2DropWatch g_drop_watch[WS2_DROP_WATCH];
static unsigned g_drop_watch_rr;
static uint32_t g_drop_state_birth;

static uint32_t ws2_drop_reg_key2_present(uint32_t head, uint32_t key)
{
    for (unsigned i = 0; i < 8u && head; i++) {
        /* A node is guest-heap and 6F99DF30 frees it on removal, so the map is
         * re-read per hop: the walk itself is what outlives the object. */
        if (!ws2_guest_readable_fresh(head, 0x10u)) return 0;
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
    char line[320];
    int k;
    if (c) {
        unsigned depth = (unsigned)c->disp_depth;
        unsigned slot = depth % WS2_GCALL_DEPTH;
        k = snprintf(line, sizeof line,
                     "[net:state] t=%u seq=%u>%u hook=%08X>%08X key=%u>%u "
                     "abort=%u>%u cnt=%u>%u key2=%d>%d nd=%08X conn=%08X "
                     "f50=%08X chain=%08X,%08X,%08X\n",
                     (unsigned)now, (unsigned)g_drop_p_seq, (unsigned)seq,
                     (unsigned)g_drop_p_hook, (unsigned)hook,
                     (unsigned)g_drop_p_key, (unsigned)key,
                     (unsigned)g_drop_p_abort, (unsigned)abort,
                     (unsigned)g_drop_p_cnt, (unsigned)cnt,
                     g_drop_p_key2, key2, (unsigned)g_drop_b_node,
                     (unsigned)g_drop_b_conn, (unsigned)g_drop_state_birth,
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 1u) %
                                             WS2_GCALL_DEPTH],
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 2u) %
                                             WS2_GCALL_DEPTH],
                     (unsigned)c->disp_chain[(slot + WS2_GCALL_DEPTH - 3u) %
                                             WS2_GCALL_DEPTH]);
    } else {
        k = snprintf(line, sizeof line,
                     "[net:state] t=%u seq=%u>%u hook=%08X>%08X key=%u>%u "
                     "abort=%u>%u cnt=%u>%u key2=%d>%d nd=%08X conn=%08X "
                     "f50=%08X chain=-\n",
                     (unsigned)now, (unsigned)g_drop_p_seq, (unsigned)seq,
                     (unsigned)g_drop_p_hook, (unsigned)hook,
                     (unsigned)g_drop_p_key, (unsigned)key,
                     (unsigned)g_drop_p_abort, (unsigned)abort,
                     (unsigned)g_drop_p_cnt, (unsigned)cnt,
                     g_drop_p_key2, key2, (unsigned)g_drop_b_node,
                     (unsigned)g_drop_b_conn, (unsigned)g_drop_state_birth);
    }
    if (k > 0) fwrite(line, 1, (size_t)k < sizeof line ? (size_t)k
                                                       : sizeof line - 1u,
                      stderr);
    ws2_drop_push(WS2_DROP_STATE, (uint32_t)key2, seq, hook, abort, cnt,
                  head & 0xFFFFu, 0u, 0u, 0u, 0u, c, 0u);
}

/* Called from wc3_net_ws2_call with the trace lock held.  One baseline per
 * connection (g_drop_watch): a bind happens only on a real change of the
 * watched pair, and the compare trigger excludes seq/head, which move on
 * every message and would spend the 12-line budget before the first flag. */
static void ws2_drop_sample(const CPU *c)
{
    uint32_t conn = atomic_load_explicit(&g_drop_conn_hint,
                                         memory_order_relaxed);
    uint32_t node = atomic_load_explicit(&g_drop_node_hint,
                                         memory_order_relaxed);
    /* A registry miss never publishes a node, and that is exactly the run the
     * timeline is needed for, so only the connection is required here. */
    if (!conn) return;
    if (atomic_load_explicit(&g_drop_reported, memory_order_acquire)) return;
    uint32_t now = ws2_trace_now_ms();
    Ws2DropWatch *w = 0;
    for (unsigned i = 0; i < WS2_DROP_WATCH; i++) {
        Ws2DropWatch *s = &g_drop_watch[i];
        if (s->conn != conn) continue;
        if (s->node && node && s->node != node) continue;
        w = s;
        break;
    }
    int bind = 0;
    if (!w) {
        /* A torn-down connection is replaced by a new node under the same
         * handle: reuse that handle's slot instead of spending another one. */
        for (unsigned i = 0; i < WS2_DROP_WATCH; i++)
            if (g_drop_watch[i].conn == conn) { w = &g_drop_watch[i]; break; }
    }
    if (!w) {
        for (unsigned i = 0; i < WS2_DROP_WATCH; i++)
            if (!g_drop_watch[i].conn) { w = &g_drop_watch[i]; break; }
        if (!w) w = &g_drop_watch[g_drop_watch_rr++ % WS2_DROP_WATCH];
        w->conn = conn; w->node = 0; w->seq = 0; w->hook = 0; w->key = 0;
        w->abort = 0; w->cnt = 0; w->head = 0; w->valid_ms = 0;
        w->birth = 0; w->key2 = 0; w->ok = 0;
        bind = 1;
    }
    if (!w->node && node) { w->node = node; bind = 1; }
    if (w->node && !node) node = w->node;   /* hint lost: keep the known node */
    /* Both objects are re-validated on every sample, with a fresh page map:
     * the connection is freed during teardown and the registry node is freed
     * by the removal that 6F998BB8 performs, both within one second of the
     * reads that follow.  A 100 ms cache was measured fatal once already. */
    int forced = atomic_load_explicit(&g_ws2_gcall_stop, memory_order_relaxed);
    if (bind || forced || now - w->valid_ms > 100u) {
        w->valid_ms = now;
        if (!ws2_guest_readable_fresh2(conn, 0x44u, node,
                                       node ? 0x58u : 0u)) {
            w->ok = 0;
            return;
        }
        w->ok = 1;
        if (bind) {
            w->seq = wc3_legacy_rd32g(conn + 0x38u);
            w->hook = wc3_legacy_rd32g(conn + 0x3Cu);
            w->key = wc3_legacy_rd32g(conn + 0x40u);
            w->abort = node ? wc3_legacy_rd32g(node + 0x54u) : 0u;
            w->cnt = wc3_legacy_rd32g(WS2_DROP_REG_COUNT);
            w->head = wc3_legacy_rd32g(WS2_DROP_REG_HEAD);
            w->key2 = ws2_drop_reg_key2_present(w->head, w->key);
            w->birth = node ? wc3_legacy_rd32g(node + 0x50u) : 0u;
            g_drop_b_conn = conn;
            g_drop_b_node = node;
            fprintf(stderr, "[net:bind] t=%u conn=%08X node=%08X\n",
                    (unsigned)now, (unsigned)conn, (unsigned)node);
            return;
        }
    }
    if (!w->ok) return;
    uint32_t seq = wc3_legacy_rd32g(conn + 0x38u);
    uint32_t hook = wc3_legacy_rd32g(conn + 0x3Cu);
    uint32_t key = wc3_legacy_rd32g(conn + 0x40u);
    uint32_t abort = node ? wc3_legacy_rd32g(node + 0x54u) : 0u;
    uint32_t cnt = wc3_legacy_rd32g(WS2_DROP_REG_COUNT);
    uint32_t head = wc3_legacy_rd32g(WS2_DROP_REG_HEAD);
    int key2 = ws2_drop_reg_key2_present(head, key);
    if (hook == w->hook && key == w->key && abort == w->abort &&
        cnt == w->cnt && key2 == w->key2) {
        w->seq = seq;
        w->head = head;
        return;
    }
    g_drop_b_conn = conn;
    g_drop_b_node = node;
    g_drop_p_seq = w->seq;
    g_drop_p_hook = w->hook;
    g_drop_p_key = w->key;
    g_drop_p_abort = w->abort;
    g_drop_p_cnt = w->cnt;
    g_drop_p_head = w->head;
    g_drop_p_key2 = w->key2;
    g_drop_state_birth = w->birth;
    ws2_drop_state_line(now, seq, hook, key, abort, cnt, head, key2, c);
    w->seq = seq;
    w->hook = hook;
    w->key = key;
    w->abort = abort;
    w->cnt = cnt;
    w->head = head;
    w->key2 = key2;
}

/* ---- report -------------------------------------------------------------
 * Runs from ws2_trace_end_locked, i.e. on the HLE side with the trace lock
 * held, so the heap objects can be validated before they are read. */
static uint32_t ws2_drop_rd_safe(uint32_t va, uint32_t n, int *ok)
{
    if (!*ok || !va) return 0u;
    if (!ws2_guest_readable_fresh(va, n)) { *ok = 0; return 0u; }
    return wc3_legacy_rd32g(va);
}

/* One sink sample, one line.  r/slot/o20/o24 exist so the reader can prove the
 * frame before trusting op/len: at sink entry [esp] must be 6F96EF8A, [esp+4]
 * a guest stack word, and [obj+0x24] the member vtable 6FA8024C of the class
 * built by 6F981BA0.  A sample that fails any of the three is not the object
 * 6F96EF0A measured, so op/len from it mean nothing. */
static void ws2_drop_sink_line(const char *tag, const Ws2DropSinkSnap *s,
                               unsigned guard, int fatal, int latched,
                               int stale)
{
    fprintf(stderr,
            "[net:sink%s] t=%u obj=%08X vt=%08X r=%08X slot=%08X "
            "o20=%08X o24=%08X f50=%08X f54=%08X f58=%08X "
            "f60=%08X f5c=%08X f64=%08X op=%u len=%u argop=%u "
            "arglen=%u conn=%08X key=%08X back=%08X seq=%u guard=%u fatal=%d latched=%d "
            "stale=%d chain=%08X,%08X,%08X dir=%u frap=%08X fra=%08X\n",
            tag, (unsigned)s->ms, (unsigned)s->obj, (unsigned)s->vt,
            (unsigned)s->r, (unsigned)s->slot, (unsigned)s->o20,
            (unsigned)s->o24, (unsigned)s->f50, (unsigned)s->f54,
            (unsigned)s->f58, (unsigned)s->f60, (unsigned)s->f5c,
            (unsigned)s->f64,
            (unsigned)s->op, (unsigned)s->len, (unsigned)s->argop,
            (unsigned)s->arglen, (unsigned)s->conn, (unsigned)s->key,
            (unsigned)s->back, (unsigned)s->seq, guard,
            fatal, latched, stale, (unsigned)s->ch[0], (unsigned)s->ch[1],
            (unsigned)s->ch[2], (unsigned)s->dir, (unsigned)s->frame_ebp,
            (unsigned)s->frame_ra);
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
            if (ws2_trace_in_stack(e->esp) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->esp);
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
            /* node is an address by now, not an object: 6F998BB8 removed it
             * from the registry before jumping here, and the connection is
             * freed by the teardown that follows.  Both were sampled by the
             * probe; this report reads no guest memory. */
            uint32_t node = e->c, conn = e->e;
            uint32_t hook = e->g, hkey = e->h, handle = e->f;
            fprintf(stderr,
                    "[net:dec] t=%u ret=%u sink=%u node=%08X len=%u "
                    "conn=%08X h=%08X hook=%08X/%u buf=%08X "
                    "chain=%08X,%08X,%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)e->b,
                    (unsigned)node, (unsigned)e->d, (unsigned)conn,
                    (unsigned)handle, (unsigned)hook, (unsigned)hkey,
                    (unsigned)e->i, (unsigned)e->ch[0],
                    (unsigned)e->ch[1], (unsigned)e->ch[2]);
            break;
        }
        case WS2_DROP_TEAR: {
            uint32_t ra = 0u, vt = e->d, close_fn = e->h, handle = e->e,
                     unsent = e->f, hook = e->g;
            if (ws2_trace_in_stack(e->esp) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->esp);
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
        case WS2_DROP_RM: {
            fprintf(stderr,
                    "[net:rm] t=%u ptr=%08X f54=%08X key=%08X conn=%08X "
                    "chain=%08X,%08X,%08X\n",
                    (unsigned)t, (unsigned)e->a, (unsigned)e->b,
                    (unsigned)e->c, (unsigned)e->d, (unsigned)e->ch[0],
                    (unsigned)e->ch[1], (unsigned)e->ch[2]);
            break;
        }
        case WS2_DROP_CLOSE: {
            uint32_t ra = 0u, handle = e->b;
            if (ws2_trace_in_stack(e->esp) && !(e->h & 3u))
                ra = wc3_legacy_rd32g(e->esp);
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

/* Printed by the report, never by the probe: the dispatcher path takes no host
 * lock and calls no stdio. */
static void ws2_drop_arm_line(const char *tag, const Ws2DropArm *a)
{
    fprintf(stderr,
            "[net:arm%s] t=%u ra=%08X obj=%08X to=%u key=%u f54=%08X "
            "f3c=%08X f50=%08X esi=%08X ebx=%08X edi=%08X "
            "e4=%08X d8=%08X d0=%08X dc=%08X e8=%08X ec=%08X "
            "pre t=%u ra=%08X ecx=%08X edx=%08X e4=%08X d8=%08X d0=%08X\n",
            tag, (unsigned)a->t, (unsigned)a->ra, (unsigned)a->obj,
            (unsigned)a->to, (unsigned)a->key, (unsigned)a->f54,
            (unsigned)a->f3c, (unsigned)a->f50, (unsigned)a->esi,
            (unsigned)a->ebx, (unsigned)a->edi, (unsigned)a->e4,
            (unsigned)a->d8, (unsigned)a->d0, (unsigned)a->dc,
            (unsigned)a->e8, (unsigned)a->ec, (unsigned)a->pre.t,
            (unsigned)a->pre.ra, (unsigned)a->pre.ecx,
            (unsigned)a->pre.edx, (unsigned)a->pre.e4,
            (unsigned)a->pre.d8, (unsigned)a->pre.d0);
}

/* §12.13.4: one line per flush, newest last.  The entries are resolved here,
 * under the HLE lock, with a fresh page map per node: the removal 6F99DF30 and
 * the teardown free these objects, and the interim report can run after them.
 * An entry marked arm=1 is one the loop arms (index != trig); if the drop is
 * this flush's doing, the node the sink later refused is one of them. */
static void ws2_drop_print_flushes(void)
{
    static unsigned printed;
    unsigned total = atomic_load_explicit(&g_drop_c_flush,
                                          memory_order_relaxed);
    /* Both the interim and the final report run; the cursor keeps the second
     * one from repeating lines it already printed, exactly like the ring. */
    if (total - printed > WS2_DROP_FLUSHES) {
        unsigned lost = total - printed - WS2_DROP_FLUSHES;
        fprintf(stderr, "[net:flush] ring lost %u records\n", (unsigned)lost);
        printed = total - WS2_DROP_FLUSHES;
    }
    for (unsigned seq = printed + 1u; seq <= total; seq++) {
        printed = seq;
        Ws2DropFlush *f = &g_drop_flush[seq % WS2_DROP_FLUSHES];
        uint32_t t = __atomic_load_n(&f->t, __ATOMIC_ACQUIRE);
        if (!t || f->seq != seq) continue;
        char ent[WS2_DROP_FLUSH_ENTRIES * 64u + 1u];
        size_t off = 0;
        ent[0] = '\0';
        for (uint32_t i = 0; i < f->n && i < WS2_DROP_FLUSH_ENTRIES; i++) {
            int ok = 1;
            uint32_t k2 = ws2_drop_rd_safe(f->e[i].node + 0x0Cu, 4u, &ok);
            uint32_t conn = ws2_drop_rd_safe(f->e[i].node + 0x3Cu, 4u, &ok);
            uint32_t f54 = ws2_drop_rd_safe(f->e[i].node + 0x54u, 4u, &ok);
            int armed = f->have ? (f->e[i].key != f->tkey ? 1 : 0) : -1;
            int w = snprintf(ent + off, sizeof ent - off,
                             " i=%u k=%08X n=%08X k2=%08X c=%08X a=%08X arm=%d",
                             (unsigned)i, (unsigned)f->e[i].key,
                             (unsigned)f->e[i].node, (unsigned)k2,
                             (unsigned)conn, (unsigned)f54, armed);
            if (w < 0 || (size_t)w >= sizeof ent - off) break;
            off += (size_t)w;
        }
        fprintf(stderr,
                "[net:flush] t=%u seq=%u caller=%08X enode=%08X tid=%u "
                "trig=%u tkey=%08X have=%u "
                "count=%u mgr=%08X d8=%08X d0=%08X edx=%08X%s\n",
                (unsigned)t, seq, (unsigned)f->caller, (unsigned)f->enode,
                (unsigned)f->tid, (unsigned)f->trig,
                (unsigned)f->tkey, (unsigned)f->have, (unsigned)f->count,
                (unsigned)f->mgr, (unsigned)f->d8, (unsigned)f->d0,
                (unsigned)f->edx, ent);
        if (f->head || f->listn) {
            char lst[WS2_DROP_LIST_NODES * 80u + 1u];
            size_t lo = 0;
            lst[0] = '\0';
            for (uint32_t i = 0; i < f->listn && i < WS2_DROP_LIST_NODES; i++) {
                const Ws2DropListNode *e = &f->list[i];
                int w = snprintf(lst + lo, sizeof lst - lo,
                                 " %u:n=%08X k=%08X c=%08X f54=%08X "
                                 "f64=%08X ch=%08X sq=%u tk=%u",
                                 (unsigned)i, (unsigned)e->node,
                                 (unsigned)e->key, (unsigned)e->conn,
                                 (unsigned)e->f54, (unsigned)e->f64,
                                 (unsigned)e->chain, (unsigned)e->seq,
                                 (unsigned)e->tick);
                if (w < 0 || (size_t)w >= sizeof lst - lo) break;
                lo += (size_t)w;
            }
            fprintf(stderr,
                    "[net:pend] t=%u seq=%u cc=%08X head=%08X n=%u%s\n",
                    (unsigned)t, seq, (unsigned)f->cc, (unsigned)f->head,
                    (unsigned)f->listn, lst);
        }
    }
}

/* §12.15: the raw order around the drop, oldest first.  Printed only on the
 * final report: the interim one runs at the verdict, when the last enqueues of
 * the teardown are still arriving, and those are exactly the records that make
 * the interleaving readable. */
static void ws2_drop_print_order(void)
{
    uint32_t total = atomic_load_explicit(&g_drop_order_pos,
                                          memory_order_relaxed);
    if (!total) return;
    uint32_t keep = total < WS2_DROP_ORDER ? total : WS2_DROP_ORDER;
    fprintf(stderr, "[net:order] n=%u total=%u\n", (unsigned)keep,
            (unsigned)total);
    for (uint32_t i = total - keep; i < total; i++) {
        const Ws2DropOrderRec *o = &g_drop_order[i % WS2_DROP_ORDER];
        uint32_t t = __atomic_load_n(&o->t, __ATOMIC_ACQUIRE);
        if (!t) continue;
        if (o->kind == 2u) {
            fprintf(stderr,
                    "[net:order] t=%u f seq=%u caller=%08X count=%u edx=%08X "
                    "head=%08X e0=%08X/k%08X e1=%08X tid=%u\n",
                    (unsigned)t, (unsigned)o->seq, (unsigned)o->caller,
                    (unsigned)o->a, (unsigned)o->b, (unsigned)o->c,
                    (unsigned)o->node, (unsigned)o->key, (unsigned)o->msg,
                    (unsigned)o->tid);
        } else {
            fprintf(stderr,
                    "[net:order] t=%u e node=%08X key=%08X seq=%u "
                    "prev64=%08X flag=%08X caller=%08X msg=%08X tick=%u "
                    "conn=%08X f54=%08X head=%08X tid=%u\n",
                    (unsigned)t, (unsigned)o->node, (unsigned)o->key,
                    (unsigned)o->seq, (unsigned)o->prev64, (unsigned)o->flag,
                    (unsigned)o->caller, (unsigned)o->msg, (unsigned)o->tick,
                    (unsigned)o->a, (unsigned)o->b, (unsigned)o->c,
                    (unsigned)o->tid);
        }
    }
}

/* §12.16: the router ring.  Printed only in the final report, like the order
 * ring: the arm that matters is the last one before the guard refuses. */
static void ws2_drop_print_routes(void)
{
    uint32_t total = atomic_load_explicit(&g_drop_route_pos,
                                          memory_order_relaxed);
    if (!total) return;
    uint32_t keep = total < WS2_DROP_ROUTES ? total : WS2_DROP_ROUTES;
    fprintf(stderr, "[net:route] n=%u total=%u\n", (unsigned)keep,
            (unsigned)total);
    for (uint32_t i = total - keep; i < total; i++) {
        const Ws2DropRoute *r = &g_drop_routes[i % WS2_DROP_ROUTES];
        uint32_t t = __atomic_load_n(&r->t, __ATOMIC_ACQUIRE);
        if (!t) continue;
        fprintf(stderr,
                "[net:route] t=%u site=%u ra=%08X ctx=%08X ebx=%08X esi=%08X "
                "head=%08X dl=%02X e80=%08X eb4=%08X e54=%08X "
                "s80=%08X sb4=%08X s54=%08X\n",
                (unsigned)t, (unsigned)r->site, (unsigned)r->ra,
                (unsigned)r->ctx, (unsigned)r->ebx, (unsigned)r->esi,
                (unsigned)r->head, (unsigned)r->dl, (unsigned)r->e80,
                (unsigned)r->eb4, (unsigned)r->e54, (unsigned)r->s80,
                (unsigned)r->sb4, (unsigned)r->s54);
    }
}

/* §12.22: the exits of 6F99A170, newest last.  Printed only in the final
 * report for the same reason as the order ring: the last rows before the guard
 * are the ones that name the enqueue whose own flush did not drain.  The ring
 * is bounded and lock-free; `t` is written last. */
static void ws2_drop_print_a170(void)
{
    uint32_t total = atomic_load_explicit(&g_drop_a170_pos,
                                          memory_order_relaxed);
    if (!total) return;
    uint32_t keep = total < WS2_DROP_A170S ? total : WS2_DROP_A170S;
    fprintf(stderr, "[net:a170] n=%u total=%u\n", (unsigned)keep,
            (unsigned)total);
    for (uint32_t i = total - keep; i < total; i++) {
        const Ws2DropA170 *r = &g_drop_a170[i % WS2_DROP_A170S];
        uint32_t t = __atomic_load_n(&r->t, __ATOMIC_ACQUIRE);
        if (!t) continue;
        fprintf(stderr,
                "[net:a170] t=%u site=%u tid=%u ra=%08X mgr=%08X node=%08X "
                "head=%08X h0=%08X h1=%08X m1c8=%08X d4=%08X cc=%08X "
                "e4=%08X f54=%08X f5c=%08X f60=%08X f88=%08X b4=%02X "
                "eax=%08X ebx=%08X ecx=%08X edx=%08X esp=%08X ebp=%08X\n",
                (unsigned)t, (unsigned)r->site, (unsigned)r->tid,
                (unsigned)r->ra, (unsigned)r->mgr, (unsigned)r->node,
                (unsigned)r->head, (unsigned)r->head0, (unsigned)r->head1,
                (unsigned)r->m1c8, (unsigned)r->d4, (unsigned)r->cc,
                (unsigned)r->e4, (unsigned)r->f54, (unsigned)r->f5c,
                (unsigned)r->f60, (unsigned)r->f88, (unsigned)r->b4,
                (unsigned)r->eax, (unsigned)r->ebx, (unsigned)r->ecx,
                (unsigned)r->edx, (unsigned)r->esp, (unsigned)r->ebp);
    }
}

/* §12.23: the enqueue tail and the flush exits that decide whether the
 * enqueue's own flush ran.  Printed newest last, like the other rings. */
static void ws2_drop_print_exq(void)
{
    uint32_t total = atomic_load_explicit(&g_drop_exq_pos,
                                          memory_order_relaxed);
    if (!total) return;
    uint32_t keep = total < WS2_DROP_EXQS ? total : WS2_DROP_EXQS;
    fprintf(stderr, "[net:exq] n=%u total=%u\n", (unsigned)keep,
            (unsigned)total);
    for (uint32_t i = total - keep; i < total; i++) {
        const Ws2DropExq *r = &g_drop_exq[i % WS2_DROP_EXQS];
        uint32_t t = __atomic_load_n(&r->t, __ATOMIC_ACQUIRE);
        if (!t) continue;
        fprintf(stderr,
                "[net:exq] t=%u site=%u tid=%u ra=%08X ebp=%08X node=%08X "
                "msg=%08X head64=%08X msg0=%08X flag=%08X c1c=%08X c20=%08X "
                "mgr=%08X d4=%08X h64=%08X f54=%08X count=%08X tkey=%08X "
                "e4=%08X d0=%08X edx=%08X enode=%08X\n",
                (unsigned)t, (unsigned)r->site, (unsigned)r->tid,
                (unsigned)r->ra, (unsigned)r->ebp, (unsigned)r->node,
                (unsigned)r->msg, (unsigned)r->head64, (unsigned)r->msg0,
                (unsigned)r->flag, (unsigned)r->c1c, (unsigned)r->c20,
                (unsigned)r->mgr, (unsigned)r->d4, (unsigned)r->h64,
                (unsigned)r->f54, (unsigned)r->count, (unsigned)r->tkey,
                (unsigned)r->e4, (unsigned)r->d0, (unsigned)r->edx_frame,
                (unsigned)r->enode);
    }
}

/* §12.24: every 0x27 sink entry, newest last.  `dispatch=1` means the guard
 * allowed the sink to continue; `dispatch=0` means f54 refused it.  The first
 * refused row after the arm is the exact frame the pump reacts to. */
static void ws2_drop_print_sink27(void)
{
    uint32_t total = atomic_load_explicit(&g_drop_sink27_pos,
                                          memory_order_relaxed);
    if (!total) return;
    uint32_t keep = total < WS2_DROP_SINK27 ? total : WS2_DROP_SINK27;
    fprintf(stderr, "[net:s27] n=%u total=%u\n", (unsigned)keep,
            (unsigned)total);
    for (uint32_t i = total - keep; i < total; i++) {
        const Ws2DropSink27 *r = &g_drop_sink27[i % WS2_DROP_SINK27];
        uint32_t t = __atomic_load_n(&r->t, __ATOMIC_ACQUIRE);
        if (!t) continue;
        fprintf(stderr,
                "[net:s27] t=%u seq=%u tid=%u obj=%08X conn=%08X key=%08X "
                "f54=%08X f60=%08X f64=%08X arglen=%u dir=%u dispatch=%u\n",
                (unsigned)t, (unsigned)r->seq, (unsigned)r->tid,
                (unsigned)r->obj, (unsigned)r->conn, (unsigned)r->key,
                (unsigned)r->f54, (unsigned)r->f60, (unsigned)r->f64,
                (unsigned)r->arglen, (unsigned)r->dir,
                (unsigned)r->dispatch);
    }
}

/* §12.14: the two aggregate tables.  Printed only on the final report: the
 * interim one runs at the verdict, while the enqueue that armed the deadline
 * has already happened, so both would carry the same rows and only add noise.
 * A row per key and per node is enough because the question is "did this node
 * ever enqueue while the previous marker was set", not "in what order". */
static void ws2_drop_print_nodes(void)
{
    uint32_t kw = atomic_load_explicit(&g_drop_c_key_overflow,
                                       memory_order_relaxed);
    uint32_t nw = atomic_load_explicit(&g_drop_c_node_overflow,
                                       memory_order_relaxed);
    for (unsigned i = 0; i < WS2_DROP_KEYROWS; i++) {
        const Ws2DropKeyRow *r = &g_drop_keys[i];
        if (!r->count) continue;
        fprintf(stderr,
                "[net:hook] t=%u key=%08X conn=%08X arg2=%08X mode=%u>%u "
                "count=%u window=%u..%u%s\n",
                (unsigned)r->last_t, (unsigned)r->key, (unsigned)r->conn,
                (unsigned)r->arg2, (unsigned)r->first_mode, (unsigned)r->mode,
                (unsigned)r->count, (unsigned)r->first_t,
                (unsigned)r->last_t, kw ? " (rows lost)" : "");
    }
    for (unsigned i = 0; i < WS2_DROP_NODEROWS; i++) {
        const Ws2DropNodeRow *r = &g_drop_nodes[i];
        if (!r->count) continue;
        fprintf(stderr,
                "[net:enq] t=%u node=%08X conn=%08X h=%08X key=%08X count=%u "
                "window=%u..%u prev64=%08X>%08X msg=%08X mnext=%08X f54=%08X "
                "seq=%u tick=%u flag=%08X ra=%08X mgr=%08X head=%08X "
                "m1c8=%08X me4=%08X tid=%u%s\n",
                (unsigned)r->last_t,
                (unsigned)r->node, (unsigned)r->conn, (unsigned)r->handle,
                (unsigned)r->key, (unsigned)r->count, (unsigned)r->first_t,
                (unsigned)r->last_t, (unsigned)r->prev64_first,
                (unsigned)r->prev64_last, (unsigned)r->msg,
                (unsigned)r->msg_next, (unsigned)r->f54, (unsigned)r->seq,
                (unsigned)r->tick, (unsigned)r->flag, (unsigned)r->ra,
                (unsigned)r->mgr, (unsigned)r->head, (unsigned)r->m1c8,
                (unsigned)r->me4, (unsigned)r->tid,
                nw ? " (rows lost)" : "");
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
    if (final) atomic_store_explicit(&g_drop_reported, 1u,
                                     memory_order_release);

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
    ws2_drop_print_flushes();
    if (final) ws2_drop_print_nodes();
    if (final) ws2_drop_print_order();
    if (final) ws2_drop_print_routes();
    if (final) ws2_drop_print_a170();
    if (final) ws2_drop_print_exq();
    if (final) ws2_drop_print_sink27();

    /* The armed deadline is the drop: print the writer's last capture, and the
     * first one of the run when they differ. */
    {
        uint32_t arms = atomic_load_explicit(&g_drop_c_arm,
                                             memory_order_relaxed);
        if (arms) {
            ws2_drop_arm_line("", &g_drop_arm_last);
            if (arms > 1u &&
                atomic_load_explicit(&g_drop_arm_first_valid,
                                     memory_order_acquire))
                ws2_drop_arm_line("-first", &g_drop_arm_first);
        }
    }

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
        ws2_drop_sink_line("", s, (unsigned)guard_seq, fatal, latched,
                           latched ? 0 : 1);
        if (atomic_load_explicit(&g_drop_sink_first_valid,
                                 memory_order_acquire))
            ws2_drop_sink_line("-first", &g_drop_sink_first, 0u, 0, 0, 0);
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
            tear_hook_zero = e->g == 0u;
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
            "dec0=%u tear=%u close=%u sink=%u guard=%u rm=%u rm54=%u flush=%u "
            "enq=%u enqdrop=%u enqdup=%u "
            "trip=%d bind=%08X/%08X f54=%08X verdict=%s\n",
            final ? "" : "-at-end",
            (unsigned)ws2_trace_now_ms(), (unsigned)send, (unsigned)b20,
            (unsigned)b7b, (unsigned)bb8, (unsigned)dec, (unsigned)dec0,
            (unsigned)tear, (unsigned)close, (unsigned)sink, (unsigned)guard,
            (unsigned)g_drop_c_rm, (unsigned)g_drop_c_rm54,
            (unsigned)atomic_load_explicit(&g_drop_c_flush,
                                           memory_order_relaxed),
            (unsigned)atomic_load_explicit(&g_drop_c_enq,
                                           memory_order_relaxed),
            (unsigned)atomic_load_explicit(&g_drop_c_enq_drop,
                                           memory_order_relaxed),
            (unsigned)atomic_load_explicit(&g_drop_c_enq_dup,
                                           memory_order_relaxed),
            trip, (unsigned)g_drop_b_conn, (unsigned)g_drop_b_node,
            (unsigned)sink_reason, verdict);
}

#endif /* WC3_DEBUG && WC3_DEBUG_NET */

#endif /* WC3_HLE_WS2_32_DROP_FORENSICS_H */
