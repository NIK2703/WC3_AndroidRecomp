/* selection_profile.c - fail-closed runtime-hook LiftPass for the adaptive
 * selection profile (docs/research/SELECTION_24_ADAPTIVE.md section 57).
 *
 * The pass inserts the seven wc3_sel_profile_* calls into functions that are
 * not part of the selection diff set.  Anchors are the generated per-
 * instruction address comments, so the pass accepts both the explicit
 * push32 + WC3_DIRECT_CALL form and the return-address-elided
 * c->esp -= 4; WC3_DIRECT_CALL form.  It is idempotent, fails closed on any
 * missing, ambiguous or context-mismatched anchor in a present target
 * function, and publishes a per-kind counts object for --verify-coverage.
 *
 *   selection_profile --lift IN --out OUT [--json REPORT] [--quiet]
 *   selection_profile --verify-coverage @manifest
 *   selection_profile --self-test
 *
 * This file is self-contained: it does not include selection_process.h or
 * selection_sites.h and does not modify any file under build/corpus-full.
 */
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

#define PASS "selection_profile"
#define PASS_REV 2

/* ------------------------------------------------------------------ */
/* Kinds and fixed hook table                                          */
/* ------------------------------------------------------------------ */

typedef enum {
    K_SESSION_RESET = 0,
    K_SLOTS_SUCCESS,
    K_SAVE_READY,
    K_PROVIDER_REQUEST,
    K_PROVIDER_SET,
    K_PROVIDER_CLEAR,
    K_MARK_REPLAY,
    K_COUNT
} Kind;

static const char *const kind_name[K_COUNT] = {
    "session_reset",
    "slots_success",
    "save_ready",
    "provider_request",
    "provider_set",
    "provider_clear",
    "mark_replay"
};

static const unsigned expected_total[K_COUNT] = {
    1, /* session_reset */
    1, /* slots_success */
    1, /* save_ready: L_6F2A24C0 after L_6F29DFB0 returns */
    1, /* provider_request */
    1, /* provider_set */
    1, /* provider_clear */
    1  /* mark_replay: L_6F2A0FD0 replay flag 0x100 only */
};

typedef struct {
    unsigned n[K_COUNT];
} Counts;

typedef struct {
    Kind kind;
    uint32_t va;
    const char *action;
    int line;
    char before[65];
    char after[65];
} Site;

typedef struct {
    struct {
        Site *v;
        size_t n;
        size_t cap;
    } s;
} Sites;

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

static int counts_match(const Counts *c, const unsigned *exp)
{
    int i;

    for (i = 0; i < K_COUNT; ++i)
        if (c->n[i] != exp[i])
            return 0;
    return 1;
}

static unsigned counts_sum(const Counts *c)
{
    unsigned total = 0;
    int i;

    for (i = 0; i < K_COUNT; ++i)
        total += c->n[i];
    return total;
}

/* ------------------------------------------------------------------ */
/* Small buffers and line helpers                                      */
/* ------------------------------------------------------------------ */

static int buf_append(Buf *b, const char *p, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        char *np;
        while (cap < b->n + n + 1)
            cap *= 2;
        np = (char *)realloc(b->p, cap);
        if (!np)
            return -1;
        b->p = np;
        b->cap = cap;
    }
    if (n)
        memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = '\0';
    return 0;
}

static void buf_free(Buf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = 0;
    b->cap = 0;
}

static int ascii_lower(int ch)
{
    if (ch >= 'A' && ch <= 'Z')
        return ch - 'A' + 'a';
    return ch;
}

static int hex_value(int ch)
{
    if (ch >= '0' && ch <= '9')
        return ch - '0';
    ch = ascii_lower(ch);
    if (ch >= 'a' && ch <= 'f')
        return ch - 'a' + 10;
    return -1;
}

static int slice_has_ci(const char *p, size_t len, const char *needle)
{
    size_t m = strlen(needle);
    size_t i, j;

    if (m == 0)
        return 1;
    if (m > len)
        return 0;
    for (i = 0; i + m <= len; ++i) {
        for (j = 0; j < m; ++j) {
            if (ascii_lower((unsigned char)p[i + j]) !=
                ascii_lower((unsigned char)needle[j]))
                break;
        }
        if (j == m)
            return 1;
    }
    return 0;
}

static size_t count_occurrences(const char *p, size_t len, const char *needle)
{
    size_t m = strlen(needle);
    size_t i, n = 0;

    if (m == 0 || m > len)
        return 0;
    for (i = 0; i + m <= len; ++i) {
        if (memcmp(p + i, needle, m) == 0) {
            ++n;
            i += m - 1;
        }
    }
    return n;
}

static void hash_hex(const char *p, size_t len, char out[65])
{
    sha256_ctx ctx;
    unsigned char digest[32];

    sha256_init(&ctx);
    sha256_update(&ctx, p, len);
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
}

/* Return the byte offset just after the comment opener if the line contains
 * a generated instruction-address comment ("slash-star XXXXXXXX: ...") at
 * that point.  Both the explicit and the elided call forms keep these
 * comments. */
static int comment_addr_at(const char *p, size_t len, size_t i,
                           const char *want, size_t *after)
{
    size_t j;
    int k;

    if (i + 2 >= len || p[i] != '/' || p[i + 1] != '*')
        return 0;
    j = i + 2;
    while (j < len && (p[j] == ' ' || p[j] == '\t'))
        ++j;
    if (j + 9 > len || p[j + 8] != ':')
        return 0;
    for (k = 0; k < 8; ++k) {
        if (want && ascii_lower((unsigned char)p[j + (size_t)k]) !=
                        ascii_lower((unsigned char)want[k]))
            return 0;
        if (!want && hex_value((unsigned char)p[j + (size_t)k]) < 0)
            return 0;
    }
    if (after)
        *after = j + 9;
    return 1;
}

static int line_has_comment_va(const char *p, size_t len, const char *va8)
{
    size_t i;

    for (i = 0; i + 2 < len; ++i) {
        if (p[i] == '/' && p[i + 1] == '*' &&
            comment_addr_at(p, len, i, va8, NULL))
            return 1;
    }
    return 0;
}

static int line_has_any_addr_comment(const char *p, size_t len)
{
    size_t i;

    for (i = 0; i + 2 < len; ++i) {
        if (p[i] == '/' && p[i + 1] == '*' &&
            comment_addr_at(p, len, i, NULL, NULL))
            return 1;
    }
    return 0;
}

