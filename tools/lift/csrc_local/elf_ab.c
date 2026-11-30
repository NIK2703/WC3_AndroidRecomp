/* elf_ab.c - stable A/B measurement for arm64 ELF objects and libraries.
 *
 * Why this exists
 * ---------------
 * Recompiler work is always an A/B question: did a LiftPass or call-frame
 * change reduce generated code, and did it move code into helpers or unwind
 * metadata?  ad-hoc dir sizes and llvm-size output are easy to compare
 * incorrectly.  This tool reads two directories (or two files), aggregates
 * arm64 ELF sections and STT_FUNC symbols, and reports:
 *
 *   .text*        executable sections (the actual generated code)
 *   .eh_frame*    unwind metadata
 *   .rodata*      read-only data
 *   .data*        writable data
 *   .bss*         zero-filled data
 *   total         the sum above
 *
 * It also reports per-file deltas, function-level deltas, and can fail a
 * build/test step when text or total growth exceeds a declared threshold.
 * Object files are expected to be arm64 ELF64 produced by the NDK; the parser
 * is deliberately self-contained and has no libelf/capstone dependency.
 *
 * Usage:
 *   elf_ab --a PATH --b PATH [--ext .o] [--top N]
 *          [--json FILE] [--csv FILE] [--quiet]
 *          [--fail-on-text-growth] [--max-text-growth BYTES]
 *          [--max-total-growth BYTES]
 *   elf_ab --self-test
 *
 * PATH may be a directory scanned recursively or one file.  Directories are
 * compared by relative path; each file must have the same relative key in A
 * and B unless it is reported as missing/extra.
 *
 * Exit codes: 0 success, 1 threshold exceeded, 2 usage or parse error.
 */
#include "dirwalk.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define ELF_HDR_SIZE 64u
#define ELF_SHDR_SIZE 64u
#define ELF_SYM_SIZE 24u
#define SHF_EXECINSTR 0x4u
#define SHT_SYMTAB 2u
#define SHT_STRTAB 3u
#define SHT_NOBITS 8u
#define SHT_DYNSYM 11u
#define STT_FUNC 2u
#define SHN_UNDEF 0u

typedef struct {
    char *name;
    uint64_t size;
} Func;

typedef struct {
    char *key;
    uint64_t text;
    uint64_t eh_frame;
    uint64_t rodata;
    uint64_t data;
    uint64_t bss;
    Func *funcs;
    size_t nfuncs;
    size_t fcap;
    uint64_t func_bytes;
} FileStats;

typedef struct {
    FileStats *v;
    size_t n;
    size_t cap;
} FileSet;

typedef struct {
    uint64_t text;
    uint64_t eh_frame;
    uint64_t rodata;
    uint64_t data;
    uint64_t bss;
    uint64_t total;
    uint64_t func_bytes;
    uint64_t func_count;
    uint64_t files;
} Totals;

typedef struct {
    char *key;
    uint64_t a;
    uint64_t b;
    int64_t delta;
} Delta;

typedef struct {
    Delta *v;
    size_t n;
    size_t cap;
} DeltaVec;

typedef struct {
    char *key;
    uint64_t size;
} FuncRec;

typedef struct {
    FuncRec *v;
    size_t n;
    size_t cap;
} FuncRecVec;

typedef struct {
    char root[DIR_MAX_PATH];
    size_t root_len;
    const char *ext;
    FileSet *out;
} WalkCtx;

typedef struct {
    const unsigned char *buf;
    size_t size;
} ElfView;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("elf_ab: ", stderr);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(2);
}

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s) + 1;
    char *p = (char *)xmalloc(n);
    memcpy(p, s, n);
    return p;
}

static char *xasprintf(const char *a, const char *b, const char *c)
{
    size_t na = strlen(a), nb = strlen(b), nc = strlen(c);
    char *p = (char *)xmalloc(na + nb + nc + 1);
    memcpy(p, a, na);
    memcpy(p + na, b, nb);
    memcpy(p + na + nb, c, nc);
    p[na + nb + nc] = 0;
    return p;
}

static uint16_t get16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t get32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t get64(const unsigned char *p)
{
    return (uint64_t)get32(p) | ((uint64_t)get32(p + 4) << 32);
}

static size_t bounded_strlen(const char *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        if (!p[i]) return i;
    return n;
}

static void add_func(FileStats *fs, const char *name, uint64_t size)
{
    if (fs->nfuncs == fs->fcap) {
        fs->fcap = fs->fcap ? fs->fcap * 2 : 32;
        fs->funcs = (Func *)xrealloc(fs->funcs,
                                     fs->fcap * sizeof *fs->funcs);
    }
    fs->funcs[fs->nfuncs].name = xstrdup(name);
    fs->funcs[fs->nfuncs].size = size;
    fs->nfuncs++;
}

