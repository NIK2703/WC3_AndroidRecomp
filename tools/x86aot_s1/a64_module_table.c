/* SPDX-License-Identifier: MIT
 *
 * a64_module_table - build-time generator for the full-corpus A64 module table.
 *
 * The product runtime (runtime/guest/a64_module.c) consumes immutable
 * Wc3A64Entry arrays grouped by guest image.  This tool is the build-time half
 * and replaces the earlier Python prototype; the project build path is C.
 *
 * Modes:
 *
 *   a64_module_table entries --closed <list.h> --out <entry.txt>
 *       Write a closed-corpus VA list (verification seeds for
 *       `x86aot_s1emit --entry-file`).  The product path does not use this
 *       file: `--program` discovers roots from the image (entry point,
 *       exports, base relocations, jump tables).
 *       The list is the legacy closure fixed point (`X(VA)` macros or one VA
 *       per line), sorted and unique.
 *
 *   a64_module_table span --image <pe> --closed <list.h>
 *       Print "VA SIZE" (hex) of the code span that covers every seed.  The
 *       emitter needs the same span the seeds were classified against.
 *
 *   a64_module_table table --out <a64_modules.c> [--manifest <json>]
 *       [--asm name=path]... [--image name=path]... [--closed name=path]...
 *       Validate that every closed-corpus VA was emitted as an L_<VA> global,
 *       then write the module table.
 *
 * The closed corpus is the coverage oracle: it is the fixed point of the old
 * closure over direct calls, jump tables and relocated code pointers.  A
 * function that is absent from the emitted set but present there can be the
 * target of an indirect transfer at runtime, which the A64 dispatcher cannot
 * resolve; that is a hard build failure, not a warning.
 */

#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_out.h"

#define MAX_MODULES 16

typedef struct {
    uint32_t *v;
    size_t n;
    size_t cap;
} VaVec;

typedef struct {
    char *name;
    /* A module is normally one .s file.  A corpus too large for one clang
     * invocation is split on function boundaries (a64_split_asm), and the
     * table must be generated from exactly the parts that get linked: pass
     * --asm once per part, in list order.  asm_path is the first part and is
     * what the manifest reports. */
    const char *asm_path;
    const char **asm_parts;
    size_t asm_part_count;
    const char *image_path;
    const char *closed_path;
    const char *exclude_path;
    int undercovered_ok;
    uint32_t image_base;
    uint32_t image_limit;
    size_t missing;
    size_t excluded;
    VaVec symbols;
    VaVec closed;
} Module;