static void trim_slice(const char *p, size_t len, const char **out,
                       size_t *outn)
{
    while (len && (p[0] == ' ' || p[0] == '\t' || p[0] == '\r' ||
                   p[0] == '\n')) {
        ++p;
        --len;
    }
    while (len && (p[len - 1] == ' ' || p[len - 1] == '\t' ||
                   p[len - 1] == '\r' || p[len - 1] == '\n'))
        --len;
    *out = p;
    *outn = len;
}

typedef struct {
    size_t off;
    size_t len;
    int no;
} Line;

static int split_lines(const char *p, size_t n, Line **out, size_t *outn,
                       char *err, size_t errsz)
{
    Line *v = NULL;
    size_t cnt = 0, cap = 0, pos = 0;
    int no = 1;

    while (pos < n) {
        size_t end = pos;
        if (cnt == cap) {
            size_t ncap = cap ? cap * 2 : 1024;
            Line *nv = (Line *)realloc(v, ncap * sizeof(*v));
            if (!nv) {
                free(v);
                snprintf(err, errsz, "out of memory splitting lines");
                return -1;
            }
            v = nv;
            cap = ncap;
        }
        while (end < n && p[end] != '\n')
            ++end;
        if (end < n)
            ++end;
        v[cnt].off = pos;
        v[cnt].len = end - pos;
        v[cnt].no = no++;
        ++cnt;
        pos = end;
    }
    *out = v;
    *outn = cnt;
    return 0;
}

static void sites_add(Sites *sites, Kind kind, uint32_t va, const char *action,
                      int line, const char *before, const char *after)
{
    if (sites->s.n == sites->s.cap) {
        size_t cap = sites->s.cap ? sites->s.cap * 2 : 16;
        Site *nv = (Site *)realloc(sites->s.v, cap * sizeof(*nv));
        if (!nv)
            return;
        sites->s.v = nv;
        sites->s.cap = cap;
    }
    {
        Site *st = &sites->s.v[sites->s.n++];
        memset(st, 0, sizeof(*st));
        st->kind = kind;
        st->va = va;
        st->action = action;
        st->line = line;
        memcpy(st->before, before, 65);
        memcpy(st->after, after, 65);
    }
}

/* ------------------------------------------------------------------ */
/* Hook site table                                                     */
/* ------------------------------------------------------------------ */

typedef struct {
    Kind kind;
    const char *func_va;     /* function whose body receives the hook */
    const char *anchor_va;   /* instruction address comment to insert before */
    const char *anchor_token;/* token required on the anchor line */
    const char *pred_va;     /* previous instruction address comment, or NULL */
    const char *pred_token;  /* token required on the previous instruction line */
    const char *pred_prefix; /* trimmed prefix required on the previous line */
    const char *req_va;      /* earlier required instruction, or NULL */
    const char *req_token;   /* token required on that earlier instruction */
    const char *hook_marker; /* unique substring of the inserted hook */
    const char *insert_text; /* complete inserted line(s), with newline */
    int first_insn;          /* anchor must be the first instruction line */
} SiteDef;

static const SiteDef site_defs[] = {
    {
        K_SESSION_RESET,
        "6F1E7C20", "6F1E7C20", "push ebp",
        NULL, NULL, NULL, NULL, NULL,
        "wc3_sel_profile_session_reset(c);",
        "    wc3_sel_profile_session_reset(c); /* selection_profile: session_reset */\n",
        1
    },
    {
        K_SLOTS_SUCCESS,
        "6F29E77C", "6F29E7E4", "cmp esi, 5",
        "6F29E7DE", "je 0x6f29e439", "}",
        "6F29E7D7", "6f2a01d0",
        "wc3_sel_profile_slots_success();",
        "    wc3_sel_profile_slots_success(); /* selection_profile: slots_success */\n",
        0
    },
    {
        K_SAVE_READY,
        "6F2A24C0", "6F2A267B", "6f29f370",
        "6F2A2676", "6f29dfb0", NULL,
        NULL, NULL,
        "wc3_sel_profile_save_ready();",
        "    wc3_sel_profile_save_ready(); /* selection_profile: save_ready */\n",
        0
    },
    {
        K_PROVIDER_REQUEST,
        "6F32BD80", "6F32BDB4", "mov ebx, ecx",
        "6F32BDAE", "mov dword ptr [ebp - 0x2b0], edx", NULL,
        NULL, NULL,
        "wc3_sel_profile_provider_request(c);",
        "    wc3_sel_profile_provider_request(c); /* selection_profile: provider_request */\n",
        0
    },
    {
        K_PROVIDER_SET,
        "6F969A21", "6F969A38", "pop ebx",
        "6F969A33", "6f06c1e0", NULL,
        NULL, NULL,
        "wc3_sel_profile_provider_set(c);",
        "    wc3_sel_profile_provider_set(c); /* selection_profile: provider_set */\n",
        0
    },
    {
        K_PROVIDER_CLEAR,
        "6F969510", "6F969593", "6f96ee70",
        "6F96958E", "6f06c1e0", NULL,
        NULL, NULL,
        "wc3_sel_profile_provider_clear();",
        "    wc3_sel_profile_provider_clear(); /* selection_profile: provider_clear */\n",
        0
    },
    {
        K_MARK_REPLAY,
        "6F2A0FD0", "6F2A0FD3", "sub esp, 0xd8",
        "6F2A0FD1", "mov ebp, esp", NULL,
        NULL, NULL,
        "wc3_sel_profile_mark_replay();",
        "    if ((rd32(c->ebp + 0x00000014u) & 0x00000100u) != 0u) "
        "wc3_sel_profile_mark_replay(); /* selection_profile: mark_replay */\n",
        0
    }
};

#define SITE_COUNT (sizeof(site_defs) / sizeof(site_defs[0]))

static int find_line_comment_va(const Line *lines, const char *data,
                                size_t bs, size_t be, const char *va8,
                                size_t *idx, size_t *hits)
{
    size_t i, n = 0, found = 0;

    for (i = bs; i < be; ++i) {
        if (line_has_comment_va(data + lines[i].off, lines[i].len, va8)) {
            found = i;
            ++n;
        }
    }
    if (idx)
        *idx = found;
    if (hits)
        *hits = n;
    return n == 1;
}

static size_t count_marker_in_body(const Line *lines, const char *data,
                                   size_t bs, size_t be, const char *marker,
                                   size_t *first_idx)
{
    size_t i, total = 0, first = 0;
    int have = 0;

    for (i = bs; i < be; ++i) {
        size_t c = count_occurrences(data + lines[i].off, lines[i].len,
                                     marker);
        if (c && !have) {
            first = i;
            have = 1;
        }
        total += c;
    }
    if (first_idx)
        *first_idx = first;
    return total;
}