static int cmp_func(const void *a, const void *b)
{
    return strcmp(((const Func *)a)->name, ((const Func *)b)->name);
}

static void sort_and_dedup_funcs(FileStats *fs)
{
    size_t i, w = 0;

    qsort(fs->funcs, fs->nfuncs, sizeof *fs->funcs, cmp_func);
    for (i = 0; i < fs->nfuncs; i++) {
        if (w && strcmp(fs->funcs[w - 1].name, fs->funcs[i].name) == 0) {
            if (fs->funcs[i].size > fs->funcs[w - 1].size)
                fs->funcs[w - 1].size = fs->funcs[i].size;
            free(fs->funcs[i].name);
            continue;
        }
        if (w != i) fs->funcs[w] = fs->funcs[i];
        w++;
    }
    fs->nfuncs = w;
    fs->func_bytes = 0;
    for (i = 0; i < fs->nfuncs; i++) fs->func_bytes += fs->funcs[i].size;
}

static void file_stats_free(FileStats *fs)
{
    size_t i;
    free(fs->key);
    for (i = 0; i < fs->nfuncs; i++) free(fs->funcs[i].name);
    free(fs->funcs);
    memset(fs, 0, sizeof *fs);
}

static int read_whole_file(const char *path, unsigned char **out, size_t *out_n)
{
    FILE *f = fopen(path, "rb");
    long n;
    unsigned char *p;
    if (!f) {
        fprintf(stderr, "elf_ab: cannot open %s\n", path);
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (n = ftell(f)) < 0 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        fprintf(stderr, "elf_ab: cannot size %s\n", path);
        return -1;
    }
    if ((unsigned long)n > (unsigned long)((size_t)-1)) {
        fclose(f);
        fprintf(stderr, "elf_ab: file too large: %s\n", path);
        return -1;
    }
    p = (unsigned char *)xmalloc((size_t)n ? (size_t)n : 1u);
    if ((size_t)n && fread(p, 1, (size_t)n, f) != (size_t)n) {
        fclose(f);
        free(p);
        fprintf(stderr, "elf_ab: short read: %s\n", path);
        return -1;
    }
    fclose(f);
    *out = p;
    *out_n = (size_t)n;
    return 0;
}

static const char *section_name(const ElfView *v, uint64_t shstr_off,
                                uint64_t shstr_size, uint32_t name_off)
{
    const char *p;
    size_t n;
    if (name_off >= shstr_size || shstr_off + name_off >= v->size) return "";
    p = (const char *)v->buf + shstr_off + name_off;
    n = (size_t)(shstr_size - name_off);
    if (bounded_strlen(p, n) == n) return "";
    return p;
}

