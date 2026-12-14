/* Debug-only packet dump helpers for ws2_32_hle.c.
 * Moved verbatim out of ws2_32_hle.c to keep its source under R4; include
 * it where the block used to sit.
 *
 * WC3_DEBUG_NET additionally carries the NET trace ring (ws2_trace_* below).
 * It lives here, and not next to the sockets, because this is the only file in
 * the HLE with spare R4 headroom; ws2_32_core.h/ws2_32_hle.c are within a few
 * dozen lines of the 2000-line limit and only ever call into it. */
#ifndef WC3_HLE_WS2_32_DEBUG_DUMP_H
#define WC3_HLE_WS2_32_DEBUG_DUMP_H

/* The whole body is debug-only.  The include site already requires
 * `WC3_DEBUG && (WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET)`, but the guard is
 * repeated here because the file is compiled on its own by the release-hygiene
 * scan: a header whose body is only reachable through a guarded #include still
 * has to prove its own guards, and `debug_dump_packet()` logs unconditionally.
 * With the guard a mistaken unguarded include loses the calls at compile time
 * instead of printing packets in a product build. */
#if WC3_DEBUG

/* Battle.net failures happen between a received SID_AUTH_INFO and the
 * SID_AUTH_CHECK the client should send back.  The byte counts alone cannot
 * tell a bad formula/filetime from a file-read failure, so dump the first
 * bytes of every game packet.  The cap keeps a runaway LAN loop from filling
 * the log; one Battle.net handshake is far below it.
 *
 * The client frames Battle.net packets as FF <id> <length-lo> <length-hi>.
 * The old trace printed only the FF marker as the packet id, which hid the
 * SID_AUTH_INFO/SID_AUTH_CHECK distinction.  Decode the inner id as well. */
#if WC3_DEBUG_NET
#define WC3_PACKET_TAG "net"
#else
#define WC3_PACKET_TAG "bnet"
#endif

static _Atomic unsigned g_packet_dumps;

#if WC3_DEBUG_BATTLE_NET
static const char *battle_net_packet_name(uint32_t id)
{
    switch (id) {
    case 0x50u: return "SID_AUTH_INFO";
    case 0x51u: return "SID_AUTH_CHECK";
    case 0x52u: return "SID_AUTH_ACCOUNTCREATE";
    case 0x53u: return "SID_AUTH_ACCOUNTLOGON";
    case 0x54u: return "SID_AUTH_ACCOUNTLOGONPROOF";
    case 0x55u: return "SID_AUTH_ACCOUNTCHANGE";
    case 0x56u: return "SID_AUTH_ACCOUNTCHANGEPROOF";
    default:     return NULL;
    }
}

static uint32_t battle_net_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t battle_net_cstr_len(const uint8_t *p, uint32_t length,
                                    uint32_t offset)
{
    uint32_t n = 0;
    while (offset + n < length && p[offset + n] != 0) n++;
    return n;
}

/* SID_AUTH_INFO has two different layouts.  Decode the fields that decide the
 * next step, especially the server's FILETIME and version filename.  A mismatch
 * there sends the client down the patch path instead of SID_AUTH_CHECK. */
static void battle_net_decode_0x50(const char *direction,
                                   const uint8_t *bytes, uint32_t length)
{
    if (length < 4u) return;

    if (strcmp(direction, "send") == 0) {
        if (length < 48u) {
            fprintf(stderr, "[bnet] 0x50 client short len=%u\n", length);
            return;
        }
        char platform[5] = { (char)bytes[8], (char)bytes[9],
                             (char)bytes[10], (char)bytes[11], 0 };
        char product[5] = { (char)bytes[12], (char)bytes[13],
                            (char)bytes[14], (char)bytes[15], 0 };
        char language[5] = { (char)bytes[20], (char)bytes[21],
                             (char)bytes[22], (char)bytes[23], 0 };
        fprintf(stderr,
                "[bnet] 0x50 client protocol=%u platform=\"%s\" product=\"%s\" "
                "version=%u language=\"%s\" ip=%u.%u.%u.%u tz=%d "
                "locale=%u langid=%u len=%u\n",
                battle_net_le32(bytes + 4), platform, product,
                battle_net_le32(bytes + 16), language,
                bytes[24], bytes[25], bytes[26], bytes[27],
                (int32_t)battle_net_le32(bytes + 28),
                battle_net_le32(bytes + 32), battle_net_le32(bytes + 36),
                length);
        return;
    }

    if (length < 24u) {
        fprintf(stderr, "[bnet] 0x50 server short len=%u\n", length);
        return;
    }
    uint32_t off = 24u;
    uint32_t fn_len = battle_net_cstr_len(bytes, length, off);
    uint32_t fn_off = off;
    off += fn_len;
    if (off < length) off++;
    uint32_t formula_len = battle_net_cstr_len(bytes, length, off);
    uint32_t formula_off = off;
    off += formula_len;
    if (off < length) off++;
    fprintf(stderr,
            "[bnet] 0x50 server logon=%u token=%08X udp=%08X "
            "filetime=%08X%08X filename=\"%.*s\" formula=\"%.*s\" "
            "trailing=%u len=%u\n",
            battle_net_le32(bytes + 4), battle_net_le32(bytes + 8),
            battle_net_le32(bytes + 12), battle_net_le32(bytes + 20),
            battle_net_le32(bytes + 16),
            (int)fn_len, (const char *)(bytes + fn_off),
            (int)formula_len, (const char *)(bytes + formula_off),
            length - off, length);
}
#endif