static int line_is_blank(const Line *lines, const char *data, size_t idx)
{
    const char *t;
    size_t tn;

    trim_slice(data + lines[idx].off, lines[idx].len, &t, &tn);
    return tn == 0;
}

static long prev_addr_line(const Line *lines, const char *data,
                           size_t bs, size_t before)
{
    size_t i = before;

    while (i > bs) {
        --i;
        if (line_is_blank(lines, data, i))
            continue;
        if (line_has_any_addr_comment(data + lines[i].off, lines[i].len))
            return (long)i;
    }
    return -1;
}

static long next_nonblank_line(const Line *lines, const char *data,
                               size_t be, size_t after)
{
    size_t i;

    for (i = after + 1; i < be; ++i) {
        if (!line_is_blank(lines, data, i))
            return (long)i;
    }
    return -1;
}

static int check_pred_context(const SiteDef *def, const Line *lines,
                              const char *data, size_t bs, size_t start,
                              char *err, size_t errsz)
{
    long pi;
    const char *t;
    size_t tn;

    if (!def->pred_va)
        return 0;
    pi = prev_addr_line(lines, data, bs, start);
    if (pi < 0) {
        snprintf(err, errsz,
                 "L_%s: required predecessor 0x%s not found before anchor 0x%s",
                 def->func_va, def->pred_va, def->anchor_va);
        return -1;
    }
    if (!line_has_comment_va(data + lines[pi].off, lines[pi].len,
                             def->pred_va)) {
        snprintf(err, errsz,
                 "L_%s: predecessor before anchor 0x%s is not 0x%s",
                 def->func_va, def->anchor_va, def->pred_va);
        return -1;
    }
    if (def->pred_token &&
        !slice_has_ci(data + lines[pi].off, lines[pi].len, def->pred_token)) {
        snprintf(err, errsz,
                 "L_%s: predecessor 0x%s lacks token '%s'",
                 def->func_va, def->pred_va, def->pred_token);
        return -1;
    }
    if (def->pred_prefix) {
        trim_slice(data + lines[pi].off, lines[pi].len, &t, &tn);
        if (tn < strlen(def->pred_prefix) ||
            memcmp(t, def->pred_prefix, strlen(def->pred_prefix)) != 0) {
            snprintf(err, errsz,
                     "L_%s: predecessor 0x%s does not start with '%s'",
                     def->func_va, def->pred_va, def->pred_prefix);
            return -1;
        }
    }
    return 0;
}

static int apply_site(Buf *text, const SiteDef *def, Counts *counts,
                      Sites *sites, char *err, size_t errsz)
{
    char header[128];
    const char *data = text->p;
    size_t n = text->n;
    const char *hit;
    Line *lines = NULL;
    size_t nlines = 0;
    size_t hidx = 0, hcount = 0;
    size_t bs, be, close_idx = 0;
    size_t i;
    size_t anchor_idx = 0, anchor_hits = 0;
    size_t hook_idx = 0;
    size_t marker_count;
    long nxt;
    int already = 0;
    int rc = 0;
    uint32_t va;
    char before[65], after[65];
    const char *hook_line = NULL;
    size_t hook_len = 0;

    snprintf(header, sizeof(header), "void L_%s(CPU *restrict c)",
             def->func_va);
    hit = strstr(data, header);
    if (!hit)
        return 0;

    if (split_lines(data, n, &lines, &nlines, err, errsz) != 0)
        return -1;

    for (i = 0; i < nlines; ++i) {
        const char *t;
        size_t tn;
        trim_slice(data + lines[i].off, lines[i].len, &t, &tn);
        if (tn == strlen(header) && memcmp(t, header, tn) == 0) {
            hidx = i;
            ++hcount;
        }
    }
    if (hcount != 1) {
        snprintf(err, errsz,
                 "L_%s: expected one definition, found %zu",
                 def->func_va, hcount);
        rc = -1;
        goto done;
    }
    if (hidx + 1 >= nlines) {
        snprintf(err, errsz, "L_%s: missing opening brace", def->func_va);
        rc = -1;
        goto done;
    }
    {
        const char *t;
        size_t tn;
        trim_slice(data + lines[hidx + 1].off, lines[hidx + 1].len, &t, &tn);
        if (tn != 1 || t[0] != '{') {
            snprintf(err, errsz, "L_%s: expected '{' after header",
                     def->func_va);
            rc = -1;
            goto done;
        }
    }
    bs = hidx + 2;
    close_idx = (size_t)-1;
    for (i = bs; i < nlines; ++i) {
        const char *t;
        size_t tn;
        if (lines[i].len && data[lines[i].off] == '}') {
            trim_slice(data + lines[i].off, lines[i].len, &t, &tn);
            if (tn == 1 && t[0] == '}') {
                close_idx = i;
                break;
            }
        }
    }
    if (close_idx == (size_t)-1) {
        snprintf(err, errsz, "L_%s: missing closing brace", def->func_va);
        rc = -1;
        goto done;
    }
    be = close_idx;

    if (!find_line_comment_va(lines, data, bs, be, def->anchor_va,
                              &anchor_idx, &anchor_hits) ||
        anchor_hits != 1) {
        snprintf(err, errsz,
                 "L_%s: anchor 0x%s matched %zu line(s), expected exactly one",
                 def->func_va, def->anchor_va, anchor_hits);
        rc = -1;
        goto done;
    }
    if (def->anchor_token &&
        !slice_has_ci(data + lines[anchor_idx].off, lines[anchor_idx].len,
                      def->anchor_token)) {
        snprintf(err, errsz,
                 "L_%s: anchor 0x%s lacks token '%s'",
                 def->func_va, def->anchor_va, def->anchor_token);
        rc = -1;
        goto done;
    }
    if (def->first_insn) {
        size_t fi = (size_t)-1;
        for (i = bs; i < be; ++i) {
            if (line_has_any_addr_comment(data + lines[i].off,
                                          lines[i].len)) {
                fi = i;
                break;
            }
        }
        if (fi != anchor_idx) {
            snprintf(err, errsz,
                     "L_%s: anchor 0x%s is not the first instruction line",
                     def->func_va, def->anchor_va);
            rc = -1;
            goto done;
        }
    }
    if (def->req_va) {
        size_t ridx = 0, rhits = 0;
        if (!find_line_comment_va(lines, data, bs, anchor_idx, def->req_va,
                                  &ridx, &rhits) ||
            rhits != 1 ||
            (def->req_token &&
             !slice_has_ci(data + lines[ridx].off, lines[ridx].len,
                           def->req_token))) {
            snprintf(err, errsz,
                     "L_%s: required call 0x%s ('%s') not found uniquely "
                     "before anchor 0x%s",
                     def->func_va, def->req_va,
                     def->req_token ? def->req_token : "",
                     def->anchor_va);
            rc = -1;
            goto done;
        }
    }

    marker_count = count_marker_in_body(lines, data, bs, be,
                                        def->hook_marker, &hook_idx);
    if (marker_count > 1) {
        snprintf(err, errsz,
                 "L_%s: hook '%s' occurs %zu times in body",
                 def->func_va, def->hook_marker, marker_count);
        rc = -1;
        goto done;
    }
    if (marker_count == 1) {
        nxt = next_nonblank_line(lines, data, be, hook_idx);
        if (nxt < 0 || (size_t)nxt != anchor_idx) {
            snprintf(err, errsz,
                     "L_%s: existing hook is not immediately before "
                     "anchor 0x%s",
                     def->func_va, def->anchor_va);
            rc = -1;
            goto done;
        }
        if (check_pred_context(def, lines, data, bs, hook_idx,
                               err, errsz) != 0) {
            rc = -1;
            goto done;
        }
        already = 1;
        hook_line = data + lines[hook_idx].off;
        hook_len = lines[hook_idx].len;
    } else {
        if (check_pred_context(def, lines, data, bs, anchor_idx,
                               err, errsz) != 0) {
            rc = -1;
            goto done;
        }
    }

    va = (uint32_t)strtoul(def->func_va, NULL, 16);
    if (already) {
        hash_hex(data + lines[anchor_idx].off, lines[anchor_idx].len,
                 before);
        hash_hex(hook_line, hook_len, after);
        counts->n[def->kind]++;
        sites_add(sites, def->kind, va, "already", lines[anchor_idx].no,
                  before, after);
        rc = 0;
        goto done;
    }

    {
        size_t ins_off = lines[anchor_idx].off;
        size_t ins_len = strlen(def->insert_text);
        Buf out = {0};
        int line_no = lines[anchor_idx].no;

        hash_hex(data + lines[anchor_idx].off, lines[anchor_idx].len,
                 before);
        hash_hex(def->insert_text, ins_len, after);
        if (buf_append(&out, data, ins_off) != 0 ||
            buf_append(&out, def->insert_text, ins_len) != 0 ||
            buf_append(&out, data + ins_off, n - ins_off) != 0) {
            buf_free(&out);
            snprintf(err, errsz, "L_%s: out of memory inserting hook",
                     def->func_va);
            rc = -1;
            goto done;
        }
        buf_free(text);
        *text = out;
        counts->n[def->kind]++;
        sites_add(sites, def->kind, va, "insert", line_no, before, after);
        rc = 0;
    }

done:
    free(lines);
    return rc;
}

