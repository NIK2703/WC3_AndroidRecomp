static int ver_res_data(const uint8_t *d, size_t n, const VerPe *pe,
                        uint32_t rel, uint32_t *out_off, uint32_t *out_size)
{
    if (rel & 0x80000000u || rel + 16u > pe->res_size) return -1;
    uint64_t base = (uint64_t)pe->res_off + rel;
    if (base + 16u > (uint64_t)n) return -1;
    const uint8_t *p = d + base;
    uint32_t rva  = ver32(p);
    uint32_t size = ver32(p + 4);
    if (!size || ver_rva_to_off(pe, n, rva, size, out_off) != 0) return -1;
    *out_size = size;
    return 0;
}

static int ver_load_resource(const char *guest_path, uint8_t **out_file,
                             uint32_t *out_off, uint32_t *out_size)
{
    char host[512], real[520];
    win_path(guest_path, host, sizeof host);
    if (ci_resolve(host, real, sizeof real) != 0)
        snprintf(real, sizeof real, "%s", host);

    FILE *f = fopen(real, "rb");
    if (!f) return -1;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long len = ftell(f);
    if (len <= 0) { fclose(f); return -1; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return -1; }
    uint8_t *d = malloc((size_t)len);
    if (!d) { fclose(f); return -1; }
    if (fread(d, 1, (size_t)len, f) != (size_t)len) {
        free(d); fclose(f); return -1;
    }
    fclose(f);

    VerPe pe;
    if (ver_parse_pe(d, (size_t)len, &pe) != 0) { free(d); return -1; }
    uint32_t type_rel, name_rel, lang_rel;
    /* type -> name -> language; the language entry is already the
     * IMAGE_RESOURCE_DATA_ENTRY, not another directory.  Parsing it as a
     * directory reads OffsetToData as NamedEntries and always fails, which
     * made GetFileVersionInfoSizeA return 0 for every real executable. */
    if (ver_res_find(d, &pe, 0, 16, 0, &type_rel) != 0 ||
        ver_res_find(d, &pe, type_rel, 1, 0, &name_rel) != 0 ||
        ver_res_find(d, &pe, name_rel, 0, 1, &lang_rel) != 0 ||
        ver_res_data(d, (size_t)len, &pe, lang_rel, out_off, out_size) != 0) {
        free(d);
        return -1;
    }
    *out_file = d;
    return 0;
}

static int ver_guest_key(const uint8_t *p, uint32_t avail, const char *ascii)
{
    for (; *ascii; ascii++, p += 2) {
        if (avail < 2 || ver16(p) != (uint16_t)(unsigned char)*ascii) return 0;
        avail -= 2;
    }
    return avail >= 2 && ver16(p) == 0;
}

/* Locate the value of a VS_VERSIONINFO or StringFileInfo child.  `base' and
 * `len' describe the parent block, `key_off' is the offset of szKey. */
static int ver_find_child(const uint8_t *base, uint32_t len, uint32_t child_off,
                          const char *key, uint32_t *value_off, uint32_t *value_len,
                          uint32_t *block_len)
{
    uint32_t off = child_off;
    while (off + 6u <= len) {
        uint32_t wlen = ver16(base + off);
        uint32_t vlen = ver16(base + off + 2);
        if (wlen < 6u || off + wlen > len) return -1;
        uint32_t koff = off + 6u;
        if (ver_guest_key(base + koff, wlen - 6u, key)) {
            uint32_t n = 0;
            while (n + 2u <= wlen - 6u && ver16(base + koff + n) != 0) n += 2u;
            n += 2u;
            uint32_t voff = off + ver_align4(koff + n - off);
            if (voff > off + wlen || voff + vlen > off + wlen) return -1;
            *value_off = voff;
            *value_len = vlen;
            if (block_len) *block_len = wlen;
            return 0;
        }
        off += ver_align4(wlen);
    }
    return -1;
}

static void h_get_file_version_info_size_a(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t handle = arg32(c, 1);
    uint8_t *d = NULL;
    uint32_t off = 0, size = 0;
    uint32_t rc = 0;
    if (ver_load_resource(name, &d, &off, &size) == 0) {
        rc = size;
        free(d);
    }
    if (handle && guest_ok(handle, 4)) wr32g(handle, 0);
    c->hle_last_error = rc ? 0 : 1813; /* ERROR_RESOURCE_TYPE_NOT_FOUND */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] GetFileVersionInfoSizeA \"%s\" -> %u err=%u\n",
            name ? name : "(null)", (unsigned)rc, (unsigned)c->hle_last_error);
#endif
    c->eax = rc;
}

static void h_get_file_version_info_a(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t handle = arg32(c, 1), len = arg32(c, 2), buf = arg32(c, 3);
    (void)handle;
    uint8_t *d = NULL;
    uint32_t off = 0, size = 0;
    int ok = 0;
    if (ver_load_resource(name, &d, &off, &size) == 0 && buf && len >= size &&
        guest_ok(buf, len)) {
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), d + off, size);
        ok = 1;
    }
    free(d);
    c->hle_last_error = ok ? 0 : 1812; /* ERROR_RESOURCE_DATA_NOT_FOUND */
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    fprintf(stderr, "[bnet] GetFileVersionInfoA \"%s\" len=%u buf=%08X -> %d err=%u\n",
            name ? name : "(null)", (unsigned)len, (unsigned)buf, ok,
            (unsigned)c->hle_last_error);
#endif
    c->eax = (uint32_t)ok;
}

static void h_ver_query_value_a(CPU *c)
{
    uint32_t block = arg32(c, 0), subp = arg32(c, 1);
    uint32_t outp = arg32(c, 2), lenp = arg32(c, 3);
    const char *sub = gstr(subp);
    uint32_t value = 0, vlen = 0, rc = 0;

    if (block && guest_ok(block, 6)) {
        const uint8_t *b = (const uint8_t *)(uintptr_t)guest_host_ptr(block);
        uint32_t wlen = ver16(b);
        uint32_t vlen_root = ver16(b + 2);
        if (wlen >= 6 && wlen <= 0x100000u && guest_ok(block, wlen) &&
            ver_guest_key(b + 6, wlen - 6, "VS_VERSION_INFO")) {
            uint32_t root_val = ver_align4(6u + 32u); /* 16 UTF-16 chars */
            if (root_val + vlen_root <= wlen) {
                if (!strcmp(sub, "\\")) {
                    value = block + root_val;
                    vlen = vlen_root;
                    rc = 1;
                } else if (!strncmp(sub, "\\VarFileInfo\\", 13)) {
                    uint32_t vo, vl, bl;
                    if (ver_find_child(b, wlen, ver_align4(root_val + vlen_root),
                                       "VarFileInfo", &vo, &vl, &bl) == 0 &&
                        vo + vl <= wlen) {
                        const char *key = sub + 13;
                        if (!strcmp(key, "Translation") &&
                            ver_find_child(b, wlen, vo, "Translation", &vo, &vl, NULL) == 0 &&
                            vo + vl <= wlen) {
                            value = block + vo;
                            vlen = vl;
                            rc = 1;
                        }
                    }
                    (void)bl;
                }
            }
        }
    }
    if (outp && guest_ok(outp, 4)) wr32g(outp, rc ? value : 0);
    if (lenp && guest_ok(lenp, 4)) wr32g(lenp, rc ? vlen : 0);
    c->eax = rc;
}

/* Save files live under .../Save or carry the .w3z/.w3v suffix.  They are
 * always logged: the normal open/read trace has a fixed budget that is long
 * exhausted by the time a player saves, which is exactly the interval this
 * probe has to cover. */
static int save_path(const char *p)
{
    if (!p) return 0;
    if (strstr(p, "/Save/") || strstr(p, "\\Save\\")) return 1;
    size_t n = strlen(p);
    if (n >= 4 && (strcasecmp(p + n - 4, ".w3z") == 0 ||
                   strcasecmp(p + n - 4, ".w3v") == 0))
        return 1;
    return 0;
}

#if WC3_DEBUG
/*
 * Map-load telemetry (DESYNC_NET_TRACE_PLAN §10.4).
 *
 * The 2026-12-14 host run lost the LAN session 47.0 s after the peers
 * connected, and the log could not say whether the game was still loading or
 * already in a match: `[file] open` stops after 120 lines and nothing counted
 * bytes.  A per-handle byte counter separates "the handoff never finished"
 * from "the game ran and then diverged", which is the whole question.
 *
 * One line per second per handle.  The archive itself is mapped in one
 * pread(MapViewOfFile), so progress through it is not visible here by design;
 * what is visible is every ReadFile the game issues, which is where the save,
 * the replay and any direct .w3m read live.
 */
#define ASSET_SLOTS 16u
#define ASSET_NAME  44u

typedef struct {
    uint32_t handle;
    uint32_t reads;
    uint32_t last_off;
    uint32_t last_report_ms;
    uint32_t last_read_ms;
    uint64_t bytes;
    uint8_t  used;
    uint8_t  eof;
    char     name[ASSET_NAME];
} AssetSlot;

static AssetSlot g_asset[ASSET_SLOTS];

/* .w3m/.w3x/.mpq are the map and archive; .w3z/.w3g are the save and replay
 * the LAN session itself writes and reads.  Case folded because the guest
 * path is not normalised. */
static int asset_data_path(const char *name)
{
    static const char *const ext[] = { ".w3m", ".w3x", ".mpq", ".w3z",
                                       ".w3g", ".w3v" };
    if (!name) return 0;
    size_t n = strlen(name);
    for (unsigned i = 0; i < sizeof ext / sizeof ext[0]; i++) {
        size_t e = strlen(ext[i]);
        if (n < e) continue;
        int same = 1;
        for (size_t k = 0; k < e; k++) {
            char a = name[n - e + k];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (a != ext[i][k]) { same = 0; break; }
        }
        if (same) return 1;
    }
    return 0;
}