#if WC3_DEBUG_NET
/* ------------------------------------------------------------------
 * NET trace ring
 *
 * Why a ring and not just a print: the failure this exists for (a LAN
 * session that ends 4-5 minutes into a game) is only decidable from the
 * last few hundred frames before the socket dies.  The 384-byte hexdump
 * above stops after 256 packets process-wide, which a running game
 * passes in seconds.  Every transfer therefore goes to a bounded ring as
 * well as to one compact line, and the ring is flushed when the socket
 * ends -- peer close, terminal error, stall, or the guest closing it.
 *
 * The compact line is the primary artifact: `fnv` over the payload lets
 * a phone trace be matched byte-for-byte against a PC-side capture
 * without shipping payloads in the log.
 * ------------------------------------------------------------------ */
#include <time.h>

#define WS2_TRACE_DEPTH    1024u
#define WS2_TRACE_SLOTS    64u   /* WC3 opens bnet + LAN + helpers; 16 was not enough */
#define WS2_TRACE_HEX      32u
#define WS2_TRACE_STREAM   8192u  /* last bytes of each direction, per socket */
#define WS2_TRACE_STREAM_DUMP 8192u /* of that, printed in the post-mortem */
#define WS2_TRACE_TAIL_MAX 8u  /* full ring dumps per process */
#define WS2_TRACE_IDLE_MS  3000u /* no data for this long is a stall */
#define WS2_TRACE_NO_HANDLE 0xFFFFFFFFu

enum { WS2_TRACE_TX = 1, WS2_TRACE_RX = 2, WS2_TRACE_EV = 3 };

typedef struct {
    uint32_t t_ms;   /* CLOCK_MONOTONIC, ms */
    uint32_t handle; /* guest socket handle */
    uint32_t a;      /* tx/rx length, or the event's `a` */
    uint32_t b;      /* tx/rx cumulative bytes, or the event's `b` */
    uint32_t hash;   /* FNV-1a 32 over this payload */
    uint32_t cfnv;   /* FNV-1a 32 over every byte of this direction so far */
    uint32_t seq;    /* per-socket, per-direction chunk number */
    uint32_t gap_ms; /* rx only: ms since the previous rx on this socket */
    uint8_t  kind;
    uint8_t  hex_len;
    uint8_t  ev_id;  /* tx: first byte; rx: same byte, advisory only */
    uint8_t  pad;
    uint8_t  hex[WS2_TRACE_HEX];
    char     note[16];
} Ws2TraceRec;

typedef struct {
    uint32_t handle;
    uint32_t tx_bytes, rx_bytes, tx_calls, rx_calls;
    uint32_t fnv_tx, fnv_rx;
    uint32_t seq_tx, seq_rx;
    uint32_t first_ms, last_rx_ms, max_gap_ms, last_ms;
    uint32_t stream_tx_pos, stream_rx_pos;
    int32_t  last_error;
    uint8_t  used, dumped, peer_closed;
    /* The running hash says *where* two streams diverged; this ring keeps the
     * last bytes so the post-mortem can also say *what* was there.  Without it
     * a divergence offset would need a second reproduction to interpret. */
    uint8_t  stream_tx[WS2_TRACE_STREAM];
    uint8_t  stream_rx[WS2_TRACE_STREAM];
} Ws2TraceSlot;

static Ws2TraceRec g_ws2_ring[WS2_TRACE_DEPTH];
static unsigned g_ws2_ring_head;
static unsigned g_ws2_ring_count;
static Ws2TraceSlot g_ws2_slots[WS2_TRACE_SLOTS];
static unsigned g_ws2_tail_dumps;
static pthread_mutex_t g_ws2_trace_lock = PTHREAD_MUTEX_INITIALIZER;

static uint32_t ws2_trace_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u +
                      (uint64_t)ts.tv_nsec / 1000000u);
}