static int process_buffer(const char *data, size_t n, Buf *out,
                          Counts *counts, Sites *sites, char *err,
                          size_t errsz)
{
    Buf cur = {0};
    size_t i;

    memset(counts, 0, sizeof(*counts));
    sites->s.v = NULL;
    sites->s.n = 0;
    sites->s.cap = 0;
    if (buf_append(&cur, data, n) != 0) {
        snprintf(err, errsz, "out of memory copying input");
        return -1;
    }
    for (i = 0; i < SITE_COUNT; ++i) {
        if (apply_site(&cur, &site_defs[i], counts, sites,
                       err, errsz) != 0) {
            buf_free(&cur);
            free(sites->s.v);
            sites->s.v = NULL;
            sites->s.n = 0;
            sites->s.cap = 0;
            return -1;
        }
    }
    *out = cur;
    return 0;
}

/* ------------------------------------------------------------------ */
/* File IO                                                             */
/* ------------------------------------------------------------------ */

static char *read_file(const char *path, size_t *out_n, char *err,
                       size_t errsz)
{
    FILE *f;
    char *buf;
    size_t cap = 1 << 20;
    size_t n = 0;

    f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errsz, "cannot open '%s': %s",
                 path, strerror(errno));
        return NULL;
    }
    buf = (char *)malloc(cap + 1);
    if (!buf) {
        fclose(f);
        snprintf(err, errsz, "out of memory reading '%s'", path);
        return NULL;
    }
    for (;;) {
        size_t got;
        if (n == cap) {
            char *nb;
            cap *= 2;
            nb = (char *)realloc(buf, cap + 1);
            if (!nb) {
                free(buf);
                fclose(f);
                snprintf(err, errsz, "out of memory reading '%s'", path);
                return NULL;
            }
            buf = nb;
        }
        got = fread(buf + n, 1, cap - n, f);
        n += got;
        if (got == 0) {
            if (ferror(f)) {
                free(buf);
                fclose(f);
                snprintf(err, errsz, "read error on '%s': %s",
                         path, strerror(errno));
                return NULL;
            }
            break;
        }
    }
    fclose(f);
    buf[n] = '\0';
    *out_n = n;
    return buf;
}

static int files_equal(const char *path, const char *data, size_t n)
{
    size_t m = 0;
    char *old = read_file(path, &m, NULL, 0);
    int eq = 0;

    if (old) {
        eq = (m == n) && memcmp(old, data, n) == 0;
        free(old);
    }
    return eq;
}

static unsigned long temp_serial(void)
{
    static unsigned long serial;
    return (++serial * 2654435761u) +
           (unsigned long)(uintptr_t)&serial;
}

static int write_file_atomic(const char *path, const char *data, size_t n,
                             char *err, size_t errsz)
{
    char tmp[4096];
    FILE *f;
    int wrote = 0;

    if (files_equal(path, data, n))
        return 0;
    snprintf(tmp, sizeof(tmp), "%s.tmp.%lu", path,
             (unsigned long)temp_serial());
    f = fopen(tmp, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create '%s': %s", tmp, strerror(errno));
        return -1;
    }
    wrote = fwrite(data, 1, n, f) == n;
    if (fclose(f) != 0)
        wrote = 0;
    if (!wrote) {
        remove(tmp);
        snprintf(err, errsz, "short write on '%s'", tmp);
        return -1;
    }
    remove(path);
    if (rename(tmp, path) != 0) {
        remove(tmp);
        snprintf(err, errsz, "cannot replace '%s': %s", path, strerror(errno));
        return -1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* JSON                                                                */
/* ------------------------------------------------------------------ */

static void write_json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; ++s) {
        unsigned char ch = (unsigned char)*s;
        switch (ch) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (ch < 0x20)
                fprintf(f, "\\u%04x", ch);
            else
                fputc(ch, f);
            break;
        }
    }
    fputc('"', f);
}