static AssetSlot *asset_slot(uint32_t h)
{
    AssetSlot *spare = NULL;
    for (unsigned i = 0; i < ASSET_SLOTS; i++) {
        if (g_asset[i].used && g_asset[i].handle == h) return &g_asset[i];
        if (!g_asset[i].used && !spare) spare = &g_asset[i];
    }
    return spare;
}

static void asset_open(uint32_t h, const char *name)
{
    if (!asset_data_path(name)) return;
    AssetSlot *s = asset_slot(h);
    if (!s) return;
    memset(s, 0, sizeof *s);
    s->used = 1;
    s->handle = h;
    s->last_report_ms = wc3_log_ms();
    s->last_read_ms = s->last_report_ms;
    /* Keep the basename: the directory is identical for every map and the
     * basename is what identifies the file in a log. */
    const char *base = name;
    for (const char *p = name; *p; p++)
        if (*p == '/' || *p == '\\') base = p + 1;
    size_t n = strlen(base);
    if (n >= ASSET_NAME) n = ASSET_NAME - 1u;
    memcpy(s->name, base, n);
    s->name[n] = '\0';
    fprintf(stderr, "[asset] t=%u open h=%08X \"%s\"\n",
            (unsigned)wc3_log_ms(), (unsigned)h, s->name);
}

static void asset_read(uint32_t h, uint32_t request, int64_t off, ssize_t moved)
{
    AssetSlot *s = asset_slot(h);
    if (!s || !s->used) return;
    uint32_t now = wc3_log_ms();
    s->last_read_ms = now;
    s->last_off = (uint32_t)off;    /* -1 when the position is unknown */
    if (moved > 0) {
        s->bytes += (uint64_t)moved;
        s->reads++;
    } else if (moved == 0) {
        s->eof = 1;
    }
    if (now - s->last_report_ms < 1000u) return;
    s->last_report_ms = now;
    fprintf(stderr,
            "[asset] t=%u progress h=%08X \"%s\" bytes=%llu reads=%u "
            "req=%u off=%d eof=%u\n",
            (unsigned)now, (unsigned)h, s->name,
            (unsigned long long)s->bytes, (unsigned)s->reads,
            (unsigned)request, (int)s->last_off, (unsigned)s->eof);
}

/* Every data-file close is a milestone: "the save finished" and "the map was
 * released" are different answers to the same 47-second question. */
static void asset_close(uint32_t h)
{
    AssetSlot *s = asset_slot(h);
    if (!s || !s->used) return;
    fprintf(stderr,
            "[asset] t=%u close h=%08X \"%s\" bytes=%llu reads=%u eof=%u\n",
            (unsigned)wc3_log_ms(), (unsigned)h, s->name,
            (unsigned long long)s->bytes, (unsigned)s->reads,
            (unsigned)s->eof);
    s->used = 0;
}
#endif /* WC3_DEBUG */

static void h_create_file(CPU *c)
{
    const char *name = gstr(arg32(c, 0));
    uint32_t access = arg32(c, 1), disp = arg32(c, 4), flags = arg32(c, 5);
    char host[512], real[512];
    win_path(name, host, sizeof host);
    ci_resolve(host, real, sizeof real);
    int is_save = save_path(real);
    int oflags = 0;
    int rd = (access & 0x80000000u) != 0, wr = (access & 0x40000000u) != 0;
    switch (disp) {
    case 1: oflags = O_CREAT | O_EXCL | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 2: oflags = O_CREAT | O_TRUNC | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 3: oflags = (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 4: oflags = O_CREAT | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    case 5: oflags = O_TRUNC | (rd && wr ? O_RDWR : (wr ? O_WRONLY : O_RDONLY)); break;
    default: oflags = O_RDONLY; break;
    }
    int fd = open(real, oflags, 0666);
    if (fd < 0) {
        c->hle_last_error = (errno == ENOENT) ? 2u : (errno == EACCES ? 5u : 3u);
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (is_save)
            fprintf(stderr, "[save] create failed \"%s\" access=%08X disp=%u "
                            "flags=%08X errno=%d\n",
                    real, access, disp, flags, errno);
#endif
#if WC3_DEBUG
        if (g_trace) fprintf(stderr, "[file] open failed %s (%s) errno=%d\n", name, real, errno);
#endif
        c->eax = GH_INVALID;
        return;
    }
    uint32_t h = gh_new(1);
    GHandle *g = gh_get(h);
    if (!g) { close(fd); c->eax = GH_INVALID; return; }
    g->fd = fd;
    g->save_trace = is_save;
    g->overlapped = (flags & 0x40000000u) != 0;   /* FILE_FLAG_OVERLAPPED */
    c->hle_last_error = 0;
#if WC3_DEBUG
    asset_open(h, name);
#endif
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (is_save)
        fprintf(stderr, "[save] create \"%s\" access=%08X disp=%u flags=%08X "
                        "-> h=%08X fd=%d\n", real, access, disp, flags, h, fd);
#endif
    /* The archive open path is the one place where "found" and "opened" differ,
     * so name the handle as well as the file.  Every data-file open is logged
     * unconditionally: the 120-line cap used to hide the map and the save, and
     * "was the file opened at all" is exactly what the load timeline turns on.
     * Other opens stay bounded because a running game reopens UI files. */
#if WC3_DEBUG
    {
        static unsigned opens;
        int data = asset_data_path(name);
        if (data || opens < 120) {
            if (!data && opens < 120) opens++;
            fprintf(stderr,
                    "[file] t=%u open \"%s\" -> handle=%08X fd=%d ra=%08X\n",
                    (unsigned)wc3_log_ms(), real, h, fd, rd32g(c->esp));
        }
    }
#endif
    c->eax = h;
}

static int ev_close(uint32_t h);    /* defined with the sync objects below */
static int ev_close_if_used(uint32_t h);
static int mutex_close(uint32_t h);
static int iocp_close(uint32_t h);  /* defined with the completion ports below */
static void file_view_release(GHandle *m);

static void h_close_handle(CPU *c)
{
    uint32_t h = arg32(c, 0);
    if (mutex_close(h)) { c->eax = 1; return; }
    if (ev_close_if_used(h)) { c->eax = 1; return; }
    /* Completion ports are handed out from the stateless range too, but they
     * own a queue and blocked waiters; close has to wake those waiters before
     * the generic "nothing to free" branch below swallows the handle. */
    if (iocp_close(h)) { c->eax = 1; return; }
    /* Semaphore and thread handles share the stateless range and have no
     * state to free here. */
    if (h >= SYNC_BASE && h < SYNC_MID && ((h - SYNC_BASE) % 4u) == 0) {
        c->eax = 1;
        return;
    }
    GHandle *g = gh_get(h);
    if (!g) { c->eax = 0; return; }
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] close h=%08X fd=%d\n", h, g->fd);
#endif
#if WC3_DEBUG
    asset_close(h);
#endif
    if (g->fd >= 0) close(g->fd);
    if (g->dir) closedir(g->dir);
    if (g->kind == 4) file_view_release(g);
    /* Clear the payload first, then publish the slot as free: a concurrent
     * gh_new() claims it with a CAS and must not see stale fields. */
    memset((char *)g + offsetof(GHandle, kind), 0,
           sizeof *g - offsetof(GHandle, kind));
    __atomic_store_n(&g->used, 0, __ATOMIC_RELEASE);
    c->eax = 1;
}

/* Defined with the completion-port block further down; ReadFile/WriteFile post
 * their completions through it so an overlapped caller is woken the same way a
 * real port would wake it. */
static void iocp_complete_file(uint32_t file, uint32_t bytes, uint32_t ov);

/* The guest opens save files with FILE_FLAG_OVERLAPPED and carries the file
 * position in OVERLAPPED.Offset/OffsetHigh, not in the host file pointer.
 * Honor it with pread/pwrite: the save writer lays out header at 0 and body at
 * 0x44, and a plain sequential write appends the header after the body. */
static int h_ov_offset(uint32_t ov, off_t *off)
{
    if (!ov || !guest_ok(ov, 0x14)) return 0;
    uint32_t lo = rd32g(ov + 8), hi = rd32g(ov + 0xc);
    if (lo == 0xFFFFFFFFu && hi == 0xFFFFFFFFu) return 0;  /* current position */
    *off = (off_t)(((uint64_t)hi << 32) | (uint64_t)lo);
    return 1;
}

static void h_read_file(CPU *c)
{
    uint32_t h = arg32(c, 0), buf = arg32(c, 1), n = arg32(c, 2), got = arg32(c, 3);
    uint32_t ov = arg32(c, 4);
    GHandle *g = gh_get(h);
    if (got && guest_ok(got, 4)) wr32g(got, 0);
    if (!g || g->fd < 0 || !guest_ok(buf, n)) { c->hle_last_error = 6; c->eax = 0; return; }
    off_t off = -1;
    ssize_t r;
    if (g->overlapped && h_ov_offset(ov, &off))
        r = pread(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n, off);
    else
        r = read(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned save_reads;
    if (g->save_trace && save_reads++ < 400)
        fprintf(stderr, "[save] read h=%08X n=%u off=%lld -> %d errno=%d\n",
                h, n, (long long)off, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->hle_last_error = 3; c->eax = 0; return; }
    if (got && guest_ok(got, 4)) wr32g(got, (uint32_t)r);
#if WC3_DEBUG
    asset_read(h, n, (int64_t)off, r);
    if (g_io_trace < 400) { g_io_trace++; fprintf(stderr, "[file] t=%u read h=%08X n=%u -> %d\n", (unsigned)wc3_log_ms(), h, n, (int)r); }
#endif
    /* Win32 queues a completion packet only for an overlapped request.  A
     * synchronous ReadFile on a port-associated handle completes in place and
     * must not put an unexpected key into the worker's queue. */
    if (ov) iocp_complete_file(h, (uint32_t)r, ov);
    c->eax = 1;
}

static void h_write_file(CPU *c)
{
    uint32_t h = arg32(c, 0), buf = arg32(c, 1), n = arg32(c, 2), put = arg32(c, 3);
    uint32_t ov = arg32(c, 4);
    GHandle *g = gh_get(h);
    if (put && guest_ok(put, 4)) wr32g(put, 0);
    if (!g || g->fd < 0 || !guest_ok(buf, n)) { c->eax = 0; return; }
    off_t off = -1;
    ssize_t r;
    if (g->overlapped && h_ov_offset(ov, &off))
        r = pwrite(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n, off);
    else
        r = write(g->fd, (void *)(uintptr_t)guest_host_ptr(buf), n);
#if WC3_DEBUG && WC3_DEBUG_HLE
    static unsigned save_writes;
    if (g->save_trace && save_writes++ < 400)
        fprintf(stderr, "[save] write h=%08X n=%u off=%lld -> %d errno=%d\n",
                h, n, (long long)off, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->eax = 0; return; }
    if (put && guest_ok(put, 4)) wr32g(put, (uint32_t)r);
    if (ov) iocp_complete_file(h, (uint32_t)r, ov);
    c->eax = 1;
}

static void h_flush_file_buffers(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    int rc = 0;
    if (g && g->fd >= 0) rc = fsync(g->fd);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g && g->save_trace)
        fprintf(stderr, "[save] flush h=%08X fd=%d -> %d errno=%d\n",
                arg32(c, 0), g->fd, rc, rc < 0 ? errno : 0);
#endif
    c->eax = 1;
}