/* Minimal ELF64 little-endian parser.  Returns 0 on success. */
static int parse_elf64(const unsigned char *buf, size_t size, const char *path,
                       FileStats *fs)
{
    ElfView v;
    uint64_t shoff;
    uint16_t shentsize, shnum, shstrndx;
    uint64_t shstr_off = 0, shstr_size = 0;
    uint64_t sym_off = 0, sym_str_off = 0, sym_str_size = 0;
    uint32_t sym_entsize = 0, sym_count = 0;
    int have_sym = 0;
    uint16_t i;

    memset(fs, 0, sizeof *fs);
    if (size < ELF_HDR_SIZE || memcmp(buf, "\177ELF", 4) != 0 ||
        buf[4] != 2u || buf[5] != 1u || buf[6] != 1u) {
        fprintf(stderr, "elf_ab: %s: not little-endian ELF64\n", path);
        return -1;
    }
    if (get16(buf + 18) != 183u) {
        fprintf(stderr, "elf_ab: %s: not AArch64 (e_machine=%u)\n",
                path, (unsigned)get16(buf + 18));
        return -1;
    }
    shoff = get64(buf + 40);
    shentsize = get16(buf + 58);
    shnum = get16(buf + 60);
    shstrndx = get16(buf + 62);
    if (shentsize < ELF_SHDR_SIZE || shnum == 0 || shstrndx >= shnum) {
        fprintf(stderr, "elf_ab: %s: unsupported section header table\n", path);
        return -1;
    }
    if (shoff > size || (uint64_t)shnum * shentsize > size - shoff) {
        fprintf(stderr, "elf_ab: %s: section headers out of bounds\n", path);
        return -1;
    }
    v.buf = buf;
    v.size = size;

    {
        const unsigned char *sh = buf + shoff + (uint64_t)shstrndx * shentsize;
        uint64_t off = get64(sh + 24);
        uint64_t s = get64(sh + 32);
        if (off > size || s > size - off) {
            fprintf(stderr, "elf_ab: %s: shstrtab out of bounds\n", path);
            return -1;
        }
        shstr_off = off;
        shstr_size = s;
    }

    for (i = 0; i < shnum; i++) {
        const unsigned char *sh = buf + shoff + (uint64_t)i * shentsize;
        uint32_t name_off = get32(sh);
        uint32_t type = get32(sh + 4);
        uint64_t sec_off = get64(sh + 24);
        uint64_t sec_size = get64(sh + 32);
        const char *name = section_name(&v, shstr_off, shstr_size, name_off);
        if (strncmp(name, ".text", 5) == 0) {
            fs->text += sec_size;
        } else if (strncmp(name, ".eh_frame", 9) == 0) {
            fs->eh_frame += sec_size;
        } else if (strncmp(name, ".rodata", 7) == 0) {
            fs->rodata += sec_size;
        } else if (strncmp(name, ".data", 5) == 0) {
            fs->data += sec_size;
        } else if (strncmp(name, ".bss", 4) == 0) {
            fs->bss += sec_size;
        }
        if (!have_sym && type == SHT_SYMTAB) {
            uint32_t entsize = get32(sh + 56);
            uint32_t link = get32(sh + 40);
            if (entsize == 0) entsize = ELF_SYM_SIZE;
            if (entsize < ELF_SYM_SIZE) {
                fprintf(stderr, "elf_ab: %s: bad .symtab entsize\n", path);
                return -1;
            }
            if (link >= shnum || sec_off > size ||
                sec_size > size - sec_off) {
                fprintf(stderr, "elf_ab: %s: bad .symtab bounds\n", path);
                return -1;
            }
            {
                const unsigned char *strsh =
                    buf + shoff + (uint64_t)link * shentsize;
                uint64_t str_off = get64(strsh + 24);
                uint64_t str_size = get64(strsh + 32);
                if (str_off > size || str_size > size - str_off) {
                    fprintf(stderr, "elf_ab: %s: bad .strtab bounds\n", path);
                    return -1;
                }
                sym_str_off = str_off;
                sym_str_size = str_size;
            }
            if (sec_size / entsize > 0xffffffffu) {
                fprintf(stderr, "elf_ab: %s: too many symbols\n", path);
                return -1;
            }
            sym_off = sec_off;
            sym_entsize = entsize;
            sym_count = (uint32_t)(sec_size / entsize);
            have_sym = 1;
        }
    }

    if (have_sym) {
        uint32_t k;
        for (k = 1; k < sym_count; k++) {
            const unsigned char *s = buf + sym_off + (uint64_t)k * sym_entsize;
            uint32_t name_off = get32(s);
            uint8_t info = s[4];
            uint16_t shndx = get16(s + 6);
            uint64_t sym_size = get64(s + 16);
            const char *name;
            size_t name_len;
            if ((info & 0x0fu) != STT_FUNC || sym_size == 0 ||
                shndx == SHN_UNDEF || shndx >= shnum)
                continue;
            {
                const unsigned char *target_sh =
                    buf + shoff + (uint64_t)shndx * shentsize;
                if ((get64(target_sh + 8) & SHF_EXECINSTR) == 0)
                    continue;
            }
            if (name_off >= sym_str_size) continue;
            name = (const char *)buf + sym_str_off + name_off;
            name_len = bounded_strlen(name, (size_t)(sym_str_size - name_off));
            if (name_len == 0 ||
                name_len == (size_t)(sym_str_size - name_off))
                continue;
            add_func(fs, name, sym_size);
        }
        sort_and_dedup_funcs(fs);
    }
    return 0;
}

static int parse_path(const char *path, FileStats *fs)
{
    unsigned char *buf = NULL;
    size_t size = 0;
    int rc;
    if (read_whole_file(path, &buf, &size) != 0) return -1;
    rc = parse_elf64(buf, size, path, fs);
    free(buf);
    return rc;
}

static const char *path_basename(const char *path)
{
    const char *p = strrchr(path, '/');
    const char *q = strrchr(path, '\\');
    if (q && (!p || q > p)) p = q;
    return p ? p + 1 : path;
}

static int visit_elf(const char *path, void *user)
{
    WalkCtx *w = (WalkCtx *)user;
    char norm[DIR_MAX_PATH];
    char rel[DIR_MAX_PATH];
    const char *p;
    FileStats fs;
    struct stat st;

    if (strlen(path) >= sizeof norm) return 1;
    strcpy(norm, path);
    path_slash(norm);
    if (strncmp(norm, w->root, w->root_len) == 0) {
        p = norm + w->root_len;
        while (*p == '/') p++;
    } else {
        p = norm;
    }
    if (!*p) return 0;
    if (w->ext && !path_ends_with(p, w->ext)) return 0;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (strlen(p) >= sizeof rel) return 1;
    strcpy(rel, p);
    if (parse_path(path, &fs) != 0) return 1;
    fs.key = xstrdup(rel);
    if (w->out->n == w->out->cap) {
        w->out->cap = w->out->cap ? w->out->cap * 2 : 64;
        w->out->v = (FileStats *)xrealloc(
            w->out->v, w->out->cap * sizeof *w->out->v);
    }
    w->out->v[w->out->n++] = fs;
    return 0;
}