static int write_json(const char *path, const char *input, const char *output,
                      const Counts *c, const Sites *s, char *err, size_t errsz)
{
    FILE *f;
    int i;
    size_t j;
    int applied = 0;

    f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create '%s': %s", path, strerror(errno));
        return -1;
    }
    for (j = 0; j < s->s.n; ++j)
        if (strcmp(s->s.v[j].action, "already") != 0)
            applied = 1;
    fputs("{\n", f);
    fputs("  \"pass\": \"" PASS "\",\n", f);
    fprintf(f, "  \"pass_rev\": %d,\n", PASS_REV);
    fputs("  \"input\": ", f);
    write_json_string(f, input);
    fputs(",\n  \"output\": ", f);
    write_json_string(f, output ? output : "");
    fputs(",\n  \"counts\": {\n", f);
    for (i = 0; i < K_COUNT; ++i) {
        fputs("    \"", f);
        fputs(kind_name[i], f);
        fprintf(f, "\": %u", c->n[i]);
        fputs(i + 1 == K_COUNT ? "\n" : ",\n", f);
    }
    fputs("  },\n", f);
    fprintf(f, "  \"total\": %u,\n", counts_sum(c));
    fputs("  \"applied\": ", f);
    fputs(applied ? "true" : "false", f);
    fputs(",\n  \"sites\": [", f);
    if (s->s.n) {
        fputc('\n', f);
        for (j = 0; j < s->s.n; ++j) {
            const Site *st = &s->s.v[j];
            fputs("    {\n      \"kind\": ", f);
            write_json_string(f, kind_name[st->kind]);
            fprintf(f, ",\n      \"va\": \"0x%08X\"", st->va);
            fputs(",\n      \"action\": ", f);
            write_json_string(f, st->action);
            fprintf(f, ",\n      \"line\": %d", st->line);
            fputs(",\n      \"before_sha256\": ", f);
            write_json_string(f, st->before);
            fputs(",\n      \"after_sha256\": ", f);
            write_json_string(f, st->after);
            fputs("\n    }", f);
            fputs(j + 1 == s->s.n ? "\n" : ",\n", f);
        }
        fputs("  ]\n", f);
    } else {
        fputs("]\n", f);
    }
    fputs("}\n", f);
    if (fclose(f) != 0) {
        snprintf(err, errsz, "write error on '%s': %s",
                 path, strerror(errno));
        return -1;
    }
    return 0;
}

static int json_counts_parse(const char *text, Counts *c, char *err,
                             size_t errsz)
{
    const char *p = strstr(text, "\"counts\"");
    const char *q;
    unsigned seen[K_COUNT];
    int i;

    memset(c, 0, sizeof(*c));
    memset(seen, 0, sizeof(seen));
    if (!p) {
        snprintf(err, errsz, "no counts object");
        return -1;
    }
    p = strchr(p + 8, '{');
    if (!p) {
        snprintf(err, errsz, "malformed counts object");
        return -1;
    }
    ++p;
    for (;;) {
        while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' ||
               *p == ',')
            ++p;
        if (*p == '}' || *p == '\0')
            break;
        if (*p != '"') {
            snprintf(err, errsz, "malformed counts key");
            return -1;
        }
        ++p;
        q = strchr(p, '"');
        if (!q) {
            snprintf(err, errsz, "unterminated counts key");
            return -1;
        }
        {
            char name[64];
            size_t len = (size_t)(q - p);
            int kind = -1;
            unsigned long ul;
            char *endp = NULL;

            if (len >= sizeof(name)) {
                snprintf(err, errsz, "counts key too long");
                return -1;
            }
            memcpy(name, p, len);
            name[len] = '\0';
            for (i = 0; i < K_COUNT; ++i)
                if (strcmp(name, kind_name[i]) == 0)
                    kind = i;
            if (kind < 0) {
                snprintf(err, errsz, "unknown counts key '%s'", name);
                return -1;
            }
            p = q + 1;
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
                ++p;
            if (*p != ':') {
                snprintf(err, errsz, "missing ':' after counts key '%s'",
                         name);
                return -1;
            }
            ++p;
            while (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')
                ++p;
            errno = 0;
            ul = strtoul(p, &endp, 10);
            if (errno != 0 || endp == p || ul > 0xFFFFFFFFul) {
                snprintf(err, errsz, "bad value for counts key '%s'", name);
                return -1;
            }
            if (seen[kind]) {
                snprintf(err, errsz, "duplicate counts key '%s'", name);
                return -1;
            }
            seen[kind] = 1;
            c->n[kind] = (unsigned)ul;
            p = endp;
        }
    }
    for (i = 0; i < K_COUNT; ++i)
        if (!seen[i]) {
            snprintf(err, errsz, "missing counts key '%s'", kind_name[i]);
            return -1;
        }
    return 0;
}

static int json_pass_ok(const char *text)
{
    return strstr(text, "\"" PASS "\"") != NULL;
}

static int verify_coverage_one(const char *path, Counts *sum, int *reports,
                               char *err, size_t errsz)
{
    char *text;
    size_t n = 0;
    Counts c;

    text = read_file(path, &n, err, errsz);
    if (!text)
        return -1;
    if (!json_pass_ok(text)) {
        free(text);
        snprintf(err, errsz, "'%s' is not a " PASS " report", path);
        return -1;
    }
    if (json_counts_parse(text, &c, err, errsz) != 0) {
        free(text);
        return -1;
    }
    free(text);
    {
        int i;
        for (i = 0; i < K_COUNT; ++i)
            sum->n[i] += c.n[i];
    }
    ++*reports;
    return 0;
}

