/* Shared types, site table and text helpers for w3l_compat.c.
 * Moved verbatim out of the pass to keep its source under R4.  The
 * including translation unit supplies the standard headers, sha256.h and
 * the PASS/PROFILE macros first. */
#ifndef WC3_LIFT_W3L_COMPAT_COMMON_H
#define WC3_LIFT_W3L_COMPAT_COMMON_H

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

typedef struct {
    char **v;
    size_t n;
    size_t cap;
} StrVec;

typedef struct {
    const char *key;
    const char *function;
    const char *va;
    const char *anchor;
    int profiles;
    const char *marker;
    const char *reason;
} Site;

typedef enum {
    ST_ABSENT = 0,
    ST_APPLIED,
    ST_ALREADY
} Status;

typedef struct {
    const Site *site;
    Status status;
} Result;

typedef struct {
    size_t start;
    size_t end;
    char *replacement;
} Edit;

typedef struct {
    const char *function;
    size_t *idx;
    size_t n;
    size_t cap;
    char *before_sha;
    char *after_sha;
    char *reason;
} FuncChange;

typedef struct {
    char **keys;
    char **statuses;
    size_t n;
    size_t cap;
} SiteRecVec;

typedef struct {
    const char *s;
    size_t n;
    size_t p;
    char err[256];
} J;

static const Site SITES[] = {
    {
        "auth_req",
        "L_6F8DDC80",
        "0x6F8DDD94",
        "/* 6F8DDD94:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT auth_req",
        "wl27 auth_req: NOP the jne to the auth failure path",
    },
    {
        "logon_proof_hash_verify",
        "L_6F8DD71D",
        "0x6F8DD732",
        "/* 6F8DD732:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT logon_proof",
        "wl27 logon_proof_hash_verify: invert je to jne",
    },
    {
        "create_account",
        "L_6F9A7DB0",
        "0x6F9A7DFB",
        "/* 6F9A7DFB:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT create_account",
        "wl27 create_account: copy 32 plaintext password bytes",
    },
    {
        "hash_56",
        "L_6F8DD290",
        "0x6F8DD2A4",
        "/* 6F8DD2A4:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT hash_56",
        "wl27 PvPGN logon-proof hash replacement, packet 0x56",
    },
    {
        "hash_54",
        "L_6F8DD62D",
        "0x6F8DD63E",
        "/* 6F8DD63E:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT hash_54",
        "wl27 PvPGN logon-proof hash replacement, packet 0x54",
    },
    {
        "delay_reducer",
        "L_6F970FA0",
        "0x6F970FA0",
        "/* 6F970FA0:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT delay_reducer",
        "wl27 delay_reducer: replace 0xFA with WC3_W3L_LATENCY",
    },
    {
        "local_auth_308",
        "L_6F094308",
        "0x6F09439C",
        "/* 6F09439C:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT local_auth",
        "Android HLE workaround: accept SFileAuthenticateArchive status 1..4 "
        "so an unsigned version archive does not stop the host before "
        "SID_AUTH_CHECK (not a wl27 effect)",
    },
    {
        "local_auth_364",
        "L_6F094364",
        "0x6F09439C",
        "/* 6F09439C:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT local_auth",
        "Android HLE workaround: same local-auth branch in the duplicate "
        "block reachable from four callers (not a wl27 effect)",
    },
    {
        "local_auth_checkrev",
        "L_6F094807",
        "0x6F09482F",
        "/* 6F09482F:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT local_auth_checkrev",
        "Android HLE workaround: accept SFileAuthenticateArchive status 1..4 "
        "in the CheckRevision path before ver-IX86-*.mpq extraction "
        "(not a wl27 effect)",
    },
    {
        "local_auth_extrawork",
        "L_6F09497F",
        "0x6F0949A7",
        "/* 6F0949A7:",
        PROFILE_BOTH,
        "WC3_W3L_COMPAT local_auth_extrawork",
        "Android HLE workaround: accept SFileAuthenticateArchive status 1..4 "
        "in the ExtraWork path before ver-IX86-*.mpq extraction "
        "(not a wl27 effect)",
    },
    {
        "rubattle_0x50",
        "L_6F8D3EB0",
        "0x6F8D3F22",
        "/* 6F8D3F22:",
        PROFILE_RUB,
        "WC3_W3L_COMPAT rubattle_0x50",
        "rubattle SID_AUTH_INFO: append dword 3",
    },
    {
        "rubattle_0x83",
        "L_6F8DC630",
        "0x6F8DC63C",
        "/* 6F8DC63C:",
        PROFILE_RUB,
        "WC3_W3L_COMPAT rubattle_0x83",
        "rubattle packet 0x83 handler",
    },
};