static int cmp_file(const void *a, const void *b)
{
    return strcmp(((const FileStats *)a)->key, ((const FileStats *)b)->key);
}

static void file_set_free(FileSet *set)
{
    size_t i;
    for (i = 0; i < set->n; i++) file_stats_free(&set->v[i]);
    free(set->v);
    memset(set, 0, sizeof *set);
}

static int load_set(const char *path, const char *ext, FileSet *out)
{
    memset(out, 0, sizeof *out);
    if (path_is_dir(path)) {
        WalkCtx w;
        if (strlen(path) >= sizeof w.root) {
            fprintf(stderr, "elf_ab: root path too long: %s\n", path);
            return -1;
        }
        strcpy(w.root, path);
        path_slash(w.root);
        while (strlen(w.root) > 1 && w.root[strlen(w.root) - 1] == '/')
            w.root[strlen(w.root) - 1] = 0;
        w.root_len = strlen(w.root);
        w.ext = ext;
        w.out = out;
        if (dir_walk(path, visit_elf, &w) != 0) {
            file_set_free(out);
            return -1;
        }
    } else {
        FileStats fs;
        if (parse_path(path, &fs) != 0) return -1;
        fs.key = xstrdup(path_basename(path));
        out->v = (FileStats *)xmalloc(sizeof *out->v);
        out->v[0] = fs;
        out->n = 1;
        out->cap = 1;
    }
    qsort(out->v, out->n, sizeof *out->v, cmp_file);
    return 0;
}

static void totals_reset(Totals *t)
{
    memset(t, 0, sizeof *t);
}

static void totals_add_file(Totals *t, const FileStats *fs)
{
    t->files++;
    t->text += fs->text;
    t->eh_frame += fs->eh_frame;
    t->rodata += fs->rodata;
    t->data += fs->data;
    t->bss += fs->bss;
    t->func_bytes += fs->func_bytes;
    t->func_count += fs->nfuncs;
}

static void totals_finish(Totals *t)
{
    t->total = t->text + t->eh_frame + t->rodata + t->data + t->bss;
}

static void delta_push(DeltaVec *v, const char *key, uint64_t a, uint64_t b)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 256;
        v->v = (Delta *)xrealloc(v->v, v->cap * sizeof *v->v);
    }
    v->v[v->n].key = xstrdup(key);
    v->v[v->n].a = a;
    v->v[v->n].b = b;
    v->v[v->n].delta = (int64_t)(b - a);
    v->n++;
}

static void delta_free(DeltaVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i].key);
    free(v->v);
    memset(v, 0, sizeof *v);
}

static int cmp_delta_asc(const void *a, const void *b)
{
    int64_t x = ((const Delta *)a)->delta;
    int64_t y = ((const Delta *)b)->delta;
    if (x < y) return -1;
    if (x > y) return 1;
    return strcmp(((const Delta *)a)->key, ((const Delta *)b)->key);
}

static int cmp_delta_desc(const void *a, const void *b)
{
    return -cmp_delta_asc(a, b);
}

static void rec_push(FuncRecVec *v, const char *key, uint64_t size)
{
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 1024;
        v->v = (FuncRec *)xrealloc(v->v, v->cap * sizeof *v->v);
    }
    v->v[v->n].key = xstrdup(key);
    v->v[v->n].size = size;
    v->n++;
}

static void rec_free(FuncRecVec *v)
{
    size_t i;
    for (i = 0; i < v->n; i++) free(v->v[i].key);
    free(v->v);
    memset(v, 0, sizeof *v);
}

static int cmp_rec(const void *a, const void *b)
{
    return strcmp(((const FuncRec *)a)->key, ((const FuncRec *)b)->key);
}

static void build_func_recs(const FileSet *set, FuncRecVec *out)
{
    size_t i, j;
    memset(out, 0, sizeof *out);
    for (i = 0; i < set->n; i++) {
        const FileStats *fs = &set->v[i];
        for (j = 0; j < fs->nfuncs; j++) {
            char *key = xasprintf(fs->key, "::", fs->funcs[j].name);
            rec_push(out, key, fs->funcs[j].size);
            free(key);
        }
    }
    qsort(out->v, out->n, sizeof *out->v, cmp_rec);
}

static void print_bytes(const char *name, uint64_t a, uint64_t b)
{
    int64_t d = (int64_t)(b - a);
    double pct = a ? 100.0 * (double)d / (double)a : 0.0;
    printf("%-12s %14llu %14llu %+14lld %+9.2f%%\n",
           name, (unsigned long long)a, (unsigned long long)b,
           (long long)d, pct);
}

