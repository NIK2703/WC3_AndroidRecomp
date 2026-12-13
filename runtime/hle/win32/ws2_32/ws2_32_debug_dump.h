/* Debug-only packet dump helpers for ws2_32_hle.c.
 * Moved verbatim out of ws2_32_hle.c to keep its source under R4; include
 * it where the block used to sit. */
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

static void debug_dump_packet(const char *direction, uint32_t handle,
                              const void *data, uint32_t length)
{
    const uint8_t *bytes = (const uint8_t *)data;
    unsigned sequence;
    uint32_t bnet_id = 0;

    if (!bytes || !length) return;
    sequence = atomic_fetch_add_explicit(&g_packet_dumps, 1u,
                                         memory_order_relaxed);
    if (sequence >= 256u) return;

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