static int verify_coverage(const char *arg, int quiet, char *err,
                           size_t errsz)
{
    const char *manifest;
    char *text;
    size_t n = 0;
    Counts sum;
    int reports = 0;
    int failed = 0;

    memset(&sum, 0, sizeof(sum));
    manifest = (arg[0] == '@') ? arg + 1 : NULL;
    if (manifest) {
        text = read_file(manifest, &n, err, errsz);
        if (!text)
            return -1;
        {
            char *p = text;
            char *end = text + n;
            while (p < end) {
                char *le = (char *)memchr(p, '\n', (size_t)(end - p));
                size_t len = le ? (size_t)(le - p) : (size_t)(end - p);
                char path[4096];

                while (len && (p[len - 1] == '\r' || p[len - 1] == ' ' ||
                               p[len - 1] == '\t'))
                    --len;
                if (len) {
                    if (len >= sizeof(path))
                        len = sizeof(path) - 1;
                    memcpy(path, p, len);
                    path[len] = '\0';
                    if (verify_coverage_one(path, &sum, &reports,
                                            err, errsz) != 0) {
                        failed = 1;
                        break;
                    }
                }
                if (!le)
                    break;
                p = le + 1;
            }
        }
        free(text);
    } else {
        if (verify_coverage_one(arg, &sum, &reports, err, errsz) != 0)
            failed = 1;
    }

    if (!failed && reports == 0) {
        snprintf(err, errsz, "coverage manifest is empty");
        return -1;
    }
    if (!failed && !counts_match(&sum, expected_total)) {
        int i;

        snprintf(err, errsz, "coverage mismatch:");
        for (i = 0; i < K_COUNT; ++i)
            if (sum.n[i] != expected_total[i])
                snprintf(err + strlen(err), errsz - strlen(err),
                         " %s=%u/%u", kind_name[i], sum.n[i],
                         expected_total[i]);
        failed = 1;
    }
    if (!quiet) {
        int i;
        printf("%s coverage:", PASS);
        for (i = 0; i < K_COUNT; ++i)
            printf(" %s=%u", kind_name[i], sum.n[i]);
        printf(" reports=%d %s\n", reports,
               failed ? "MISMATCH" : "OK");
    }
    return failed ? -1 : 0;
}