static void print_table(const Totals *a, const Totals *b)
{
    printf("%-12s %14s %14s %14s %10s\n",
           "section", "A bytes", "B bytes", "delta", "percent");
    print_bytes(".text*", a->text, b->text);
    print_bytes(".eh_frame*", a->eh_frame, b->eh_frame);
    print_bytes(".rodata*", a->rodata, b->rodata);
    print_bytes(".data*", a->data, b->data);
    print_bytes(".bss*", a->bss, b->bss);
    print_bytes("total", a->total, b->total);
    printf("%-12s %14llu %14llu %+14lld\n",
           "functions", (unsigned long long)a->func_count,
           (unsigned long long)b->func_count,
           (long long)((int64_t)b->func_count - (int64_t)a->func_count));
    print_bytes("func bytes", a->func_bytes, b->func_bytes);
}

static void print_top_deltas(const DeltaVec *v, size_t top, int regressions)
{
    size_t i, printed = 0;
    Delta *copy;
    if (!v->n || !top) return;
    copy = (Delta *)xmalloc(v->n * sizeof *copy);
    memcpy(copy, v->v, v->n * sizeof *copy);
    qsort(copy, v->n, sizeof *copy,
          regressions ? cmp_delta_desc : cmp_delta_asc);
    for (i = 0; i < v->n && printed < top; i++) {
        if (regressions ? copy[i].delta <= 0 : copy[i].delta >= 0) continue;
        printf("  %+12lld  %s\n", (long long)copy[i].delta, copy[i].key);
        printed++;
    }
    free(copy);
}

static void json_string(FILE *f, const char *s)
{
    const unsigned char *p = (const unsigned char *)s;
    fputc('"', f);
    while (*p) {
        unsigned char c = *p++;
        if (c == '"' || c == '\\') {
            fputc('\\', f);
            fputc(c, f);
        } else if (c < 0x20) {
            fprintf(f, "\\u%04x", (unsigned)c);
        } else {
            fputc(c, f);
        }
    }
    fputc('"', f);
}

static void write_delta_array(FILE *f, const DeltaVec *v, size_t top,
                              int positive)
{
    size_t i, n = 0;
    fputc('[', f);
    for (i = 0; i < v->n && n < top; i++) {
        if (positive ? v->v[i].delta <= 0 : v->v[i].delta >= 0) continue;
        if (n) fputs(", ", f);
        fputs("{\"key\": ", f);
        json_string(f, v->v[i].key);
        fprintf(f, ", \"delta\": %lld}", (long long)v->v[i].delta);
        n++;
    }
    fputc(']', f);
}

static void write_json(const char *path, const Totals *a, const Totals *b,
                       const DeltaVec *file_imp, const DeltaVec *file_reg,
                       const DeltaVec *func_imp, const DeltaVec *func_reg,
                       size_t top)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    fprintf(f,
            "{\n"
            "  \"schema\": 1,\n"
            "  \"a\": {\"files\": %llu, \"text\": %llu, \"eh_frame\": %llu, "
            "\"rodata\": %llu, \"data\": %llu, \"bss\": %llu, "
            "\"total\": %llu, \"functions\": %llu, \"func_bytes\": %llu},\n"
            "  \"b\": {\"files\": %llu, \"text\": %llu, \"eh_frame\": %llu, "
            "\"rodata\": %llu, \"data\": %llu, \"bss\": %llu, "
            "\"total\": %llu, \"functions\": %llu, \"func_bytes\": %llu},\n"
            "  \"delta\": {\"text\": %lld, \"eh_frame\": %lld, "
            "\"rodata\": %lld, \"data\": %lld, \"bss\": %lld, "
            "\"total\": %lld, \"functions\": %lld, \"func_bytes\": %lld},\n",
            (unsigned long long)a->files, (unsigned long long)a->text,
            (unsigned long long)a->eh_frame, (unsigned long long)a->rodata,
            (unsigned long long)a->data, (unsigned long long)a->bss,
            (unsigned long long)a->total, (unsigned long long)a->func_count,
            (unsigned long long)a->func_bytes,
            (unsigned long long)b->files, (unsigned long long)b->text,
            (unsigned long long)b->eh_frame, (unsigned long long)b->rodata,
            (unsigned long long)b->data, (unsigned long long)b->bss,
            (unsigned long long)b->total, (unsigned long long)b->func_count,
            (unsigned long long)b->func_bytes,
            (long long)((int64_t)b->text - (int64_t)a->text),
            (long long)((int64_t)b->eh_frame - (int64_t)a->eh_frame),
            (long long)((int64_t)b->rodata - (int64_t)a->rodata),
            (long long)((int64_t)b->data - (int64_t)a->data),
            (long long)((int64_t)b->bss - (int64_t)a->bss),
            (long long)((int64_t)b->total - (int64_t)a->total),
            (long long)((int64_t)b->func_count - (int64_t)a->func_count),
            (long long)((int64_t)b->func_bytes - (int64_t)a->func_bytes));
    fputs("  \"top_file_improvements\": ", f);
    write_delta_array(f, file_imp, top, 0);
    fputs(",\n  \"top_file_regressions\": ", f);
    write_delta_array(f, file_reg, top, 1);
    fputs(",\n  \"top_function_improvements\": ", f);
    write_delta_array(f, func_imp, top, 0);
    fputs(",\n  \"top_function_regressions\": ", f);
    write_delta_array(f, func_reg, top, 1);
    fputs("\n}\n", f);
    fclose(f);
}