static void h_set_file_pointer(CPU *c)
{
    uint32_t h = arg32(c, 0), lo = arg32(c, 1), hi = arg32(c, 2), method = arg32(c, 3);
    GHandle *g = gh_get(h);
    if (!g || g->fd < 0) { c->eax = GH_INVALID; return; }
    int whence = method == 0 ? SEEK_SET : (method == 1 ? SEEK_CUR : SEEK_END);
    uint32_t hin = (hi && guest_ok(hi, 4)) ? rd32g(hi) : 0;
    off_t off = (off_t)(int32_t)lo;
    off_t r = lseek(g->fd, off, whence);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] seek h=%08X lo=%d hi=%08X method=%u -> %d errno=%d\n",
                h, (int)(int32_t)lo, hin, method, (int)r, r < 0 ? errno : 0);
#endif
    if (r < 0) { c->eax = GH_INVALID; return; }
    if (hi && guest_ok(hi, 4)) wr32g(hi, (uint32_t)((uint64_t)r >> 32));
#if WC3_DEBUG
    if (g_io_trace < 400) { g_io_trace++; fprintf(stderr, "[file] seek h=%08X lo=%d hi=%08X method=%u -> %d\n",
                                                  h, (int)(int32_t)lo, hin, method, (int)r); }
#endif
    c->eax = (uint32_t)r;
}

static void h_get_file_size(CPU *c)
{
    uint32_t h = arg32(c, 0), hi = arg32(c, 1);
    GHandle *g = gh_get(h);
    if (!g || g->fd < 0) { c->eax = GH_INVALID; return; }
    struct stat st;
    if (fstat(g->fd, &st) != 0) { c->eax = GH_INVALID; return; }
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] size h=%08X -> %lld\n", h, (long long)st.st_size);
#endif
    if (hi && guest_ok(hi, 4)) wr32g(hi, (uint32_t)((uint64_t)st.st_size >> 32));
    c->eax = (uint32_t)st.st_size;
}

static void h_get_file_time(CPU *c)
{
    uint32_t h = arg32(c, 0);
    GHandle *g = gh_get(h);
    struct stat st;
    if (!g || g->fd < 0 || fstat(g->fd, &st) != 0) { c->eax = 0; return; }
    uint64_t ft = filetime_from_time_t(st.st_mtime);
    uint32_t cr = arg32(c, 1), ac = arg32(c, 2), wr = arg32(c, 3);
    if (cr && guest_ok(cr, 8)) wr_filetime(cr, ft);
    if (ac && guest_ok(ac, 8)) wr_filetime(ac, ft);
    if (wr && guest_ok(wr, 8)) wr_filetime(wr, ft);
    c->eax = 1;
}

static void h_set_file_time(CPU *c) { (void)c; c->eax = 1; }

static void h_set_end_of_file(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    if (!g || g->fd < 0) { c->eax = 0; return; }
    off_t cur = lseek(g->fd, 0, SEEK_CUR);
    int rc = ftruncate(g->fd, cur);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g->save_trace)
        fprintf(stderr, "[save] truncate h=%08X at=%lld -> %d errno=%d\n",
                arg32(c, 0), (long long)cur, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_get_file_attributes(CPU *c)
{
    char host[512], real[512];
    struct stat st;
    const char *guest = gstr(arg32(c, 0));
    win_path(guest, host, sizeof host);
    ci_resolve(host, real, sizeof real);
    if (stat(real, &st) != 0) {
        /* The cwd is part of the answer: the guest resolves relative names
         * against its *current* directory, and game.dll calls
         * SetCurrentDirectoryA to its install path, so "the file is there but
         * not found" almost always means "it is there, in another directory". */
#if WC3_DEBUG
        char cwd[256];
        if (!getcwd(cwd, sizeof cwd)) cwd[0] = 0;
        fprintf(stderr, "[file] t=%u attributes \"%s\" -> \"%s\": not found ra=%08X cwd=%s\n",
                (unsigned)wc3_log_ms(), guest, real, rd32g(c->esp), cwd);
#endif
        c->hle_last_error = 2;
        c->eax = GH_INVALID;
        return;
    }
    /* The guest return address is what identifies the caller: the archive
     * check in game.dll and Storm's own SFileOpenArchive both ask, and only
     * the address tells them apart. */
#if WC3_DEBUG
    fprintf(stderr, "[file] t=%u attributes \"%s\" -> \"%s\": found attr=%08X ra=%08X\n",
            (unsigned)wc3_log_ms(), guest, real, st_attrs(&st), rd32g(c->esp));
#endif
    c->eax = st_attrs(&st);
}

static void h_set_file_attributes(CPU *c) { (void)c; c->eax = 1; }

static void h_delete_file(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    int rc = unlink(host);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (save_path(host))
        fprintf(stderr, "[save] delete \"%s\" -> %d errno=%d\n",
                host, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_move_file(CPU *c)
{
    char a[512], b[512];
    win_path(gstr(arg32(c, 0)), a, sizeof a);
    win_path(gstr(arg32(c, 1)), b, sizeof b);
    int rc = rename(a, b);
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (save_path(a) || save_path(b))
        fprintf(stderr, "[save] move \"%s\" -> \"%s\" = %d errno=%d\n",
                a, b, rc, rc < 0 ? errno : 0);
#endif
    c->eax = rc == 0 ? 1u : 0u;
}

static void h_copy_file(CPU *c)
{
    char a[512], b[512];
    win_path(gstr(arg32(c, 0)), a, sizeof a);
    win_path(gstr(arg32(c, 1)), b, sizeof b);
    int in = open(a, O_RDONLY);
    if (in < 0) { c->eax = 0; return; }
    int out = open(b, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (out < 0) { close(in); c->eax = 0; return; }
    char buf[65536];
    ssize_t n;
    int ok = 1;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) { ok = 0; break; }
    close(in); close(out);
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[file] copy \"%s\" -> \"%s\" = %d\n", a, b, ok);
#endif
    c->eax = ok ? 1u : 0u;
}

static void h_create_directory(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    c->eax = mkdir(host, 0777) == 0 ? 1u : 0u;
}

static void h_remove_directory(CPU *c)
{
    char host[512];
    win_path(gstr(arg32(c, 0)), host, sizeof host);
    c->eax = rmdir(host) == 0 ? 1u : 0u;
}

static void h_find_first_file(CPU *c)
{
    const char *pat = gstr(arg32(c, 0));
    uint32_t dst = arg32(c, 1);
    char host[512], dirpath[512];
    win_path(pat, host, sizeof host);
    char *slash = strrchr(host, '/');
    const char *mask;
    if (slash) {
        size_t n = (size_t)(slash - host);
        if (n >= sizeof dirpath) n = sizeof dirpath - 1;
        memcpy(dirpath, host, n);
        dirpath[n] = 0;
        if (!n) snprintf(dirpath, sizeof dirpath, "/");
        mask = slash + 1;
    } else {
        snprintf(dirpath, sizeof dirpath, ".");
        mask = host;
    }
    if (!*mask) mask = "*";
#if WC3_DEBUG
    fprintf(stderr, "[find] first \"%s\" -> dir=\"%s\" mask=\"%s\"\n",
            pat, dirpath, mask);
#endif
    DIR *d = opendir(dirpath);
    if (!d) {
        fprintf(stderr, "[find]   opendir failed: %s\n", strerror(errno));
        c->hle_last_error = 2;
        c->eax = GH_INVALID;
        return;
    }
    uint32_t h = gh_new(2);
    GHandle *g = gh_get(h);
    if (!g) { closedir(d); c->eax = GH_INVALID; return; }
    g->dir = d;
    snprintf(g->pattern, sizeof g->pattern, "%s", mask);
    snprintf(g->dirpath, sizeof g->dirpath, "%s", dirpath);
    /* first entry */
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (fnmatch(g->pattern, de->d_name, 0) != 0) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s", dirpath, de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        if (dst && guest_ok(dst, 318)) {
            fill_find_data(dst, de->d_name, &st);
            pin_war3_exe_time(dst, de->d_name);
        }
#if WC3_DEBUG
        fprintf(stderr, "[find]   match \"%s\"\n", de->d_name);
#endif
        c->eax = h;
        return;
    }
    closedir(d);
    memset(g, 0, sizeof *g);
#if WC3_DEBUG
    fprintf(stderr, "[find]   no match\n");
#endif
    c->hle_last_error = 2;
    c->eax = GH_INVALID;
}