#define NSITES (sizeof(SITES) / sizeof(SITES[0]))
#define NPOS ((size_t)-1)

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "w3l_compat: out of memory\n");
        exit(2);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "w3l_compat: out of memory\n");
        exit(2);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = (char *)xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static char *xstrndup(const char *s, size_t n)
{
    char *p = (char *)xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static void buf_reserve(Buf *b, size_t extra)
{
    if (b->n + extra + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 256;
        while (cap < b->n + extra + 1) cap *= 2;
        b->p = (char *)xrealloc(b->p, cap);
        b->cap = cap;
    }
}

static void buf_ch(Buf *b, char c)
{
    buf_reserve(b, 1);
    b->p[b->n++] = c;
    b->p[b->n] = '\0';
}

static void buf_mem(Buf *b, const char *s, size_t n)
{
    buf_reserve(b, n);
    if (n) memcpy(b->p + b->n, s, n);
    b->n += n;
    b->p[b->n] = '\0';
}

static void buf_str(Buf *b, const char *s)
{
    buf_mem(b, s, strlen(s));
}

static char *buf_take(Buf *b)
{
    if (!b->p) return xstrdup("");
    return b->p;
}

static void vec_push(StrVec *v, char *s)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->v = (char **)xrealloc(v->v, v->cap * sizeof(*v->v));
    }
    v->v[v->n++] = s;
}

static void vec_free(StrVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i]);
    free(v->v);
    v->v = NULL;
    v->n = v->cap = 0;
}

static char *vfmt(const char *fmt, va_list ap)
{
    va_list ap2;
    int n;
    char *p;

    va_copy(ap2, ap);
    n = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (n < 0) n = 0;
    p = (char *)xmalloc((size_t)n + 1);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    return p;
}

static char *fmt(const char *f, ...)
{
    va_list ap;
    char *p;
    va_start(ap, f);
    p = vfmt(f, ap);
    va_end(ap);
    return p;
}

static void set_err(char **err, const char *f, ...)
{
    va_list ap;
    if (*err) free(*err);
    va_start(ap, f);
    *err = vfmt(f, ap);
    va_end(ap);
}

static size_t find_sub(const char *h, size_t hn, const char *needle,
                       size_t nn, size_t from)
{
    size_t i;
    if (from > hn || nn > hn - from) return NPOS;
    if (nn == 0) return from;
    for (i = from; i + nn <= hn; i++) {
        if (h[i] == needle[0] && memcmp(h + i, needle, nn) == 0)
            return i;
    }
    return NPOS;
}

static int contains_range(const char *h, size_t hn, size_t start, size_t end,
                          const char *needle)
{
    size_t nn = strlen(needle);
    size_t p;
    if (end > hn) end = hn;
    if (start > end) return 0;
    p = find_sub(h, end, needle, nn, start);
    return p != NPOS && p + nn <= end;
}

static int has_crlf(const char *s, size_t n)
{
    return find_sub(s, n, "\r\n", 2, 0) != NPOS;
}

static char *with_nl(const char *s, const char *nl)
{
    Buf b = {0};
    size_t i;
    for (i = 0; s[i]; i++) {
        if (s[i] == '\n') buf_str(&b, nl);
        else buf_ch(&b, s[i]);
    }
    return buf_take(&b);
}

static char *read_file(const char *path, size_t *out_n, char **err)
{
    FILE *f;
    long sz;
    size_t n;
    char *p;

    f = fopen(path, "rb");
    if (!f) {
        set_err(err, "cannot read %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (sz = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        set_err(err, "cannot read %s: %s", path, strerror(errno));
        return NULL;
    }
    n = (size_t)sz;
    p = (char *)xmalloc(n + 1);
    if (n && fread(p, 1, n, f) != n) {
        fclose(f);
        free(p);
        set_err(err, "cannot read %s: %s", path, strerror(errno));
        return NULL;
    }
    fclose(f);
    p[n] = '\0';
    *out_n = n;
    return p;
}

static int write_file(const char *path, const char *p, size_t n, char **err)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        set_err(err, "cannot write %s: %s", path, strerror(errno));
        return 0;
    }
    if (n && fwrite(p, 1, n, f) != n) {
        fclose(f);
        set_err(err, "cannot write %s: %s", path, strerror(errno));
        return 0;
    }
    if (fclose(f) != 0) {
        set_err(err, "cannot write %s: %s", path, strerror(errno));
        return 0;
    }
    return 1;
}

/* Python's Path.write_text() uses text mode: on Windows every LF in the
 * JSON report becomes CRLF.  Keep the report byte-identical to the Python
 * reference without touching the generated C, which uses newline="". */