static uint32_t ws2_trace_fnv_state(uint32_t state, const uint8_t *p,
                                    uint32_t n)
{
    uint32_t h = state;
    for (uint32_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

/* The per-payload hash answers "is this the same chunk".  The per-direction
 * hash answers the question that actually matters against a PC capture:
 * "is the byte stream identical up to offset N" -- TCP segmentation differs
 * between implementations, so only the running hash is comparable. */
static uint32_t ws2_trace_fnv(const uint8_t *p, uint32_t n)
{
    return ws2_trace_fnv_state(2166136261u, p, n);
}

/* Names come from the incoming-event jump table at game.dll:0x6F328440
 * (0x30 entries, id = index + 1): each case block loads its class-name
 * string as the argument of CNetObserver::ParseError.  Ids 0x1E, 0x1F,
 * 0x20, 0x22 and 0x23 have no class string in the image -- their cases
 * load only the EVENT_ID_* marker -- so the labels below are handler
 * names, not RTTI names.  Only the first byte of a tx chunk is a reliable
 * id: the wire framing has no per-event length prefix, so an rx chunk can
 * start mid-event and its byte is printed without a name. */
static const char *ws2_trace_event_name(uint32_t id)
{
    switch (id) {
    case 0x01u: return "Connect";
    case 0x02u: return "Disconnect";
    case 0x03u: return "GameListStart";
    case 0x04u: return "GameListStop";
    case 0x05u: return "GameListError";
    case 0x06u: return "GameListAdd";
    case 0x07u: return "GameListUpdate";
    case 0x08u: return "GameListDelete";
    case 0x09u: return "TeamGameListStart";
    case 0x0Au: return "TeamGameListStop";
    case 0x0Bu: return "TeamGameListAdd";
    case 0x0Cu: return "TeamGameListUpdate";
    case 0x0Du: return "TeamGameListDelete";
    case 0x0Eu: return "AnonGameFind";
    case 0x0Fu: return "AnonGameJoin";
    case 0x10u: return "GameCreate";
    case 0x11u: return "GameAd";
    case 0x12u: return "TeamGameAd";
    case 0x13u: return "TeamInfo";
    case 0x14u: return "GameFind";
    case 0x15u: return "GameJoin";
    case 0x16u: return "PlayerJoin";
    case 0x17u: return "PlayerLeave";
    case 0x18u: return "PlayerReady";
    case 0x19u: return "GameSetup";
    case 0x1Au: return "GameClose";
    case 0x1Bu: return "GameStart";
    case 0x1Cu: return "GameReady";
    case 0x1Du: return "PlayerUpdate";
    case 0x1Eu: return "TurnData0";
    case 0x1Fu: return "TurnData1";
    case 0x20u: return "TurnService";
    case 0x21u: return "SetTurnsLatency";
    case 0x22u: return "TurnSync";
    case 0x23u: return "TurnSyncMismatch";
    case 0x24u: return "GameSuspend";
    case 0x25u: return "PlayerResume";
    case 0x26u: return "RouterHandoffSearching";
    case 0x27u: return "RouterHandoffSyncing";
    case 0x28u: return "RouterHandoffDone";
    case 0x29u: return "RouterUnresponsive";
    case 0x2Au: return "RouterResponsive";
    case 0x2Bu: return "DistFileStart";
    case 0x2Cu: return "DistFileProgress";
    case 0x2Du: return "DistFileComplete";
    case 0x2Eu: return "OfficialPlayers";
    case 0x2Fu: return "Trigger";
    case 0x30u: return "TrustedDesync";
    default:    return NULL;
    }
}

/* `with_hex` doubles as the "this is a replay from the ring" marker: the tail
 * re-prints records that were already printed live, so it must use a different
 * prefix or a reader (and tools/net_trace_report.py) counts every chunk twice. */
static void ws2_trace_line(const Ws2TraceRec *r, int with_hex)
{
    const char *tag = with_hex ? "[net:tail] " : "[net] ";
    char line[384];
    int n;

    if (r->kind == WS2_TRACE_EV) {
        n = snprintf(line, sizeof line, "%s%u ev h=%08X %s a=%u b=%u",
                     tag, (unsigned)r->t_ms, (unsigned)r->handle, r->note,
                     (unsigned)r->a, (unsigned)r->b);
    } else if (r->kind == WS2_TRACE_TX) {
        const char *name = ws2_trace_event_name(r->ev_id);
        n = snprintf(line, sizeof line,
                     "%s%u tx #%u h=%08X len=%u cum=%u fnv=%08X "
                     "cfnv=%08X id=%02X %s",
                     tag, (unsigned)r->t_ms, (unsigned)r->seq,
                     (unsigned)r->handle, (unsigned)r->a, (unsigned)r->b,
                     (unsigned)r->hash, (unsigned)r->cfnv,
                     (unsigned)r->ev_id, name ? name : "?");
    } else {
        n = snprintf(line, sizeof line,
                     "%s%u rx #%u h=%08X len=%u cum=%u gap=%u "
                     "fnv=%08X cfnv=%08X b0=%02X",
                     tag, (unsigned)r->t_ms, (unsigned)r->seq,
                     (unsigned)r->handle, (unsigned)r->a, (unsigned)r->b,
                     (unsigned)r->gap_ms, (unsigned)r->hash,
                     (unsigned)r->cfnv, (unsigned)r->ev_id);
    }
    if (n < 0) return;
    size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1u;

    if (with_hex && r->kind != WS2_TRACE_EV) {
        /* 16 bytes is enough to see whether an rx chunk starts on an event
         * boundary without turning the tail into a hexdump. */
        uint32_t shown = r->hex_len < 16u ? r->hex_len : 16u;
        if (shown && len + 4u < sizeof line) {
            static const char digits[] = "0123456789ABCDEF";
            line[len++] = ' ';
            line[len++] = 'x';
            line[len++] = '=';
            for (uint32_t i = 0; i < shown && len + 2u < sizeof line; i++) {
                line[len++] = digits[(r->hex[i] >> 4) & 0x0Fu];
                line[len++] = digits[r->hex[i] & 0x0Fu];
            }
        }
    }
    if (len + 1u < sizeof line) line[len++] = '\n';
    /* One write.  Several stdio calls per record let another thread's log line
     * land inside this one, and a torn record is unparseable (measured: 5 of
     * 339 rx records in the first LAN repro). */
    fwrite(line, 1, len, stderr);
}

/* One summary slot per live socket.  A handle number is recycled by the guest
 * after close, so the "socket"/"accept" notes reset the slot explicitly rather
 * than letting the next socket inherit the previous counters. */
static Ws2TraceSlot *ws2_trace_slot_locked(uint32_t handle)
{
    Ws2TraceSlot *free_slot = NULL;
    for (unsigned i = 0; i < WS2_TRACE_SLOTS; i++) {
        Ws2TraceSlot *s = &g_ws2_slots[i];
        if (s->used && s->handle == handle) return s;
        if (!s->used && !free_slot) free_slot = s;
    }
    if (!free_slot) {
        /* All slots are bound.  Never steal the slot that was used most
         * recently: WC3 keeps its game connection alive while opening short
         * lived sockets, and stealing slot 0 unconditionally reset the game
         * connection's counters every time a helper socket appeared.  Prefer a
         * slot already summarised, then the least recently active one, and say
         * so once per eviction so the loss is never silent. */
        Ws2TraceSlot *lru = NULL;
        for (unsigned i = 0; i < WS2_TRACE_SLOTS; i++)
            if (g_ws2_slots[i].dumped) { free_slot = &g_ws2_slots[i]; break; }
        if (!free_slot) {
            for (unsigned i = 0; i < WS2_TRACE_SLOTS; i++) {
                Ws2TraceSlot *s = &g_ws2_slots[i];
                if (!s->used) continue;
                if (!lru || s->last_ms < lru->last_ms) lru = s;
            }
            free_slot = lru ? lru : &g_ws2_slots[0];
        }
        fprintf(stderr, "[net:slot] evict h=%08X bytes=%u/%u calls=%u/%u\n",
                (unsigned)free_slot->handle, (unsigned)free_slot->tx_bytes,
                (unsigned)free_slot->rx_bytes, (unsigned)free_slot->tx_calls,
                (unsigned)free_slot->rx_calls);
    }
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->used = 1;
    free_slot->handle = handle;
    free_slot->fnv_tx = 2166136261u;
    free_slot->fnv_rx = 2166136261u;
    return free_slot;
}

static void ws2_trace_slot_fresh_locked(uint32_t handle)
{
    Ws2TraceSlot *s = ws2_trace_slot_locked(handle);
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->handle = handle;
    s->fnv_tx = 2166136261u;
    s->fnv_rx = 2166136261u;
}

static void ws2_trace_push_locked(const Ws2TraceRec *r)
{
    g_ws2_ring[g_ws2_ring_head] = *r;
    g_ws2_ring_head = (g_ws2_ring_head + 1u) % WS2_TRACE_DEPTH;
    if (g_ws2_ring_count < WS2_TRACE_DEPTH) g_ws2_ring_count++;
}

static void ws2_trace_stream_put(uint8_t *buf, uint32_t *pos,
                                 const uint8_t *data, uint32_t length)
{
    while (length) {
        uint32_t room = WS2_TRACE_STREAM - *pos;
        uint32_t take = length < room ? length : room;
        memcpy(buf + *pos, data, take);
        *pos = (*pos + take) % WS2_TRACE_STREAM;
        data += take;
        length -= take;
    }
}

/* Print the tail of one direction with absolute stream offsets, so a byte at
 * the offset reported by tools/net_trace_report.py can be read off directly. */
static void ws2_trace_stream_dump(const char *dir, const uint8_t *buf,
                                  uint32_t pos, uint32_t total)
{
    uint32_t avail = total < WS2_TRACE_STREAM ? total : WS2_TRACE_STREAM;
    uint32_t shown = avail < WS2_TRACE_STREAM_DUMP ? avail : WS2_TRACE_STREAM_DUMP;
    if (!shown) return;
    uint32_t start = (pos + WS2_TRACE_STREAM - shown) % WS2_TRACE_STREAM;
    uint32_t first = total - shown;
    fprintf(stderr, "[net:tail] stream %s total=%u from=%u\n", dir,
            (unsigned)total, (unsigned)first);
    for (uint32_t off = 0; off < shown; off += 32u) {
        char line[128];
        int n = snprintf(line, sizeof line, "[net:tail]  %8u:",
                         (unsigned)(first + off));
        if (n < 0) return;
        size_t len = (size_t)n < sizeof line ? (size_t)n : sizeof line - 1u;
        for (uint32_t i = 0; i < 32u && off + i < shown; i++) {
            static const char digits[] = "0123456789ABCDEF";
            if (len + 3u >= sizeof line) break;
            unsigned v = buf[(start + off + i) % WS2_TRACE_STREAM];
            line[len++] = digits[v >> 4];
            line[len++] = digits[v & 0x0Fu];
        }
        line[len++] = '\n';
        /* One write, like ws2_trace_line: the bytes are the whole point of the
         * window, so a torn line is not acceptable here either. */
        fwrite(line, 1, len, stderr);
    }
}

static void ws2_trace_tail_locked(uint32_t handle, const char *reason,
                                  unsigned *budget, unsigned max_dumps)
{
    Ws2TraceSlot *s = handle == WS2_TRACE_NO_HANDLE
                          ? NULL
                          : ws2_trace_slot_locked(handle);
    if (s && s->dumped) return;
    if (*budget >= max_dumps) return;
    (*budget)++;
    if (s) s->dumped = 1;
    fprintf(stderr,
            "[net:tail] reason=%s h=%08X rx=%u/%u tx=%u/%u first=%u now=%u "
            "maxgap=%u cfnv=%08X/%08X err=%d ring=%u\n",
            reason, (unsigned)handle,
            (unsigned)(s ? s->rx_bytes : 0u), (unsigned)(s ? s->rx_calls : 0u),
            (unsigned)(s ? s->tx_bytes : 0u), (unsigned)(s ? s->tx_calls : 0u),
            (unsigned)(s ? s->first_ms : 0u), (unsigned)ws2_trace_now_ms(),
            (unsigned)(s ? s->max_gap_ms : 0u),
            (unsigned)(s ? s->fnv_tx : 0u), (unsigned)(s ? s->fnv_rx : 0u),
            (int)(s ? s->last_error : 0), (unsigned)g_ws2_ring_count);
    unsigned n = g_ws2_ring_count;
    if (n > WS2_TRACE_DEPTH) n = WS2_TRACE_DEPTH;
    unsigned start = (g_ws2_ring_head + WS2_TRACE_DEPTH - n) % WS2_TRACE_DEPTH;
    for (unsigned i = 0; i < n; i++)
        ws2_trace_line(&g_ws2_ring[(start + i) % WS2_TRACE_DEPTH], 1);
    if (s) {
        ws2_trace_stream_dump("tx", s->stream_tx, s->stream_tx_pos, s->tx_bytes);
        ws2_trace_stream_dump("rx", s->stream_rx, s->stream_rx_pos, s->rx_bytes);
    }
    fprintf(stderr, "[net:tail] end %s\n", reason);
}

/* Called before the legacy 256-packet cap on purpose: the hexdump is a
 * fixed-size convenience, the ring is the durable record. */
static void ws2_trace_xfer(int is_recv, uint32_t handle, const void *data,
                           uint32_t length)
{
    if (!data || !length) return;
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t now = ws2_trace_now_ms();
    Ws2TraceRec r;
    memset(&r, 0, sizeof r);
    r.t_ms = now;
    r.handle = handle;
    r.a = length;
    r.hash = ws2_trace_fnv(bytes, length);
    r.kind = is_recv ? WS2_TRACE_RX : WS2_TRACE_TX;
    r.ev_id = bytes[0];
    r.hex_len = (uint8_t)(length < WS2_TRACE_HEX ? length : WS2_TRACE_HEX);
    memcpy(r.hex, bytes, r.hex_len);

    pthread_mutex_lock(&g_ws2_trace_lock);
    Ws2TraceSlot *s = ws2_trace_slot_locked(handle);
    if (s) {
        if (!s->first_ms) s->first_ms = now;
        /* A stall is "no data on this socket for N ms", measured from the
         * traffic itself.  The io worker polls select() every 20 ms, so the
         * timeout is not an idle signal and must not be recorded as one. */
        if (s->last_ms && now - s->last_ms > WS2_TRACE_IDLE_MS) {
            Ws2TraceRec idle;
            memset(&idle, 0, sizeof idle);
            idle.kind = WS2_TRACE_EV;
            idle.t_ms = now;
            idle.handle = handle;
            idle.a = now - s->last_ms;
            idle.b = s->tx_bytes + s->rx_bytes;
            memcpy(idle.note, "stall", 6);
            ws2_trace_push_locked(&idle);
            ws2_trace_line(&idle, 0);
        }
        s->last_ms = now;
        if (is_recv) {
            r.seq = ++s->seq_rx;
            if (s->last_rx_ms) {
                r.gap_ms = now - s->last_rx_ms;
                if (r.gap_ms > s->max_gap_ms) s->max_gap_ms = r.gap_ms;
            }
            s->last_rx_ms = now;
            s->rx_bytes += length;
            s->rx_calls++;
            s->fnv_rx = ws2_trace_fnv_state(s->fnv_rx, bytes, length);
            ws2_trace_stream_put(s->stream_rx, &s->stream_rx_pos, bytes, length);
            r.b = s->rx_bytes;
            r.cfnv = s->fnv_rx;
        } else {
            r.seq = ++s->seq_tx;
            s->tx_bytes += length;
            s->tx_calls++;
            s->fnv_tx = ws2_trace_fnv_state(s->fnv_tx, bytes, length);
            ws2_trace_stream_put(s->stream_tx, &s->stream_tx_pos, bytes, length);
            r.b = s->tx_bytes;
            r.cfnv = s->fnv_tx;
        }
    }
    ws2_trace_push_locked(&r);
    ws2_trace_line(&r, 0);
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

static void ws2_trace_note(uint32_t handle, const char *what, uint32_t a,
                           uint32_t b)
{
    Ws2TraceRec r;
    memset(&r, 0, sizeof r);
    r.kind = WS2_TRACE_EV;
    r.t_ms = ws2_trace_now_ms();
    r.handle = handle;
    r.a = a;
    r.b = b;
    /* "close" and "peer-close" are terminal for the socket. */
    int terminal = strcmp(what, "close") == 0 ||
                   strcmp(what, "peer-close") == 0;
    int fresh = strcmp(what, "socket") == 0 || strcmp(what, "accept") == 0;
    if (what[0]) {
        size_t n = strlen(what);
        if (n >= sizeof r.note) n = sizeof r.note - 1u;
        memcpy(r.note, what, n);
    }
    pthread_mutex_lock(&g_ws2_trace_lock);
    if (fresh) ws2_trace_slot_fresh_locked(handle);
    Ws2TraceSlot *s = ws2_trace_slot_locked(handle);
    ws2_trace_push_locked(&r);
    ws2_trace_line(&r, 0);
    int has_traffic = s && (s->rx_calls || s->tx_calls);
    if (terminal && has_traffic)
        ws2_trace_tail_locked(handle, what, &g_ws2_tail_dumps,
                              WS2_TRACE_TAIL_MAX);
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

static void ws2_trace_error(uint32_t handle, int is_recv, int error)
{
    Ws2TraceRec r;
    memset(&r, 0, sizeof r);
    r.kind = WS2_TRACE_EV;
    r.t_ms = ws2_trace_now_ms();
    r.handle = handle;
    r.a = (uint32_t)error;
    r.b = is_recv ? 1u : 0u;
    snprintf(r.note, sizeof r.note, "%s-error", is_recv ? "recv" : "send");
    pthread_mutex_lock(&g_ws2_trace_lock);
    Ws2TraceSlot *s = ws2_trace_slot_locked(handle);
    if (s) s->last_error = error;
    ws2_trace_push_locked(&r);
    ws2_trace_line(&r, 0);
    /* Only codes that end a stream dump the ring; a datagram error such as
     * WSAEMSGSIZE is routine and would bury the log. */
    int fatal = error == 10054 || error == 10053 || error == 10057 ||
                error == 10038;
    if (fatal && s && (s->rx_calls || s->tx_calls))
        ws2_trace_tail_locked(handle, is_recv ? "recv-error" : "send-error",
                              &g_ws2_tail_dumps, WS2_TRACE_TAIL_MAX);
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

static void ws2_trace_peer_close(uint32_t handle, uint32_t requested)
{
    Ws2TraceRec r;
    memset(&r, 0, sizeof r);
    r.kind = WS2_TRACE_EV;
    r.handle = handle;
    memcpy(r.note, "peer-close", 11);
    pthread_mutex_lock(&g_ws2_trace_lock);
    Ws2TraceSlot *s = ws2_trace_slot_locked(handle);
    /* The guest re-posts a receive after a zero-byte completion; one note per
     * socket lifetime is what the timeline needs, not one per re-post.  A slot
     * already dumped by an error still gets its peer-close line: the two say
     * different things. */
    if (s && s->peer_closed) {
        pthread_mutex_unlock(&g_ws2_trace_lock);
        return;
    }
    r.t_ms = ws2_trace_now_ms();
    r.a = requested;
    r.b = s ? s->rx_bytes : 0u;
    if (s) s->peer_closed = 1;
    ws2_trace_push_locked(&r);
    ws2_trace_line(&r, 0);
    ws2_trace_tail_locked(handle, "peer-close", &g_ws2_tail_dumps,
                          WS2_TRACE_TAIL_MAX);
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

/* ------------------------------------------------------------------
 * Guest stack samples and the object dump at close
 *
 * The socket layer says what the wire carried and when it stopped; it cannot
 * say which game function decided to end the game.  The decision is reached
 * through a vtable -- L_6F09D000 (CNetSocket::Close) has no static caller in
 * the lifted corpus -- so the caller's chain exists only in the guest stack
 * that is still live at the API boundary.  Walking it here costs nothing in
 * release (not compiled) and names the deciding function offline, from the
 * corpus index.
 *
 * Sampling every socket call, not just the close, turns the 10 Hz session
 * tick into a profiler: a check that runs once per tick appears in every
 * sample, and a check that only runs before the disconnect is a function
 * that appears at the end and nowhere earlier.  The two cases are the whole
 * difference between "fixed timeout" and "game logic ended the game".
 * ------------------------------------------------------------------ */
#define WS2_CHAIN_MAX   8u   /* frames printed per sample */
#define WS2_CHAIN_SCAN  192u /* dwords above esp that are searched */
#define WS2_CHAIN_LINES 6000u /* samples per process; keeps the log mailable */
#define WS2_OBJ_SPAN    256u /* bytes dumped for the object at Close() */
#define WS2_OBJ_FOLLOW  8u   /* pointers in it that get dumped as well */
#define WS2_OBJ_LEAF    64u  /* bytes per followed pointer */

static unsigned g_ws2_chain_lines;

/* wc3_legacy_guest_ok() answers "is this VA inside a declared arena", not "is
 * this page mapped".  Image arenas are declared at their full 16 MB PE span
 * while only SizeOfImage is mapped, so a junk stack word such as 0x006D3375
 * passes the arena test and the opcode read below then faults (measured: the
 * first PC connect after this sampler landed, signal 11 at 0x1006D3375).
 * The kernel page map is the only truthful oracle.  It is re-read at most once
 * a second so a module mapped after the first socket call still becomes
 * readable, and a probe costs one short parse plus a binary search. */
#define WS2_HOST_RANGES 1024u

typedef struct {
    uintptr_t lo, hi;
} Ws2HostRange;

static Ws2HostRange g_ws2_host_ranges[WS2_HOST_RANGES];
static unsigned g_ws2_host_range_count;
static uint32_t g_ws2_host_ranges_ms;
static pthread_mutex_t g_ws2_host_lock = PTHREAD_MUTEX_INITIALIZER;

static void ws2_host_ranges_read_locked(void)
{
    g_ws2_host_range_count = 0;
    FILE *f = fopen("/proc/self/maps", "r");
    if (f) {
        char line[256];
        while (g_ws2_host_range_count < WS2_HOST_RANGES &&
               fgets(line, sizeof line, f)) {
            unsigned long lo = 0, hi = 0;
            char perms[5] = { 0 };
            if (sscanf(line, "%lx-%lx %4s", &lo, &hi, perms) != 3) continue;
            if (perms[0] != 'r' || hi <= lo) continue;
            g_ws2_host_ranges[g_ws2_host_range_count].lo = (uintptr_t)lo;
            g_ws2_host_ranges[g_ws2_host_range_count].hi = (uintptr_t)hi;
            g_ws2_host_range_count++;
        }
        fclose(f);
    }
    g_ws2_host_ranges_ms = ws2_trace_now_ms();
}

static int ws2_host_lookup_locked(uintptr_t addr, uintptr_t end)
{
    unsigned lo = 0, hi = g_ws2_host_range_count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2u;
        if (g_ws2_host_ranges[mid].hi <= addr) lo = mid + 1u;
        else hi = mid;
    }
    return lo < g_ws2_host_range_count &&
           addr >= g_ws2_host_ranges[lo].lo && end <= g_ws2_host_ranges[lo].hi;
}

/* Fail closed: with no page map nothing is probed at all, because an unmapped
 * read is a crash, not a lost sample. */
static int ws2_host_readable(const void *p, uint32_t n)
{
    const uintptr_t addr = (uintptr_t)p;
    uint32_t now = ws2_trace_now_ms();
    pthread_mutex_lock(&g_ws2_host_lock);
    if (!g_ws2_host_range_count || now - g_ws2_host_ranges_ms > 1000u)
        ws2_host_ranges_read_locked();
    int ok = ws2_host_lookup_locked(addr, addr + n);
    pthread_mutex_unlock(&g_ws2_host_lock);
    return ok;
}

/* The guest window is a flat host offset (identity mapping plus the arena
 * base), so the host address is what /proc/self/maps lists. */
static int ws2_guest_readable(uint32_t va, uint32_t n)
{
    return ws2_host_readable((const void *)(uintptr_t)guest_host_ptr(va), n);
}

static int ws2_trace_in_code(uint32_t va)
{
    if (va >= GUEST_IMAGE_WAR3 && va < GUEST_IMAGE_WAR3 + 0x00600000u) return 1;
    if (va >= GUEST_IMAGE_GAME && va < GUEST_IMAGE_GAME + 0x00800000u) return 1;
    if (va >= GUEST_IMAGE_STORM && va < GUEST_IMAGE_MP3DEC + 0x00100000u) return 1;
    if (va >= GUEST_IMAGE_IJL && va < GUEST_IMAGE_IJL + 0x00100000u) return 1;
    return 0;
}

static int ws2_trace_in_stack(uint32_t va)
{
    if (va >= GUEST_STACK_BASE && va < GUEST_STACK_BASE + GUEST_STACK_SIZE)
        return 1;
    return va >= GUEST_THREAD_STACK_BASE &&
           va < GUEST_THREAD_STACK_BASE +
                    (uint32_t)GUEST_THREAD_MAX * GUEST_THREAD_STACK_SIZE;
}

/* A return address is the byte after a call instruction.  Accepting only the
 * encodings this build emits keeps a stack word that happens to point into
 * .text from being reported as a frame. */
static int ws2_trace_is_callsite(uint32_t ra)
{
    static const uint8_t lens[4] = { 2u, 3u, 5u, 6u };
    if (ra < 8u || !ws2_trace_in_code(ra)) return 0;
    if (!ws2_guest_readable(ra - 8u, 8u)) return 0;
    for (unsigned i = 0; i < 4u; i++) {
        uint8_t op = wc3_legacy_rd8g(ra - lens[i]);
        if (lens[i] == 5u && (op == 0xE8u || op == 0xE9u)) return 1;
        if (op != 0xFFu) continue;
        uint8_t modrm = wc3_legacy_rd8g(ra - lens[i] + 1u);
        if ((modrm & 0x38u) != 0x10u) continue;          /* /2 = call */
        if (lens[i] == 2u) return 1;                     /* call reg / [reg] */
        if (lens[i] == 6u && (modrm & 0xC7u) == 0x05u) return 1; /* [disp32] */
        if (lens[i] == 3u && (modrm & 0xC0u) == 0x40u) return 1; /* [reg+8] */
    }
    return 0;
}

static void ws2_trace_add(uint32_t *list, unsigned *count, uint32_t ra)
{
    if (*count >= WS2_CHAIN_MAX) return;
    for (unsigned i = 0; i < *count; i++)
        if (list[i] == ra) return;
    list[(*count)++] = ra;
}

/* Print one sample: the immediate return address, the ebp frame chain (exact
 * where the callee keeps a frame pointer, which most of the 1.27 net code
 * does) and then the plain stack scan for the frames in between. */
static void ws2_trace_chain(const char *what, uint32_t handle, const CPU *c,
                            uint32_t a, uint32_t b)
{
    if (!c || g_ws2_chain_lines >= WS2_CHAIN_LINES) return;
    uint32_t list[WS2_CHAIN_MAX];
    unsigned n = 0;
    uint32_t esp = c->esp;
    if (ws2_guest_readable(esp, 4u)) {
        uint32_t ra = wc3_legacy_rd32g(esp);
        if (ws2_trace_is_callsite(ra)) ws2_trace_add(list, &n, ra);
    }
    uint32_t fp = c->ebp;
    for (unsigned i = 0; i < WS2_CHAIN_MAX && n < WS2_CHAIN_MAX &&
                            ws2_trace_in_stack(fp) &&
                            ws2_guest_readable(fp, 8u); i++) {
        uint32_t ra = wc3_legacy_rd32g(fp + 4u);
        uint32_t next = wc3_legacy_rd32g(fp);
        if (ws2_trace_is_callsite(ra)) ws2_trace_add(list, &n, ra);
        if (next <= fp) break;
        fp = next;
    }
    for (uint32_t i = 1; i < WS2_CHAIN_SCAN && n < WS2_CHAIN_MAX; i++) {
        uint32_t va = esp + i * 4u;
        if (!ws2_trace_in_stack(va) || !ws2_guest_readable(va, 4u)) break;
        uint32_t word = wc3_legacy_rd32g(va);
        if (ws2_trace_is_callsite(word)) ws2_trace_add(list, &n, word);
    }
    char line[224];
    int k = snprintf(line, sizeof line,
                     "[net:stk] t=%u %s h=%08X a=%u b=%u n=%u",
                     (unsigned)ws2_trace_now_ms(), what, (unsigned)handle,
                     (unsigned)a, (unsigned)b, n);
    if (k < 0) return;
    size_t len = (size_t)k < sizeof line ? (size_t)k : sizeof line - 1u;
    for (unsigned i = 0; i < n && len + 10u < sizeof line; i++) {
        int m = snprintf(line + len, sizeof line - len, " %08X",
                         (unsigned)list[i]);
        if (m < 0) break;
        len += (size_t)m;
    }
    if (len + 20u < sizeof line) {
        int m = snprintf(line + len, sizeof line - len, " esp=%08X ebp=%08X",
                         (unsigned)esp, (unsigned)c->ebp);
        if (m > 0) len += (size_t)m;
    }
    if (len + 1u < sizeof line) line[len++] = '\n';
    fwrite(line, 1, len, stderr);
    g_ws2_chain_lines++;
}

static void ws2_trace_hex(const char *tag, const char *what, uint32_t handle,
                          uint32_t base, uint32_t span)
{
    static const char digits[] = "0123456789ABCDEF";
    if (!span || !ws2_guest_readable(base, span)) return;
    fprintf(stderr, "[net:%s] %s h=%08X base=%08X span=%u\n", tag, what,
            (unsigned)handle, (unsigned)base, (unsigned)span);
    char line[128];
    for (uint32_t off = 0; off + 16u <= span; off += 16u) {
        int k = snprintf(line, sizeof line, "[net:%s]  +%02X:", tag,
                         (unsigned)off);
        if (k < 0) return;
        size_t len = (size_t)k;
        for (uint32_t i = 0; i < 16u; i++) {
            unsigned v = rd8(base + off + i);
            line[len++] = ' ';
            line[len++] = digits[v >> 4];
            line[len++] = digits[v & 0x0Fu];
        }
        line[len++] = ' ';
        line[len++] = '|';
        for (uint32_t i = 0; i < 16u; i++) {
            unsigned v = rd8(base + off + i);
            line[len++] = (char)(v >= 0x20u && v < 0x7Fu ? v : '.');
        }
        line[len++] = '|';
        line[len++] = '\n';
        fwrite(line, 1, len, stderr);
    }
}

/* CNetSocket::Close() is `mov esi, ecx; ... call closesocket`, so ecx is
 * still the connection object when the HLE entry runs.  Its fields are the
 * only per-connection state (handle, expected sequence, last frame) that the
 * socket layer itself does not keep. */
static void ws2_trace_object(uint32_t handle, uint32_t obj, const char *what)
{
    if (!obj || !ws2_guest_readable(obj, WS2_OBJ_SPAN)) return;
    ws2_trace_hex("obj", what, handle, obj, WS2_OBJ_SPAN);
    unsigned followed = 0;
    for (uint32_t off = 0; off < WS2_OBJ_SPAN && followed < WS2_OBJ_FOLLOW;
         off += 4u) {
        uint32_t v = rd32(obj + off);
        if (v < 0x00010000u || v == obj) continue;
        if (ws2_trace_in_code(v) || ws2_trace_in_stack(v)) continue;
        if (!ws2_guest_readable(v, WS2_OBJ_LEAF)) continue;
        char label[32];
        snprintf(label, sizeof label, "%s+%02X", what, (unsigned)off);
        ws2_trace_hex("obj", label, handle, v, WS2_OBJ_LEAF);
        followed++;
    }
}

static void ws2_trace_close(CPU *c, uint32_t handle, int failed)
{
    ws2_trace_chain("close", handle, c, failed ? 1u : 0u, 0u);
    if (c) ws2_trace_object(handle, c->ecx, "close");
    ws2_trace_note(handle, "close", failed ? 1u : 0u, 0u);
}
#endif /* WC3_DEBUG_NET */

/* The hexdump above is a start-of-session head sample.  With NET the ring
 * carries every chunk in bounded form, so 64 packets are enough to read the
 * opening exchange; without NET the original 256-packet cap stays as it was. */
static unsigned ws2_dump_cap(void)
{
#if WC3_DEBUG_NET
    return 64u;
#else
    return 256u;
#endif
}

static void debug_dump_packet(const char *direction, uint32_t handle,
                              const void *data, uint32_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    unsigned sequence;
    uint32_t bnet_id = 0;

    if (!bytes || !length) return;
#if WC3_DEBUG_NET
    ws2_trace_xfer(direction[0] == 'r', handle, data, length);
#endif
    sequence = atomic_fetch_add_explicit(&g_packet_dumps, 1u,
                                         memory_order_relaxed);
    if (sequence >= ws2_dump_cap()) return;

    fprintf(stderr, "[" WC3_PACKET_TAG "] %s packet h=%08X len=%u id=%02X",
            direction, (unsigned)handle, (unsigned)length,
            (unsigned)bytes[0]);
    if (length >= 4u && bytes[0] == 0xFFu) {
        const uint32_t declared = (uint32_t)bytes[2] |
                                  ((uint32_t)bytes[3] << 8);
        bnet_id = bytes[1];
        fprintf(stderr, " bnet=%02X declared=%u", (unsigned)bnet_id,
                (unsigned)declared);
#if WC3_DEBUG_BATTLE_NET
        const char *name = battle_net_packet_name(bnet_id);
        if (name) fprintf(stderr, " (%s)", name);
#endif
    }
    fputc('\n', stderr);
#if WC3_DEBUG_BATTLE_NET
    if (bnet_id == 0x50u) battle_net_decode_0x50(direction, bytes, length);
#endif
#if WC3_DEBUG_NET
    int dump_hex = 1;
#elif WC3_DEBUG_BATTLE_NET
    /* The auth exchange is small and the fields alone do not reveal a malformed
     * filetime or a missing trailing byte; show those two frames in full. */
    int dump_hex = (bnet_id == 0x50u || bnet_id == 0x51u);
#else
    int dump_hex = 0;
#endif
#if WC3_DEBUG_NET || WC3_DEBUG_BATTLE_NET
    if (dump_hex) {
        uint32_t shown = length > 384u ? 384u : length;
        for (uint32_t offset = 0; offset < shown; offset += 16u) {
            fprintf(stderr, "[" WC3_PACKET_TAG "]  %04X:", (unsigned)offset);
            for (uint32_t i = 0; i < 16u; i++) {
                if (offset + i < shown)
                    fprintf(stderr, " %02X", (unsigned)bytes[offset + i]);
                else
                    fprintf(stderr, "   ");
            }
            fprintf(stderr, "  ");
            for (uint32_t i = 0; i < 16u && offset + i < shown; i++) {
                unsigned char ch = bytes[offset + i];
                fputc(ch >= 0x20u && ch < 0x7Fu ? (int)ch : '.', stderr);
            }
            fputc('\n', stderr);
        }
        if (shown < length)
            fprintf(stderr, "[" WC3_PACKET_TAG "]  ... %u bytes omitted\n",
                    (unsigned)(length - shown));
    }
#endif
}

#endif /* WC3_DEBUG */

#endif /* WC3_HLE_WS2_32_DEBUG_DUMP_H */