static void h_find_next_file(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    uint32_t dst = arg32(c, 1);
    if (!g || !g->dir) { c->eax = 0; return; }
    struct dirent *de;
    while ((de = readdir(g->dir)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (fnmatch(g->pattern, de->d_name, 0) != 0) continue;
        char full[1024];
        snprintf(full, sizeof full, "%s/%s",
                 g->dirpath[0] ? g->dirpath : ".", de->d_name);
        struct stat st;
        if (stat(full, &st) != 0) {
#if WC3_DEBUG
            fprintf(stderr, "[find] next pattern=\"%s\" skip \"%s\" "
                            "(stat failed)\n", g->pattern, de->d_name);
#endif
            continue;
        }
#if WC3_DEBUG
        fprintf(stderr, "[find] next pattern=\"%s\" match \"%s\"\n",
                g->pattern, de->d_name);
#endif
        if (dst && guest_ok(dst, 318)) {
            fill_find_data(dst, de->d_name, &st);
            pin_war3_exe_time(dst, de->d_name);
        }
        c->eax = 1;
        return;
    }
#if WC3_DEBUG
    fprintf(stderr, "[find] next pattern=\"%s\" done\n", g->pattern);
#endif
    c->eax = 0;
}

static void h_find_close(CPU *c)
{
    GHandle *g = gh_get(arg32(c, 0));
    if (g && g->dir) { closedir(g->dir); memset(g, 0, sizeof *g); }
    c->eax = 1;
}

static void h_get_disk_free_space(CPU *c)
{
    uint32_t a = arg32(c, 1), b = arg32(c, 2), cc = arg32(c, 3), d = arg32(c, 4);
    if (a && guest_ok(a, 4)) wr32g(a, 512);
    if (b && guest_ok(b, 4)) wr32g(b, 0x00010000);
    if (cc && guest_ok(cc, 4)) wr32g(cc, 0x00040000);
    if (d && guest_ok(d, 4)) wr32g(d, 0x00100000);
    c->eax = 1;
}

/* 64-bit variant.  The profile-creation path asks this before it creates the
 * new profile directory; a failure here sends it down an error path that
 * formats an object it has not built yet and crashes.  Report the same volume
 * geometry as GetDiskFreeSpaceA so the two answers agree. */
static void h_get_disk_free_space_ex(CPU *c)
{
    uint32_t avail = arg32(c, 1), total = arg32(c, 2), freeb = arg32(c, 3);
    const uint64_t bytes_per_cluster = 512ull * 0x10000ull;
    const uint64_t free_bytes = bytes_per_cluster * 0x40000ull;
    const uint64_t total_bytes = bytes_per_cluster * 0x100000ull;

    if (avail && guest_ok(avail, 8)) {
        wr32g(avail, (uint32_t)free_bytes);
        wr32g(avail + 4, (uint32_t)(free_bytes >> 32));
    }
    if (total && guest_ok(total, 8)) {
        wr32g(total, (uint32_t)total_bytes);
        wr32g(total + 4, (uint32_t)(total_bytes >> 32));
    }
    if (freeb && guest_ok(freeb, 8)) {
        wr32g(freeb, (uint32_t)free_bytes);
        wr32g(freeb + 4, (uint32_t)(free_bytes >> 32));
    }
    c->eax = 1;
}

static void h_get_logical_drive_strings(CPU *c)
{
    uint32_t n = arg32(c, 0), buf = arg32(c, 1);
    const char *s = "C:\\";
    size_t len = strlen(s) + 2;
    if (buf && n >= len && guest_ok(buf, (uint32_t)len)) {
        memcpy((void *)(uintptr_t)guest_host_ptr(buf), s, strlen(s) + 1);
        ((char *)(uintptr_t)guest_host_ptr(buf))[strlen(s) + 1] = 0;
    }
    c->eax = (uint32_t)len;
}

static void h_get_drive_type(CPU *c) { (void)c; c->eax = 3; }  /* DRIVE_FIXED */

/* The launcher identifies the install medium by volume label.  Reporting
 * success with the retail label is what a hard-disk install looks like; a
 * failure here makes 1.27 show "please insert the Warcraft III CD". */
static void h_get_volume_information(CPU *c)
{
    uint32_t name_buf = arg32(c, 1), name_len = arg32(c, 2);
    uint32_t serial = arg32(c, 3), maxcomp = arg32(c, 4), flags = arg32(c, 5);
    uint32_t fs_buf = arg32(c, 6), fs_len = arg32(c, 7);

    if (name_buf && name_len > 1 && guest_ok(name_buf, name_len)) {
        const char *label = "WARCRAFT3";
        size_t n = strlen(label) + 1;
        if (n > name_len) n = name_len;
        memcpy((void *)(uintptr_t)guest_host_ptr(name_buf), label, n);
        ((char *)(uintptr_t)guest_host_ptr(name_buf))[n - 1] = 0;
    }
    if (fs_buf && fs_len > 1 && guest_ok(fs_buf, fs_len)) {
        const char *fs = "FAT32";
        size_t n = strlen(fs) + 1;
        if (n > fs_len) n = fs_len;
        memcpy((void *)(uintptr_t)guest_host_ptr(fs_buf), fs, n);
        ((char *)(uintptr_t)guest_host_ptr(fs_buf))[n - 1] = 0;
    }
    if (serial && guest_ok(serial, 4)) wr32g(serial, 0x1A2B3C4Du);
    if (maxcomp && guest_ok(maxcomp, 4)) wr32g(maxcomp, 255);
    if (flags && guest_ok(flags, 4)) wr32g(flags, 0);
    c->eax = 1;
}

/* ---- memory ---- */
static void h_global_alloc(CPU *c)
{
    uint32_t flags = arg32(c, 0), size = arg32(c, 1);
    if (flags & 0x0040u) {                 /* GMEM_ZEROINIT */
        c->eax = hle_alloc0(size ? size : 1);
    } else {
        c->eax = hle_guest_alloc(size ? size : 1);
    }
}
static void h_global_free(CPU *c) { hle_guest_free(arg32(c, 0)); c->eax = 0; }
static void h_global_lock(CPU *c) { c->eax = arg32(c, 0); }
static void h_global_unlock(CPU *c) { (void)c; c->eax = 1; }
static void h_global_size(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (!p) { c->eax = 0; return; }
    uint32_t hdr = p - 8;
    if (!guest_ok(hdr, 8)) { c->eax = 0; return; }
    c->eax = rd32g(hdr);
}

/* A 16 MB-or-larger reserve is rare enough to log without a switch, and the
 * caller is the only way to tell a genuine game buffer from a stale live entry.
 * The guest stack still holds the return addresses of Storm's allocator and of
 * its caller at HLE entry, so print the code-looking words in the first 32
 * slots with a module label. */
#if WC3_DEBUG
static const char *va_module_name(uint32_t v)
{
    if (v >= 0x00400000u && v < 0x01000000u) return "war3";
    if (v >= GUEST_IMAGE_STORM && v < GUEST_IMAGE_MSS) return "storm";
    if (v >= GUEST_IMAGE_MSS && v < GUEST_IMAGE_MSSFAST) return "mss32";
    if (v >= GUEST_IMAGE_MSSFAST && v < GUEST_IMAGE_MSSFAST + 0x00100000u) return "mssfast";
    if (v >= GUEST_IMAGE_MP3DEC && v < GUEST_IMAGE_MP3DEC + 0x00040000u) return "mp3dec";
    if (v >= GUEST_IMAGE_VER && v < GUEST_IMAGE_VER + 0x00010000u) return "ver-IX86-3";
    if (v >= GUEST_IMAGE_GAME && v < GUEST_IMAGE_GAME + 0x01000000u) return "game";
    return NULL;
}

static void va_log_callers(CPU *c)
{
    uint32_t sp = c->esp;
    if (!guest_ok(sp, 32 * 4)) return;
    for (unsigned i = 0; i < 32; i++) {
        uint32_t v = rd32g(sp + i * 4);
        const char *m = va_module_name(v);
        if (m) fprintf(stderr, "[va]   stack[%u] %08X %s\n", i, v, m);
    }

    /* The raw stack scan above only finds return addresses that happened to
     * be spilled.  The EBP chain is the real call stack; the lifted Storm
     * allocator keeps frame pointers, so this names the game function that
     * asked for the huge block instead of stopping inside SMemAlloc. */
    uint32_t ebp = c->ebp;
    for (unsigned frame = 0; ebp && frame < 32 && guest_ok(ebp, 8); frame++) {
        uint32_t next = rd32g(ebp);
        uint32_t ret  = rd32g(ebp + 4);
        const char *m = va_module_name(ret);
        if (m || (ret >= 0x00400000u && ret < 0x10000000u))
            fprintf(stderr, "[va]   frame[%u] %08X %s\n",
                    frame, ret, m ? m : "?");
        if (next <= ebp || (uint64_t)next - ebp > 0x00100000u) break;
        ebp = next;
    }
}
#endif

/* ver-IX86-3 compiles the CheckRevision equation into a guest page and jumps
 * to it.  Only allocations with an execute protection can contain such code;
 * register those with the interpreter so the dispatcher can route them without
 * treating every unknown VA as executable memory. */
static void dyn_register_exec(uint32_t base, uint32_t size, uint32_t prot)
{
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* Log every request that can matter for dynamic code.  A request without
     * an execute bit is still interesting: Warden's loader allocates the
     * module PAGE_READWRITE and only some of its copies are protected later.
     * If a second copy is executed while still RW, this line says so. */
    if (base && size &&
        ((prot & 0x00F0u) ||
         (base >= GUEST_VA2_BASE &&
          (uint64_t)base < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE))) {
        fprintf(stderr, "[dyn] register-request base=%08X size=%08X prot=%08X exec=%d\n",
                base, size, prot, (prot & 0x00F0u) != 0);
    }
#endif
    if (base && size && (prot & 0x00F0u))
        wc3_dyn_x86_register(base, size);
}

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* guest_ok() also accepts the reserved-but-not-committed part of a VA arena,
 * because the host window maps the whole 32-bit range.  Reading such a page
 * faults inside the trace and hides the crash it was meant to explain.  Only
 * read pages that a VirtualAlloc block actually covers. */
static int va_trace_readable(uint32_t addr, unsigned n)
{
    return va_live_covers(addr, n) || va_fixed_mapped(addr, n);
}

static void va_trace_bytes(const char *tag, uint32_t addr, unsigned n)
{
    if (!va_trace_readable(addr, n)) {
        fprintf(stderr, "[va-trace] %s %08X not committed\n", tag, addr);
        return;
    }
    fprintf(stderr, "[va-trace] %s %08X:", tag, addr);
    for (unsigned i = 0; i < n; i++)
        fprintf(stderr, " %02X", rd8g(addr + i));
    fputc('\n', stderr);
}

/* The packed module is the only artifact that explains an unpacked export
 * entry pointing outside the image.  Keep one copy next to the private log so
 * it can be unpacked and inspected without another live session. */
static void warden_dump_source(uint32_t src, uint32_t size)
{
    if (!src || !size || !va_trace_readable(src, 1)) return;
    uint32_t avail = 0;
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint32_t a = g_va_live[i].addr, s = g_va_live[i].size;
        if (!a || !s || src < a || (uint64_t)src >= (uint64_t)a + s) continue;
        avail = (uint32_t)((uint64_t)a + s - src);
        break;
    }
    if (!avail) avail = size;
    if (size > avail) size = avail;
    FILE *f = fopen("/data/user/0/wc3.recomp.debug/files/warden_src.bin", "wb");
    if (!f) f = fopen("/storage/emulated/0/Download/wc3_warden_src.bin", "wb");
    if (!f) {
        fprintf(stderr, "[va-trace] warden source dump: open failed\n");
        return;
    }
    uint8_t buf[0x1000];
    uint32_t written = 0;
    while (written < size) {
        uint32_t n = size - written;
        if (n > sizeof(buf)) n = sizeof(buf);
        if (!va_trace_readable(src + written, n)) break;
        for (uint32_t i = 0; i < n; i++) buf[i] = rd8g(src + written + i);
        if (fwrite(buf, 1, n, f) != n) break;
        written += n;
    }
    fclose(f);
    fprintf(stderr, "[va-trace] warden source dump %u bytes\n", written);
}