static int write_json_file(const char *path, const char *p, size_t n, char **err)
{
#if defined(_WIN32)
    Buf b = {0};
    size_t i;
    int rc;
    for (i = 0; i < n; i++) {
        if (p[i] == '\n') buf_str(&b, "\r\n");
        else buf_ch(&b, p[i]);
    }
    rc = write_file(path, b.p, b.n, err);
    free(b.p);
    return rc;
#else
    return write_file(path, p, n, err);
#endif
}

static void make_parent_dirs(const char *path)
{
    char *tmp = xstrdup(path);
    char *p;
    for (p = tmp + 1; *p; p++) {
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = '\0';
            if (tmp[0] && !(strlen(tmp) == 2 && tmp[1] == ':'))
                make_dir(tmp);
            *p = save;
        }
    }
    free(tmp);
}

static int same_path(const char *a, const char *b)
{
#if defined(_WIN32)
    char *fa = _fullpath(NULL, a, 0);
    char *fb = _fullpath(NULL, b, 0);
    int same = fa && fb && _stricmp(fa, fb) == 0;
    free(fa);
    free(fb);
    return same;
#else
    char *fa = realpath(a, NULL);
    char *fb = realpath(b, NULL);
    int same = fa && fb && strcmp(fa, fb) == 0;
    free(fa);
    free(fb);
    return same;
#endif
}

static int site_selected(const Site *site, const char *profile)
{
    int mask = strcmp(profile, "pvpgn") == 0 ? PROFILE_PVP : PROFILE_RUB;
    return (site->profiles & mask) != 0;
}

static const char *status_name(Status st)
{
    switch (st) {
    case ST_APPLIED: return "applied";
    case ST_ALREADY: return "already";
    default: return "absent";
    }
}

/* Returns 1 when found, 0 when absent, -1 on a structural error. */
static int function_span(const char *text, size_t n, const char *name,
                         size_t *out_start, size_t *out_end, char **err)
{
    static const char *const forms[] = {
        "void %s(CPU *c)",
        "void %s(CPU *restrict c)",
    };
    size_t positions[2];
    size_t npos = 0;
    size_t brace;
    size_t start;
    size_t i;
    int depth;
    size_t fi;

    for (fi = 0; fi < sizeof forms / sizeof forms[0]; fi++) {
        char *needle = fmt(forms[fi], name);
        size_t nn = strlen(needle);
        size_t search = 0;
        size_t pos;
        while ((pos = find_sub(text, n, needle, nn, search)) != NPOS) {
            size_t ls = pos;
            while (ls > 0 && text[ls - 1] != '\n') ls--;
            if (pos == ls) {
                size_t t = pos + nn;
                if ((t + 5 <= n && memcmp(text + t, "\r\n{\r\n", 5) == 0) ||
                    (t + 3 <= n && memcmp(text + t, "\n{\n", 3) == 0)) {
                    if (npos < 2) positions[npos] = pos;
                    npos++;
                }
            }
            search = pos + 1;
        }
        free(needle);
    }

    if (npos == 0) return 0;
    if (npos != 1) {
        set_err(err, "%s appears %zu times; expected one", name, npos);
        return -1;
    }

    brace = find_sub(text, n, "{", 1, positions[0]);
    if (brace == NPOS) {
        set_err(err, "%s has no body brace", name);
        return -1;
    }
    start = brace + 1;
    if (start + 2 <= n && text[start] == '\r' && text[start + 1] == '\n')
        start += 2;
    else if (start < n && text[start] == '\n')
        start += 1;

    depth = 1;
    for (i = start; i < n; i++) {
        if (text[i] == '{') depth++;
        else if (text[i] == '}') {
            depth--;
            if (depth == 0) {
                *out_start = start;
                *out_end = i;
                return 1;
            }
        }
    }
    set_err(err, "unterminated body for %s", name);
    return -1;
}

static void normalize_range(Buf *out, const char *s, size_t n)
{
    Buf clean = {0};
    size_t i = 0;
    size_t j;
    int pending = 0;

    while (i < n) {
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '*') {
            size_t close = find_sub(s, n, "*/", 2, i + 2);
            if (close != NPOS) {
                buf_ch(&clean, ' ');
                i = close + 2;
                continue;
            }
        }
        if (s[i] == '/' && i + 1 < n && s[i + 1] == '/') {
            buf_ch(&clean, ' ');
            i += 2;
            while (i < n && s[i] != '\n') i++;
            continue;
        }
        buf_ch(&clean, s[i]);
        i++;
    }

    for (j = 0; j < clean.n; j++) {
        unsigned char c = (unsigned char)clean.p[j];
        if (isspace(c)) {
            pending = 1;
        } else {
            if (pending && out->n) buf_ch(out, ' ');
            pending = 0;
            buf_ch(out, (char)c);
        }
    }
    free(clean.p);
}


#endif /* WC3_LIFT_W3L_COMPAT_COMMON_H */