static void write_csv(const char *path, const DeltaVec *files)
{
    FILE *f = fopen(path, "wb");
    size_t i;
    if (!f) die("cannot write %s", path);
    fputs("key,text_a,text_b,delta_text\n", f);
    for (i = 0; i < files->n; i++) {
        fputs("\"", f);
        fputs(files->v[i].key, f);
        fprintf(f, "\",%llu,%llu,%lld\n",
                (unsigned long long)files->v[i].a,
                (unsigned long long)files->v[i].b,
                (long long)files->v[i].delta);
    }
    fclose(f);
}

static int self_test(void)
{
    /* Build a tiny ELF64 object with one executable section, metadata,
     * two functions and a symbol table. The layout is deliberately simple;
     * the parser must reject nothing and must total every section exactly. */
    unsigned char buf[4096];
    const size_t shoff = 240;
    const size_t shnum = 9;
    const size_t symoff = 96;
    static const char shstr[] =
        "\0.text.foo\0.eh_frame\0.rodata\0.data\0.bss\0.strtab\0.symtab\0.shstrtab\0";
    static const char strtab[] = "\0foo\0bar\0";
    const size_t shstr_size = sizeof shstr - 1;
    const size_t strtab_size = sizeof strtab - 1;
    FileStats fs;
    uint64_t text, eh, ro, da, bs, fb;
    size_t i;

    memset(buf, 0, sizeof buf);
    memcpy(buf, "\177ELF", 4);
    buf[4] = 2; buf[5] = 1; buf[6] = 1;
    /* e_type, e_machine, e_version */
    buf[16] = 1; buf[17] = 0;
    buf[18] = 183; buf[19] = 0;
    buf[20] = 1;
    /* e_shoff = 240, e_ehsize = 64, e_shentsize = 64, e_shnum = 9,
     * e_shstrndx = 8 */
    buf[40] = (unsigned char)shoff;
    buf[52] = 64;
    buf[58] = 64;
    buf[60] = (unsigned char)shnum;
    buf[62] = 8;
    /* strtab at 84, symtab at 96, shstrtab at 168 */
    memcpy(buf + 84, strtab, strtab_size);
    memcpy(buf + 168, shstr, shstr_size);
    /* section 1: .text.foo, 8 bytes at 64 */
    /* section 2: .eh_frame, 4 bytes at 72 */
    /* section 3: .rodata, 4 bytes at 76 */
    /* section 4: .data, 4 bytes at 80 */
    /* section 5: .bss, NOBITS, 8 bytes at 84 */
    /* section 6: .strtab, 9 bytes at 84 */
    /* section 7: .symtab, 72 bytes at 96 */
    /* section 8: .shstrtab, 66 bytes at 168 */
    for (i = 0; i < shnum; i++) {
        unsigned char *sh = buf + shoff + i * 64;
        uint32_t name = 0;
        uint64_t off = 0, sz = 0;
        uint32_t type = i ? 1u : 0u, link = 0, info = 0;
        uint64_t flags = 0, align = 4, entsize = 0;
        switch (i) {
        case 1: name = 1; flags = 0x6; off = 64; sz = 8; break;
        case 2: name = 11; flags = 0x2; off = 72; sz = 4; break;
        case 3: name = 21; flags = 0x2; off = 76; sz = 4; break;
        case 4: name = 29; flags = 0x3; off = 80; sz = 4; break;
        case 5: name = 35; flags = 0x3; off = 84; sz = 8;
                type = SHT_NOBITS; break;
        case 6: name = 40; type = SHT_STRTAB; off = 84;
                sz = strtab_size; break;
        case 7: name = 48; type = SHT_SYMTAB; off = 96; sz = 72;
                link = 6; info = 1; entsize = 24; break;
        case 8: name = 56; type = SHT_STRTAB; off = 168;
                sz = shstr_size; align = 1; break;
        default: break;
        }
        sh[0] = (unsigned char)name;
        sh[4] = (unsigned char)type;
        sh[8] = (unsigned char)flags;
        sh[24] = (unsigned char)off;
        sh[32] = (unsigned char)sz;
        sh[40] = (unsigned char)link;
        sh[44] = (unsigned char)info;
        sh[48] = (unsigned char)align;
        sh[56] = (unsigned char)entsize;
    }
    /* symbols: null, foo (4 bytes), bar (4 bytes) */
    {
        unsigned char *s = buf + symoff + 24;
        s[0] = 1; s[4] = 0x12; s[6] = 1; s[16] = 4;
        s = buf + symoff + 48;
        s[0] = 5; s[4] = 0x12; s[6] = 1; s[8] = 4; s[16] = 4;
    }
    if (parse_elf64(buf, shoff + shnum * 64, "self-test", &fs) != 0)
        return 1;
    text = fs.text; eh = fs.eh_frame; ro = fs.rodata; da = fs.data;
    bs = fs.bss; fb = fs.func_bytes;
    if (text != 8u || eh != 4u || ro != 4u || da != 4u || bs != 8u ||
        fs.nfuncs != 2u || fb != 8u) {
        fprintf(stderr,
                "elf_ab self-test: bad totals text=%llu eh=%llu ro=%llu "
                "data=%llu bss=%llu funcs=%llu bytes=%llu\n",
                (unsigned long long)text, (unsigned long long)eh,
                (unsigned long long)ro, (unsigned long long)da,
                (unsigned long long)bs, (unsigned long long)fs.nfuncs,
                (unsigned long long)fb);
        file_stats_free(&fs);
        return 1;
    }
    file_stats_free(&fs);
    puts("elf_ab self-test: OK");
    return 0;
}

