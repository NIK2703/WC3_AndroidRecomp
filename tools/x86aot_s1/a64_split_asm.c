/*
 * Split one emitted A64 assembly file into parts at whole-function
 * boundaries.
 *
 * The textual backend emits one translation unit per image.  For game.dll
 * that unit is about 1.05 GiB with 253 052 functions, and the NDK clang
 * integrated assembler needs more memory than a 16 GiB host has: the only
 * way to build the product on that host is to assemble the same code as
 * several smaller translation units, and smaller units also let ninja run
 * them in parallel.
 *
 * The split is byte preserving.  Nothing inside a function is rewritten: the
 * file is cut only in front of a `    .global L_<VA>` line and each part
 * repeats the original file header (comments, `.text`, `.p2align 2`).
 * A function is never split, so a part may exceed --max-bytes by the size of
 * its last function.
 * `verify` proves that the parts, in list order and each without its repeated
 * header, are byte identical to the input and cover it completely.
 *
 * Usage:
 *   a64_split_asm split --in <file.s> --out-dir <dir> --base <name>
 *                       --max-bytes <N> [--manifest <json>] [--list <txt>]
 *   a64_split_asm verify --in <file.s> --list <txt>
 *
 * Exit codes: 0 success, 1 failure, 2 usage.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "json_out.h"
#include "sha256.h"

#define LINE_CAP 4096
#define GLOBAL_PREFIX "    .global L_"
#define GLOBAL_PREFIX_LEN (sizeof GLOBAL_PREFIX - 1)

static void fail(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("a64_split_asm: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void usage(void)
{
    fputs("usage:\n"
          "  a64_split_asm split --in <file.s> --out-dir <dir> --base <name>\n"
          "                      --max-bytes <N> [--manifest <json>] "
          "[--list <txt>]\n"
          "  a64_split_asm verify --in <file.s> --list <txt>\n",
          stderr);
    exit(2);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (p == NULL)
        fail("out of memory");
    return p;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *out = xmalloc(n);
    memcpy(out, s, n);
    return out;
}

static char *join_path(const char *dir, const char *name)
{
    size_t d = strlen(dir);
    size_t n = strlen(name);
    int needs = d > 0 && dir[d - 1] != '/' && dir[d - 1] != '\\';
    char sep = strchr(dir, '\\') != NULL ? '\\' : '/';
    char *out = xmalloc(d + (size_t)needs + n + 1);
    memcpy(out, dir, d);
    if (needs)
        out[d] = sep;
    memcpy(out + d + (size_t)needs, name, n + 1);
    return out;
}

/* One line of the input, copied verbatim.  Instructions and directives are
 * far shorter than LINE_CAP; a longer line is reported instead of being cut,
 * because a silent cut would stop the byte-for-byte guarantee. */
typedef struct {
    char data[LINE_CAP];
    size_t len;
} Line;

static int read_line(FILE *f, Line *line)
{
    if (fgets(line->data, (int)sizeof line->data, f) == NULL)
        return 0;
    line->len = strlen(line->data);
    if (line->len + 1 == sizeof line->data && line->data[line->len - 1] != '\n') {
        int next = fgetc(f);
        if (next != EOF) {
            int c = next;
            while (c != EOF && c != '\n')
                c = fgetc(f);
            fail("input line is longer than %d bytes", LINE_CAP - 1);
        }
    }
    return 1;
}

static int is_global(const Line *line)
{
    return line->len >= GLOBAL_PREFIX_LEN &&
           memcmp(line->data, GLOBAL_PREFIX, GLOBAL_PREFIX_LEN) == 0;
}

/* Read everything before the first function: those bytes become the per-part
 * header.  The first function line is returned in `first` and not consumed
 * from the caller's point of view. */