static void va_trace_slot(uint32_t obj, uint32_t off, const char *name)
{
    if (!va_trace_readable(obj + off, 4))
        return;
    uint32_t p = rd32g(obj + off);
    fprintf(stderr,
            "[va-trace] obj+%02X %-8s = %08X mapped=%d live=%d dyn=%d\n",
            off, name, p, p ? guest_ok(p, 1) : 0,
            p ? va_live_covers(p, 1) : 0,
            p ? wc3_dyn_x86_contains(p) : 0);
    if (!p || !va_trace_readable(p, 0x20)) return;
    /* The Warden slot object is a small base/count/value table.  Printing its
     * header separates a real map from a pointer that landed in code. */
    fprintf(stderr,
            "[va-trace]   hdr arr=%08X cnt=%08X first=%08X p+0x1C=%08X\n",
            rd32g(p + 0x10), rd32g(p + 0x14), rd32g(p + 0x18),
            rd32g(p + 0x1C));
    va_trace_bytes("slot", p, 0x20);
}

void wc3_va_trace_target(uint32_t target, uint32_t obj)
{
    int mapped = target ? guest_ok(target, 1) : 0;
    int in_va2 = target >= GUEST_VA2_BASE &&
                 (uint64_t)target < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE;
    fprintf(stderr,
            "[va-trace] target=%08X mapped=%d va2=%d dyn=%d live=%d arena=%d\n",
            target, mapped, in_va2,
            target ? wc3_dyn_x86_contains(target) : 0,
            target ? va_live_covers(target, 1) : 0,
            target ? va_arena_range(target, 1) : 0);

    int inside = 0;
    fprintf(stderr, "[va-trace] live=%u next2=%08X\n", g_va_live_n, g_va2_next);
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint32_t a = g_va_live[i].addr, s = g_va_live[i].size;
        if (!a || !s) continue;
        uint64_t e = (uint64_t)a + s;
        int hit = target >= a && (uint64_t)target < e;
        /* Near is one 1 MB step on either side; enough to show the allocation
         * that owns the page before/after the bogus target. */
        int near = !hit &&
                   a <= (uint64_t)target + 0x00100000u &&
                   e + 0x00100000u >= target;
        if (hit || near) {
            fprintf(stderr, "[va-trace]   live[%u] %08X+%X%s\n",
                    i, a, s, hit ? " <== TARGET" : "");
            if (hit) inside = 1;
        }
    }
    if (!inside)
        fprintf(stderr, "[va-trace]   no live block covers target\n");

    if (mapped) {
        uint32_t page = target & ~0x00000FFFu;
        va_trace_bytes("target-page", page, 0x40);
        va_trace_bytes("target", target, 0x20);
        if (target >= 0x10)
            va_trace_bytes("target-16", target - 0x10, 0x30);
    }

    if (obj && va_trace_readable(obj, 0x80)) {
        fprintf(stderr, "[va-trace] ecx obj %08X:\n", obj);
        for (unsigned i = 0; i < 0x20; i += 8) {
            fprintf(stderr, "[va-trace]  +%02X:", i * 4);
            for (unsigned j = 0; j < 8; j++)
                fprintf(stderr, " %08X", rd32g(obj + (i + j) * 4));
            fputc('\n', stderr);
        }
        /* L_6F9AE990 selects one of two inline slots with [obj+0x20], then
         * L_6F9AEFD0 reads the pointer stored in that slot.  Dump both slots
         * and the selected pointer.  This is the exact value that became the
         * unknown call target. */
        uint32_t sel = va_trace_readable(obj + 0x20, 4) ? rd32g(obj + 0x20) : 0;
        uint32_t slot = obj + (sel * 3u + 2u) * 4u;
        uint32_t selp = va_trace_readable(slot, 4) ? rd32g(slot) : 0;
        fprintf(stderr,
                "[va-trace] selector=%08X slot=%08X ptr=%08X mapped=%d "
                "live=%d dyn=%d\n",
                sel, slot, selp, selp ? guest_ok(selp, 1) : 0,
                selp ? va_live_covers(selp, 1) : 0,
                selp ? wc3_dyn_x86_contains(selp) : 0);
        va_trace_slot(obj, 0x08, "slot0");
        va_trace_slot(obj, 0x14, "slot1");
    }
    fflush(stderr);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
/* The Warden loader copies a PE image into a PAGE_READWRITE VirtualAlloc and
 * then calls VirtualProtect on each section.  The entry point is only known
 * after that copy, so this is the first point where the module can be dumped
 * for offline disassembly.  One dump per process; the image is small. */
static uint32_t g_warden_base, g_warden_size;
static int g_warden_dumped;

static void warden_dump_exec(uint32_t base, uint32_t size)
{
    if (g_warden_dumped || !g_warden_base || !g_warden_size) return;
    if (base < g_warden_base ||
        (uint64_t)base >= (uint64_t)g_warden_base + g_warden_size)
        return;
    g_warden_dumped = 1;
    fprintf(stderr, "[warden] image base=%08X size=%08X text=%08X+%08X\n",
            g_warden_base, g_warden_size, base, size);
    for (uint32_t off = 0; off < g_warden_size; off += 16) {
        fprintf(stderr, "[warden] %08X:", g_warden_base + off);
        for (unsigned i = 0; i < 16 && off + i < g_warden_size; i++)
            fprintf(stderr, " %02X", rd8(g_warden_base + off + i));
        fputc('\n', stderr);
    }
    fflush(stderr);
}
#endif