static int run_pass(const char *in_path, const char *out_path,
                    const char *json_path, int quiet, char *err, size_t errsz)
{
    size_t n = 0;
    char *data;
    Buf out = {0};
    Counts counts;
    Sites sites;
    int rc;

    data = read_file(in_path, &n, err, errsz);
    if (!data)
        return -1;
    rc = process_buffer(data, n, &out, &counts, &sites, err, errsz);
    free(data);
    if (rc != 0) {
        buf_free(&out);
        return -1;
    }
    if (out_path &&
        write_file_atomic(out_path, out.p, out.n, err, errsz) != 0) {
        buf_free(&out);
        free(sites.s.v);
        return -1;
    }
    if (json_path &&
        write_json(json_path, in_path, out_path, &counts, &sites,
                   err, errsz) != 0) {
        buf_free(&out);
        free(sites.s.v);
        return -1;
    }
    if (!quiet) {
        printf("%s: %s -> %s (%u site%s)\n", PASS, in_path,
               out_path ? out_path : "-", counts_sum(&counts),
               counts_sum(&counts) == 1 ? "" : "s");
    }
    buf_free(&out);
    free(sites.s.v);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Self-test                                                           */
/* ------------------------------------------------------------------ */

static const char SELF_FIXTURE[] =
"/* selection_profile self-test fixture */\n"
"void L_6F1E7C20(CPU *restrict c)\n"
"{\n"
"    push32(c, c->ebp);                                           /* 6F1E7C20: push ebp */\n"
"    c->ebp = c->esp;                                             /* 6F1E7C21: mov ebp, esp */\n"
"}\n"
"void L_6F29E77C(CPU *restrict c)\n"
"{\n"
"    push32(c, 0x6F29E7DCu); WC3_DIRECT_CALL(L_6F2A01D0, c);            /* 6F29E7D7: call 0x6f2a01d0 */\n"
"    { uint32_t _fa_6F29E7DC = (uint32_t)(c->eax); uint32_t _fb_6F29E7DC = (uint32_t)(c->eax); uint32_t _fr_6F29E7DC = (_fa_6F29E7DC & _fb_6F29E7DC);  /* 6F29E7DC: test eax, eax */\n"
"    if ((_fr_6F29E7DC == 0u)) { WC3_DIRECT_TAIL(L_6F29E439, c); return; } /* 6F29E7DE: je 0x6f29e439 */\n"
"    }                                                            /* 6F29E7DE: je 0x6f29e439 */\n"
"    { uint32_t _fa_6F29E7E4 = (uint32_t)(c->esi); uint32_t _fb_6F29E7E4 = (uint32_t)(0x5u); uint32_t _fr_6F29E7E4 = (_fa_6F29E7E4 - _fb_6F29E7E4);  /* 6F29E7E4: cmp esi, 5 */\n"
"    if (!((_fr_6F29E7E4 == 0u))) { flags_sub_mask(c, _fa_6F29E7E4, _fb_6F29E7E4, 4, 0x2Fu); goto L_6F29E807; } /* 6F29E7E7: jne 0x6f29e807 */\n"
"    }                                                            /* 6F29E7E7: jne 0x6f29e807 */\n"
"}\n"
"void L_6F32BD80(CPU *restrict c)\n"
"{\n"
"    wr32((c->ebp + 0xFFFFFD50u), c->edx);                        /* 6F32BDAE: mov dword ptr [ebp - 0x2b0], edx */\n"
"    c->ebx = c->ecx;                                             /* 6F32BDB4: mov ebx, ecx */\n"
"}\n"
"void L_6F969A21(CPU *restrict c)\n"
"{\n"
"    c->ecx = 0xEu;                                               /* 6F969A2E: mov ecx, 0xe */\n"
"    c->esp -= 4; WC3_DIRECT_CALL(L_6F06C1E0, c);            /* 6F969A33: call 0x6f06c1e0 */\n"
"    c->ebx = (uint32_t)(pop32(c));                               /* 6F969A38: pop ebx */\n"
"}\n"
"void L_6F969510(CPU *restrict c)\n"
"{\n"
"    c->edx = flags_logicz(c, c->edx ^ c->edx, 4);                /* 6F969589: xor edx, edx */\n"
"    c->ecx = (uint32_t)((c->edx + 0x0000000Eu));                 /* 6F96958B: lea ecx, [edx + 0xe] */\n"
"    c->esp -= 4; WC3_DIRECT_CALL(L_6F06C1E0, c);            /* 6F96958E: call 0x6f06c1e0 */\n"
"    c->esp -= 4; WC3_DIRECT_CALL(L_6F96EE70, c);            /* 6F969593: call 0x6f96ee70 */\n"
"    c->esi = (uint32_t)(pop32(c));                               /* 6F969598: pop esi */\n"
"}\n"
"void L_6F2A0D70(CPU *restrict c)\n"
"{\n"
"    c->ecx = c->edi;                                             /* 6F2A0D70: mov ecx, edi */\n"
"    push32(c, 0x6F2A0D77u); WC3_DIRECT_CALL(L_6F1E7C20, c);            /* 6F2A0D72: call 0x6f1e7c20 */\n"
"    c->esp -= 4; WC3_DIRECT_CALL(L_6F29FEB0, c);            /* 6F2A0D77: call 0x6f29feb0 */\n"
"}\n"
"void L_6F2A24C0(CPU *restrict c)\n"
"{\n"
"    c->ecx = c->edi;                                             /* 6F2A2674: mov ecx, edi */\n"
"    push32(c, 0x6F2A267Bu); WC3_DIRECT_CALL(L_6F29DFB0, c);            /* 6F2A2676: call 0x6f29dfb0 */\n"
"    push32(c, 0x6F2A2680u); WC3_DIRECT_CALL(L_6F29F370, c);            /* 6F2A267B: call 0x6f29f370 */\n"
"}\n"
"void L_6F2A0FD0(CPU *restrict c)\n"
"{\n"
"    push32(c, c->ebp);                                           /* 6F2A0FD0: push ebp */\n"
"    c->ebp = c->esp;                                             /* 6F2A0FD1: mov ebp, esp */\n"
"    c->esp = sub32(c->esp, 0xD8u, 4);                            /* 6F2A0FD3: sub esp, 0xd8 */\n"
"    c->eax = rd32((GVA(0x6FCE689C)));                            /* 6F2A0FD9: mov eax, dword ptr [0x6fce689c] */\n"
"}\n";

static int self_test(char *err, size_t errsz)
{
    Buf out = {0};
    Buf out2 = {0};
    Counts counts;
    Sites sites;
    char err2[512];
    int ok = 1;

    err2[0] = '\0';
    if (process_buffer(SELF_FIXTURE, strlen(SELF_FIXTURE), &out, &counts,
                       &sites, err2, sizeof(err2)) != 0) {
        snprintf(err, errsz, "self-test fixture failed: %s", err2);
        return -1;
    }
    if (!counts_match(&counts, expected_total) ||
        counts_sum(&counts) != 7 ||
        sites.s.n != 7) {
        snprintf(err, errsz,
                 "self-test fixture counts mismatch: total=%u sites=%zu",
                 counts_sum(&counts), sites.s.n);
        ok = 0;
        goto done;
    }
    if (count_occurrences(out.p, out.n,
                          "wc3_sel_profile_session_reset(c);") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_slots_success();") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_save_ready();") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_provider_request(c);") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_provider_set(c);") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_provider_clear();") != 1 ||
        count_occurrences(out.p, out.n,
                          "wc3_sel_profile_mark_replay();") != 1) {
        snprintf(err, errsz, "self-test fixture hook counts mismatch");
        ok = 0;
        goto done;
    }
    {
        const char *p = out.p;
        const char *h;
        const char *a;
        const char *b;

        h = strstr(p, "wc3_sel_profile_session_reset(c);");
        a = strstr(p, "/* 6F1E7C20: push ebp */");
        if (!h || !a || h > a) {
            snprintf(err, errsz, "self-test session_reset position mismatch");
            ok = 0;
            goto done;
        }
        h = strstr(p, "wc3_sel_profile_slots_success();");
        a = strstr(p, "/* 6F29E7DE: je 0x6f29e439 */");
        b = strstr(p, "/* 6F29E7E4: cmp esi, 5 */");
        {
            const char *last_je = NULL;
            const char *q = p;
            while ((q = strstr(q, "/* 6F29E7DE: je 0x6f29e439 */")) != NULL) {
                last_je = q;
                q += 1;
            }
            if (!h || !last_je || !b || h < last_je || h > b) {
                snprintf(err, errsz,
                         "self-test slots_success position mismatch");
                ok = 0;
                goto done;
            }
        }
        (void)a;
        h = strstr(p, "wc3_sel_profile_save_ready();");
        a = strstr(p, "/* 6F2A2676: call 0x6f29dfb0 */");
        b = strstr(p, "/* 6F2A267B: call 0x6f29f370 */");
        if (!h || !a || !b || h < a || h > b) {
            snprintf(err, errsz, "self-test save_ready position mismatch");
            ok = 0;
            goto done;
        }
        h = strstr(p, "wc3_sel_profile_provider_request(c);");
        a = strstr(p, "/* 6F32BDAE: mov dword ptr [ebp - 0x2b0], edx */");
        b = strstr(p, "/* 6F32BDB4: mov ebx, ecx */");
        if (!h || !a || !b || h < a || h > b) {
            snprintf(err, errsz,
                     "self-test provider_request position mismatch");
            ok = 0;
            goto done;
        }
        h = strstr(p, "wc3_sel_profile_provider_set(c);");
        a = strstr(p, "/* 6F969A33: call 0x6f06c1e0 */");
        b = strstr(p, "/* 6F969A38: pop ebx */");
        if (!h || !a || !b || h < a || h > b) {
            snprintf(err, errsz, "self-test provider_set position mismatch");
            ok = 0;
            goto done;
        }
        h = strstr(p, "wc3_sel_profile_provider_clear();");
        a = strstr(p, "/* 6F96958E: call 0x6f06c1e0 */");
        b = strstr(p, "/* 6F969593: call 0x6f96ee70 */");
        if (!h || !a || !b || h < a || h > b) {
            snprintf(err, errsz,
                     "self-test provider_clear position mismatch");
            ok = 0;
            goto done;
        }
        h = strstr(p, "if ((rd32(c->ebp + 0x00000014u) & 0x00000100u) != 0u) "
                      "wc3_sel_profile_mark_replay();");
        a = strstr(p, "/* 6F2A0FD1: mov ebp, esp */");
        b = strstr(p, "/* 6F2A0FD3: sub esp, 0xd8 */");
        if (!h || !a || !b || h < a || h > b) {
            snprintf(err, errsz,
                     "self-test mark_replay FD0 position mismatch");
            ok = 0;
            goto done;
        }
        /* D70 is the save/load branch and must stay unmarked. */
        a = strstr(p, "wc3_sel_profile_mark_replay();");
        b = strstr(p, "/* 6F2A0D77: call 0x6f29feb0 */");
        if (!a || !b || a < b) {
            snprintf(err, errsz,
                     "self-test mark_replay D70 save/load branch mismatch");
            ok = 0;
            goto done;
        }
    }

    if (process_buffer(out.p, out.n, &out2, &counts, &sites,
                       err2, sizeof(err2)) != 0) {
        snprintf(err, errsz, "self-test second pass failed: %s", err2);
        ok = 0;
        goto done;
    }
    if (out2.n != out.n || memcmp(out2.p, out.p, out.n) != 0) {
        snprintf(err, errsz, "self-test pass was not idempotent");
        ok = 0;
        goto done;
    }
    if (!counts_match(&counts, expected_total)) {
        snprintf(err, errsz, "self-test second counts mismatch");
        ok = 0;
        goto done;
    }
    {
        size_t i;
        for (i = 0; i < sites.s.n; ++i) {
            if (strcmp(sites.s.v[i].action, "already") != 0) {
                snprintf(err, errsz,
                         "self-test second pass did not report already");
                ok = 0;
                goto done;
            }
        }
    }

    /* Fail-closed: a present target function with a missing anchor. */
    {
        static const char bad_missing[] =
            "void L_6F1E7C20(CPU *restrict c)\n"
            "{\n"
            "    push32(c, c->ebp); /* 6F1E7C99: push ebp */\n"
            "}\n";
        Buf b = {0};
        Counts c;
        Sites s;
        if (process_buffer(bad_missing, strlen(bad_missing), &b, &c, &s,
                           err2, sizeof(err2)) == 0) {
            snprintf(err, errsz,
                     "self-test accepted a missing session_reset anchor");
            ok = 0;
            buf_free(&b);
            goto done;
        }
        buf_free(&b);
    }
    /* Fail-closed: ambiguous anchor in a target function. */
    {
        static const char bad_ambig[] =
            "void L_6F32BD80(CPU *restrict c)\n"
            "{\n"
            "    wr32((c->ebp + 0xFFFFFD50u), c->edx); /* 6F32BDAE: mov dword ptr [ebp - 0x2b0], edx */\n"
            "    c->ebx = c->ecx; /* 6F32BDB4: mov ebx, ecx */\n"
            "    c->ebx = c->ecx; /* 6F32BDB4: mov ebx, ecx */\n"
            "}\n";
        Buf b = {0};
        Counts c;
        Sites s;
        if (process_buffer(bad_ambig, strlen(bad_ambig), &b, &c, &s,
                           err2, sizeof(err2)) == 0) {
            snprintf(err, errsz,
                     "self-test accepted an ambiguous provider_request anchor");
            ok = 0;
            buf_free(&b);
            goto done;
        }
        buf_free(&b);
    }
    /* Fail-closed: predecessor context changed. */
    {
        static const char bad_ctx[] =
            "void L_6F969A21(CPU *restrict c)\n"
            "{\n"
            "    c->edx = c->esi; /* 6F969A2C: mov edx, esi */\n"
            "    c->esp -= 4; WC3_DIRECT_CALL(L_6F06C1E0, c); /* 6F969A30: call 0x6f06c1e0 */\n"
            "    c->ebx = (uint32_t)(pop32(c)); /* 6F969A38: pop ebx */\n"
            "}\n";
        Buf b = {0};
        Counts c;
        Sites s;
        if (process_buffer(bad_ctx, strlen(bad_ctx), &b, &c, &s,
                           err2, sizeof(err2)) == 0) {
            snprintf(err, errsz,
                     "self-test accepted a wrong provider_set context\n");
            ok = 0;
            buf_free(&b);
            goto done;
        }
        buf_free(&b);
    }
    /* Missing target function in a chunk is normal and leaves it unchanged. */
    {
        static const char unrelated[] =
            "void L_6F29E77C(CPU *c);\n"
            "void L_11111111(CPU *restrict c)\n"
            "{\n"
            "    c->eax = 0u;\n"
            "}\n";
        Buf b = {0};
        Counts c;
        Sites s;
        if (process_buffer(unrelated, strlen(unrelated), &b, &c, &s,
                           err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test failed on unrelated chunk: %s",
                     err2);
            ok = 0;
            goto done;
        }
        if (b.n != strlen(unrelated) ||
            memcmp(b.p, unrelated, b.n) != 0 ||
            counts_sum(&c) != 0 || s.s.n != 0) {
            snprintf(err, errsz,
                     "self-test changed an unrelated chunk");
            ok = 0;
            buf_free(&b);
            goto done;
        }
        buf_free(&b);
    }
    /* Counts parser round-trip and unknown-key rejection. */
    {
        static const char rep[] =
            "{\n"
            "  \"pass\": \"" PASS "\",\n"
            "  \"counts\": {\n"
            "    \"session_reset\": 1, \"slots_success\": 1, "
            "\"save_ready\": 1,\n"
            "    \"provider_request\": 1, \"provider_set\": 1,\n"
            "    \"provider_clear\": 1, \"mark_replay\": 1\n"
            "  }\n"
            "}\n";
        static const char bad_rep[] =
            "{\"pass\":\"" PASS "\",\"counts\":{\"session_reset\":1,"
            "\"bogus\":1}}";
        Counts c;
        if (!json_pass_ok(rep) ||
            json_counts_parse(rep, &c, err2, sizeof(err2)) != 0 ||
            !counts_match(&c, expected_total)) {
            snprintf(err, errsz, "self-test coverage parser mismatch");
            ok = 0;
            goto done;
        }
        if (json_counts_parse(bad_rep, &c, err2, sizeof(err2)) == 0) {
            snprintf(err, errsz,
                     "self-test coverage parser accepted unknown key");
            ok = 0;
            goto done;
        }
    }

    printf("self-test: OK (7 sites, idempotent, fail-closed)\n");
    ok = 1;