static void read_header(FILE *in, Line *first, char *header,
                        size_t *header_len)
{
    Line line;
    *header_len = 0;
    for (;;) {
        if (!read_line(in, &line))
            fail("input contains no %s line", GLOBAL_PREFIX);
        if (is_global(&line))
            break;
        if (*header_len + line.len > LINE_CAP)
            fail("input header is larger than %d bytes", LINE_CAP);
        memcpy(header + *header_len, line.data, line.len);
        *header_len += line.len;
    }
    *first = line;
}

/* ------------------------------------------------------------------ split */

typedef struct {
    char *path;
    uint64_t bytes;
    unsigned long functions;
    char sha[65];
} Part;

typedef struct {
    char *in_path;
    uint64_t in_bytes;
    char in_sha[65];
    uint64_t header_bytes;
    uint64_t max_bytes;
    Part *parts;
    size_t count;
    size_t cap;
} Manifest;

static void manifest_add(Manifest *m, char *path, uint64_t bytes,
                         unsigned long functions, const char *sha)
{
    if (m->count == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 16;
        m->parts = realloc(m->parts, m->cap * sizeof(Part));
        if (m->parts == NULL)
            fail("out of memory");
    }
    m->parts[m->count].path = path;
    m->parts[m->count].bytes = bytes;
    m->parts[m->count].functions = functions;
    memcpy(m->parts[m->count].sha, sha, sizeof m->parts[m->count].sha);
    ++m->count;
}

static void write_manifest(const Manifest *m, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        fail("cannot write %s: %s", path, strerror(errno));
    fprintf(f, "{\n  \"schema\": 1,\n  \"kind\": \"x86aot-a64-asm-split\",\n"
               "  \"max_bytes\": %llu,\n  \"input\": {\"path\": \"",
            (unsigned long long)m->max_bytes);
    json_string(f, m->in_path);
    fprintf(f, "\", \"bytes\": %llu, \"header_bytes\": %llu, \"sha256\": "
               "\"%s\"},\n  \"parts\": [\n",
            (unsigned long long)m->in_bytes,
            (unsigned long long)m->header_bytes, m->in_sha);
    for (size_t i = 0; i < m->count; ++i) {
        fprintf(f, "    {\"path\": \"");
        json_string(f, m->parts[i].path);
        fprintf(f, "\", \"bytes\": %llu, \"functions\": %lu, \"sha256\": "
                   "\"%s\"}%s\n",
                (unsigned long long)m->parts[i].bytes,
                m->parts[i].functions, m->parts[i].sha,
                i + 1 < m->count ? "," : "");
    }
    fprintf(f, "  ]\n}\n");
    if (fclose(f) != 0)
        fail("cannot close %s: %s", path, strerror(errno));
}

static void write_list(const Manifest *m, const char *path)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL)
        fail("cannot write %s: %s", path, strerror(errno));
    for (size_t i = 0; i < m->count; ++i)
        fprintf(f, "%s\n", m->parts[i].path);
    if (fclose(f) != 0)
        fail("cannot close %s: %s", path, strerror(errno));
}

