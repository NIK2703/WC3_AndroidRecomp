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

/* One clock for the whole trace: [net], [asset], [thr] and [file] lines are
 * ordered against each other, so the millisecond counter must have exactly one
 * implementation. */
#include "wc3_debug.h"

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
/* §11: game.dll is 0xE6E000 bytes (config/layout.1.27b.json).  The old
 * +0x800000 bound silently rejected every return address above 0x6F800000,
 * i.e. the whole 0x6F99 net-object range, and the network-down flag lives in
 * the same image at 0x6FCFC9FC. */
#define WS2_GAME_IMAGE_SIZE 0x00E6E000u
#define WS2_NET_FLAG_OFF    0x00CFC9FCu /* [game+0xCFC9FC] != 0: net service down */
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
    uint32_t first_ms, last_rx_ms, last_tx_ms, max_gap_ms, last_ms;
    uint32_t stream_tx_pos, stream_rx_pos;
    int32_t  last_error;
    uint8_t  used, dumped, peer_closed;
    /* Frame counters: one per wire id, per direction (plan §10.4).  The
     * "first byte of a chunk" heuristic in the old line was wrong for rx and
     * right only by accident for tx; counting parsed frames makes the opcode
     * mix a fact. */
    uint16_t frame_tx[256];
    uint16_t frame_rx[256];
    /* Connection object watch (plan §10.5).  The object address is learnt at
     * the first ws2 call whose ecx points at a struct whose +4 is this guest
     * handle -- the layout CNetSocket::Close() already relies on.  The
     * snapshot lets the post-mortem date the moment the internal dispatch
     * hook (+0x38..+0x40) went away, which is when teardown actually began. */
    uint32_t obj;
    uint32_t obj_fp;
    uint32_t obj_changes;
    uint32_t obj_dumps;
    uint8_t  obj_snap[256];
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
    return wc3_log_ms();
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

/* Defined with the rest of the post-mortem below; declared here because the
 * three terminal paths (guest close, peer FIN, fatal error) all have to emit
 * the session verdict before the packet tail, and the transfer path calls the
 * frame parser. */
static void ws2_trace_end_locked(uint32_t handle, const char *cause);
static void ws2_trace_frames_locked(Ws2TraceSlot *s, int is_recv,
                                    uint32_t handle, const uint8_t *bytes,
                                    uint32_t length);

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
            s->last_tx_ms = now;
            s->fnv_tx = ws2_trace_fnv_state(s->fnv_tx, bytes, length);
            ws2_trace_stream_put(s->stream_tx, &s->stream_tx_pos, bytes, length);
            r.b = s->tx_bytes;
            r.cfnv = s->fnv_tx;
        }
    }
    ws2_trace_push_locked(&r);
    ws2_trace_line(&r, 0);
    if (s) ws2_trace_frames_locked(s, is_recv, handle, bytes, length);
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

/* Defined with the rest of the post-mortem below; declared here because the
 * three terminal paths (guest close, peer FIN, fatal error) all have to emit
 * the session verdict before the packet tail. */
static void ws2_trace_end_locked(uint32_t handle, const char *cause);
/* Frame-boundary parser, also below: ws2_trace_xfer calls it for every chunk. */
static void ws2_trace_frames_locked(Ws2TraceSlot *s, int is_recv,
                                    uint32_t handle, const uint8_t *bytes,
                                    uint32_t length);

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
    if (terminal && has_traffic) {
        /* The verdict line and the control-plane/decision rings come first:
         * they say *why* the socket ended, the packet tail says what it
         * carried.  Reading them in the other order already cost one run. */
        ws2_trace_end_locked(handle, what);
        ws2_trace_tail_locked(handle, what, &g_ws2_tail_dumps,
                              WS2_TRACE_TAIL_MAX);
    }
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
    if (fatal && s && (s->rx_calls || s->tx_calls)) {
        ws2_trace_end_locked(handle, is_recv ? "recv-error" : "send-error");
        ws2_trace_tail_locked(handle, is_recv ? "recv-error" : "send-error",
                              &g_ws2_tail_dumps, WS2_TRACE_TAIL_MAX);
    }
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
    ws2_trace_end_locked(handle, "peer-close");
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

/* The one-second cache above is right for an object that outlives the call
 * (a socket), and wrong for the drop forensics: those read the connection
 * after teardown and the registry node after removal.  Measured: signal 11 in
 * wc3_legacy_rd32g called from ws2_drop_rd_safe, on the freed connection
 * arena 647A0000+0x20000 -- the snapshot still listed it as mapped.  These
 * callers re-read the map before every probe; the pass variant re-reads once
 * and then answers several ranges from the same snapshot. */
static void ws2_host_ranges_refresh_locked(void)
{
    ws2_host_ranges_read_locked();
}

static int ws2_guest_readable_fresh(uint32_t va, uint32_t n)
{
    uintptr_t a = (uintptr_t)guest_host_ptr(va);
    pthread_mutex_lock(&g_ws2_host_lock);
    ws2_host_ranges_refresh_locked();
    int ok = ws2_host_lookup_locked(a, a + n);
    pthread_mutex_unlock(&g_ws2_host_lock);
    return ok;
}