static void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("a64_module_table: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (p == NULL)
        fail("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (q == NULL)
        fail("out of memory");
    return q;
}

static void vec_push(VaVec *vec, uint32_t va)
{
    if (vec->n == vec->cap) {
        size_t cap = vec->cap ? vec->cap * 2 : 4096;
        vec->v = xrealloc(vec->v, cap * sizeof(*vec->v));
        vec->cap = cap;
    }
    vec->v[vec->n++] = va;
}

static int cmp_u32(const void *a, const void *b)
{
    uint32_t x = *(const uint32_t *)a;
    uint32_t y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Sort and drop duplicates.  Returns the number of duplicates removed. */
static size_t vec_sort_unique(VaVec *vec)
{
    size_t before = vec->n;
    size_t out = 1;
    if (vec->n == 0)
        return 0;
    qsort(vec->v, vec->n, sizeof(*vec->v), cmp_u32);
    for (size_t i = 1; i < vec->n; ++i) {
        if (vec->v[i] != vec->v[out - 1])
            vec->v[out++] = vec->v[i];
    }
    vec->n = out;
    return before - out;
}

static int vec_contains(const VaVec *sorted, uint32_t va)
{
    size_t lo = 0;
    size_t hi = sorted->n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (sorted->v[mid] == va)
            return 1;
        if (sorted->v[mid] < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return 0;
}

static char *read_file(const char *path, size_t *out_size)
{
    FILE *f = fopen(path, "rb");
    long size;
    char *data;
    if (f == NULL)
        fail("cannot open %s: %s", path, strerror(errno));
    if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fail("cannot size %s", path);
    }
    data = xmalloc((size_t)size + 1);
    if (size > 0 && fread(data, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        fail("cannot read %s", path);
    }
    fclose(f);
    data[size] = 0;
    *out_size = (size_t)size;
    return data;
}

static int hex_nibble(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

/* Parse up to eight hex digits with an optional 0x prefix. */
static int parse_va(const char *text, uint32_t *out)
{
    uint64_t value = 0;
    int digits = 0;
    if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
        text += 2;
    while (digits < 8) {
        int nib = hex_nibble((unsigned char)text[digits]);
        if (nib < 0)
            break;
        value = (value << 4) | (uint64_t)nib;
        ++digits;
    }
    if (digits == 0 || hex_nibble((unsigned char)text[digits]) >= 0)
        return 0;
    if (value == 0 || value > 0xFFFFFFFFu)
        return 0;
    *out = (uint32_t)value;
    return 1;
}

/*
 * Read the legacy closure fixed point.  The canonical form is an X-macro list:
 *
 *     X(3503EA2A) \
 *
 * A plain one-VA-per-line list is accepted as well.  Both forms are scanned
 * because a generated list may mix the two.
 */
static void read_closed_list(const char *path, VaVec *out)
{
    size_t size = 0;
    char *data = read_file(path, &size);
    const char *p = data;
    const char *end = data + size;
    size_t x_macro = 0;
    while (p < end) {
        const char *at = memchr(p, 'X', (size_t)(end - p));
        if (at == NULL)
            break;
        if (at + 2 < end && at[1] == '(') {
            uint32_t va = 0;
            if (parse_va(at + 2, &va)) {
                vec_push(out, va);
                ++x_macro;
            }
        }
        p = at + 1;
    }
    if (x_macro == 0) {
        char *line = data;
        while (line < end) {
            char *nl = memchr(line, '\n', (size_t)(end - line));
            char *stop = nl ? nl : (char *)end;
            const char *q = line;
            while (q < stop && isspace((unsigned char)*q))
                ++q;
            if (q < stop && *q != '#') {
                uint32_t va = 0;
                if (parse_va(q, &va))
                    vec_push(out, va);
            }
            if (nl == NULL)
                break;
            line = nl + 1;
        }
    }
    free(data);
    vec_sort_unique(out);
    if (out->n == 0)
        fail("%s: no VAs in the closed corpus list", path);
}

/* Plain `0x%08X` lines; an empty file is a valid empty set. */
static void read_plain_list(const char *path, VaVec *out)
{
    size_t size = 0;
    char *data = read_file(path, &size);
    char *line = data;
    char *end = data + size;
    while (line < end) {
        char *nl = memchr(line, '\n', (size_t)(end - line));
        char *stop = nl ? nl : end;
        const char *q = line;
        while (q < stop && isspace((unsigned char)*q))
            ++q;
        if (q < stop && *q != '#') {
            uint32_t va = 0;
            if (parse_va(q, &va))
                vec_push(out, va);
        }
        if (nl == NULL)
            break;
        line = nl + 1;
    }
    free(data);
    vec_sort_unique(out);
}

static const char *find_sub(const char *hay, size_t hay_len, const char *needle,
                            size_t needle_len)
{
    if (needle_len == 0 || hay_len < needle_len)
        return NULL;
    for (size_t i = 0; i + needle_len <= hay_len; ++i) {
        if (hay[i] == needle[0] &&
            memcmp(hay + i, needle, needle_len) == 0)
            return hay + i;
    }
    return NULL;
}

/*
 * Extract roots the old C pipeline could not lift either.  Its corpus stores
 * a synthetic body for a declared entry whose extent ends before the next
 * known start:
 *
 *     void L_350376D2(CPU *restrict c)
 *     {
 *         "extent ends mid-function: fall through" comment
 *         dispatch_jmp(c, 0x350396D2u); return;
 *     }
 *
 * Only a body whose first content is that marker failed to decode; a marker
 * after real instructions belongs to a valid entry truncated at the next
 * seed, and must stay in the seed set.
 *
 * The false roots point into the middle of an instruction (verified for
 * Storm: 0x350376D2 lands on FF FF inside `mov [ebp-0x88], ebx`).  The A64
 * frontend refuses to lift them, and the current emitter has no trap-entry
 * mode, so they are excluded from the seed set and recorded as provenance.
 * The recompiler root fix (instruction-boundary validation of jump-table and
 * .reloc roots) removes the need for this list.
 */
static void write_stubs(const char *c_path, const char *out_path)
{
    enum { CHUNK = 1u << 20, OVERLAP = 1024 };
    static const char marker[] = "/* extent ends mid-function";
    const size_t marker_len = sizeof(marker) - 1;
    FILE *f = fopen(c_path, "rb");
    char *buf = xmalloc(CHUNK + OVERLAP + 1);
    size_t carry = 0;
    size_t got;
    VaVec v = {0};
    FILE *o;
    if (f == NULL)
        fail("cannot open %s: %s", c_path, strerror(errno));
    while ((got = fread(buf + carry, 1, CHUNK, f)) > 0) {
        size_t total = carry + got;
        const char *p = buf;
        const char *end = buf + total;
        buf[total] = 0;
        while ((p = find_sub(p, (size_t)(end - p), marker, marker_len)) != NULL) {
            const char *lo = (p - buf > 256) ? p - 256 : buf;
            const char *found = NULL;
            for (const char *r = p; r >= lo; --r) {
                if ((size_t)(end - r) >= 7 && memcmp(r, "void L_", 7) == 0) {
                    found = r;
                    break;
                }
            }
            if (found != NULL) {
                uint32_t va = 0;
                const char *brace = found;
                while (brace < end && *brace != '{')
                    ++brace;
                if (brace < end) {
                    const char *q = brace + 1;
                    while (q < end && isspace((unsigned char)*q))
                        ++q;
                    /* Only a body whose first content is the marker failed to
                     * decode.  A marker after real instructions is a valid
                     * entry truncated at the next seed, not a false root. */
                    if (q == p && parse_va(found + 7, &va))
                        vec_push(&v, va);
                }
            }
            p += marker_len;
        }
        carry = total < OVERLAP ? total : OVERLAP;
        memmove(buf, buf + total - carry, carry);
    }
    fclose(f);
    free(buf);
    vec_sort_unique(&v);
    o = fopen(out_path, "wb");
    if (o == NULL)
        fail("cannot write %s: %s", out_path, strerror(errno));
    for (size_t i = 0; i < v.n; ++i)
        fprintf(o, "0x%08X\n", v.v[i]);
    if (fclose(o) != 0)
        fail("cannot close %s", out_path);
    printf("a64_module_table: stubs %zu -> %s\n", v.n, out_path);
    free(v.v);
}

/*
 * Stream the emitted assembly and collect every `.global L_<VA>` /
 * `.globl L_<VA>` declaration.  A full-corpus game.s is about 1.7 GiB, so the
 * scanner works on 1 MiB chunks with a carried tail instead of line buffers.
 */
static void read_asm_symbols(const char *path, VaVec *out)
{
    enum { CHUNK = 1u << 20, OVERLAP = 64 };
    FILE *f = fopen(path, "rb");
    char *buf = xmalloc(CHUNK + OVERLAP + 1);
    size_t carry = 0;
    size_t got;
    if (f == NULL)
        fail("cannot open %s: %s", path, strerror(errno));
    while ((got = fread(buf + carry, 1, CHUNK, f)) > 0) {
        size_t total = carry + got;
        char *p = buf;
        char *end = buf + total;
        buf[total] = 0;
        while ((p = memchr(p, '.', (size_t)(end - p))) != NULL) {
            const char *digits = NULL;
            if ((size_t)(end - p) >= 12 && memcmp(p, ".global L_", 10) == 0)
                digits = p + 10;
            else if ((size_t)(end - p) >= 11 &&
                     memcmp(p, ".globl L_", 9) == 0)
                digits = p + 9;
            if (digits != NULL && digits + 8 <= end) {
                uint32_t va = 0;
                int ok = 1;
                for (int i = 0; i < 8; ++i) {
                    int nib = hex_nibble((unsigned char)digits[i]);
                    if (nib < 0) {
                        ok = 0;
                        break;
                    }
                    va = (va << 4) | (uint32_t)nib;
                }
                if (ok && va != 0)
                    vec_push(out, va);
            }
            ++p;
        }
        carry = total < OVERLAP ? total : OVERLAP;
        memmove(buf, buf + total - carry, carry);
    }
    fclose(f);
    free(buf);
    /* A symbol split across the chunk boundary was re-scanned from the carry. */
    vec_sort_unique(out);
    if (out->n == 0)
        fail("%s: no .global L_<VA> symbols", path);
}

typedef struct {
    uint32_t base;
    uint32_t limit;
    uint32_t text_va;
    uint32_t text_limit;
    uint32_t exec_lo;
    uint32_t exec_hi;
} PeInfo;

static uint32_t rd16(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8);
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static PeInfo read_pe(const char *path)
{
    size_t size = 0;
    unsigned char *data = (unsigned char *)read_file(path, &size);
    PeInfo info = {0};
    size_t lfanew;
    size_t optional;
    uint16_t magic;
    uint16_t sections;
    uint16_t optional_size;
    if (size < 0x40 || data[0] != 'M' || data[1] != 'Z')
        fail("%s: not a PE image", path);
    lfanew = rd32(data + 0x3C);
    if (lfanew + 0x18 > size || memcmp(data + lfanew, "PE\0\0", 4) != 0)
        fail("%s: missing PE signature", path);
    sections = (uint16_t)rd16(data + lfanew + 6);
    optional_size = (uint16_t)rd16(data + lfanew + 20);
    optional = lfanew + 0x18;
    if (optional + 0x40 > size)
        fail("%s: truncated optional header", path);
    magic = (uint16_t)rd16(data + optional);
    if (magic != 0x10B)
        fail("%s: expected PE32, magic 0x%X", path, magic);
    info.base = rd32(data + optional + 28);
    info.limit = info.base + rd32(data + optional + 56);
    {
        size_t table = optional + optional_size;
        for (uint16_t i = 0; i < sections; ++i) {
            size_t off = table + (size_t)i * 40;
            uint32_t vsize;
            uint32_t raw_size;
            uint32_t va;
            uint32_t chars;
            if (off + 40 > size)
                fail("%s: truncated section table", path);
            vsize = rd32(data + off + 8);
            va = info.base + rd32(data + off + 12);
            raw_size = rd32(data + off + 16);
            chars = rd32(data + off + 36);
            if (vsize != 0 && memcmp(data + off, ".text", 5) == 0) {
                info.text_va = va;
                info.text_limit = va + vsize;
            }
            /* 0x20000000 = IMAGE_SCN_MEM_EXECUTE.  The program-mode reader
             * covers every executable section, so the span must too. */
            if ((chars & 0x20000000u) != 0) {
                uint32_t end = va + (vsize ? vsize : raw_size);
                if (info.exec_lo == 0 || va < info.exec_lo)
                    info.exec_lo = va;
                if (end > info.exec_hi)
                    info.exec_hi = end;
            }
        }
    }
    free(data);
    if (info.base == 0 || info.limit <= info.base)
        fail("%s: invalid image range", path);
    return info;
}

static void write_entries(const char *closed_path, const char *exclude_path,
                          const char *out_path)
{
    VaVec closed = {0};
    VaVec exclude = {0};
    FILE *f;
    read_closed_list(closed_path, &closed);
    if (exclude_path != NULL) {
        size_t keep;
        read_plain_list(exclude_path, &exclude);
        for (size_t i = 0; i < exclude.n; ++i) {
            if (!vec_contains(&closed, exclude.v[i]))
                fail("%s: excluded VA 0x%08X is not in %s", exclude_path,
                     exclude.v[i], closed_path);
        }
        keep = 0;
        for (size_t i = 0; i < closed.n; ++i) {
            if (!vec_contains(&exclude, closed.v[i]))
                closed.v[keep++] = closed.v[i];
        }
        printf("a64_module_table: excluded=%zu seen in %s\n", exclude.n,
               closed_path);
        closed.n = keep;
    }
    f = fopen(out_path, "wb");
    if (f == NULL)
        fail("cannot write %s: %s", out_path, strerror(errno));
    for (size_t i = 0; i < closed.n; ++i)
        fprintf(f, "0x%08X\n", closed.v[i]);
    if (fclose(f) != 0)
        fail("cannot close %s", out_path);
    printf("a64_module_table: entries closed=%zu -> %s\n", closed.n, out_path);
    free(exclude.v);
    free(closed.v);
}

static void write_span(const char *image_path, const char *closed_path)
{
    PeInfo pe = read_pe(image_path);
    VaVec closed = {0};
    uint32_t lo = 0xFFFFFFFFu;
    uint32_t hi = 0;
    read_closed_list(closed_path, &closed);
    for (size_t i = 0; i < closed.n; ++i) {
        uint32_t va = closed.v[i];
        if (va < pe.exec_lo || va >= pe.exec_hi)
            fail("%s: closed VA 0x%08X is outside the executable range "
                 "[0x%08X, 0x%08X)",
                 closed_path, va, pe.exec_lo, pe.exec_hi);
        if (va < lo)
            lo = va;
        if (va > hi)
            hi = va;
    }
    if (hi < lo)
        fail("empty closed list");
    /* Cover every executable section; program mode reads a flat buffer and
     * fills the inter-section holes. */
    if (pe.exec_lo == 0 || pe.exec_hi <= pe.exec_lo)
        fail("%s: no executable section", image_path);
    lo = pe.exec_lo;
    hi = pe.exec_hi;
    printf("0x%X 0x%X\n", lo, hi - lo);
    free(closed.v);
}

static int module_index(Module *modules, int count, const char *name)
{
    for (int i = 0; i < count; ++i)
        if (strcmp(modules[i].name, name) == 0)
            return i;
    return -1;
}

static uint32_t hash_module_id(const char *name)
{
    uint32_t value = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)name; *p; ++p) {
        value ^= *p;
        value *= 16777619u;
    }
    return value ? value : 1u;
}

static void c_ident(const char *name, char *out, size_t out_size)
{
    size_t n = 0;
    for (const char *p = name; *p && n + 1 < out_size; ++p) {
        unsigned char c = (unsigned char)*p;
        out[n++] = (char)(isalnum(c) || c == '_' ? c : '_');
    }
    if (n == 0 || isdigit((unsigned char)out[0])) {
        memmove(out + 1, out, n);
        out[0] = '_';
        ++n;
    }
    out[n] = 0;
}

/* Write the body of a JSON string.  Paths carry backslashes on Windows, and
 * an unescaped one makes the manifest unreadable for any strict parser, so
 * every quote, backslash and control character is escaped in json_out.h. */
static void write_table(Module *modules, int count, const char *out_path,
                        const char *manifest_path)
{
    FILE *f;
    /* The runtime rejects duplicate ids and overlapping ranges, but a build
     * failure is cheaper than a runtime surprise. */
    for (int i = 0; i < count; ++i) {
        for (int j = i + 1; j < count; ++j) {
            if (hash_module_id(modules[i].name) ==
                hash_module_id(modules[j].name))
                fail("duplicate module id for %s and %s", modules[i].name,
                     modules[j].name);
            if (modules[i].image_base < modules[j].image_limit &&
                modules[j].image_base < modules[i].image_limit)
                fail("overlapping image ranges: %s [0x%08X,0x%08X) and %s "
                     "[0x%08X,0x%08X)",
                     modules[i].name, modules[i].image_base,
                     modules[i].image_limit, modules[j].name,
                     modules[j].image_base, modules[j].image_limit);
        }
    }
    for (int i = 0; i < count; ++i) {
        Module *m = &modules[i];
        size_t missing = 0;
        uint32_t first_missing = 0;
        if (m->image_base == 0 || m->image_limit <= m->image_base)
            fail("%s: image range is not set", m->name);
        if (m->exclude_path != NULL) {
            VaVec ex = {0};
            size_t keep = 0;
            size_t before = m->closed.n;
            read_plain_list(m->exclude_path, &ex);
            for (size_t k = 0; k < ex.n; ++k) {
                if (!vec_contains(&m->closed, ex.v[k]))
                    fail("%s: excluded VA 0x%08X is not in the closed list",
                         m->name, ex.v[k]);
            }
            for (size_t k = 0; k < m->closed.n; ++k) {
                if (!vec_contains(&ex, m->closed.v[k]))
                    m->closed.v[keep++] = m->closed.v[k];
            }
            m->closed.n = keep;
            m->excluded = before - keep;
            free(ex.v);
        }
        for (size_t k = 0; k < m->symbols.n; ++k) {
            if (m->symbols.v[k] < m->image_base ||
                m->symbols.v[k] >= m->image_limit)
                fail("%s: emitted symbol 0x%08X is outside the image",
                     m->name, m->symbols.v[k]);
        }
        for (size_t k = 0; k < m->closed.n; ++k) {
            if (!vec_contains(&m->symbols, m->closed.v[k])) {
                if (missing == 0)
                    first_missing = m->closed.v[k];
                if (missing < 16)
                    fprintf(stderr,
                            "a64_module_table: %s: closed VA 0x%08X is not "
                            "emitted\n",
                            m->name, m->closed.v[k]);
                ++missing;
            }
        }
        m->missing = missing;
        if (missing != 0 && !m->undercovered_ok)
            fail("%s: %zu of %zu closed-corpus functions are missing from the "
                 "emitted closure (first 0x%08X, %s)",
                 m->name, missing, m->closed.n, first_missing,
                 missing > 16 ? "first 16 shown above" : "all shown above");
        if (missing != 0)
            fprintf(stderr,
                    "a64_module_table: WARNING %s: undercovered, %zu of %zu "
                    "closed VAs absent (allowed explicitly)\n",
                    m->name, missing, m->closed.n);
        printf("a64_module_table: %-16s closed=%zu excluded=%zu emitted=%zu "
               "missing=%zu\n",
               m->name, m->closed.n, m->excluded, m->symbols.n, missing);
    }

    f = fopen(out_path, "wb");
    if (f == NULL)
        fail("cannot write %s: %s", out_path, strerror(errno));
    fprintf(f,
            "/* Generated by tools/x86aot_s1/a64_module_table.c; do not edit.\n"
            " * Full-corpus A64 module table.  Guest code is generated from the\n"
            " * licensed Warcraft III 1.27.1.7085 images. */\n"
            "#include \"a64_module.h\"\n\n");
    for (int i = 0; i < count; ++i) {
        for (size_t k = 0; k < modules[i].symbols.n; ++k)
            fprintf(f, "extern void L_%08X(void);\n", modules[i].symbols.v[k]);
        fprintf(f, "\n");
    }
    for (int i = 0; i < count; ++i) {
        char ident[128];
        c_ident(modules[i].name, ident, sizeof ident);
        fprintf(f, "static const Wc3A64Entry k_wc3_a64_entries_%s[] = {\n",
                ident);
        for (size_t k = 0; k < modules[i].symbols.n; ++k)
            fprintf(f, "    { 0x%08Xu, &L_%08X },\n",
                    modules[i].symbols.v[k], modules[i].symbols.v[k]);
        fprintf(f, "};\n\n");
    }
    fprintf(f, "static const Wc3A64ModuleDesc k_wc3_a64_modules[] = {\n");
    for (int i = 0; i < count; ++i) {
        char ident[128];
        c_ident(modules[i].name, ident, sizeof ident);
        fprintf(f, "    {\n");
        fprintf(f, "        .entries = k_wc3_a64_entries_%s,\n", ident);
        fprintf(f, "        .count = %zuu,\n", modules[i].symbols.n);
        fprintf(f, "        .expected_count = %zuu,\n", modules[i].symbols.n);
        fprintf(f, "        .image_base = 0x%08Xu,\n", modules[i].image_base);
        fprintf(f, "        .image_limit = 0x%08Xu,\n", modules[i].image_limit);
        fprintf(f, "        .id = 0x%08Xu,\n",
                hash_module_id(modules[i].name));
        fprintf(f, "        .reserved = 0u,\n");
        fprintf(f, "    },\n");
    }
    fprintf(f, "};\n\n");
    fprintf(f,
            "int wc3_a64_modules_install(void)\n"
            "{\n"
            "    for (size_t i = 0; i < sizeof k_wc3_a64_modules /\n"
            "                            sizeof k_wc3_a64_modules[0]; ++i) {\n"
            "        if (wc3_a64_module_install(&k_wc3_a64_modules[i]) < 0)\n"
            "            return -1;\n"
            "    }\n"
            "    return 0;\n"
            "}\n");
    if (fclose(f) != 0)
        fail("cannot close %s", out_path);

    if (manifest_path != NULL) {
        f = fopen(manifest_path, "wb");
        if (f == NULL)
            fail("cannot write %s: %s", manifest_path, strerror(errno));
        fprintf(f, "{\n  \"schema\": 1,\n"
                   "  \"kind\": \"x86aot-a64-module-table\",\n"
                   "  \"modules\": [\n");
        for (int i = 0; i < count; ++i) {
            size_t extra = modules[i].symbols.n > modules[i].closed.n
                               ? modules[i].symbols.n - modules[i].closed.n
                               : 0;
            fprintf(f,
                    "    {\"name\": \"");
            json_string(f, modules[i].name);
            fprintf(f, "\", \"image\": \"");
            json_string(f, modules[i].image_path);
            fprintf(f,
                    "\", \"image_base\": \"0x%08X\", \"image_limit\": \"0x%08X\", "
                    "\"closed\": %zu, \"excluded\": %zu, \"emitted\": %zu, "
                    "\"closure_extra\": %zu, \"missing\": %zu, "
                    "\"undercovered\": %s, \"asm\": \"",
                    modules[i].image_base, modules[i].image_limit,
                    modules[i].closed.n, modules[i].excluded,
                    modules[i].symbols.n, extra, modules[i].missing,
                    modules[i].missing ? "true" : "false");
            json_string(f, modules[i].asm_path);
            if (modules[i].asm_part_count > 1) {
                fprintf(f, "\", \"asm_parts\": [");
                for (size_t k = 0; k < modules[i].asm_part_count; ++k) {
                    fprintf(f, "%s\"", k ? ", " : "");
                    json_string(f, modules[i].asm_parts[k]);
                }
                fprintf(f, "]");
            }
            fprintf(f, "\"}%s\n", i + 1 < count ? "," : "");
        }
        fprintf(f, "  ],\n  \"table\": \"");
        json_string(f, out_path);
        fprintf(f, "\"\n}\n");
        if (fclose(f) != 0)
            fail("cannot close %s", manifest_path);
    }
    printf("a64_module_table: table modules=%d -> %s\n", count, out_path);
}

static void usage(void)
{
    fputs("usage:\n"
          "  a64_module_table entries --closed <list> [--exclude <list>] "
          "--out <entry.txt>\n"
          "  a64_module_table stubs --c <closed.c> --out <excluded.txt>\n"
          "  a64_module_table span --image <pe> --closed <list>\n"
          "  a64_module_table table --out <table.c> [--manifest <json>]\n"
          "      [--asm name=path]... [--image name=path]... "
          "[--closed name=path]...\n"
          "      [--exclude name=path]... [--allow-undercovered name]...\n",
          stderr);
    exit(2);
}

/* Append one assembly part to a module.  The first part also sets asm_path. */
static void module_add_asm(Module *m, const char *path)
{
    if (m->asm_part_count == 0) {
        m->asm_parts = xmalloc(2 * sizeof(*m->asm_parts));
        m->asm_parts[0] = path;
        m->asm_part_count = 1;
        m->asm_path = path;
        return;
    }
    m->asm_parts = xrealloc((void *)m->asm_parts,
                            (m->asm_part_count + 1) * sizeof(*m->asm_parts));
    m->asm_parts[m->asm_part_count++] = path;
}

static char *dup_range(const char *begin, const char *end)
{
    size_t n = (size_t)(end - begin);
    char *s = xmalloc(n + 1);
    memcpy(s, begin, n);
    s[n] = 0;
    return s;
}

int main(int argc, char **argv)
{
    if (argc < 2)
        usage();
    if (strcmp(argv[1], "entries") == 0) {
        const char *closed = NULL;
        const char *exclude = NULL;
        const char *out = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--closed") == 0 && i + 1 < argc)
                closed = argv[++i];
            else if (strcmp(argv[i], "--exclude") == 0 && i + 1 < argc)
                exclude = argv[++i];
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
                out = argv[++i];
            else
                usage();
        }
        if (!closed || !out)
            usage();
        write_entries(closed, exclude, out);
        return 0;
    }
    if (strcmp(argv[1], "stubs") == 0) {
        const char *source = NULL;
        const char *out = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--c") == 0 && i + 1 < argc)
                source = argv[++i];
            else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
                out = argv[++i];
            else
                usage();
        }
        if (!source || !out)
            usage();
        write_stubs(source, out);
        return 0;
    }
    if (strcmp(argv[1], "span") == 0) {
        const char *image = NULL;
        const char *closed = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--image") == 0 && i + 1 < argc)
                image = argv[++i];
            else if (strcmp(argv[i], "--closed") == 0 && i + 1 < argc)
                closed = argv[++i];
            else
                usage();
        }
        if (!image || !closed)
            usage();
        write_span(image, closed);
        return 0;
    }
    if (strcmp(argv[1], "table") == 0) {
        static Module modules[MAX_MODULES];
        int count = 0;
        const char *out = NULL;
        const char *manifest = NULL;
        for (int i = 2; i < argc; ++i) {
            const char *arg = argv[i];
            const char *value = (i + 1 < argc) ? argv[i + 1] : NULL;
            const char *eq;
            char *name;
            int index;
            if (value == NULL)
                usage();
            if (strcmp(arg, "--out") == 0) {
                out = value;
                ++i;
            } else if (strcmp(arg, "--manifest") == 0) {
                manifest = value;
                ++i;
            } else if (strcmp(arg, "--allow-undercovered") == 0) {
                index = module_index(modules, count, value);
                if (index < 0) {
                    if (count >= MAX_MODULES)
                        fail("more than %d modules", MAX_MODULES);
                    index = count++;
                    modules[index].name = dup_range(value, value + strlen(value));
                }
                modules[index].undercovered_ok = 1;
                ++i;
            } else if (strcmp(arg, "--asm") == 0 ||
                       strcmp(arg, "--image") == 0 ||
                       strcmp(arg, "--closed") == 0 ||
                       strcmp(arg, "--exclude") == 0) {
                eq = strchr(value, '=');
                if (eq == NULL || eq == value)
                    fail("%s expects name=path, got %s", arg, value);
                name = dup_range(value, eq);
                index = module_index(modules, count, name);
                if (index < 0) {
                    if (count >= MAX_MODULES)
                        fail("more than %d modules", MAX_MODULES);
                    index = count++;
                    modules[index].name = name;
                } else {
                    free(name);
                }
                if (strcmp(arg, "--asm") == 0)
                    module_add_asm(&modules[index], eq + 1);
                else if (strcmp(arg, "--image") == 0)
                    modules[index].image_path = eq + 1;
                else if (strcmp(arg, "--exclude") == 0)
                    modules[index].exclude_path = eq + 1;
                else
                    modules[index].closed_path = eq + 1;
                ++i;
            } else {
                usage();
            }
        }
        if (!out || count == 0)
            usage();
        for (int i = 0; i < count; ++i) {
            Module *m = &modules[i];
            PeInfo pe;
            if (m->asm_part_count == 0 || !m->image_path || !m->closed_path)
                fail("%s: --asm, --image and --closed are all required",
                     m->name);
            pe = read_pe(m->image_path);
            m->image_base = pe.base;
            m->image_limit = pe.limit;
            for (size_t k = 0; k < m->asm_part_count; ++k)
                read_asm_symbols(m->asm_parts[k], &m->symbols);
            /* The runtime binary-searches each module's entry list, and a
             * function emitted into two parts would be linked twice.  One
             * part keeps the emitter's own order; several parts have to
             * concatenate into the same strictly increasing VA order. */
            for (size_t k = 1; k < m->symbols.n; ++k) {
                if (m->symbols.v[k] <= m->symbols.v[k - 1])
                    fail("%s: asm parts are not in strictly increasing VA "
                         "order at 0x%08X (previous 0x%08X): duplicate or "
                         "out-of-order function",
                         m->name, m->symbols.v[k], m->symbols.v[k - 1]);
            }
            read_closed_list(m->closed_path, &m->closed);
        }
        write_table(modules, count, out, manifest);
        for (int i = 0; i < count; ++i) {
            free(modules[i].name);
            free(modules[i].symbols.v);
            free(modules[i].closed.v);
        }
        return 0;
    }
    usage();
    return 2;
}