static void h_virtual_alloc_impl(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1), type = arg32(c, 2), prot = arg32(c, 3);
#if WC3_DEBUG
    if (size >= 0x01000000u) {
        fprintf(stderr, "[va] BIG alloc ra=%08X addr=%08X size=%u type=%08X\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, type);
        va_log_callers(c);
    }
#endif
    /* Win32 rejects a request whose range wraps, and a commit without a
     * reservation.  Returning an address for either is how run 12 walked off
     * the top of the address space: Storm committed 32 MB at 0xFFAD7000 inside
     * a 256 MB reserve that itself ended at 0x10BAD7000, and the heap's bump
     * pointer then wrapped to 0xFFFFFF80. */
    if (!size || (uint64_t)addr + size > 0x100000000ull) {
        fprintf(stderr, "[va] VirtualAlloc bad range addr=%08X size=%u type=%08X ra=%08X\n",
                addr, size, type, guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
        c->hle_last_error = 87;                 /* ERROR_INVALID_PARAMETER */
        c->eax = 0;
        return;
    }
    int want_reserve = (type & 0x2000u) != 0;  /* MEM_RESERVE */
    int want_commit  = (type & 0x1000u) != 0;  /* MEM_COMMIT */

    if (addr) {
        if (want_commit && !want_reserve) {
            /* Commit-only: the pages must already be reserved. */
            if (va_live_covers(addr, size) || va_fixed_mapped(addr, size)) {
                c->eax = addr;
                dyn_register_exec(addr, size, prot);
            } else {
#if WC3_DEBUG
                static int rejected;
                if (rejected++ < 32)
                    fprintf(stderr, "[va] commit reject %08X+%X type=%08X ra=%08X\n",
                            addr, size, type,
                            guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#endif
                c->hle_last_error = 487;        /* ERROR_INVALID_ADDRESS */
                c->eax = 0;
            }
            return;
        }
        /* A specific-address reserve: the range is already inside one of the
         * arenas, so hand it back mapped and remember the size - Win32 will
         * release it with dwSize 0.
         *
         * A failed map is normally EEXIST, i.e. the range is already mapped.
         * If it is also already *ours*, adding a second live entry is the bug
         * described at va_live_overlaps(): one release then unmaps a range
         * that another entry still owns.  Keep the existing entry instead. */
        if (guest_ok(addr, size)) {
            uint32_t rounded = va_round(size);
            if (va_live_overlaps(addr, rounded)) {
#if WC3_DEBUG
                if (g_va_trace)
                    fprintf(stderr, "[va] reserve %08X+%X already live, keeping it\n",
                            addr, rounded);
#endif
                c->eax = addr;
                if (want_commit) dyn_register_exec(addr, rounded, prot);
                return;
            }
            if (!guest_map(addr, rounded)) {
                /* The range belongs to someone else (the D3D9 bridge owns its
                 * staging arena).  Win32 reports failure and the guest is
                 * expected to retry elsewhere; recording it as live would hide
                 * the range from every later allocation. */
                fprintf(stderr, "[va] reserve %08X+%X FAILED\n", addr, rounded);
                c->eax = 0;
                return;
            }
            if (!va_live_add(addr, rounded)) {
                /* Same rule as the bump and free-list paths: a mapping the
                 * table cannot track must not reach the guest, because the
                 * next MEM_COMMIT in it would be rejected.  Give it back and
                 * report the allocation failure at the call that caused it. */
                guest_unmap(addr, rounded);
                c->eax = 0;
                return;
            }
#if WC3_DEBUG
            if (g_va_trace)
                fprintf(stderr, "[va] reserve %08X+%X\n", addr, rounded);
#endif
            c->eax = addr;
            if (want_commit) dyn_register_exec(addr, rounded, prot);
            return;
        }
    } else if (want_commit && !want_reserve) {
        /* Windows accepts VirtualAlloc(NULL, n, MEM_COMMIT, ...) and treats it
         * as a fresh reservation (measured on the Windows host: it returns a
         * usable address).  Storm's war3.mpq buffer allocator uses exactly
         * this form, so falling through to va_alloc is the faithful path. */
#if WC3_DEBUG
        if (g_va_trace)
            fprintf(stderr, "[va] commit %u without an address, reserving\n", size);
#endif
    }
    c->eax = va_alloc(size);
    if (c->eax && (want_commit || !want_reserve))
        dyn_register_exec(c->eax, size, prot);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    /* L_6F9AF000 allocates the Warden module image and stores the result in
     * the connection slot.  This is the exact allocation behind the login
     * crash: log the caller, the size and the returned base. */
    if (guest_ok(c->esp, 4) && rd32g(c->esp) == 0x6F9AF05Eu) {
        fprintf(stderr, "[warden] VirtualAlloc size=%08X type=%08X -> %08X\n",
                size, type, c->eax);
        if (c->eax) {
            g_warden_base = c->eax;
            g_warden_size = size;
        }
    }
#endif
    /* Storm's SMemAlloc turns a NULL here into SErrSetLastError(8), so every
     * failure has to be visible: the guest just returns 0 from the open. */
    if (!c->eax) {
        fprintf(stderr, "[va] VirtualAlloc(%08X, %u, %08X) FAILED "
                        "(arena1 %08X/%08X, arena2 %08X, arena3 %08X, "
                        "arena4 %08X, arena5 %08X, arena6 %08X, "
                        "arena7 %08X, live %u, free %u)\n",
                addr, size, type, g_va_next, GUEST_VA_BASE + GUEST_VA_SIZE,
                g_va2_next, g_va3_next, g_va4_next, g_va5_next,
                g_va6_next, g_va7_next, g_va_live_n, g_va_free_n);
        /* The sizes that matter are the few large blocks: a 480 MB live
         * reservation explains a failed 256 MB reserve much better than the
         * number of 64 KB Storm slots does. */
        for (unsigned i = 0; i < g_va_live_n; i++)
            if (g_va_live[i].addr && g_va_live[i].size >= 0x00100000u)
                fprintf(stderr, "[va]   live %08X+%X\n",
                        g_va_live[i].addr, g_va_live[i].size);
        for (unsigned i = 0; i < g_va_free_n; i++)
            if (g_va_free[i].size >= 0x00100000u)
                fprintf(stderr, "[va]   free %08X+%X\n",
                        g_va_free[i].addr, g_va_free[i].size);
    }
}

static void h_virtual_alloc(CPU *c)
{
    pthread_mutex_lock(&g_va_lock);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    uint32_t ra = guest_ok(c->esp, 4) ? rd32g(c->esp) : 0;
    uint32_t req_addr = arg32(c, 0), req_size = arg32(c, 1);
    uint32_t req_type = arg32(c, 2), req_prot = arg32(c, 3);
#endif
    h_virtual_alloc_impl(c);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    uint32_t got = c->eax;
    int in_va2 = got >= GUEST_VA2_BASE &&
                 (uint64_t)got < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE;
    if (req_addr || (req_prot & 0x00F0u) || in_va2 || ra == 0x6F9AF05Eu) {
        fprintf(stderr,
                "[va-trace] VirtualAlloc ra=%08X addr=%08X size=%08X "
                "type=%08X prot=%08X -> %08X mapped=%d live=%d arena=%d dyn=%d\n",
                ra, req_addr, req_size, req_type, req_prot, got,
                got ? guest_ok(got, 1) : 0,
                got ? va_live_covers(got, 1) : 0,
                got ? va_arena_range(got, 1) : 0,
                got ? wc3_dyn_x86_contains(got) : 0);
    }
    if (ra == 0x6F9AF05Eu) {
        /* L_6F9AF000's destination is the inline slot at EDX/EDI; the source
         * module blob is still in ESI.  Print both: the export map inside the
         * copy is what produced the unknown target, so the raw source header
         * and the export entry have to be compared with it. */
        uint32_t src = c->esi, dst = c->edi;
        fprintf(stderr,
                "[va-trace] warden src=%08X slot=%08X src[0]=%08X "
                "slot_base=%08X slot_size=%08X\n",
                src, dst,
                src && va_trace_readable(src, 4) ? rd32g(src) : 0,
                dst && va_trace_readable(dst, 4) ? rd32g(dst) : 0,
                dst && va_trace_readable(dst + 4, 4) ? rd32g(dst + 4) : 0);
        if (src) warden_dump_source(src, 0x20000);
        if (src && va_trace_readable(src, 0x50)) {
            va_trace_bytes("warden-src", src, 0x50);
            uint32_t sections = rd32g(src + 0x24);
            if (sections > 8) sections = 8;
            for (uint32_t i = 0; i < sections; i++) {
                uint32_t e = src + 0x28 + i * 12;
                if (!va_trace_readable(e, 12)) break;
                fprintf(stderr,
                        "[va-trace] warden section[%u] %08X %08X %08X\n",
                        i, rd32g(e), rd32g(e + 4), rd32g(e + 8));
            }
            va_trace_bytes("warden-stream", src + 0x4C, 0x20);
        }
        if (got && va_trace_readable(got, 0x28))
            va_trace_bytes("warden-dst", got, 0x28);
        if (got && va_trace_readable(got + 0x3078, 0x10))
            va_trace_bytes("warden-dst+3078", got + 0x3078, 0x10);
    }
#endif
    pthread_mutex_unlock(&g_va_lock);
}

static void h_virtual_free(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1), type = arg32(c, 2);
    pthread_mutex_lock(&g_va_lock);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if (addr >= GUEST_VA2_BASE &&
        (uint64_t)addr < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE)
        fprintf(stderr,
                "[va-trace] VirtualFree ra=%08X addr=%08X size=%08X type=%08X\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, type);
#endif
    /* A released/decommitted range must stop being a dispatch fallback even if
     * the guest later reuses the same base for ordinary data. */
    wc3_dyn_x86_unregister(addr);
#if WC3_DEBUG
    if (g_va_trace || size >= 0x01000000u)
        fprintf(stderr, "[va] release req %08X+%X type=%08X ra=%08X\n",
                addr, size, type, guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#endif
    if (type & 0x8000u) {                  /* MEM_RELEASE */
        uint32_t n = va_live_take(addr);
        if (!n) n = va_round(size);
        if (n && (uint64_t)addr + n > 0x100000000ull) n = 0;
        if (addr && n) {
            guest_unmap(addr, n);
            va_release(addr, n);
        }
    }
    c->eax = 1;
    pthread_mutex_unlock(&g_va_lock);
}

/* The HLE keeps every guest page mapped for the life of the allocation; a
 * protection change never changes host permissions.  The one guest-visible
 * effect that matters for execution is the transition of a live dynamic
 * allocation to an executable protection.  Warden's loader allocates the
 * module PAGE_READWRITE, copies the image, then calls VirtualProtect per
 * section.  Without registering .text here the dispatcher has neither a
 * lifted body nor a dynamic range for the module entry, and the first call
 * into Warden is a fatal unknown target (the SIGABRT observed at
 * L_6F9AE990's `call eax` with eax=40042532). */
static void h_virtual_protect(CPU *c)
{
    uint32_t addr = arg32(c, 0), size = arg32(c, 1);
    uint32_t prot = arg32(c, 2), oldp = arg32(c, 3);
    pthread_mutex_lock(&g_va_lock);

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if ((addr >= GUEST_VA2_BASE &&
         (uint64_t)addr < (uint64_t)GUEST_VA2_BASE + GUEST_VA2_SIZE) ||
        (prot & 0x00F0u)) {
        fprintf(stderr,
                "[va-trace] VirtualProtect ra=%08X addr=%08X size=%08X "
                "prot=%08X oldp=%08X live=%d arena=%d mapped=%d\n",
                guest_ok(c->esp, 4) ? rd32g(c->esp) : 0, addr, size, prot,
                oldp,
                addr ? va_live_covers(addr, size) : 0,
                addr ? va_arena_range(addr, size) : 0,
                addr ? guest_ok(addr, size) : 0);
    }
#endif

    if (addr && size && (prot & 0x00F0u) && va_live_covers(addr, size)) {
        wc3_dyn_x86_register(addr, size);
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        fprintf(stderr, "[warden] VirtualProtect %08X+%08X prot=%08X\n",
                addr, size, prot);
        warden_dump_exec(addr, size);
#endif
    }

    /* Protection is not tracked per page: VirtualQuery already reports
     * PAGE_READWRITE for every live guest page.  Return that same value as the
     * previous protection, so a caller that restores it observes the model it
     * already got from VirtualQuery. */
    if (oldp && guest_ok(oldp, 4))
        wr32g(oldp, 0x04u);
    c->eax = 1;
    pthread_mutex_unlock(&g_va_lock);
}

/* MEMORY_BASIC_INFORMATION (32-bit) is 28 bytes: BaseAddress, AllocationBase,
 * AllocationProtect, RegionSize, State, Protect, Type.  The crash reporter and
 * the CRT use this to decide whether an address is readable; returning 0 made
 * them treat live guest memory as unmapped and then walk a bogus frame. */
static void h_virtual_query(CPU *c)
{
    uint32_t addr = arg32(c, 0), out = arg32(c, 1), len = arg32(c, 2);
    if (!addr || !out || len < 28 || !guest_ok(out, 28)) { c->eax = 0; return; }

    uint32_t base = addr & ~(VA_PAGE - 1u);
    uint32_t region = VA_PAGE;
    pthread_mutex_lock(&g_va_lock);
    for (unsigned i = 0; i < g_va_live_n; i++) {
        uint64_t lo = g_va_live[i].addr;
        uint64_t hi = lo + g_va_live[i].size;
        if (!lo || !g_va_live[i].size || addr < lo || addr >= hi) continue;
        base = g_va_live[i].addr;
        region = g_va_live[i].size;
        break;
    }
    pthread_mutex_unlock(&g_va_lock);
    if (!guest_ok(addr, 1) && region == VA_PAGE) { c->eax = 0; return; }

    memset((void *)(uintptr_t)guest_host_ptr(out), 0, 28);
    wr32g(out + 0, base);              /* BaseAddress */
    wr32g(out + 4, base);              /* AllocationBase */
    wr32g(out + 8, 0x04);              /* PAGE_READWRITE */
    wr32g(out + 12, region);           /* RegionSize */
    wr32g(out + 16, 0x1000);           /* MEM_COMMIT */
    wr32g(out + 20, 0x04);             /* PAGE_READWRITE */
    wr32g(out + 24, 0x20000);          /* MEM_PRIVATE */
    c->eax = 28;
}

/* IsBadReadPtr / IsBadWritePtr.  Deprecated on Windows and every real caller
 * uses SEH instead, but Storm's crash reporter still probes the stack with
 * them before it dumps it.  Returning 0 ("readable") made it walk a bogus
 * frame and then *call through a stack address*, which is the SIGABRT that
 * hid the real error report.  The question they actually ask is "is this
 * inside the guest's mapped space", and the arena table answers that. */
static void h_is_bad_ptr(CPU *c)
{
    uint32_t p = arg32(c, 0), n = arg32(c, 1);
    if (!p) { c->eax = 1; return; }
    if (!n) { c->eax = 0; return; }
    c->eax = guest_clamp(p, n) == n ? 0u : 1u;
}

/* OutputDebugStringA: the guest's only unfiltered channel for "what I think
 * went wrong".  Bounded, because a debug build in a loop can emit thousands. */
static void h_output_debug_string(CPU *c)
{
#if WC3_DEBUG
    static unsigned n;
    if (n++ < 40) fprintf(stderr, "[dbg] %s\n", gstr(arg32(c, 0)));
#endif
    c->eax = 0;
}

static void h_heap_create(CPU *c) { (void)c; c->eax = 0x00090000u + (g_fake_next += 4); }
static void h_heap_destroy(CPU *c) { (void)c; c->eax = 1; }
static void h_heap_alloc(CPU *c)
{
    uint32_t flags = arg32(c, 1), size = arg32(c, 2);
    c->eax = (flags & 8u) ? hle_alloc0(size ? size : 1)
                          : hle_guest_alloc(size ? size : 1);
}
static void h_heap_free(CPU *c) { hle_guest_free(arg32(c, 2)); c->eax = 1; }
static void h_heap_realloc(CPU *c)
{
    uint32_t p = arg32(c, 2), size = arg32(c, 3);
    if (!p) { c->eax = hle_guest_alloc(size ? size : 1); return; }
    uint32_t old = rd32g(p - 8);
    uint32_t q = hle_guest_alloc(size ? size : 1);
    if (!q) { c->eax = 0; return; }
    memcpy((void *)(uintptr_t)guest_host_ptr(q), (void *)(uintptr_t)guest_host_ptr(p), old < size ? old : size);
    hle_guest_free(p);
    c->eax = q;
}
static void h_heap_size(CPU *c)
{
    uint32_t p = arg32(c, 2);
    c->eax = p ? rd32g(p - 8) : 0;
}
static void h_get_process_heap(CPU *c) { c->eax = 0x00090000u; }
static void h_get_process_heaps(CPU *c)
{
    uint32_t n = arg32(c, 0), arr = arg32(c, 1);
    if (arr && n >= 4 && guest_ok(arr, 4)) wr32g(arr, 0x00090000u);
    c->eax = 1;
}

/* ---- wait clocks ---------------------------------------------------- */
/*
 * Every HLE wait object used to be created with the default condvar clock,
 * CLOCK_REALTIME.  Android steps the wall clock on its own (network time), and
 * a step makes a bounded wait end early or run past its deadline; Win32 waits
 * are relative timers, so the guest can observe either.  Create the condvars
 * on CLOCK_MONOTONIC where the C library supports it, remember which clock
 * each object got, and build every deadline from that same clock.  The flag
 * keeps a host without pthread_condattr_setclock() on the old path instead of
 * arming a deadline in the wrong clock.
 *
 * This also retires the 10 ms re-arm in the event wait.  Those slices existed
 * only to bound the damage of a wall-clock step; with a monotonic deadline the
 * wait is armed once and woken by the broadcast that SetEvent already does.
 */
static int hle_wait_cond_init(pthread_cond_t *cv)
{
    pthread_condattr_t attr;
    int mono = 0;

    if (pthread_condattr_init(&attr) != 0) {
        if (pthread_cond_init(cv, NULL) != 0) return -1;
        return 0;
    }
#if defined(__ANDROID__) || defined(__linux__)
    if (pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0) mono = 1;
#endif
    if (pthread_cond_init(cv, &attr) != 0) {
        pthread_condattr_destroy(&attr);
        if (pthread_cond_init(cv, NULL) != 0) return -1;
        return 0;
    }
    pthread_condattr_destroy(&attr);
    return mono;
}

/* Absolute deadline for a relative millisecond timeout, in the clock the
 * condvar was created with. */
static void hle_wait_deadline(int mono, uint32_t ms, struct timespec *ts)
{
    clock_gettime(mono ? CLOCK_MONOTONIC : CLOCK_REALTIME, ts);
    ts->tv_sec  += (time_t)(ms / 1000u);
    ts->tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

/* ---- sync ----------------------------------------------------------- */
/*
 * The guest really runs worker threads (CreateThread -> pthread_create), so
 * events must carry state.  They used to be stateless dummies and
 * WaitForSingleObject returned WAIT_OBJECT_0 at once.  That broke every MPQ
 * file read in the guest:
 *
 *   SFileReadFile (0x150230E0)
 *     -> 0x1501F200   CreateEventA(NULL, TRUE, FALSE)   completion event
 *                     SetEvent(0x84054)                 wake the read-ahead thread
 *                     WaitForSingleObject(done, INFINITE)   <-- returned instantly
 *     -> 0x1503F040   memcpy(buf, sector, 0)            nothing had been read
 *     -> SErrSetLastError(38 = ERROR_HANDLE_EOF)        so the read "hit EOF"
 *     -> LoadFile returns 0
 *
 * With no bytes read, font\font.gid came back empty, L_6F330AB0 produced a
 * zero-entry font list, L_6F046CF0's loop found count == 0, and
 * L_6F046800 showed "Warcraft III was unable to initialize." - and
 * ui\startupstrings.txt failed the same way, which is why the dialog text was
 * empty too.  One stub, two symptoms.
 */
#define EV_MAX 8192
typedef struct {
    int used;
    int manual;
    int signalled;
    int closing;    /* CloseHandle seen: wake every waiter, never reuse early */
    int refs;       /* live HLE accesses; destroy only when closing && refs == 0 */
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t  cv;
} GEvent;

static GEvent g_events[EV_MAX];

/* One lock per object slot, hashed into SYNC_SHARDS buckets.  A single global
 * lock serialises every event and mutex HLE access in the process, and the
 * guest runs up to GUEST_THREAD_MAX threads that touch disjoint objects.  The
 * lifetime protocol is unchanged -- create, ref, unref and destroy all run
 * under the bucket lock that owns the slot -- so a slot can never be
 * reinitialised while another thread holds a reference.  That is also why the
 * refcount stays plain: a lock-free take can read used==1, lose the CPU, and
 * then increment a slot ev_new has already reused (ABA), so removing the lock
 * would have to tag handles with a generation, not just use atomics. */
#define SYNC_SHARDS 16u
_Static_assert((SYNC_SHARDS & (SYNC_SHARDS - 1u)) == 0u,
               "shard index masks with SYNC_SHARDS - 1");
static pthread_mutex_t g_ev_locks[SYNC_SHARDS];
static pthread_mutex_t g_mutex_locks[SYNC_SHARDS];
static pthread_once_t g_sync_shards_once = PTHREAD_ONCE_INIT;

static void sync_shards_init(void)
{
    for (uint32_t i = 0; i < SYNC_SHARDS; i++) {
        pthread_mutex_init(&g_ev_locks[i], NULL);
        pthread_mutex_init(&g_mutex_locks[i], NULL);
    }
}

static pthread_mutex_t *sync_shard(pthread_mutex_t *locks, uint32_t i)
{
    return &locks[i & (SYNC_SHARDS - 1u)];
}

/* Only the create paths need this.  Every other entry point first observes a
 * published slot (used == 1), and publishing happens after this call, so the
 * bucket lock it is about to take is already initialised. */
static void sync_shards_ready(void)
{
    pthread_once(&g_sync_shards_once, sync_shards_init);
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* M5: contention on the sync-object bucket locks.  P3 replaced the two global
 * locks with 16 buckets per table, so this counter now measures the residual
 * contention and confirms (or refutes) the sharding choice; it no longer gates
 * P3.  The block is absent from release and from the default debug tag set.
 * Build with WC3_DEBUG_TAGS=HLE_SYNC and set WC3_SYNC_M5=1 to print a window
 * every 8192 acquisitions. */
static unsigned long long g_m5_ev_locks;
static unsigned long long g_m5_ev_contended;
static unsigned long long g_m5_mutex_locks;
static unsigned long long g_m5_mutex_contended;
static int g_m5_ready;
static int g_m5_on;

static void m5_state(void)
{
    if (__atomic_load_n(&g_m5_ready, __ATOMIC_ACQUIRE)) return;
    __atomic_store_n(&g_m5_on, getenv("WC3_SYNC_M5") != NULL,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_m5_ready, 1, __ATOMIC_RELEASE);
}

static void m5_dump(void)
{
    unsigned long long ev =
        __atomic_load_n(&g_m5_ev_locks, __ATOMIC_RELAXED);
    unsigned long long evc =
        __atomic_load_n(&g_m5_ev_contended, __ATOMIC_RELAXED);
    unsigned long long mx =
        __atomic_load_n(&g_m5_mutex_locks, __ATOMIC_RELAXED);
    unsigned long long mxc =
        __atomic_load_n(&g_m5_mutex_contended, __ATOMIC_RELAXED);
    double ev_pct = ev ? 100.0 * (double)evc / (double)ev : 0.0;
    double mx_pct = mx ? 100.0 * (double)mxc / (double)mx : 0.0;

    fprintf(stderr, "[hle-sync] m5 ev_lock=%llu ev_contended=%llu (%.2f%%) "
                    "mutex_lock=%llu mutex_contended=%llu (%.2f%%)\n",
            ev, evc, ev_pct, mx, mxc, mx_pct);
}

static void m5_lock(pthread_mutex_t *m, unsigned long long *locks,
                    unsigned long long *contended)
{
    int was_contended = 0;

    m5_state();
    if (!__atomic_load_n(&g_m5_on, __ATOMIC_RELAXED)) {
        pthread_mutex_lock(m);
        return;
    }
    if (pthread_mutex_trylock(m) != 0) {
        was_contended = 1;
        pthread_mutex_lock(m);
    }
    if (was_contended) __atomic_fetch_add(contended, 1ull, __ATOMIC_RELAXED);
    unsigned long long n =
        __atomic_add_fetch(locks, 1ull, __ATOMIC_RELAXED);
    if ((n & 8191ull) == 0ull) m5_dump();
}

#define M5_EV_LOCK(lk) \
    m5_lock((lk), &g_m5_ev_locks, &g_m5_ev_contended)
#define M5_MUTEX_LOCK(lk) \
    m5_lock((lk), &g_m5_mutex_locks, &g_m5_mutex_contended)
#else
#define M5_EV_LOCK(lk) pthread_mutex_lock(lk)
#define M5_MUTEX_LOCK(lk) pthread_mutex_lock(lk)
#endif

#if WC3_DEBUG
static int g_wait_no_block;      /* WC3_WAIT_NOBLOCK=1: never block (debug only) */
static unsigned g_wait_many_log;
#endif
static unsigned g_wait_timeouts;
#if WC3_DEBUG
static unsigned g_wait_many_timeouts;
#endif

static uint32_t ev_new(int manual, int initial)
{
    sync_shards_ready();
    for (int i = 0; i < EV_MAX; i++) {
        if (__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE)) continue;
        pthread_mutex_t *lk = sync_shard(g_ev_locks, (uint32_t)i);
        M5_EV_LOCK(lk);
        GEvent *e = &g_events[i];
        if (__atomic_load_n(&e->used, __ATOMIC_ACQUIRE)) {
            pthread_mutex_unlock(lk);
            continue;           /* another creator claimed this slot */
        }
        pthread_mutex_init(&e->m, NULL);
        e->mono = hle_wait_cond_init(&e->cv) > 0;
        e->manual = manual;
        e->signalled = initial ? 1 : 0;
        e->closing = 0;
        e->refs = 0;
        __atomic_store_n(&e->used, 1, __ATOMIC_RELEASE);
        pthread_mutex_unlock(lk);
        return SYNC_MID + (uint32_t)i * 4u;
    }
    fprintf(stderr, "[hle] event table exhausted (max %d)\n", EV_MAX);
    return gh_new_sync();
}

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Only the WC3_SYNC_TRACE probe classifies a handle by its object table. */
static GEvent *ev_get(uint32_t h)
{
    if (h < SYNC_MID || h >= SYNC_END) return NULL;
    uint32_t i = (h - SYNC_MID) / 4u;
    if (i >= EV_MAX ||
        !__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE))
        return NULL;
    return &g_events[i];
}
#endif

/*
 * A guest CloseHandle may race with another guest thread blocked in
 * WaitForSingleObject on the same event.  Destroying the pthread condvar under
 * that waiter corrupts the host stack and lets the guest continue into freed
 * game state.  Take a reference for every HLE access; CloseHandle marks the
 * object closing and broadcasts, and only the last reference destroys it.
 */
static GEvent *ev_ref(uint32_t h)
{
    if (h < SYNC_MID || h >= SYNC_END) return NULL;
    uint32_t i = (h - SYNC_MID) / 4u;
    if (i >= EV_MAX) return NULL;
    /* Unlocked publication check: it names a slot whose bucket lock was
     * initialised before ev_new published it, so the lock below is valid even
     * before the first event exists. */
    if (!__atomic_load_n(&g_events[i].used, __ATOMIC_ACQUIRE)) return NULL;
    pthread_mutex_t *lk = sync_shard(g_ev_locks, i);
    M5_EV_LOCK(lk);
    GEvent *e = &g_events[i];
    if (!__atomic_load_n(&e->used, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(lk);
        return NULL;
    }
    e->refs++;
    pthread_mutex_unlock(lk);
    return e;
}

static void ev_unref(GEvent *e)
{
    pthread_mutex_t *lk = sync_shard(g_ev_locks, (uint32_t)(e - g_events));
    M5_EV_LOCK(lk);
    if (--e->refs == 0 && e->closing) {
        pthread_mutex_destroy(&e->m);
        pthread_cond_destroy(&e->cv);
        e->manual = 0;
        e->signalled = 0;
        e->closing = 0;
        e->mono = 0;
        e->refs = 0;
        __atomic_store_n(&e->used, 0, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(lk);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
static unsigned g_sync_close_log;
#endif

static int ev_close(uint32_t h)
{
    GEvent *e = ev_ref(h);
    if (!e) return 0;
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (g_sync_close_log++ < 64)
        fprintf(stderr, "[hle] CloseHandle event h=%08X refs=%d closing=%d\n",
                h, e->refs, e->closing);
#endif
    pthread_mutex_lock(&e->m);
    e->closing = 1;
    e->signalled = 1;
    pthread_cond_broadcast(&e->cv);
    pthread_mutex_unlock(&e->m);
    ev_unref(e);
    return 1;
}

static int ev_close_if_used(uint32_t h)
{
    return ev_close(h);
}

/* ---- real guest mutexes ------------------------------------------------
 *
 * The guest uses WaitForSingleObject/ReleaseMutex to protect the Miles waveOut
 * buffer queue.  Treating every handle as an always-signalled dummy lets the
 * waveOut callback run concurrently with Miles' audio thread; the queue then
 * develops a cycle and the game's free-list grows without bound.  A Win32
 * mutex is recursive and owned by a thread, so keep exactly that state here.
 */
#define MUTEX_MAX ((MUTEX_END - MUTEX_BASE) / 4u)
typedef struct {
    int used;
    int owner_valid;
    pthread_t owner;
    int count;
    int closing;    /* CloseHandle seen: wake every waiter, never reuse early */
    int refs;       /* live HLE accesses; destroy only when closing && refs == 0 */
    int mono;       /* condvar clock: 1 = CLOCK_MONOTONIC, 0 = CLOCK_REALTIME */
    pthread_mutex_t m;
    pthread_cond_t cv;
} GMutex;

static GMutex g_mutexes[MUTEX_MAX];

#if WC3_DEBUG && WC3_DEBUG_HLE_SYNC
/* Only the WC3_SYNC_TRACE probe classifies a handle by its object table. */
static GMutex *mutex_get(uint32_t h)
{
    if (h < MUTEX_BASE || h >= MUTEX_END) return NULL;
    uint32_t i = (h - MUTEX_BASE) / 4u;
    if (i >= MUTEX_MAX ||
        !__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE))
        return NULL;
    return &g_mutexes[i];
}
#endif

/* Same lifetime rule as ev_ref: a waiter may still be inside the mutex when
 * CloseHandle arrives, so destroy only after the last reference leaves. */
static GMutex *mutex_ref(uint32_t h)
{
    if (h < MUTEX_BASE || h >= MUTEX_END) return NULL;
    uint32_t i = (h - MUTEX_BASE) / 4u;
    if (i >= MUTEX_MAX) return NULL;
    if (!__atomic_load_n(&g_mutexes[i].used, __ATOMIC_ACQUIRE)) return NULL;
    pthread_mutex_t *lk = sync_shard(g_mutex_locks, i);
    M5_MUTEX_LOCK(lk);
    GMutex *mx = &g_mutexes[i];
    if (!__atomic_load_n(&mx->used, __ATOMIC_ACQUIRE)) {
        pthread_mutex_unlock(lk);
        return NULL;
    }
    mx->refs++;
    pthread_mutex_unlock(lk);
    return mx;
}