static int ws2_guest_readable_fresh2(uint32_t va1, uint32_t n1, uint32_t va2,
                                     uint32_t n2)
{
    uintptr_t a = (uintptr_t)guest_host_ptr(va1);
    uintptr_t b = (uintptr_t)guest_host_ptr(va2);
    pthread_mutex_lock(&g_ws2_host_lock);
    ws2_host_ranges_refresh_locked();
    int ok = ws2_host_lookup_locked(a, a + n1) &&
             (!va2 || ws2_host_lookup_locked(b, b + n2));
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
    if (va >= GUEST_IMAGE_GAME && va < GUEST_IMAGE_GAME + WS2_GAME_IMAGE_SIZE)
        return 1;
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

/* ------------------------------------------------------------------
 * Session verdict, control plane, object watch, frame boundaries and the
 * guest decision ring (plan DESYNC_NET_TRACE_PLAN §10.4-§10.6)
 *
 * Every block below exists because one measured run could not answer one
 * question:
 *
 *  - §10.4 frame boundaries.  The old compact line assumed the first byte of
 *    a chunk is the wire opcode.  That is true for tx (the game hands send()
 *    a batch starting on an event boundary) and false for rx.  The wire does
 *    carry an explicit length -- F7 <id> <len16 LE> where len counts the
 *    4-byte header, measured on `F7 0C 06 00 <2 B>`, `F7 27 09 00 <5 B>` and
 *    `F7 0E 0E 00 <10 B>` -- so walking it makes the opcode mix a fact.
 *  - §10.5 control plane.  Only send/recv/shutdown/close were traced.  A LAN
 *    session ends on a *control* decision (select timeout, SO_ERROR,
 *    overlapped completion), so all of it goes into a ring that the verdict
 *    prints.
 *  - §10.5 object watch.  The deciding branch is behind a vtable and the
 *    send that failed in the 2026-12-14 run found an internal dispatch hook
 *    (+0x38..+0x40) already cleared.  Diffing the 256-byte connection object
 *    at every ws2 call dates that clear to one call interval instead of
 *    leaving it as "somewhere between the last good send and the close".
 *  - §10.6 decision ring.  The close stack is the chain of consequences, and
 *    the game reaches the decision through tail jumps (`dispatch_jmp`), which
 *    leave no return address on the guest stack.  The dispatcher knows both
 *    the target and CPU.disp_depth, so a per-depth logical chain names the
 *    function that decided -- which is exactly what a stack scan cannot do.
 *
 * All of it is bounded, allocation-free on the hot path and lock-free in the
 * dispatcher: the guest ring is a single index advanced with a relaxed
 * atomic, the chains are thread-local, and nothing takes a host lock while
 * the guest is being dispatched.
 * ------------------------------------------------------------------ */
#define WS2_CALL_RING      4096u  /* ws2 calls kept for the verdict */
#define WS2_CALL_DUMP      1536u  /* of those, printed */
#define WS2_FRAME_LINES    3000u  /* generic frame lines per process */
#define WS2_FRAME_WATCH    200u   /* lines for 0E/26/28/23 regardless */
#define WS2_OBJ_CHANGES    200u   /* object-diff lines per socket */
#define WS2_GCALL_RING     32768u /* net-module dispatches kept */
#define WS2_GCALL_DUMP     1024u  /* of those, printed (newest) */
#define WS2_GCALL_EDGE_WIN 48u    /* extra records printed before the flip */
#define WS2_GCALL_EDGE_AFT 16u    /* extra records printed after the flip */
#define WS2_GCALL_CHAIN    6u     /* logical parents per record */
#define WS2_GCALL_DEPTH    8u     /* CPU.disp_chain slots; must be a power of 2 */
#define WS2_GCALL_TOPN     40u    /* distinct targets in the summary */

/* §11: the network-down flag is one global word in game.dll .data.  It is
 * raised only by L_6F99875D and cleared only by L_6F99884C, so naming the
 * transition names the decision. */
#define WS2_NET_WATCH_MAX   16u         /* ladder + flip records, all runs */
#define WS2_NET_FLAG_MAX    8u          /* value edges of the flag */
#define WS2_NET_REGS        8u          /* eax ebx ecx edx esi edi ebp esp */
#define WS2_NET_STK         12u         /* raw words from esp */
#define WS2_NET_FRAME       8u          /* raw {ebp, [ebp+4]} pairs */
#define WS2_NET_FRAME_SPAN  0x4000u     /* frames live between esp and esp+16K */

typedef struct {
    uint32_t t_ms;
    uint32_t handle;
    int32_t  result;
    uint32_t a0, a1;
    uint16_t call;
    uint16_t flag;      /* §11: network-down flag sampled at call time */
} Ws2CallRec;

typedef struct {
    uint32_t t_ms;
    uint32_t target;
    uint32_t caller;
    uint32_t depth;
    uint32_t via;       /* same-depth predecessor: the tail caller */
    uint32_t flag;
    uint32_t chain[WS2_GCALL_CHAIN];
} Ws2GuestCall;

/* One dispatcher-side observation of the teardown ladder or of a flag edge.
 * Filled without a lock and without I/O (the dispatcher must not print), and
 * printed later by the verdict or by the next ws2 call.  Frame words are
 * stored raw: a return address is only a number, so the call-site test can run
 * at print time on immutable .text. */
typedef struct {
    uint32_t t_ms;                      /* written last: 0 = slot not ready */
    uint32_t va;                        /* ladder entry, or entry at the edge */
    uint32_t via;
    uint32_t ra;
    uint32_t depth;
    uint32_t flag;
    uint32_t tid;
    uint32_t regs[WS2_NET_REGS];
    uint32_t stk[WS2_NET_STK];
    uint32_t frame[WS2_NET_FRAME][2];
    uint32_t chain[WS2_GCALL_CHAIN];
    uint8_t  nstk;
    uint8_t  nframe;
    uint8_t  tail;
    uint8_t  is_edge;
} Ws2NetWatch;

static Ws2CallRec g_ws2_calls[WS2_CALL_RING];
static unsigned g_ws2_call_head;
static unsigned g_ws2_call_count;
static unsigned g_ws2_call_total;
static unsigned g_ws2_frame_lines;
static unsigned g_ws2_frame_watch_lines;
static int g_ws2_stopped;          /* first terminal event stops recording */
static Ws2GuestCall g_ws2_gcall[WS2_GCALL_RING];
static _Atomic unsigned g_ws2_gcall_pos;
static _Atomic unsigned g_ws2_gcall_total;
static _Atomic int g_ws2_gcall_stop;

/* ---------------------------------------------------------------------
 * §11: naming the writer of the network-down flag
 *
 * The product build rewrites every `dispatch_jmp(c, VA)` into
 * WC3_DIRECT_TAIL, which publishes a *host function pointer*; the drain
 * therefore calls fn(c) and the guest VA is never seen by the dispatcher.
 * The ladder below is a closed set of six lifted entry points, so a pointer
 * comparison names the entry exactly -- no reverse map, no re-lift.
 *
 * The flag itself has one writer of 1 (L_6F99875D) and one writer of 0
 * (L_6F99884C) in the whole corpus; a value edge is therefore a decision,
 * not a sample.  Both detectors write a bounded record and print nothing:
 * the dispatcher must not take a host lock or touch stdio.
 * ------------------------------------------------------------------ */
#include <sys/syscall.h>
#include <unistd.h>

/* Weak on purpose: the T0 ws2 unit test links this translation unit without
 * the corpus, and an undefined weak symbol is 0 there instead of a link error.
 * The arm step reports the missing ladder once, so a silent no-watch build is
 * visible in the log. */
#if defined(__GNUC__) || defined(__clang__)
#define WS2_NET_WEAK __attribute__((weak))
#else
#define WS2_NET_WEAK
#endif
WS2_NET_WEAK void L_6F9985D1(CPU *c);
WS2_NET_WEAK void L_6F998621(CPU *c);
WS2_NET_WEAK void L_6F9986EF(CPU *c);
WS2_NET_WEAK void L_6F99872F(CPU *c);
WS2_NET_WEAK void L_6F99875D(CPU *c);
WS2_NET_WEAK void L_6F99884C(CPU *c);

typedef struct {
    uint32_t va;
    void (*fn)(CPU *);
} Ws2NetLadder;

static const Ws2NetLadder g_net_ladder[] = {
    { 0x6F9985D1u, L_6F9985D1 },   /* service/factory entry */
    { 0x6F998621u, L_6F998621 },   /* after a successful object lookup */
    { 0x6F9986EFu, L_6F9986EF },   /* reinit branch */
    { 0x6F99872Fu, L_6F99872F },   /* lookup failed, no lock held */
    { 0x6F99875Du, L_6F99875D },   /* raises the flag: only writer of 1 */
    { 0x6F99884Cu, L_6F99884C },   /* clears the flag: only writer of 0 */
};
#define WS2_NET_LADDER (sizeof g_net_ladder / sizeof g_net_ladder[0])

static Ws2NetWatch g_net_watch[WS2_NET_WATCH_MAX];
static _Atomic unsigned g_net_watch_pos;
static _Atomic unsigned g_net_flag_edges;
static _Atomic uint32_t g_net_flag_last;
static _Atomic uint32_t g_net_flag_edge_t;
static _Atomic int g_net_flag_armed;
static _Atomic int g_net_flag_ok;
static _Atomic int g_net_edge_have;
static _Atomic unsigned g_net_edge_gpos;
static unsigned g_net_watch_printed;

static void ws2_net_dump_pending(void);

static uint32_t ws2_net_flag_word(void)
{
    if (!atomic_load_explicit(&g_net_flag_armed, memory_order_relaxed) ||
        !atomic_load_explicit(&g_net_flag_ok, memory_order_relaxed))
        return 0u;
    return wc3_legacy_rd32g(GUEST_IMAGE_GAME + WS2_NET_FLAG_OFF);
}

/* One validation makes every later plain read safe: the image and the two
 * stack windows are mapped for the whole process.  Called from the HLE side,
 * where a host lock is allowed. */
static void ws2_net_arm(void)
{
    if (atomic_load_explicit(&g_net_flag_armed, memory_order_relaxed)) return;
    int ok = ws2_guest_readable(GUEST_IMAGE_GAME + WS2_NET_FLAG_OFF, 4u);
    if (!ws2_guest_readable(GUEST_STACK_BASE, 0x1000u)) ok = 0;
    if (!ws2_guest_readable(GUEST_THREAD_STACK_BASE, 0x1000u)) ok = 0;
    atomic_store_explicit(&g_net_flag_last,
                          ok ? wc3_legacy_rd32g(GUEST_IMAGE_GAME +
                                                WS2_NET_FLAG_OFF)
                             : 0u,
                          memory_order_relaxed);
    atomic_store_explicit(&g_net_flag_ok, ok, memory_order_relaxed);
    atomic_store_explicit(&g_net_flag_armed, 1, memory_order_relaxed);
    /* One bounded line: a build where the corpus is not linked (T0 ws2 unit
     * test) must say so rather than silently never matching the ladder. */
    if (!g_net_ladder[4].fn)
        fprintf(stderr, "[net:note] t=%u ladder=absent flag=%d\n",
                (unsigned)ws2_trace_now_ms(), ok);
}

/* Raw capture only: every read is bounded by a live stack window and a
 * strict increase of the frame pointer, so a stale ebp cannot walk away.
 * The call-site test runs at print time, on immutable .text. */
static void ws2_net_capture(Ws2NetWatch *w, const CPU *c)
{
    w->tid = (uint32_t)syscall(__NR_gettid);
    w->regs[0] = c->eax; w->regs[1] = c->ebx; w->regs[2] = c->ecx;
    w->regs[3] = c->edx; w->regs[4] = c->esi; w->regs[5] = c->edi;
    w->regs[6] = c->ebp; w->regs[7] = c->esp;

    uint32_t esp = c->esp;
    if (ws2_trace_in_stack(esp) && !(esp & 3u) &&
        ws2_trace_in_stack(esp + 4u * (WS2_NET_STK - 1u))) {
        for (unsigned i = 0; i < WS2_NET_STK; i++)
            w->stk[i] = wc3_legacy_rd32g(esp + 4u * i);
        w->nstk = (uint8_t)WS2_NET_STK;
        /* The immediate return address; for a tail entry the callee shares the
         * frame, so this is the call that entered the whole tail chain. */
        w->ra = w->stk[0];
    }
    uint32_t fp = c->ebp;
    if (esp && fp > esp && fp < esp + WS2_NET_FRAME_SPAN && !(fp & 3u) &&
        ws2_trace_in_stack(fp + 8u)) {
        for (unsigned i = 0; i < WS2_NET_FRAME; i++) {
            w->frame[i][0] = wc3_legacy_rd32g(fp);
            w->frame[i][1] = wc3_legacy_rd32g(fp + 4u);
            w->nframe = (uint8_t)(i + 1u);
            uint32_t next = w->frame[i][0];
            if (next <= fp || next >= esp + WS2_NET_FRAME_SPAN ||
                (next & 3u))
                break;
            fp = next;
        }
    }
}

static void ws2_net_record(CPU *c, uint32_t va, uint32_t via, uint32_t ra,
                           unsigned depth, int tail, int is_edge)
{
    unsigned pos = atomic_fetch_add_explicit(&g_net_watch_pos, 1u,
                                             memory_order_relaxed);
    if (pos >= WS2_NET_WATCH_MAX) return;
    if (is_edge &&
        atomic_fetch_add_explicit(&g_net_flag_edges, 1u,
                                  memory_order_relaxed) >= WS2_NET_FLAG_MAX)
        return;
    unsigned slot = depth % WS2_GCALL_DEPTH;
    unsigned have = depth < WS2_GCALL_DEPTH ? depth : WS2_GCALL_DEPTH;
    Ws2NetWatch *w = &g_net_watch[pos];
    memset(w, 0, sizeof *w);
    w->va = va;
    w->via = via;
    w->ra = ra;
    w->depth = depth;
    w->flag = ws2_net_flag_word();
    w->tail = tail ? 1u : 0u;
    w->is_edge = is_edge ? 1u : 0u;
    for (unsigned i = 0; i < WS2_GCALL_CHAIN && i < have; i++)
        w->chain[i] = c->disp_chain[(slot + WS2_GCALL_DEPTH - 1u - i) %
                                    WS2_GCALL_DEPTH];
    ws2_net_capture(w, c);
    __atomic_store_n(&w->t_ms, ws2_trace_now_ms(), __ATOMIC_RELEASE);
}

/* The flag changed while the guest was running: record the boundary that
 * observed it, the entry being made, and the guest frame chain below it.
 * `via` is the same-depth predecessor, i.e. the function that tail-jumped
 * here when the caller was itself dispatched. */
static void ws2_net_flag_edge(CPU *c, uint32_t target, int tail,
                              uint32_t before, unsigned depth)
{
    uint32_t v = ws2_net_flag_word();
    uint32_t prev = atomic_load_explicit(&g_net_flag_last,
                                         memory_order_relaxed);
    if (v == prev) return;
    atomic_store_explicit(&g_net_flag_last, v, memory_order_relaxed);
    uint32_t now = ws2_trace_now_ms();
    uint32_t zero = 0u;
    atomic_compare_exchange_strong_explicit(&g_net_flag_edge_t, &zero, now,
                                            memory_order_relaxed,
                                            memory_order_relaxed);
    if (!atomic_exchange_explicit(&g_net_edge_have, 1, memory_order_relaxed))
        atomic_store_explicit(&g_net_edge_gpos,
                             atomic_load_explicit(&g_ws2_gcall_pos,
                                                  memory_order_relaxed),
                             memory_order_relaxed);
    ws2_net_record(c, target, before, 0u, depth, tail, 1);
}

static void ws2_net_ladder_hit(CPU *c, uint32_t va, uint32_t before,
                               unsigned depth, int tail)
{
    ws2_net_record(c, va, before, 0u, depth, tail, 0);
}

/* The logical chain is CPU.disp_chain, not a _Thread_local: the generated code
 * already owns exactly one CPU per guest thread, and a general-dynamic TLS
 * lookup on every dispatch would cost more than the dispatch it observes -- and
 * would perturb the very timing this trace exists to explain. */

static const char *ws2_call_name(unsigned call)
{
    switch (call) {
    case WS2_CALL_BIND:      return "bind";
    case WS2_CALL_CONNECT:   return "connect";
    case WS2_CALL_LISTEN:    return "listen";
    case WS2_CALL_ACCEPT:    return "accept";
    case WS2_CALL_ACCEPTEX:  return "AcceptEx";
    case WS2_CALL_SOCKET:    return "socket";
    case WS2_CALL_CLOSE:     return "closesocket";
    case WS2_CALL_SEND:      return "send";
    case WS2_CALL_RECV:      return "recv";
    case WS2_CALL_SENDTO:    return "sendto";
    case WS2_CALL_RECVFROM:  return "recvfrom";
    case WS2_CALL_SHUTDOWN:  return "shutdown";
    case WS2_CALL_SELECT:    return "select";
    case WS2_CALL_IOCTLSOCKET: return "ioctlsocket";
    case WS2_CALL_GETSOCKOPT:  return "getsockopt";
    case WS2_CALL_SETSOCKOPT:  return "setsockopt";
    case WS2_CALL_WSASEND:     return "WSASend";
    case WS2_CALL_WSARECV:     return "WSARecv";
    case WS2_CALL_READFILE:    return "ReadFile";
    case WS2_CALL_WRITEFILE:   return "WriteFile";
    case WS2_CALL_CREATEIOCP:  return "CreateIoCompletionPort";
    case WS2_CALL_GETQUEUED:   return "GetQueuedCompletionStatus";
    default:                   return "?";
    }
}

/* Ranges measured in the 2026-12-14 runs and expressed from the frozen image
 * base, so a base change cannot silently disable the filter: the queue
 * builders at 0x6F06B1xx-0x6F06B5xx, the transport at 0x6F098xxx-0x6F0A5xxx
 * and the event appender at 0x6F32EEC0. */
#define WS2_NET_RANGE(base, off, size) \
    ((va) - ((base) + (off)) < (size))
static int ws2_net_range(uint32_t va)
{
    if (WS2_NET_RANGE(GUEST_IMAGE_GAME, 0x0006A000u, 0x00004000u)) return 1;
    if (WS2_NET_RANGE(GUEST_IMAGE_GAME, 0x00098000u, 0x0000E000u)) return 1;
    if (WS2_NET_RANGE(GUEST_IMAGE_GAME, 0x0032E000u, 0x00002000u)) return 1;
    /* §11: the net object/service ladder at 0x6F998xxx.  Without it the send
     * path and the teardown entry are probed but never recorded. */
    if (WS2_NET_RANGE(GUEST_IMAGE_GAME, 0x00998000u, 0x00002000u)) return 1;
    return 0;
}
#undef WS2_NET_RANGE

/* §12: the four zero sites, the teardown entry, the socket close and the
 * change timeline for the objects the send path actually uses.  Included here
 * because it needs the page map, the ring helpers and CPU.disp_chain above,
 * and because the two probes below are its only dispatcher-side callers. */
#include "ws2_32_drop_forensics.h"

/* Entry point from the boot dispatcher.  `tail` is 1 for a drained
 * dispatch_jmp target: such an entry has no return address, and the chain
 * below is what identifies its caller instead. */
void wc3_net_call_probe(CPU *c, uint32_t target, int tail)
{
    if (!c) return;
    unsigned depth = (unsigned)c->disp_depth;
    unsigned slot = depth % WS2_GCALL_DEPTH;
    /* The value the slot held before this entry is the immediate tail caller:
     * a drained target runs at the caller's depth and overwrites its slot. */
    uint32_t before = c->disp_chain[slot];
    c->disp_chain[slot] = target;
    ws2_net_flag_edge(c, target, tail, before, depth);
    /* §12: counted and recorded before the stop check below, so the teardown
     * that follows a close still names itself. */
    ws2_drop_probe_va(c, target);
    if (!target) return;
    /* §11: the ladder and the flip are recorded even after the verdict; the
     * teardown that follows the close is the part worth reading. */
    if (target - 0x6F9985D1u <= 0x0000027Bu) {
        for (unsigned i = 0; i < WS2_NET_LADDER; i++) {
            if (g_net_ladder[i].va != target) continue;
            ws2_net_ladder_hit(c, target, before, depth, tail);
            break;
        }
    }
    if (atomic_load_explicit(&g_ws2_gcall_stop, memory_order_relaxed))
        return;
    unsigned have = depth < WS2_GCALL_DEPTH ? depth : WS2_GCALL_DEPTH;
    uint32_t parent = have ? c->disp_chain[(slot + WS2_GCALL_DEPTH - 1u) %
                                           WS2_GCALL_DEPTH] : 0u;
    if (!ws2_net_range(target) && !ws2_net_range(parent)) return;

    Ws2GuestCall r;
    memset(&r, 0, sizeof r);
    r.t_ms = ws2_trace_now_ms();
    r.target = target;
    r.depth = depth;
    r.via = tail ? before : 0u;
    r.flag = ws2_net_flag_word() ? 1u : 0u;
    if (!tail && ws2_guest_readable(c->esp, 4u))
        r.caller = wc3_legacy_rd32g(c->esp);
    for (unsigned i = 0; i < WS2_GCALL_CHAIN && i < have; i++)
        r.chain[i] = c->disp_chain[(slot + WS2_GCALL_DEPTH - 1u - i) %
                                   WS2_GCALL_DEPTH];

    unsigned pos = atomic_fetch_add_explicit(&g_ws2_gcall_pos, 1u,
                                             memory_order_relaxed);
    g_ws2_gcall[pos % WS2_GCALL_RING] = r;
    atomic_fetch_add_explicit(&g_ws2_gcall_total, 1u, memory_order_relaxed);
}

/* A rewritten tail publishes only a host function pointer.  The six ladder
 * functions are compared by address, so their entry stays named after the
 * corpus replaced the VA with a pointer; everything else keeps the old
 * clearing behaviour. */
void wc3_net_call_probe_fn(CPU *c, void (*fn)(CPU *), int tail)
{
    if (!c || !fn) return;
    unsigned depth = (unsigned)c->disp_depth;
    unsigned slot = depth % WS2_GCALL_DEPTH;
    uint32_t before = c->disp_chain[slot];
    c->disp_chain[slot] = 0u;
    ws2_net_flag_edge(c, 0u, tail, before, depth);
    ws2_drop_probe_fn(c, fn, before);
    for (unsigned i = 0; i < WS2_NET_LADDER; i++) {
        if (g_net_ladder[i].fn != fn) continue;
        ws2_net_ladder_hit(c, g_net_ladder[i].va, before, depth, tail);
        break;
    }
}

static uint32_t ws2_snap_fnv(const uint8_t *p, uint32_t n)
{
    uint32_t h = 2166136261u;
    for (uint32_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static uint32_t ws2_snap_word(const uint8_t *p, uint32_t off)
{
    uint32_t v;
    memcpy(&v, p + off, 4u);
    return v;
}

/* The connection object is accepted only when the kernel page map says all
 * 256 bytes are readable and its +4 word is this guest handle -- the field
 * CNetSocket::Close() itself reads.  A wrong ecx (an fd_set, a buffer)
 * therefore costs one probe and never a fault, which is the rule the stack
 * sampler crash in the previous run established. */
static void ws2_trace_obj_watch_locked(Ws2TraceSlot *s, uint32_t obj,
                                       const char *during)
{
    if (!s || !obj || obj < 0x00010000u) return;
    if (!ws2_guest_readable(obj, WS2_OBJ_SPAN)) return;
    if (s->obj != obj) {
        if (wc3_legacy_rd32g(obj + 4u) != s->handle) return;
        s->obj = obj;
        memcpy(s->obj_snap, (const void *)(uintptr_t)guest_host_ptr(obj),
               WS2_OBJ_SPAN);
        s->obj_fp = ws2_snap_fnv(s->obj_snap, WS2_OBJ_SPAN);
        s->obj_changes = 0;
        ws2_trace_object(s->handle, obj, "bind");
        return;
    }
    if (s->obj_changes >= WS2_OBJ_CHANGES) return;

    uint8_t cur[WS2_OBJ_SPAN];
    memcpy(cur, (const void *)(uintptr_t)guest_host_ptr(obj), WS2_OBJ_SPAN);
    uint32_t fp = ws2_snap_fnv(cur, WS2_OBJ_SPAN);
    if (fp == s->obj_fp) return;

    char line[352];
    int k = snprintf(line, sizeof line,
                     "[net:objchg] t=%u h=%08X during=%s obj=%08X",
                     (unsigned)ws2_trace_now_ms(), (unsigned)s->handle,
                     during, (unsigned)obj);
    if (k < 0) return;
    size_t len = (size_t)k < sizeof line ? (size_t)k : sizeof line - 1u;
    unsigned changed = 0, shown = 0;
    for (uint32_t off = 0; off + 4u <= WS2_OBJ_SPAN; off += 4u) {
        uint32_t a = ws2_snap_word(s->obj_snap, off);
        uint32_t b = ws2_snap_word(cur, off);
        if (a == b) continue;
        changed++;
        if (shown < 6u && len + 24u < sizeof line) {
            int m = snprintf(line + len, sizeof line - len,
                             " +%02X:%08X>%08X",
                             (unsigned)off, (unsigned)a, (unsigned)b);
            if (m > 0) len += (size_t)m;
            shown++;
        }
    }
    if (len + 16u < sizeof line) {
        int m = snprintf(line + len, sizeof line - len, " n=%u", changed);
        if (m > 0) len += (size_t)m;
    }
    if (len + 1u < sizeof line) line[len++] = '\n';
    fwrite(line, 1, len, stderr);
    memcpy(s->obj_snap, cur, WS2_OBJ_SPAN);
    s->obj_fp = fp;
    s->obj_changes++;
}

static void ws2_trace_call_locked(uint32_t handle, unsigned call,
                                  int32_t result, uint32_t a0, uint32_t a1)
{
    if (g_ws2_stopped) return;
    /* Poll noise: a select that found nothing ready and an IOCP wait that
     * merely timed out are the two calls a session makes thousands of times,
     * and keeping them would fill the ring and hide the decision.  A select
     * that returned ready sockets and an IOCP completion (a1 != 2) are kept:
     * the completion carries the received byte count. */
    if (call == WS2_CALL_SELECT && result == 0) return;
    if (call == WS2_CALL_GETQUEUED && a1 == 2u) return;
    Ws2CallRec *r = &g_ws2_calls[g_ws2_call_head];
    r->t_ms = ws2_trace_now_ms();
    r->handle = handle;
    r->call = (uint16_t)call;
    r->result = result;
    r->a0 = a0;
    r->a1 = a1;
    r->flag = (uint16_t)(ws2_net_flag_word() ? 1u : 0u);
    g_ws2_call_head = (g_ws2_call_head + 1u) % WS2_CALL_RING;
    if (g_ws2_call_count < WS2_CALL_RING) g_ws2_call_count++;
    g_ws2_call_total++;
}

/* Public entry used by every ws2 HLE row through WS2_TRACE_CALL. */
void wc3_net_ws2_call(const CPU *c, uint32_t handle, unsigned call,
                      int32_t result, uint32_t a0, uint32_t a1)
{
    pthread_mutex_lock(&g_ws2_trace_lock);
    /* §11: arm the lock-free dispatcher probes here, where a host lock and a
     * page-map walk are allowed, and flush any record the dispatcher captured
     * after the verdict (the teardown that follows a close arrives here). */
    ws2_net_arm();
    ws2_net_dump_pending();
    /* §12: this is the first HLE boundary after the guest chain that followed
     * the verdict, so the drop report finally has the teardown records. */
    if (g_ws2_stopped) ws2_drop_report(1);
    ws2_trace_call_locked(handle, call, result, a0, a1);
    /* §12: sampled on the HLE side, where the page-map walk that keeps a heap
     * pointer honest is allowed; the dispatcher never reads these objects. */
    ws2_drop_sample(c);
    /* Find, never allocate: a select() passes handle 0 and an IOCP passes the
     * port, and allocating a slot for either would evict the game connection's
     * counters.  The session slot already exists from its first send/recv. */
    if (c && handle && !g_ws2_stopped) {
        for (unsigned i = 0; i < WS2_TRACE_SLOTS; i++) {
            Ws2TraceSlot *s = &g_ws2_slots[i];
            if (s->used && s->handle == handle) {
                ws2_trace_obj_watch_locked(s, c->ecx, ws2_call_name(call));
                break;
            }
        }
    }
    pthread_mutex_unlock(&g_ws2_trace_lock);
}

/* Wire framing: F7 <id> <len16 LE> <payload>, len includes the 4-byte
 * header.  Walk every frame instead of trusting the first byte of a chunk;
 * rx chunks may start mid-frame, in which case the walk stops and the chunk
 * simply contributes no frame line. */
static void ws2_trace_frames_locked(Ws2TraceSlot *s, int is_recv,
                                    uint32_t handle, const uint8_t *bytes,
                                    uint32_t length)
{
    uint32_t off = 0;
    uint32_t index = 0;
    while (off + 4u <= length) {
        if (bytes[off] != 0xF7u) break;
        uint32_t len = (uint32_t)bytes[off + 2u] |
                       ((uint32_t)bytes[off + 3u] << 8);
        if (len < 4u || len > length - off) break;
        unsigned id = bytes[off + 1u];
        uint16_t *count = is_recv ? s->frame_rx : s->frame_tx;
        if (count[id] != 0xFFFFu) count[id]++;
        int watched = id == 0x0Eu || id == 0x23u || id == 0x26u ||
                      id == 0x28u;
        if ((watched && g_ws2_frame_watch_lines < WS2_FRAME_WATCH) ||
            g_ws2_frame_lines < WS2_FRAME_LINES) {
            char line[224];
            int k = snprintf(line, sizeof line,
                             "[net:frame] t=%u dir=%s h=%08X id=%02X len=%u "
                             "of=%u",
                             (unsigned)ws2_trace_now_ms(),
                             is_recv ? "rx" : "tx", (unsigned)handle, id,
                             (unsigned)len, (unsigned)index);
            if (k > 0) {
                size_t used = (size_t)k < sizeof line ? (size_t)k
                                                      : sizeof line - 1u;
                static const char digits[] = "0123456789ABCDEF";
                uint32_t shown = len < 16u ? len : 16u;
                if (used + 6u + shown * 2u < sizeof line) {
                    line[used++] = ' ';
                    line[used++] = 'x';
                    line[used++] = '=';
                    for (uint32_t i = 0; i < shown; i++) {
                        unsigned v = bytes[off + i];
                        line[used++] = digits[v >> 4];
                        line[used++] = digits[v & 0x0Fu];
                    }
                    line[used++] = '\n';
                    fwrite(line, 1, used, stderr);
                }
            }
            if (watched) g_ws2_frame_watch_lines++;
            g_ws2_frame_lines++;
        }
        /* The object at the marker frames, not only at close: the difference
         * between "state when 0E left" and "state when the socket closed"
         * separates the decision from the teardown that followed it. */
        if (watched && s->obj && s->obj_dumps < 3u) {
            char label[16];
            s->obj_dumps++;
            snprintf(label, sizeof label, "f%02X", id);
            ws2_trace_object(handle, s->obj, label);
        }
        off += len;
        index++;
    }
}

static void ws2_trace_frame_summary(const Ws2TraceSlot *s, uint32_t handle)
{
    if (!s) return;
    char line[512];
    int k = snprintf(line, sizeof line, "[net:frames] h=%08X", (unsigned)handle);
    if (k < 0) return;
    size_t len = (size_t)k;
    for (int dir = 0; dir < 2; dir++) {
        const uint16_t *count = dir ? s->frame_rx : s->frame_tx;
        int m = snprintf(line + len, sizeof line - len, " %s=", dir ? "rx" : "tx");
        if (m > 0) len += (size_t)m;
        unsigned any = 0;
        for (unsigned id = 0; id < 256u && len + 12u < sizeof line; id++) {
            if (!count[id]) continue;
            m = snprintf(line + len, sizeof line - len, "%s%02X:%u",
                         any ? "," : "", id, (unsigned)count[id]);
            if (m > 0) len += (size_t)m;
            any++;
        }
        if (!any && len + 4u < sizeof line) {
            memcpy(line + len, "-", 1u);
            len += 1u;
        }
    }
    if (len + 2u < sizeof line) {
        line[len++] = '\n';
        fwrite(line, 1, len, stderr);
    }
}

/* §11: print the records the dispatcher captured.  Called from the verdict
 * (lock held) and from every ws2 call, so a teardown that runs *after* the
 * verdict still reaches the log.  O(1) when nothing new arrived. */
static void ws2_net_dump_pending(void)
{
    unsigned pos = atomic_load_explicit(&g_net_watch_pos, memory_order_acquire);
    if (pos > WS2_NET_WATCH_MAX) pos = WS2_NET_WATCH_MAX;
    for (unsigned i = g_net_watch_printed; i < pos; i++) {
        Ws2NetWatch *w = &g_net_watch[i];
        uint32_t t = __atomic_load_n(&w->t_ms, __ATOMIC_ACQUIRE);
        if (!t) continue;
        g_net_watch_printed = i + 1u;

        char buf[560];
        int n = snprintf(buf, sizeof buf,
                         "[net:%s] t=%u va=%08X via=%08X ra=%08X depth=%u "
                         "tail=%u tid=%u flag=%u",
                         w->is_edge ? "flag" : "watch", (unsigned)t,
                         (unsigned)w->va, (unsigned)w->via,
                         (unsigned)w->ra, (unsigned)w->depth,
                         (unsigned)w->tail, (unsigned)w->tid,
                         (unsigned)w->flag);
        if (n < 0) continue;
        size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1u;
        static const char *reg_names[WS2_NET_REGS] = {
            "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp"
        };
        for (unsigned k = 0; k < WS2_NET_REGS && len + 16u < sizeof buf; k++) {
            int m = snprintf(buf + len, sizeof buf - len, " %s=%08X",
                             reg_names[k], (unsigned)w->regs[k]);
            if (m < 0) break;
            len += (size_t)m;
        }
        for (unsigned k = 0; k < w->nframe && len + 22u < sizeof buf; k++) {
            int m = snprintf(buf + len, sizeof buf - len, " fr%d=%08X>%08X%s",
                             (int)k, (unsigned)w->frame[k][0],
                             (unsigned)w->frame[k][1],
                             ws2_trace_is_callsite(w->frame[k][1]) ? "*" : "");
            if (m < 0) break;
            len += (size_t)m;
        }
        int s = snprintf(buf + len, sizeof buf - len, " stk=");
        if (s > 0) len += (size_t)s;
        for (unsigned k = 0; k < w->nstk && len + 16u < sizeof buf; k++) {
            int m = snprintf(buf + len, sizeof buf - len, "%s%08X%s",
                             k ? "," : "", (unsigned)w->stk[k],
                             ws2_trace_is_callsite(w->stk[k]) ? "*" : "");
            if (m < 0) break;
            len += (size_t)m;
        }
        s = snprintf(buf + len, sizeof buf - len, " chain=");
        if (s > 0) len += (size_t)s;
        for (unsigned k = 0; k < WS2_GCALL_CHAIN && len + 12u < sizeof buf; k++) {
            if (!w->chain[k]) break;
            int m = snprintf(buf + len, sizeof buf - len, "%s%08X",
                             k ? " " : "", (unsigned)w->chain[k]);
            if (m < 0) break;
            len += (size_t)m;
        }
        if (len + 1u < sizeof buf) buf[len++] = '\n';
        fwrite(buf, 1, len, stderr);
    }
}

static void ws2_trace_calls_dump(uint32_t handle)
{
    unsigned total = g_ws2_call_total;
    unsigned kept = g_ws2_call_count;
    unsigned shown = kept < WS2_CALL_DUMP ? kept : WS2_CALL_DUMP;
    fprintf(stderr,
            "[net:calls] h=%08X ws2 total=%u kept=%u shown=%u guest_total=%u\n",
            (unsigned)handle, total, kept, shown,
            atomic_load_explicit(&g_ws2_gcall_total, memory_order_relaxed));

    unsigned start = (g_ws2_call_head + WS2_CALL_RING - kept) % WS2_CALL_RING;
    for (unsigned i = kept - shown; i < kept; i++) {
        const Ws2CallRec *r = &g_ws2_calls[(start + i) % WS2_CALL_RING];
        fprintf(stderr,
                "[net:ws2] t=%u h=%08X call=%s res=%d a0=%u a1=%u f=%u\n",
                (unsigned)r->t_ms, (unsigned)r->handle,
                ws2_call_name(r->call), (int)r->result,
                (unsigned)r->a0, (unsigned)r->a1, (unsigned)r->flag);
    }

    /* Guest ring: aggregate first (which net functions ran at all), then the
     * newest window in logical order.  Reading a run needs both: the summary
     * says whether a code path was ever reached, the window says what led to
     * the frame that ended the session. */
    unsigned gp = atomic_load_explicit(&g_ws2_gcall_pos, memory_order_relaxed);
    unsigned keptg = gp < WS2_GCALL_RING ? gp : WS2_GCALL_RING;
    uint32_t top_va[WS2_GCALL_TOPN];
    uint32_t top_n[WS2_GCALL_TOPN];
    unsigned top_used = 0;
    for (unsigned i = 0; i < keptg; i++) {
        uint32_t va = g_ws2_gcall[(gp - keptg + i) % WS2_GCALL_RING].target;
        if (!va) continue;
        unsigned j = 0;
        for (; j < top_used; j++)
            if (top_va[j] == va) { top_n[j]++; break; }
        if (j < top_used) continue;
        if (top_used < WS2_GCALL_TOPN) {
            top_va[top_used] = va;
            top_n[top_used] = 1;
            top_used++;
        }
    }
    char line[512];
    int k = snprintf(line, sizeof line, "[net:calls] guest");
    size_t len = k > 0 ? (size_t)k : 0u;
    for (unsigned i = 0; i < top_used && len + 16u < sizeof line; i++) {
        int m = snprintf(line + len, sizeof line - len, " %08X:%u",
                         (unsigned)top_va[i], (unsigned)top_n[i]);
        if (m > 0) len += (size_t)m;
    }
    if (len + 2u < sizeof line) {
        line[len++] = '\n';
        fwrite(line, 1, len, stderr);
    }

    unsigned shown_g = keptg < WS2_GCALL_DUMP ? keptg : WS2_GCALL_DUMP;
    for (unsigned i = keptg - shown_g; i < keptg; i++) {
        const Ws2GuestCall *r = &g_ws2_gcall[(gp - keptg + i) % WS2_GCALL_RING];
        if (!r->target) continue;
        char buf[320];
        int n = snprintf(buf, sizeof buf,
                         "[net:call] t=%u target=%08X from=%08X ra=%08X "
                         "depth=%u via=%08X f=%u chain=",
                         (unsigned)r->t_ms, (unsigned)r->target,
                         (unsigned)(r->chain[0] ? r->chain[0] : 0u),
                         (unsigned)r->caller, (unsigned)r->depth,
                         (unsigned)r->via, (unsigned)r->flag);
        if (n < 0) continue;
        size_t bl = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1u;
        for (unsigned c = 0; c < WS2_GCALL_CHAIN && bl + 10u < sizeof buf; c++) {
            if (!r->chain[c]) break;
            int m = snprintf(buf + bl, sizeof buf - bl, " %08X",
                             (unsigned)r->chain[c]);
            if (m < 0) break;
            bl += (size_t)m;
        }
        if (bl + 1u < sizeof buf) buf[bl++] = '\n';
        fwrite(buf, 1, bl, stderr);
    }

    /* §11: the newest window can be filled by poll traffic long before the
     * flip, so the records around the first flag edge are printed regardless
     * of where they sit in the ring. */
    if (atomic_load_explicit(&g_net_edge_have, memory_order_relaxed)) {
        unsigned e = atomic_load_explicit(&g_net_edge_gpos, memory_order_relaxed);
        unsigned from = e > WS2_GCALL_EDGE_WIN ? e - WS2_GCALL_EDGE_WIN : 0u;
        unsigned to = e + WS2_GCALL_EDGE_AFT;
        unsigned base = gp - keptg;
        if (to > gp) to = gp;
        if (from < base + (gp - keptg)) from = base + (gp - keptg);
        if (from < to && (to - from) + shown_g < keptg) {
            fprintf(stderr, "[net:edgewin] from=%u to=%u\n",
                    (unsigned)from, (unsigned)to);
            for (unsigned i = from; i < to; i++) {
                const Ws2GuestCall *r = &g_ws2_gcall[i % WS2_GCALL_RING];
                if (!r->target) continue;
                char buf[320];
                int n = snprintf(buf, sizeof buf,
                                 "[net:call] t=%u target=%08X from=%08X "
                                 "ra=%08X depth=%u via=%08X f=%u chain=",
                                 (unsigned)r->t_ms, (unsigned)r->target,
                                 (unsigned)(r->chain[0] ? r->chain[0] : 0u),
                                 (unsigned)r->caller, (unsigned)r->depth,
                                 (unsigned)r->via, (unsigned)r->flag);
                if (n < 0) continue;
                size_t bl = (size_t)n < sizeof buf ? (size_t)n
                                                   : sizeof buf - 1u;
                for (unsigned c = 0; c < WS2_GCALL_CHAIN &&
                                     bl + 10u < sizeof buf; c++) {
                    if (!r->chain[c]) break;
                    int m = snprintf(buf + bl, sizeof buf - bl, " %08X",
                                     (unsigned)r->chain[c]);
                    if (m < 0) break;
                    bl += (size_t)m;
                }
                if (bl + 1u < sizeof buf) buf[bl++] = '\n';
                fwrite(buf, 1, bl, stderr);
            }
        }
    }
}

/* One verdict per process.  `cause` is the first terminal observation, never
 * rewritten by a later one: in the 2026-12-14 host run the close was already
 * the fourth observable event (0E sent, next sync received, close, re-listen)
 * and only the first one describes the decision. */
static void ws2_trace_end_locked(uint32_t handle, const char *cause)
{
    static int done;
    if (done) return;
    done = 1;
    g_ws2_stopped = 1;
    atomic_store_explicit(&g_ws2_gcall_stop, 1, memory_order_relaxed);

    Ws2TraceSlot *s = handle == WS2_TRACE_NO_HANDLE
                          ? NULL
                          : ws2_trace_slot_locked(handle);
    uint32_t now = ws2_trace_now_ms();
    uint32_t since_rx = s && s->last_rx_ms ? now - s->last_rx_ms : 0u;
    uint32_t since_tx = s && s->last_tx_ms ? now - s->last_tx_ms : 0u;
    /* §11: the connection's own dispatch hook, sampled from the object the
     * trace already validated, and the flag state at the close.  A live hook
     * plus f=1 is the signature of "the object was fine, the service was
     * down". */
    uint32_t hook0 = 0u, hook1 = 0u, hook2 = 0u;
    if (s && s->obj && ws2_guest_readable(s->obj, WS2_OBJ_SPAN)) {
        hook0 = wc3_legacy_rd32g(s->obj + 0x38u);
        hook1 = wc3_legacy_rd32g(s->obj + 0x3Cu);
        hook2 = wc3_legacy_rd32g(s->obj + 0x40u);
    }
    fprintf(stderr,
            "[net:end] t=%u h=%08X cause=%s since_rx=%u since_tx=%u "
            "tx=%u/%u rx=%u/%u maxgap=%u obj=%08X objchg=%u err=%d "
            "f=%u edge=%u hook=%08X/%08X/%08X\n",
            (unsigned)now, (unsigned)handle, cause,
            (unsigned)since_rx, (unsigned)since_tx,
            (unsigned)(s ? s->tx_bytes : 0u), (unsigned)(s ? s->tx_calls : 0u),
            (unsigned)(s ? s->rx_bytes : 0u), (unsigned)(s ? s->rx_calls : 0u),
            (unsigned)(s ? s->max_gap_ms : 0u),
            (unsigned)(s ? s->obj : 0u), (unsigned)(s ? s->obj_changes : 0u),
            (int)(s ? s->last_error : 0),
            (unsigned)(ws2_net_flag_word() ? 1u : 0u),
            (unsigned)atomic_load_explicit(&g_net_flag_edge_t,
                                           memory_order_relaxed),
            (unsigned)hook0, (unsigned)hook1, (unsigned)hook2);
    ws2_net_dump_pending();
    /* §12: everything the send path recorded up to the verdict.  The teardown
     * that follows the close is still in the future here, so the final report
     * is emitted at the next HLE boundary instead. */
    ws2_drop_report(0);
    ws2_trace_frame_summary(s, handle);
    ws2_trace_calls_dump(handle);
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