static unsigned long do_split(const char *in_path, const char *out_dir,
                              const char *base, uint64_t max_bytes,
                              const char *manifest_path, const char *list_path)
{
    FILE *in = fopen(in_path, "rb");
    if (in == NULL)
        fail("cannot read %s: %s", in_path, strerror(errno));

    char header[LINE_CAP];
    size_t header_len = 0;
    Line line;
    read_header(in, &line, header, &header_len);

    sha256_ctx in_hash;
    sha256_init(&in_hash);
    sha256_update(&in_hash, header, header_len);

    Manifest m;
    memset(&m, 0, sizeof m);
    m.in_path = xstrdup(in_path);
    m.header_bytes = header_len;
    m.max_bytes = max_bytes;

    uint64_t in_bytes = header_len;
    unsigned long total_functions = 0;

    FILE *out = NULL;
    char *out_path = NULL;
    sha256_ctx part_hash;
    uint64_t part_bytes = 0;
    unsigned long part_functions = 0;
    size_t index = 0;

    for (;;) {
        int global = is_global(&line);
        if (out != NULL && global && part_functions > 0 &&
            part_bytes + line.len > max_bytes) {
            unsigned char digest[32];
            char hex[65];
            sha256_final(&part_hash, digest);
            sha256_hex(digest, hex);
            if (fclose(out) != 0)
                fail("cannot close %s: %s", out_path, strerror(errno));
            manifest_add(&m, out_path, part_bytes, part_functions, hex);
            total_functions += part_functions;
            out = NULL;
            out_path = NULL;
        }
        if (out == NULL) {
            char name[96];
            snprintf(name, sizeof name, "%s.%02zu.s", base, index++);
            out_path = join_path(out_dir, name);
            out = fopen(out_path, "wb");
            if (out == NULL)
                fail("cannot write %s: %s", out_path, strerror(errno));
            sha256_init(&part_hash);
            part_bytes = 0;
            part_functions = 0;
            if (header_len != 0) {
                if (fwrite(header, 1, header_len, out) != header_len)
                    fail("cannot write %s: %s", out_path,
                         strerror(errno));
                sha256_update(&part_hash, header, header_len);
                part_bytes += header_len;
            }
        }

        in_bytes += line.len;
        sha256_update(&in_hash, line.data, line.len);
        if (global)
            ++part_functions;
        if (fwrite(line.data, 1, line.len, out) != line.len)
            fail("cannot write %s: %s", out_path, strerror(errno));
        sha256_update(&part_hash, line.data, line.len);
        part_bytes += line.len;

        if (!read_line(in, &line))
            break;
    }

    {
        unsigned char digest[32];
        char hex[65];
        sha256_final(&part_hash, digest);
        sha256_hex(digest, hex);
        if (fclose(out) != 0)
            fail("cannot close %s: %s", out_path, strerror(errno));
        manifest_add(&m, out_path, part_bytes, part_functions, hex);
        total_functions += part_functions;
    }

    if (fclose(in) != 0)
        fail("cannot close %s: %s", in_path, strerror(errno));

    {
        unsigned char digest[32];
        sha256_final(&in_hash, digest);
        sha256_hex(digest, m.in_sha);
        m.in_bytes = in_bytes;
    }

    uint64_t part_sum = 0;
    for (size_t i = 0; i < m.count; ++i)
        part_sum += m.parts[i].bytes;
    if (part_sum != in_bytes + (uint64_t)(m.count - 1) * header_len)
        fail("split lost bytes: parts %llu, input %llu, header %llu",
             (unsigned long long)part_sum, (unsigned long long)in_bytes,
             (unsigned long long)header_len);

    if (list_path != NULL)
        write_list(&m, list_path);
    if (manifest_path != NULL)
        write_manifest(&m, manifest_path);

    printf("a64_split_asm: split %s (%llu bytes, %lu functions, sha256 %s) "
           "into %zu part(s) of about %llu bytes\n",
           in_path, (unsigned long long)in_bytes, total_functions, m.in_sha,
           m.count, (unsigned long long)max_bytes);
    for (size_t i = 0; i < m.count; ++i)
        printf("  %-44s %10llu bytes %8lu functions\n", m.parts[i].path,
               (unsigned long long)m.parts[i].bytes, m.parts[i].functions);

    for (size_t i = 0; i < m.count; ++i)
        free(m.parts[i].path);
    free(m.parts);
    free(m.in_path);
    return total_functions;
}

/* ----------------------------------------------------------------- verify */