done:
    buf_free(&out);
    buf_free(&out2);
    free(sites.s.v);
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* CLI                                                                 */
/* ------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
            "usage: " PASS " --lift IN --out OUT [--json REPORT] [--quiet]\n"
            "       " PASS " --verify-coverage @manifest [--quiet]\n"
            "       " PASS " --self-test\n");
}

int main(int argc, char **argv)
{
    const char *lift = NULL;
    const char *out = NULL;
    const char *json = NULL;
    const char *coverage = NULL;
    int quiet = 0;
    int self = 0;
    int i;
    char err[1024];

    for (i = 1; i < argc; ++i) {
        const char *a = argv[i];
        if (strcmp(a, "--lift") == 0 && i + 1 < argc) {
            lift = argv[++i];
        } else if (strcmp(a, "--out") == 0 && i + 1 < argc) {
            out = argv[++i];
        } else if (strcmp(a, "--json") == 0 && i + 1 < argc) {
            json = argv[++i];
        } else if (strcmp(a, "--verify-coverage") == 0 && i + 1 < argc) {
            coverage = argv[++i];
        } else if (strcmp(a, "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(a, "--self-test") == 0) {
            self = 1;
        } else {
            usage();
            return 2;
        }
    }

    if (self) {
        if (self_test(err, sizeof(err)) != 0) {
            fprintf(stderr, "%s: %s\n", PASS, err);
            return 1;
        }
        return 0;
    }

    if (coverage) {
        if (verify_coverage(coverage, quiet, err, sizeof(err)) != 0) {
            fprintf(stderr, "%s: %s\n", PASS, err);
            return 1;
        }
        return 0;
    }

    if (!lift || !out) {
        usage();
        return 2;
    }
    if (run_pass(lift, out, json, quiet, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", PASS, err);
        return 1;
    }
    return 0;
}