static int cmd_compare(int argc, char **argv)
{
    const char *a_path = NULL, *b_path = NULL, *ext = ".o";
    const char *json_path = NULL, *csv_path = NULL;
    size_t top = 10;
    int quiet = 0;
    int fail_text = 0;
    int64_t max_text = INT64_MIN, max_total = INT64_MIN;
    FileSet a, b;
    Totals ta, tb;
    DeltaVec file_deltas, func_deltas;
    FuncRecVec ra, rb;
    size_t i = 0, j = 0;
    size_t improved = 0, regressed = 0, same = 0;
    int rc = 0;

    for (i = 0; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--a") == 0 && i + 1 < (size_t)argc) {
            a_path = argv[++i];
        } else if (strcmp(argv[i], "--b") == 0 && i + 1 < (size_t)argc) {
            b_path = argv[++i];
        } else if (strcmp(argv[i], "--ext") == 0 && i + 1 < (size_t)argc) {
            ext = argv[++i];
        } else if (strcmp(argv[i], "--json") == 0 && i + 1 < (size_t)argc) {
            json_path = argv[++i];
        } else if (strcmp(argv[i], "--csv") == 0 && i + 1 < (size_t)argc) {
            csv_path = argv[++i];
        } else if (strcmp(argv[i], "--top") == 0 && i + 1 < (size_t)argc) {
            char *end;
            unsigned long v = strtoul(argv[++i], &end, 10);
            if (*end || v > 1000000u) die("bad --top");
            top = (size_t)v;
        } else if (strcmp(argv[i], "--max-text-growth") == 0 &&
                   i + 1 < (size_t)argc) {
            char *end;
            long long v = strtoll(argv[++i], &end, 10);
            if (*end) die("bad --max-text-growth");
            max_text = (int64_t)v;
        } else if (strcmp(argv[i], "--max-total-growth") == 0 &&
                   i + 1 < (size_t)argc) {
            char *end;
            long long v = strtoll(argv[++i], &end, 10);
            if (*end) die("bad --max-total-growth");
            max_total = (int64_t)v;
        } else if (strcmp(argv[i], "--fail-on-text-growth") == 0) {
            fail_text = 1;
        } else if (strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else {
            die("unknown argument: %s", argv[i]);
        }
    }
    if (!a_path || !b_path) die("compare requires --a and --b");
    if (load_set(a_path, ext, &a) != 0) return 2;
    if (load_set(b_path, ext, &b) != 0) {
        file_set_free(&a);
        return 2;
    }
    totals_reset(&ta);
    totals_reset(&tb);
    for (i = 0; i < a.n; i++) totals_add_file(&ta, &a.v[i]);
    for (i = 0; i < b.n; i++) totals_add_file(&tb, &b.v[i]);
    totals_finish(&ta);
    totals_finish(&tb);

    memset(&file_deltas, 0, sizeof file_deltas);
    i = j = 0;
    while (i < a.n || j < b.n) {
        int cmp;
        if (i >= a.n) cmp = 1;
        else if (j >= b.n) cmp = -1;
        else cmp = strcmp(a.v[i].key, b.v[j].key);
        if (cmp == 0) {
            delta_push(&file_deltas, a.v[i].key, a.v[i].text, b.v[j].text);
            if (b.v[j].text < a.v[i].text) improved++;
            else if (b.v[j].text > a.v[i].text) regressed++;
            else same++;
            i++; j++;
        } else if (cmp < 0) {
            delta_push(&file_deltas, a.v[i].key, a.v[i].text, 0);
            improved++;
            i++;
        } else {
            delta_push(&file_deltas, b.v[j].key, 0, b.v[j].text);
            regressed++;
            j++;
        }
    }

    build_func_recs(&a, &ra);
    build_func_recs(&b, &rb);
    memset(&func_deltas, 0, sizeof func_deltas);
    i = j = 0;
    while (i < ra.n || j < rb.n) {
        int cmp;
        if (i >= ra.n) cmp = 1;
        else if (j >= rb.n) cmp = -1;
        else cmp = strcmp(ra.v[i].key, rb.v[j].key);
        if (cmp == 0) {
            if (ra.v[i].size != rb.v[j].size)
                delta_push(&func_deltas, ra.v[i].key, ra.v[i].size,
                           rb.v[j].size);
            i++; j++;
        } else if (cmp < 0) {
            delta_push(&func_deltas, ra.v[i].key, ra.v[i].size, 0);
            i++;
        } else {
            delta_push(&func_deltas, rb.v[j].key, 0, rb.v[j].size);
            j++;
        }
    }

    if (!quiet) {
        printf("elf_ab: A=%s B=%s\n", a_path, b_path);
        print_table(&ta, &tb);
        printf("chunks: improved=%llu regressed=%llu same=%llu\n",
               (unsigned long long)improved, (unsigned long long)regressed,
               (unsigned long long)same);
        printf("top text improvements:\n");
        print_top_deltas(&file_deltas, top, 0);
        printf("top text regressions:\n");
        print_top_deltas(&file_deltas, top, 1);
        printf("top function improvements:\n");
        print_top_deltas(&func_deltas, top, 0);
        printf("top function regressions:\n");
        print_top_deltas(&func_deltas, top, 1);
    }
    if (json_path) {
        /* Sort copies for the JSON top arrays without disturbing the
         * diagnostics above. */
        DeltaVec fi = {0}, fr = {0}, ui = {0}, ur = {0};
        size_t k;
        for (k = 0; k < file_deltas.n; k++) {
            delta_push(&fi, file_deltas.v[k].key, file_deltas.v[k].a,
                       file_deltas.v[k].b);
            delta_push(&fr, file_deltas.v[k].key, file_deltas.v[k].a,
                       file_deltas.v[k].b);
        }
        for (k = 0; k < func_deltas.n; k++) {
            delta_push(&ui, func_deltas.v[k].key, func_deltas.v[k].a,
                       func_deltas.v[k].b);
            delta_push(&ur, func_deltas.v[k].key, func_deltas.v[k].a,
                       func_deltas.v[k].b);
        }
        qsort(fi.v, fi.n, sizeof *fi.v, cmp_delta_asc);
        qsort(fr.v, fr.n, sizeof *fr.v, cmp_delta_desc);
        qsort(ui.v, ui.n, sizeof *ui.v, cmp_delta_asc);
        qsort(ur.v, ur.n, sizeof *ur.v, cmp_delta_desc);
        write_json(json_path, &ta, &tb, &fi, &fr, &ui, &ur, top);
        delta_free(&fi);
        delta_free(&fr);
        delta_free(&ui);
        delta_free(&ur);
    }
    if (csv_path) write_csv(csv_path, &file_deltas);

    if (fail_text && (int64_t)tb.text > (int64_t)ta.text) rc = 1;
    if (max_text != INT64_MIN &&
        (int64_t)tb.text - (int64_t)ta.text > max_text) rc = 1;
    if (max_total != INT64_MIN &&
        (int64_t)tb.total - (int64_t)ta.total > max_total) rc = 1;

    delta_free(&file_deltas);
    delta_free(&func_deltas);
    rec_free(&ra);
    rec_free(&rb);
    file_set_free(&a);
    file_set_free(&b);
    return rc;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0)
        return self_test();
    if (argc >= 2 && strcmp(argv[1], "compare") == 0)
        return cmd_compare(argc - 2, argv + 2);
    if (argc >= 2 && strcmp(argv[1], "--a") == 0)
        return cmd_compare(argc - 1, argv + 1);
    if (argc >= 2 && strcmp(argv[1], "--help") == 0) {
        /* fall through to usage */
    }
    fprintf(stderr,
            "usage:\n"
            "  elf_ab --a PATH --b PATH [--ext .o] [--top N]\n"
            "         [--json FILE] [--csv FILE] [--quiet]\n"
            "         [--fail-on-text-growth] [--max-text-growth BYTES]\n"
            "         [--max-total-growth BYTES]\n"
            "  elf_ab --self-test\n");
    return 2;
}
