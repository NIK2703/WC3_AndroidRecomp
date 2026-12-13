/* selection.c - 12/24/40-unit selection / adaptive 6x2 <-> 8x3 <-> 10x4 panel
 * LiftPass.
 *
 * The pass edits the generated corpus through address-comment anchors.  It is
 * idempotent, fail-closed on a template mismatch, and publishes a per-kind
 * counts object plus a line-level change set.  Per-chunk runs use a subset of
 * the sites; the configure step sums every chunk JSON through
 * --verify-coverage and compares the union with the fixed totals below.
 *
 *   selection --lift IN --out OUT [--json REPORT] [--profile seed|closed]
 *               [--quiet]
 *   selection --verify-coverage @manifest
 *   selection --self-test
 *
 * Product integration is described in docs/research/SELECTION_24_ANALYSIS.md.
 * No source file under build/corpus-full is modified in place.
 */
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sha256.h"

#define PASS "selection"
#define PASS_REV 59   /* 59: accept the fused _fa_/_fb_/_fr compare header */

/* The pass always emits the product 40-entry layout.  The site table is
 * authored against the 24-reference displacements and mapped once below. */

#include "selection_sites.h"
#include "selection_process.h"
static int write_json(const char *path, const char *input, const char *output,
                      const char *profile, const Counts *c, const Sites *s,
                      char *err, size_t errsz);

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
        if (err)
            snprintf(err, errsz, "cannot open '%s': %s",
                     path, strerror(errno));
        return NULL;
    }
    buf = (char *)malloc(cap + 1);
    if (!buf) {
        fclose(f);
        if (err)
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
                if (err)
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
                if (err)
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

/* A small portability shim so the tool never pulls in windows.h. */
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

static int run_pass(const char *in_path, const char *out_path,
                    const char *json_path, const char *profile, int quiet,
                    char *err, size_t errsz)
{
    size_t n = 0;
    char *data;
    Buf out = {0};
    Counts counts;
    Sites sites = {0};
    int rc;

    data = read_file(in_path, &n, err, errsz);
    if (!data)
        return -1;
    rc = process_buffer(data, n, profile, &out, &counts, &sites,
                        err, errsz);
    free(data);
    if (rc != 0) {
        buf_free(&out);
        free(sites.v);
        return -1;
    }
    if (out_path && write_file_atomic(out_path, out.p, out.n, err, errsz) != 0) {
        buf_free(&out);
        free(sites.v);
        return -1;
    }
    if (json_path &&
        write_json(json_path, in_path, out_path, profile, &counts, &sites,
                   err, errsz) != 0) {
        buf_free(&out);
        free(sites.v);
        return -1;
    }
    if (!quiet) {
        printf("%s: %s -> %s (%u site%s", PASS, in_path,
               out_path ? out_path : "-", counts_sum(&counts),
               counts_sum(&counts) == 1 ? "" : "s");
        if (profile)
            printf(", profile %s", profile);
        printf(")\n");
    }
    buf_free(&out);
    free(sites.v);
    return 0;
}

/* ------------------------------------------------------------------ */
/* JSON                                                                */
/* ------------------------------------------------------------------ */

static void write_json_string(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; ++s) {
        unsigned char c = (unsigned char)*s;
        switch (c) {
        case '"':  fputs("\\\"", f); break;
        case '\\': fputs("\\\\", f); break;
        case '\n': fputs("\\n", f); break;
        case '\r': fputs("\\r", f); break;
        case '\t': fputs("\\t", f); break;
        default:
            if (c < 0x20)
                fprintf(f, "\\u%04x", c);
            else
                fputc(c, f);
            break;
        }
    }
    fputc('"', f);
}