static void do_verify(const char *in_path, const char *list_path)
{
    FILE *in = fopen(in_path, "rb");
    if (in == NULL)
        fail("cannot read %s: %s", in_path, strerror(errno));
    char header[LINE_CAP];
    size_t header_len = 0;
    Line first;
    read_header(in, &first, header, &header_len);
    if (fseek(in, (long)header_len, SEEK_SET) != 0)
        fail("cannot seek in %s", in_path);

    sha256_ctx hash;
    sha256_init(&hash);
    sha256_update(&hash, header, header_len);

    FILE *list = fopen(list_path, "rb");
    if (list == NULL)
        fail("cannot read %s: %s", list_path, strerror(errno));

    unsigned long total = 0;
    size_t parts = 0;
    uint64_t in_bytes = header_len;
    char path[LINE_CAP];
    while (fgets(path, sizeof path, list) != NULL) {
        size_t n = strlen(path);
        while (n > 0 && (path[n - 1] == '\n' || path[n - 1] == '\r'))
            path[--n] = 0;
        if (n == 0)
            continue;
        FILE *part = fopen(path, "rb");
        if (part == NULL)
            fail("cannot read %s: %s", path, strerror(errno));
        char got[LINE_CAP];
        if (fread(got, 1, header_len, part) != header_len)
            fail("%s is shorter than the repeated header", path);
        if (memcmp(got, header, header_len) != 0)
            fail("%s does not start with the input header", path);
        Line line;
        while (read_line(part, &line)) {
            char cmp[LINE_CAP];
            if (fread(cmp, 1, line.len, in) != line.len)
                fail("%s: the input ends before this part does", path);
            if (memcmp(cmp, line.data, line.len) != 0)
                fail("%s: bytes differ from the input", path);
            sha256_update(&hash, line.data, line.len);
            in_bytes += line.len;
            if (is_global(&line))
                ++total;
        }
        if (fclose(part) != 0)
            fail("cannot close %s: %s", path, strerror(errno));
        ++parts;
    }
    if (fclose(list) != 0)
        fail("cannot close %s: %s", list_path, strerror(errno));

    int extra = fgetc(in);
    if (extra != EOF)
        fail("the parts do not cover the whole input");
    if (fclose(in) != 0)
        fail("cannot close %s: %s", in_path, strerror(errno));

    unsigned char digest[32];
    char hex[65];
    sha256_final(&hash, digest);
    sha256_hex(digest, hex);
    printf("a64_split_asm: verified %zu part(s), %lu functions, %llu input "
           "bytes, sha256 %s\n",
           parts, total, (unsigned long long)in_bytes, hex);
}

int main(int argc, char **argv)
{
    if (argc < 2)
        usage();
    if (strcmp(argv[1], "split") == 0) {
        const char *in_path = NULL;
        const char *out_dir = NULL;
        const char *base = NULL;
        const char *manifest = NULL;
        const char *list = NULL;
        uint64_t max_bytes = 0;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--in") == 0 && i + 1 < argc)
                in_path = argv[++i];
            else if (strcmp(argv[i], "--out-dir") == 0 && i + 1 < argc)
                out_dir = argv[++i];
            else if (strcmp(argv[i], "--base") == 0 && i + 1 < argc)
                base = argv[++i];
            else if (strcmp(argv[i], "--manifest") == 0 && i + 1 < argc)
                manifest = argv[++i];
            else if (strcmp(argv[i], "--list") == 0 && i + 1 < argc)
                list = argv[++i];
            else if (strcmp(argv[i], "--max-bytes") == 0 && i + 1 < argc)
                max_bytes = strtoull(argv[++i], NULL, 10);
            else
                usage();
        }
        if (in_path == NULL || out_dir == NULL || base == NULL ||
            max_bytes < 64)
            usage();
        do_split(in_path, out_dir, base, max_bytes, manifest, list);
        return 0;
    }
    if (strcmp(argv[1], "verify") == 0) {
        const char *in_path = NULL;
        const char *list = NULL;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "--in") == 0 && i + 1 < argc)
                in_path = argv[++i];
            else if (strcmp(argv[i], "--list") == 0 && i + 1 < argc)
                list = argv[++i];
            else
                usage();
        }
        if (in_path == NULL || list == NULL)
            usage();
        do_verify(in_path, list);
        return 0;
    }
    usage();
    return 2;
}