static int write_json(const char *path, const char *input, const char *output,
                      const char *profile, const Counts *c, const Sites *s,
                      char *err, size_t errsz)
{
    FILE *f;
    int i;
    size_t j;

    f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errsz, "cannot create '%s': %s", path, strerror(errno));
        return -1;
    }
    fputs("{\n", f);
    fputs("  \"pass\": \"" PASS "\",\n", f);
    fprintf(f, "  \"pass_rev\": %d,\n", PASS_REV);
    fputs("  \"input\": ", f);
    write_json_string(f, input);
    fputs(",\n  \"output\": ", f);
    write_json_string(f, output ? output : "");
    fputs(",\n  \"profile\": ", f);
    if (profile)
        write_json_string(f, profile);
    else
        fputs("null", f);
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
    {
        int applied = 0;
        for (j = 0; j < s->n; ++j)
            if (strcmp(s->v[j].action, "already") != 0)
                applied = 1;
        fputs(applied ? "true" : "false", f);
    }
    fputs(",\n  \"sites\": [", f);
    if (s->n) {
        fputc('\n', f);
        for (j = 0; j < s->n; ++j) {
            const Site *st = &s->v[j];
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
            fputs(j + 1 == s->n ? "\n" : ",\n", f);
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
            if (errno != 0 || endp == p || ul > UINT_MAX) {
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
                char *le = (char *)find_sub(p, (size_t)(end - p), "\n");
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

/* ------------------------------------------------------------------ */
/* Self-test                                                           */
/* ------------------------------------------------------------------ */

static const char SELF_FIXTURE[] =
"/* selection self-test fixture */\n"
"void L_fixture(CPU *restrict c)\n"
"{\n"
"    push32(c, 0x134u);                                           /* 6F39E7DE: push 0x134 */\n"
"    push32(c, 0x6F39EDA9u); dispatch(c, 0x6F3B91B0u);            /* 6F39EDA4: call 0x6f3b91b0 */\n"
"    push32(c, 0x6F39EDA9u); WC3_DIRECT_CALL(L_6F3B91B0, c);            /* 6F39EDA4: call 0x6f3b91b0 */\n"
"    c->esi = rd32((c->eax + 0x00000034u));                       /* 6F3C7D35: mov esi, dword ptr [eax + 0x34] */\n"
"    wr32((c->ebp + 0xFFFFFFF0u), c->edi);                        /* 6F3C7DBB: mov dword ptr [ebp - 0x10], edi */\n"
"    wr32((c->ebp + 0xFFFFFFF0u), c->edi);                        /* 6F3C7DBB: mov dword ptr [ebp - 0x10], edi */\n"
"    { uint32_t _fa_6F3C7D71 = (uint32_t)(c->ebx); uint32_t _fb_6F3C7D71 = (uint32_t)(0xCu);  /* 6F3C7D71: cmp ebx, 0xc */\n"
"    { uint32_t _fa_6F3C7D71 = (uint32_t)(c->ebx); uint32_t _fb_6F3C7D71 = (uint32_t)(0xCu);  /* 6F3C7D71: cmp ebx, 0xc */\n"
"    flags_sub(c, c->ebx, 0xCu, 4);                               /* 6F3C7DD0: cmp ebx, 0xc */\n"
"    flags_sub(c, c->ebx, 0xCu, 4);                               /* 6F3C7DD0: cmp ebx, 0xc */\n"
"    push32(c, rd32((c->ebp + 0xFFFFFFE4u)));                     /* 6F3C7E78: push dword ptr [ebp - 0x1c] */\n"
"    c->eax = 0xAAAAAAABu;                                        /* 6F3C7E7B: mov eax, 0xaaaaaaab */\n"
"    { uint64_t _p=(uint64_t)c->eax*(uint32_t)(c->ebx); c->eax=(uint32_t)_p; c->edx=(uint32_t)(_p>>32); } /* 6F3C7E80: mul ebx */\n"
"    push32(c, c->esi);                                           /* 6F3C7E82: push esi */\n"
"    c->edx = op_shr_nf(c->edx, 0x2u, 4);                         /* 6F3C7E83: shr edx, 2 */\n"
"    c->eax = c->ebx;                                             /* 6F3C7E86: mov eax, ebx */\n"
"    push32(c, c->edx);                                           /* 6F3C7E88: push edx */\n"
"    c->ecx = (uint32_t)((c->edx + c->edx*2));                    /* 6F3C7E89: lea ecx, [edx + edx*2] */\n"
"    c->ecx = add32(c->ecx, c->ecx, 4);                           /* 6F3C7E8C: add ecx, ecx */\n"
"    c->eax = flags_sub_mask(c, c->eax, c->ecx, 4, 0x2Fu);        /* 6F3C7E8E: sub eax, ecx */\n"
"    c->ecx = rd32((c->ebp + 0xFFFFFFE0u));                       /* 6F3C7E90: mov ecx, dword ptr [ebp - 0x20] */\n"
"    push32(c, c->eax);                                           /* 6F3C7E93: push eax */\n"
"    push32(c, 0x6F3C7E99u); dispatch(c, 0x6F3DA470u);            /* 6F3C7E94: call 0x6f3da470 */\n"
"    push32(c, rd32((c->ebp + 0xFFFFFFE4u)));                     /* 6F3C7E78: push dword ptr [ebp - 0x1c] */\n"
"    c->eax = 0xAAAAAAABu;                                        /* 6F3C7E7B: mov eax, 0xaaaaaaab */\n"
"    { uint64_t _p=(uint64_t)c->eax*(uint32_t)(c->ebx); c->eax=(uint32_t)_p; c->edx=(uint32_t)(_p>>32); } /* 6F3C7E80: mul ebx */\n"
"    push32(c, c->esi);                                           /* 6F3C7E82: push esi */\n"
"    c->edx = op_shr_nf(c->edx, 0x2u, 4);                         /* 6F3C7E83: shr edx, 2 */\n"
"    c->eax = c->ebx;                                             /* 6F3C7E86: mov eax, ebx */\n"
"    push32(c, c->edx);                                           /* 6F3C7E88: push edx */\n"
"    c->ecx = (uint32_t)((c->edx + c->edx*2));                    /* 6F3C7E89: lea ecx, [edx + edx*2] */\n"
"    c->ecx = add32(c->ecx, c->ecx, 4);                           /* 6F3C7E8C: add ecx, ecx */\n"
"    c->eax = flags_sub_mask(c, c->eax, c->ecx, 4, 0x2Fu);        /* 6F3C7E8E: sub eax, ecx */\n"
"    c->ecx = rd32((c->ebp + 0xFFFFFFE0u));                       /* 6F3C7E90: mov ecx, dword ptr [ebp - 0x20] */\n"
"    push32(c, c->eax);                                           /* 6F3C7E93: push eax */\n"
"    push32(c, 0x6F3C7E99u); WC3_DIRECT_CALL(L_6F3DA470, c);            /* 6F3C7E94: call 0x6f3da470 */\n"
"    c->eax = rd32((c->ecx + 0x00000130u));                       /* 6F3DA47F: mov eax, dword ptr [ecx + 0x130] */\n"
"    flags_sub(c, c->eax, 0xCu, 4);                               /* 6F28DC30: cmp eax, 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F28EB97: push 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F28EB97: push 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F28EB97: push 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F28EB97: push 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F28EB97: push 0xc */\n"
"    push32(c, 0xCu);                                             /* 6F390293: push 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F391AD2: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F391AD2: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F391AD2: mov edx, 0xc */\n"
"    flags_sub_mask(c, rd32((c->ebx + 0x00000010u)), 0xCu, 4, 0x2Fu); /* 6F28D667: cmp dword ptr [ebx + 0x10], 0xc */\n"
"    flags_sub_mask(c, c->eax, 0xCu, 4, 0x2Fu);                   /* 6F6BC82A: cmp eax, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BCAC9: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BCAC9: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BCAC9: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BCAC9: mov edx, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BCAC9: mov edx, 0xc */\n"
"    c->ebx = 0xCu;                                               /* 6F6BCF1D: mov ebx, 0xc */\n"
"    c->ebx = 0xCu;                                               /* 6F6BCD5D: mov ebx, 0xc */\n"
"    c->ebx = c->ecx;                                             /* 6F3ACCA3: mov ebx, ecx */\n"
"    c->esp = sub32(c->esp, 0x250u, 4);                           /* 6F6B9901: sub esp, 0x250 */\n"
"    c->esp = sub32(c->esp, 0x248u, 4);                           /* 6F6B9F81: sub esp, 0x248 */\n"
"    c->esp = flags_sub(c, c->esp, 0x24Cu, 4);                    /* 6F6BAAB1: sub esp, 0x24c */\n"
"    c->esp = flags_sub(c, c->esp, 0x248u, 4);                    /* 6F6BB061: sub esp, 0x248 */\n"
"    wr32((c->esi + 0x0000004Cu), 0xCu);                          /* 6F6B879A: mov dword ptr [esi + 0x4c], 0xc */\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE40u));                 /* 6F6B9E05: lea ecx, [ebp - 0x1c0] */\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE40u));                 /* 6F6B9E05: lea ecx, [ebp - 0x1c0] */\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE40u));                 /* 6F6BA444: lea ecx, [ebp - 0x1c0] */\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE40u));                 /* 6F6BA444: lea ecx, [ebp - 0x1c0] */\n"
"    c->esi = (uint32_t)((c->ebp + 0xFFFFFE58u));                 /* 6F6B9E34: lea esi, [ebp - 0x1a8] */\n"
"    c->esi = (uint32_t)((c->ebp + 0xFFFFFE58u));                 /* 6F6B9E34: lea esi, [ebp - 0x1a8] */\n"
"    c->esi = (uint32_t)((c->ebp + 0xFFFFFE5Cu));                 /* 6F6BA473: lea esi, [ebp - 0x1a4] */\n"
"    c->esi = (uint32_t)((c->ebp + 0xFFFFFE5Cu));                 /* 6F6BA473: lea esi, [ebp - 0x1a4] */\n"
"    c->ecx = (uint32_t)((c->edi + c->eax*4));                    /* 6F6BA76E: lea ecx, [edi + eax*4] */\n"
"    c->ecx = (uint32_t)((c->edi + c->eax*4));                    /* 6F6BA76E: lea ecx, [edi + eax*4] */\n"
"    wr32((c->edi + c->eax*4 + 0x00000044u), c->ebx);             /* 6F6BA771: mov dword ptr [edi + eax*4 + 0x44], ebx */\n"
"    wr32((c->edi + c->eax*4 + 0x00000044u), c->ebx);             /* 6F6BA771: mov dword ptr [edi + eax*4 + 0x44], ebx */\n"
"    wr32((c->edi + c->eax*4 + 0x00000060u), c->edx);             /* 6F6BA775: mov dword ptr [edi + eax*4 + 0x60], edx */\n"
"    wr32((c->edi + c->eax*4 + 0x00000060u), c->edx);             /* 6F6BA775: mov dword ptr [edi + eax*4 + 0x60], edx */\n"
"    wr32((c->edi + c->ecx*4 + 0x00000048u), c->eax);             /* 6F6BA78C: mov dword ptr [edi + ecx*4 + 0x48], eax */\n"
"    wr32((c->edi + c->ecx*4 + 0x00000048u), c->eax);             /* 6F6BA78C: mov dword ptr [edi + ecx*4 + 0x48], eax */\n"
"    c->esi = (uint32_t)((c->edi + c->eax*4));                    /* 6F6BAA00: lea esi, [edi + eax*4] */\n"
"    c->esi = (uint32_t)((c->edi + c->eax*4));                    /* 6F6BAA00: lea esi, [edi + eax*4] */\n"
"    wr32((c->edi + c->ecx*4 + 0x00000048u), c->eax);             /* 6F6BAA73: mov dword ptr [edi + ecx*4 + 0x48], eax */\n"
"    wr32((c->edi + c->ecx*4 + 0x00000048u), c->eax);             /* 6F6BAA73: mov dword ptr [edi + ecx*4 + 0x48], eax */\n"
"    c->esp = sub32(c->esp, 0xCu, 4);                             /* 6F146D33: sub esp, 0xc */\n"
"    c->ecx = rd32((c->eax));                                     /* 6F04D9E7: mov ecx, dword ptr [eax] */\n"
"    c->edi = c->eax;                                             /* 6F04D9F3: mov edi, eax */\n"
"    flags_sub_mask(c, c->esi, 0xCu, 4, 0x2Fu);                   /* 6F293020: cmp esi, 0xc */\n"
"    flags_sub_mask(c, c->esi, 0xCu, 4, 0x2Fu);                   /* 6F293080: cmp esi, 0xc */\n"
"    flags_sub_mask(c, c->eax, 0xCu, 4, 0x03u);                   /* 6F6B915A: cmp eax, 0xc */\n"
"    c->edx = 0xCu;                                               /* 6F6BC1AF: mov edx, 0xc */\n"
"    wr32((c->ebp + 0xFFFFFFD8u), 0xCu);                          /* 6F6BC1BC: mov dword ptr [ebp - 0x28], 0xc */\n"
"    c->ecx = 0xCu;                                               /* 6F396916: mov ecx, 0xc */\n"
"    c->esi = rd32((c->edi));                                     /* 6F6BA59D: mov esi, dword ptr [edi] */\n"
"    c->esi = rd32((c->edi));                                     /* 6F6BA80D: mov esi, dword ptr [edi] */\n"
"    c->edx = c->eax;                                             /* 6F6BA4C2: mov edx, eax */\n"
"    c->edx = c->eax;                                             /* 6F6B9E8D: mov edx, eax */\n"
"    c->edx = c->eax;                                             /* 6F6BA4C2: mov edx, eax */\n"
"    c->edx = c->eax;                                             /* 6F6B9E8D: mov edx, eax */\n"
"    wr32((c->edi + 0x00000050u), c->eax);                        /* 6F6BB731: mov dword ptr [edi + 0x50], eax */\n"
"    wr32((c->edi + 0x00000050u), c->eax);                        /* 6F6BB90C: mov dword ptr [edi + 0x50], eax */\n"
"    wr32((c->esi + 0x0000002Cu), c->eax);                        /* 6F6BBFCC: mov dword ptr [esi + 0x2c], eax */\n"
"    flags_sub_mask(c, c->eax, 0xCu, 4, 0x0Cu);                   /* 6F67DDF1: cmp eax, 0xc */\n"
"    c->edx = rd32((c->ebp + 0x00000008u));                       /* 6F1CBFB3: mov edx, dword ptr [ebp + 8] */\n"
"    c->edi = (uint32_t)(pop32(c));                               /* 6F1CBE99: pop edi */\n"
"    push32(c, 0x6F6B93F3u); WC3_DIRECT_CALL(L_6F04CDD0, c);      /* 6F6B93EE: call 0x6f04cdd0 */\n"
"    push32(c, 0x6F6B942Bu); WC3_DIRECT_CALL(L_6F04CDD0, c);      /* 6F6B9426: call 0x6f04cdd0 */\n"
"    c->ebx = c->ecx;                                             /* 6F28EF18: mov ebx, ecx */\n"
"    wr32((c->eax + 0x000001F8u), dec32(rd32((c->eax + 0x000001F8u)), 4)); /* 6F28EFBB: dec dword ptr [eax + 0x1f8] */\n"
"    wr32((c->eax + 0x000001F8u), dec32(rd32((c->eax + 0x000001F8u)), 4)); /* 6F28EFBB: dec dword ptr [eax + 0x1f8] */\n"
"    wr32((c->eax + 0x000001F8u), dec32(rd32((c->eax + 0x000001F8u)), 4)); /* 6F28EFBB: dec dword ptr [eax + 0x1f8] */\n"
"    c->edi = c->eax;                                             /* 6F154B76: mov edi, eax */\n"
"    c->eax = c->edi;                                             /* 6F154B92: mov eax, edi */\n"
"    flags_logicz(c, c->eax & c->eax, 4);                         /* 6F69BE1B: test eax, eax */\n"
"    c->eax = c->esi;                                             /* 6F69BE5C: mov eax, esi */\n"
"    c->esi = c->eax;                                             /* 6F6B93E5: mov esi, eax */\n"
"    c->edx = c->esi;                                             /* 6F6B93EA: mov edx, esi */\n"
"    flags_sub(c, c->edi, 0xCu, 4);                               /* 6F26B522: cmp edi, 0xc */\n"
"    flags_sub(c, c->edi, 0xCu, 4);                               /* 6F3DEBEE: cmp edi, 0xc */\n"
"    flags_sub(c, c->edi, 0xCu, 4);                               /* 6F66BEFA: cmp edi, 0xc */\n"
"    flags_sub(c, c->edi, 0xCu, 4);                               /* 6F69D217: cmp edi, 0xc */\n"
"    { uint32_t _fa_6F3DB037 = (uint32_t)(c->esi); uint32_t _fb_6F3DB037 = (uint32_t)(0xCu); /* 6F3DB037: cmp esi, 0xc */\n"
"    flags_sub(c, c->esi, 0xCu, 4);                               /* 6F3DBE14: cmp esi, 0xc */\n"
"    flags_sub(c, c->esi, 0xCu, 4);                               /* 6F3DBE14: cmp esi, 0xc */\n"
"    flags_sub(c, c->esi, 0xCu, 4);                               /* 6F68C0CB: cmp esi, 0xc */\n"
"    flags_sub(c, c->esi, 0xCu, 4);                               /* 6F3C2E33: cmp esi, 0xc */\n"
"    c->eax = 0xCu;                                               /* 6F39737B: mov eax, 0xc */\n"
"    if (c->zf) goto L_6F69274B;                                  /* 6F69272C: je 0x6f69274b */\n"
"    c->edi = rd32((c->eax + 0x00000054u));                        /* 6F692727: mov edi, dword ptr [eax + 0x54] */\n"
"    flags_logicz(c, c->eax & c->eax, 4);                         /* 6F69273F: test eax, eax */\n"
"    c->ecx = 0xCu;                                               /* 6F169C68: mov ecx, 0xc */\n"
"    c->edi = (uint32_t)((c->esi + 0x000000ACu));                 /* 6F169C70: lea edi, [esi + 0xac] */\n"
"    c->ebx = add32(c->ebx, 0xACu, 4);                            /* 6F16AE63: add ebx, 0xac */\n"
"    c->edi = add32(c->edi, 0xACu, 4);                            /* 6F16B924: add edi, 0xac */\n"
"    wr32((c->ecx + 0x000000DCu), 0xFFFFFFFFu);                   /* 6F169296: mov dword ptr [ecx + 0xdc], 0xffffffff */\n"
"    c->edx = 0xBu;                                               /* 6F169231: mov edx, 0xb */\n"
"    wr32((c->esi + 0x00000100u), flags_logicz(c, rd32((c->esi + 0x00000100u)) | 0x1000u, 4)); /* 6F16BF83: or dword ptr [esi + 0x100], 0x1000 */\n"
"    push32(c, 0x108u);                                           /* 6F157A27: push 0x108 */\n"
"}\n"
"void L_6F6BAAA0(CPU *restrict c)\n"
"{\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE1Cu));                 /* 6F6BAAD6: lea ecx, [ebp - 0x1e4] */\n"
"    wr32((c->ebp + 0xFFFFFE68u), c->eax);                        /* 6F6BAAF5: mov dword ptr [ebp - 0x198], eax */\n"
"}\n"
"void L_6F6BB050(CPU *restrict c)\n"
"{\n"
"    c->ecx = (uint32_t)((c->ebp + 0xFFFFFE20u));                 /* 6F6BB086: lea ecx, [ebp - 0x1e0] */\n"
"    c->eax = rd32((c->ebp + 0xFFFFF5B4u));                       /* 6F16A672: mov eax, dword ptr [ebp - 0xa4c] */\n"
"}\n";

static size_t count_occurrences(const char *p, size_t n, const char *needle)
{
    size_t count = 0;
    const char *q = p;

    while ((q = find_sub(q, n - (size_t)(q - p), needle)) != NULL) {
        ++count;
        q += strlen(needle);
    }
    return count;
}

static int self_test(char *err, size_t errsz)
{
    int ok = 1;
    char err2[512];
    unsigned exp_fix[K_COUNT];
    unsigned tested_sites = 0;

    /* The fixture exercises one sample of every site kind, including the two
     * relocated order handlers.  Corpus totals live in expected_total and are
     * checked against the coverage JSON below. */
    memcpy(exp_fix, expected_total, sizeof(exp_fix));
    exp_fix[K_ORDER_OBJ_CONTAINER] = 5;
    exp_fix[K_ORDER_GROUP_FULL] = 1;
    exp_fix[K_TRACE_EVRELEASE] = 1;
    exp_fix[K_SLOT_UNLINK] = 1;
    exp_fix[K_ORDER_MSG10] = 0;
    exp_fix[K_LAYOUT] = 9;
    /* The fixture deliberately does not carry the new point-order anchors:
     * they are covered by the whole-corpus totals and by the real lift. */
    exp_fix[K_TRACE_FORMATION] = 0;
    exp_fix[K_ORDER_CALLBACK] = 8;
    exp_fix[K_ORDER_CURSOR] = 0;
    exp_fix[K_FORMATION_SINGLE] = 0;

    /* The fixture must produce the 40-layout targets, and a second pass must
     * be byte-identical. */
    {
        Buf out40a = {0};
        Buf out40b = {0};
        Counts c40a;
        Counts c40b;
        Sites s40a = {0};
        Sites s40b = {0};

        if (process_buffer(SELF_FIXTURE, strlen(SELF_FIXTURE), NULL,
                           &out40a, &c40a, &s40a, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test 40 first pass failed: %s", err2);
            ok = 0;
            goto fail40;
        }
        if (!counts_match(&c40a, exp_fix)) {
            snprintf(err, errsz, "self-test 40 counts mismatch");
            ok = 0;
            goto fail40;
        }
        if (count_occurrences(out40a.p, out40a.n, "0x150u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x2C8u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x0000029Cu") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x000001FCu") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x1FCu") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0x000002C0u") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFE0B4u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x7B8u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x7B4u") != 1 ||
            count_occurrences(out40a.p, out40a.n,
                              "sub esp, 0x7b8 */") != 1 ||
            count_occurrences(out40a.p, out40a.n,
                              "sub esp, 0x7b4 */") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0xBE0u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0xBE8u") != 1 ||
            count_occurrences(out40a.p, out40a.n,
                              "sub esp, 0xbe0 */") != 1 ||
            count_occurrences(out40a.p, out40a.n,
                              "sub esp, 0xbe8 */") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0x28u") != 1 ||
            count_occurrences(out40a.p, out40a.n,
                              "[esi + 0x4c], 0x28 */") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF620u") != 4 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF460u") != 4 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF478u") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF47Cu") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF664u") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF680u") != 2 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF668u") != 4 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF858u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "[ebp - 0x7a8]") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF8A4u") != 1 ||
            count_occurrences(out40a.p, out40a.n, "[ebp - 0x75c]") != 1 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF85Cu") != 1 ||
            count_occurrences(out40a.p, out40a.n, "[ebp - 0x7a4]") != 1) {
            snprintf(err, errsz, "self-test 40 first pass content mismatch");
            ok = 0;
            goto fail40;
        }
        if (count_occurrences(out40a.p, out40a.n, "0xFFFFF5B4u") != 0 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFECB4u") != 0 ||
            count_occurrences(out40a.p, out40a.n, "0xFFFFF6A0u") != 0 ||
            count_occurrences(out40a.p, out40a.n, "0x9A0u") != 0 ||
            count_occurrences(out40a.p, out40a.n, "0x1C8u") != 0 ||
            count_occurrences(out40a.p, out40a.n, "0x000001C0u") != 0) {
            snprintf(err, errsz, "self-test 40 layout shift mismatch");
            ok = 0;
            goto fail40;
        }

        if (process_buffer(out40a.p, out40a.n, NULL, &out40b, &c40b,
                           &s40b, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test 40 second pass failed: %s", err2);
            ok = 0;
            goto fail40;
        }
        if (!counts_match(&c40b, exp_fix)) {
            snprintf(err, errsz, "self-test 40 counts mismatch after second pass");
            ok = 0;
            goto fail40;
        }
        if (out40a.n != out40b.n ||
            memcmp(out40a.p, out40b.p, out40a.n) != 0) {
            snprintf(err, errsz, "self-test 40 profile is not idempotent");
            ok = 0;
            goto fail40;
        }

        tested_sites = counts_sum(&c40a);
fail40:
        buf_free(&out40a);
        buf_free(&out40b);
        free(s40a.v);
        free(s40b.v);
        if (!ok)
            goto fail;
    }

    {
        /* P0-6 return-address elision turns the two trace anchors into
         * "c->esp -= 4; WC3_DIRECT_CALL(...)".  Exercise that form so the
         * alternate anchor cannot regress silently. */
        static const char *const pushed[] = {
            "push32(c, 0x6F6B93F3u); WC3_DIRECT_CALL(L_6F04CDD0, c);",
            "push32(c, 0x6F6B942Bu); WC3_DIRECT_CALL(L_6F04CDD0, c);"
        };
        static const char elided[] =
            "c->esp -= 4; WC3_DIRECT_CALL(L_6F04CDD0, c);";
        size_t vlen = strlen(SELF_FIXTURE);
        char *variant = (char *)malloc(vlen + 1);
        Buf out3 = {0};
        Counts c3;
        Sites s3 = {0};
        size_t k;

        if (!variant) {
            snprintf(err, errsz, "self-test out of memory");
            goto fail;
        }
        memcpy(variant, SELF_FIXTURE, vlen + 1);
        for (k = 0; k < sizeof(pushed) / sizeof(pushed[0]); k++) {
            size_t plen = strlen(pushed[k]);
            size_t elen = strlen(elided);
            char *hit = (char *)find_sub(variant, strlen(variant), pushed[k]);
            if (!hit) {
                snprintf(err, errsz,
                         "self-test elided anchor %u missing from fixture",
                         (unsigned)k);
                free(variant);
                goto fail;
            }
            memmove(hit + elen, hit + plen, strlen(hit + plen) + 1);
            memcpy(hit, elided, elen);
        }
        if (process_buffer(variant, strlen(variant), NULL, &out3, &c3, &s3,
                           err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test elided anchor failed: %s", err2);
            free(variant);
            buf_free(&out3);
            free(s3.v);
            goto fail;
        }
        if (!counts_match(&c3, exp_fix) ||
            count_occurrences(out3.p, out3.n,
                              "wc3_sel_trace_order_apply") != 2) {
            snprintf(err, errsz, "self-test elided anchor mismatch");
            free(variant);
            buf_free(&out3);
            free(s3.v);
            goto fail;
        }
        free(variant);
        buf_free(&out3);
        free(s3.v);
    }

    {
        size_t flen = strlen(SELF_FIXTURE);
        char *tampered = (char *)malloc(flen + 1);
        Buf out3 = {0};
        Counts c3;
        Sites s3 = {0};

        if (!tampered) {
            snprintf(err, errsz, "self-test out of memory");
            goto fail;
        }
        memcpy(tampered, SELF_FIXTURE, flen + 1);
        {
            char *hit = (char *)find_sub(tampered, flen, "0x134u");
            if (hit)
                memcpy(hit, "0x999u", 6);
        }
        if (process_buffer(tampered, flen, NULL, &out3, &c3, &s3,
                           err2, sizeof(err2)) == 0) {
            snprintf(err, errsz, "self-test did not reject a tampered template");
            free(tampered);
            buf_free(&out3);
            free(s3.v);
            goto fail;
        }
        free(tampered);
        buf_free(&out3);
        free(s3.v);
    }

    {
        /* Mirrors a current report: PASS_REV 58 (382 sites). */
        const char json[] =
            "{\"pass\":\"" PASS "\","
            "\"pass_rev\":58,\"counts\":{\"group_alloc\":1,\"init_group\":2,\"select\":2,"
            "\"cap_outer\":2,\"cap_inner\":2,\"fill_block\":2,\"fill_grid\":1,"
            "\"note_selection\":1,\"hide_all\":1,\"addunit_cap\":1,\"cap_local_list\":5,"
            "\"cap_copy_list\":3,\"cap_sync_add\":1,\"cap_net_recv\":1,\"cap_net_apply\":5,"
            "\"cap_net_send\":2,\"cap_select_all\":1,\"order_frame\":2,\"order_sort\":4,"
            "\"order_loop\":4,\"order_callback\":9,\"order_callback_b\":4,\"trace_evt2\":1,"
            "\"trace_lookup\":2,\"cap_group_store\":3,\"cap_add_merge\":3,"
            "\"trace_order_unit_b\":1,\"trace_order_unit_c\":1,\"trace_order_loop_b\":2,"
            "\"trace_order_loop_c\":2,\"trace_order_apply\":2,\"trace_order_exec\":2,"
            "\"trace_remove\":4,\"trace_evbirth\":1,\"trace_apply\":2,"
            "\"trace_tasknull\":1,\"trace_evinit\":1,\"trace_orderdrop\":1,"
            "\"order_obj_container\":56,\"order_msg10\":5,\"trace_order_slots\":3,"
            "\"order_group_full\":2,\"trace_evrelease\":1,\"slot_unlink\":1,"
            "\"layout\":211,\"trace_formation\":17,\"order_cursor\":0,"
            "\"formation_single\":1},"
            "\"total\":382};";
        Counts c3;

        if (json_counts_parse(json, &c3, err2, sizeof(err2)) != 0 ||
            !counts_match(&c3, expected_total)) {
            snprintf(err, errsz, "self-test coverage parser mismatch");
            goto fail;
        }
    }

    /* Regression: the third-writer fragments must move with the container.
     * PASS_REV 53 stopped at 0x6F6BB5F0, so the helper below kept the
     * twelve-slot offset and the class A array walk ended on the security
     * cookie at ebp-0x10.  PASS_REV 54 lists the fragments explicitly; the
     * standalone appender below must stay on its own frame. */
    {
        static const char b_cont[] =
            "void L_6F6BBD60(CPU *restrict c)\n"
            "{\n"
            "    wr32((c->ebp + 0xFFFFFE6Cu), c->eax); /* 6F6BBD65: mov dword ptr [ebp - 0x194], eax */\n"
            "}\n";
        Buf out = {0};
        Counts counts;
        Sites sites = {0};

        if (process_buffer(b_cont, strlen(b_cont), NULL,
                           &out, &counts, &sites, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test B continuation pass failed: %s", err2);
            ok = 0;
        } else if (counts.n[K_ORDER_OBJ_CONTAINER] != 1 ||
                   count_occurrences(out.p, out.n, "0xFFFFF8A8u") != 1 ||
                   count_occurrences(out.p, out.n, "[ebp - 0x758]") != 1 ||
                   count_occurrences(out.p, out.n, "0xFFFFFE6Cu") != 0 ||
                   count_occurrences(out.p, out.n, "[ebp - 0x194]") != 0) {
            snprintf(err, errsz, "self-test B continuation mismatch");
            ok = 0;
        }
        buf_free(&out);
        free(sites.v);
        if (!ok) {
            goto done;
        }
    }

    {
        static const char b_appender[] =
            "void L_6F6BB5F0(CPU *restrict c)\n"
            "{\n"
            "    push32(c, c->ebp);\n"
            "    c->ebp = c->esp;\n"
            "    c->esp = flags_sub(c, c->esp, 0x14u, 4);\n"
            "    wr32((c->ebp + 0xFFFFFFECu), c->eax); /* 6F6BB651: mov dword ptr [ebp - 0x14], eax */\n"
            "}\n";
        Buf out = {0};
        Counts counts;
        Sites sites = {0};

        if (process_buffer(b_appender, strlen(b_appender), NULL,
                           &out, &counts, &sites, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test B appender pass failed: %s", err2);
            ok = 0;
        } else if (counts.n[K_ORDER_OBJ_CONTAINER] != 0 ||
                   count_occurrences(out.p, out.n, "0xFFFFFFECu") != 1 ||
                   count_occurrences(out.p, out.n, "[ebp - 0x14]") != 1 ||
                   count_occurrences(out.p, out.n, "0xFFFFFA28u") != 0) {
            snprintf(err, errsz, "self-test B appender was shifted");
            ok = 0;
        }
        buf_free(&out);
        free(sites.v);
        if (!ok) {
            goto done;
        }
    }

    /* Regression: the type 0x11 handler has its own container and its own
     * constructor 0x6F6B8960.  The entry frame and container, its early
     * continuation and the constructor must move with the forty-slot
     * container; the callback append gets the cap guard; the standalone
     * appender 0x6F6B8720 stays put. */
    {
        static const char h11[] =
            "void L_6F6BB980(CPU *restrict c)\n"
            "{\n"
            "    c->esp = flags_sub_mask(c, c->esp, 0x200u, 4, 0x10u); /* 6F6BB991: sub esp, 0x200 */\n"
            "    wr32((c->ebp + 0xFFFFFE3Cu), c->ebx); /* 6F6BB9B0: mov dword ptr [ebp - 0x1c4], ebx */\n"
            "    c->ebx = c->ecx; /* 6F6BB9AE: mov ebx, ecx */\n"
            "}\n"
            "void L_6F6B8960(CPU *restrict c)\n"
            "{\n"
            "    wr32((c->esi + 0x00000028u), 0xCu); /* 6F6B89CB: mov dword ptr [esi + 0x28], 0xc */\n"
            "}\n"
            "void L_6F6B8720(CPU *restrict c)\n"
            "{\n"
            "    c->eax = rd32((c->esi + 0x0000004Cu)); /* 6F6B87A1: mov eax, dword ptr [esi + 0x4c] */\n"
            "}\n"
            "void L_6F6BBD60(CPU *restrict c)\n"
            "{\n"
            "    push32(c, GVA(0x6F6BCC40)); /* 6F6BBD71: push 0x6f6bcc40 */\n"
            "}\n"
            "void L_6F6BBEB0(CPU *restrict c)\n"
            "{\n"
            "    c->edi = rd32((c->ebx + 0x00000028u)); /* 6F6BBFB6: mov edi, dword ptr [ebx + 0x28] */\n"
            "    wr32((c->esi + 0x0000002Cu), c->eax); /* 6F6BBFCC: mov dword ptr [esi + 0x2c], eax */\n"
            "}\n";
        Buf out = {0};
        Counts counts;
        Sites sites = {0};

        if (process_buffer(h11, strlen(h11), NULL,
                           &out, &counts, &sites, err2, sizeof(err2)) != 0) {
            snprintf(err, errsz, "self-test type 0x11 pass failed: %s", err2);
            ok = 0;
        } else if (counts.n[K_TRACE_FORMATION] != 4 ||
                   counts.n[K_TRACE_ORDER_SLOTS] != 1 ||
                   counts.n[K_ORDER_OBJ_CONTAINER] != 3 ||
                   counts.n[K_ORDER_CALLBACK] != 1 ||
                   count_occurrences(out.p, out.n, "0x7C4u") != 1 ||
                   count_occurrences(out.p, out.n, "sub esp, 0x7c4") != 1 ||
                   count_occurrences(out.p, out.n, "0xFFFFF878u") != 1 ||
                   count_occurrences(out.p, out.n, "[ebp - 0x788]") != 1 ||
                   count_occurrences(out.p, out.n, "0xFFFFFE3Cu") != 0 ||
                   count_occurrences(out.p, out.n, "[ebp - 0x1c4]") != 0 ||
                   count_occurrences(out.p, out.n,
                       "wr32((c->esi + 0x00000028u), 0x28u);") != 1 ||
                   count_occurrences(out.p, out.n, "0xCu") != 0 ||
                   count_occurrences(out.p, out.n,
                       "if (c->edi >= 0x28u) {") != 1 ||
                   count_occurrences(out.p, out.n,
                       "c->esp += 4; return;") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_h11(c, 0u, c->ecx, 0u, 0u);") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_h11(c, 1u, c->esi, rd32((c->ebp + 0x00000004u)), 0u);") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_h11(c, 5u, c->esi, rd32((c->ebp + 0x00000004u)), 0u);") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_h11(c, 3u, c->ecx, c->edx, c->ebp);") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_h11(c, 4u, c->ebx, c->esi, 0u);") != 1 ||
                   count_occurrences(out.p, out.n,
                       "wc3_sel_trace_order_slots(c, 3u, c->ebx, c->esi);") != 1) {
            snprintf(err, errsz, "self-test type 0x11 trace mismatch");
            ok = 0;
        } else {
            Buf out2 = {0};
            Counts counts2;
            Sites sites2 = {0};

            if (process_buffer(out.p, out.n, NULL, &out2, &counts2, &sites2,
                               err2, sizeof(err2)) != 0) {
                snprintf(err, errsz,
                         "self-test type 0x11 second pass failed: %s", err2);
                ok = 0;
            } else if (out2.n != out.n ||
                       memcmp(out2.p, out.p, out.n) != 0 ||
                       memcmp(counts2.n, counts.n,
                              sizeof(counts.n)) != 0) {
                snprintf(err, errsz,
                         "self-test type 0x11 was not idempotent");
                ok = 0;
            }
            buf_free(&out2);
            free(sites2.v);
        }
        buf_free(&out);
        free(sites.v);
        if (!ok) {
            goto done;
        }
    }

    printf("self-test: OK (%u sites, idempotent, fail-closed)\n",
           tested_sites);
    ok = 1;
    goto done;

fail:
    ok = 0;
done:
    return ok ? 0 : -1;
}

/* ------------------------------------------------------------------ */
/* CLI                                                                 */
/* ------------------------------------------------------------------ */

static void usage(void)
{
    fprintf(stderr,
            "usage: " PASS " --lift IN --out OUT [--json REPORT] "
            "[--profile seed|closed] [--quiet]\n"
            "       " PASS " --verify-coverage @manifest [--quiet]\n"
            "       " PASS " --self-test\n");
}

int main(int argc, char **argv)
{
    const char *lift = NULL;
    const char *out = NULL;
    const char *json = NULL;
    const char *profile = NULL;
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
        } else if (strcmp(a, "--profile") == 0 && i + 1 < argc) {
            profile = argv[++i];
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
    if (run_pass(lift, out, json, profile, quiet, err, sizeof(err)) != 0) {
        fprintf(stderr, "%s: %s\n", PASS, err);
        return 1;
    }
    return 0;
}
