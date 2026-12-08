/*
 * corpus_stack_scan.c - C replacement for the corpus-wide stack-adjust census.
 *
 * The Python state_boundary_flags.py remains the reference implementation for
 * report-only prototype work.  This tool performs the same conservative local
 * proof over the 300 MiB generated corpus without a Python pass:
 *
 *   c->esp = flags_sub(c, c->esp, IMM, 4);  ->  c->esp -= IMM;
 *   c->esp = flags_add(c, c->esp, IMM, 4);  ->  c->esp += IMM;
 *
 * A rewrite is counted only when the produced flags die before the first
 * barrier.  Direct calls use Wc3CallEffects.entry_reads and the local
 * post-call flag liveness walk.  Function-end candidates require
 * exit_flags_needed == 0 and --trust-exit-map; otherwise they stay skipped.
 * Computed dispatch, HLE calls, unknown targets and flag observations are
 * stops, not guesses.
 *
 * This is analysis-only.  It does not edit generated C and is not wired into
 * the product build.
 *
 * Build (MSYS2/UCRT64 gcc through ccache, BP-12):
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       -std=c11 -O2 -Wall -Wextra -c tools/analysis/corpus_stack_scan.c \
 *       -o build/tmp/corpus_stack_scan.o
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       build/tmp/corpus_stack_scan.o -o build/tmp/corpus_stack_scan.exe
 *
 * Usage:
 *   corpus_stack_scan.exe --corpus <dir> --call-effects <json> \
 *       [--profile <flat>] [--out hot.tsv] [--candidates all.tsv] \
 *       [--trust-exit-map] [--top 40] [--only game_closed_0080.c]
 */

#define _CRT_SECURE_NO_WARNINGS

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dirent.h>
#endif

#define PATH_MAX_LEN 4096
#define FLAG_ALL 0x3Fu
#define FLAG_CF 0x01u
#define FLAG_ZF 0x02u
#define FLAG_SF 0x04u
#define FLAG_OF 0x08u
#define FLAG_AF 0x10u
#define FLAG_PF 0x20u

typedef struct {
    char *path;
    char *name;
} CorpusFile;

typedef struct {
    char *raw;
    char *code;
} SourceLine;

typedef struct {
    SourceLine *v;
    int n;
} SourceLines;

typedef struct {
    char name[64];
    int body_start;
    int body_end;
} Function;

typedef struct {
    char name[64];
    uint32_t mask;
} MaskEntry;

typedef struct {
    MaskEntry *v;
    size_t n;
    size_t cap;
} MaskMap;

typedef struct {
    char name[64];
    double weight;
} ProfileEntry;

typedef struct {
    int indent;
    int ptr;
    char op;
    char imm[32];
    char tail[256];
} Candidate;

typedef struct {
    int kind; /* 0 = none, 1 = skip, 2 = kill */
    const char *reason;
} Barrier;

typedef struct {
    char name[64];
    double weight;
    size_t candidates;
    size_t rewrites;
    size_t skipped;
    char file[64];
} StatRow;

typedef struct {
    const char *reason;
    size_t count;
} ReasonRow;

typedef struct {
    char file[64];
    char function[64];
    int line;
    char kind[16];
    char imm[32];
    const char *status;
    const char *reason;
    char replacement[1024];
} Finding;

typedef struct {
    StatRow *v;
    size_t n;
    size_t cap;
} StatVec;

typedef struct {
    ReasonRow *v;
    size_t n;
    size_t cap;
} ReasonVec;

typedef struct {
    Finding *v;
    size_t n;
    size_t cap;
} FindingVec;

static void die(const char *msg) {
    fprintf(stderr, "corpus_stack_scan: %s\n", msg);
    exit(2);
}

static char *xstrdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (!p) die("out of memory");
    memcpy(p, s, n);
    return p;
}

static char *read_file(const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (!f) {
        fprintf(stderr, "corpus_stack_scan: cannot open %s: %s\n",
                path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    n = ftell(f);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    buf = (char *)malloc((size_t)n + 1);
    if (!buf) die("out of memory");
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    buf[n] = '\0';
    fclose(f);
    *out_len = (size_t)n;
    return buf;
}

static int has_prefix(const char *s, const char *prefix) {
    return strncmp(s, prefix, strlen(prefix)) == 0;
}

static int has_suffix(const char *s, const char *suffix) {
    size_t a = strlen(s), b = strlen(suffix);
    return a >= b && strcmp(s + a - b, suffix) == 0;
}

static int cmp_file(const void *a, const void *b) {
    const CorpusFile *x = (const CorpusFile *)a;
    const CorpusFile *y = (const CorpusFile *)b;
    return strcmp(x->name, y->name);
}

static CorpusFile *list_corpus(const char *dir, size_t *out_count) {
    CorpusFile *files = NULL;
    size_t count = 0, cap = 0;

#ifdef _WIN32
    char pattern[PATH_MAX_LEN];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pattern, sizeof(pattern), "%s\\game_closed_*.c", dir);
    h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "corpus_stack_scan: no game_closed_*.c in %s\n", dir);
        *out_count = 0;
        return NULL;
    }
    do {
        char full[PATH_MAX_LEN];
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!has_prefix(fd.cFileName, "game_closed_") ||
            !has_suffix(fd.cFileName, ".c")) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            files = (CorpusFile *)realloc(files, cap * sizeof(*files));
            if (!files) die("out of memory");
        }
        snprintf(full, sizeof(full), "%s/%s", dir, fd.cFileName);
        files[count].path = xstrdup(full);
        files[count].name = xstrdup(fd.cFileName);
        count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    struct dirent *ent;
    if (!d) {
        fprintf(stderr, "corpus_stack_scan: cannot open %s: %s\n",
                dir, strerror(errno));
        *out_count = 0;
        return NULL;
    }
    while ((ent = readdir(d)) != NULL) {
        char full[PATH_MAX_LEN];
        if (!has_prefix(ent->d_name, "game_closed_") ||
            !has_suffix(ent->d_name, ".c")) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 64;
            files = (CorpusFile *)realloc(files, cap * sizeof(*files));
            if (!files) die("out of memory");
        }
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        files[count].path = xstrdup(full);
        files[count].name = xstrdup(ent->d_name);
        count++;
    }
    closedir(d);
#endif
    if (count) qsort(files, count, sizeof(*files), cmp_file);
    *out_count = count;
    return files;
}

static int cmp_profile(const void *a, const void *b) {
    const ProfileEntry *x = (const ProfileEntry *)a;
    const ProfileEntry *y = (const ProfileEntry *)b;
    return strcmp(x->name, y->name);
}

static ProfileEntry *load_profile(const char *path, size_t *out_count) {
    FILE *f = fopen(path, "r");
    ProfileEntry *rows = NULL;
    size_t count = 0, cap = 0;
    char line[4096];
    if (!f) {
        fprintf(stderr, "corpus_stack_scan: cannot open profile %s: %s\n",
                path, strerror(errno));
        *out_count = 0;
        return NULL;
    }
    while (fgets(line, sizeof(line), f)) {
        char *p, *name, *end;
        double w;
        if (sscanf(line, "%lf%%", &w) != 1) continue;
        p = strstr(line, "L_");
        if (!p) continue;
        name = p;
        end = name;
        while (*end && (isalnum((unsigned char)*end) || *end == '_')) end++;
        if (end == name) continue;
        if (count == cap) {
            cap = cap ? cap * 2 : 256;
            rows = (ProfileEntry *)realloc(rows, cap * sizeof(*rows));
            if (!rows) die("out of memory");
        }
        {
            size_t n = (size_t)(end - name);
            if (n >= sizeof(rows[count].name)) n = sizeof(rows[count].name) - 1;
            memcpy(rows[count].name, name, n);
            rows[count].name[n] = '\0';
        }
        rows[count].weight = w;
        count++;
    }
    fclose(f);
    if (count) qsort(rows, count, sizeof(*rows), cmp_profile);
    *out_count = count;
    return rows;
}

static ProfileEntry *find_profile(ProfileEntry *rows, size_t n, const char *name) {
    ProfileEntry key;
    if (n == 0) return NULL;
    snprintf(key.name, sizeof(key.name), "%s", name);
    key.weight = 0;
    return (ProfileEntry *)bsearch(&key, rows, n, sizeof(*rows), cmp_profile);
}

static int cmp_mask(const void *a, const void *b) {
    const MaskEntry *x = (const MaskEntry *)a;
    const MaskEntry *y = (const MaskEntry *)b;
    return strcmp(x->name, y->name);
}

static void mask_append(MaskMap *m, const char *name, uint32_t mask) {
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 1024;
        m->v = (MaskEntry *)realloc(m->v, m->cap * sizeof(*m->v));
        if (!m->v) die("out of memory");
    }
    snprintf(m->v[m->n].name, sizeof(m->v[m->n].name), "%s", name);
    m->v[m->n].mask = mask;
    m->n++;
}

static void mask_sort(MaskMap *m) {
    if (m->n) qsort(m->v, m->n, sizeof(*m->v), cmp_mask);
}

static int mask_find(MaskMap *m, const char *name, uint32_t *out) {
    MaskEntry key;
    MaskEntry *p;
    if (!m || m->n == 0) return 0;
    snprintf(key.name, sizeof(key.name), "%s", name);
    key.mask = 0;
    p = (MaskEntry *)bsearch(&key, m->v, m->n, sizeof(*m->v), cmp_mask);
    if (!p) return 0;
    if (out) *out = p->mask;
    return 1;
}

/* Parse one top-level JSON section of the form
 *   "section": {
 *     "L_...": 0x...
 *   }
 * The call-effect JSON is flat; no nested object is expected in a section.
 */
static int load_mask_section(const char *path, const char *section, MaskMap *out) {
    FILE *f = fopen(path, "r");
    char line[4096];
    int in_section = 0;
    if (!f) {
        fprintf(stderr, "corpus_stack_scan: cannot open call effects %s: %s\n",
                path, strerror(errno));
        return 0;
    }
    while (fgets(line, sizeof(line), f)) {
        if (!in_section) {
            if (strstr(line, section)) in_section = 1;
            continue;
        }
        if (strchr(line, '}')) break;
        {
            char *p = strchr(line, '"');
            char *q;
            char *colon;
            char *end;
            uint32_t mask;
            if (!p) continue;
            q = strchr(p + 1, '"');
            if (!q) continue;
            colon = strchr(q + 1, ':');
            if (!colon) continue;
            {
                size_t n = (size_t)(q - (p + 1));
                char name[64];
                if (n == 0 || n >= sizeof(name)) continue;
                memcpy(name, p + 1, n);
                name[n] = '\0';
                mask = (uint32_t)strtoul(colon + 1, &end, 0);
                mask_append(out, name, mask);
            }
        }
    }
    fclose(f);
    mask_sort(out);
    return 1;
}

static const char *skip_ws_c(const char *s) {
    while (*s && isspace((unsigned char)*s)) s++;
    return s;
}

static int ident_char(int c) {
    return isalnum((unsigned char)c) || c == '_';
}

static int contains_word(const char *s, const char *word) {
    size_t n = strlen(word);
    const char *p = s;
    while ((p = strstr(p, word)) != NULL) {
        int left = (p == s) || !ident_char((unsigned char)p[-1]);
        int right = !ident_char((unsigned char)p[n]);
        if (left && right) return 1;
        p++;
    }
    return 0;
}

static int has_label(const char *s) {
    const char *p = skip_ws_c(s);
    if (!isalpha((unsigned char)*p) && *p != '_') return 0;
    while (ident_char((unsigned char)*p)) p++;
    p = skip_ws_c(p);
    return *p == ':';
}

static int has_control(const char *s) {
    static const char *words[] = {
        "if", "else", "for", "while", "switch", "case",
        "goto", "do", "break", "continue", NULL
    };
    int i;
    for (i = 0; words[i]; i++) {
        if (contains_word(s, words[i])) return 1;
    }
    return 0;
}

static int has_flag_read(const char *s) {
    const char *p;
    for (p = s; (p = strstr(p, "c->")) != NULL; p += 3) {
        const char *q = p + 3;
        if (strncmp(q, "cf", 2) == 0 || strncmp(q, "zf", 2) == 0 ||
            strncmp(q, "sf", 2) == 0 || strncmp(q, "of", 2) == 0 ||
            strncmp(q, "af", 2) == 0 || strncmp(q, "pf", 2) == 0 ||
            strncmp(q, "flags", 5) == 0) return 1;
    }
    if (strstr(s, "eflags_pack") || contains_word(s, "lahf") ||
        contains_word(s, "pushfd") || contains_word(s, "popfd")) return 1;
    if (contains_word(s, "adc") || contains_word(s, "sbb") ||
        contains_word(s, "daa") || contains_word(s, "das") ||
        contains_word(s, "aaa") || contains_word(s, "aas") ||
        contains_word(s, "into")) return 1;
    /* setcc() and cmovcc. */
    for (p = s; (p = strstr(p, "set")) != NULL; p += 3) {
        const char *q = p + 3;
        int n = 0;
        while (islower((unsigned char)*q) && n < 3) { q++; n++; }
        if (n >= 1) {
            const char *r = q;
            while (*r && isspace((unsigned char)*r)) r++;
            if (*r == '(') return 1;
        }
    }
    for (p = s; (p = strstr(p, "cmov")) != NULL; p += 4) {
        const char *q = p + 4;
        int n = 0;
        while (islower((unsigned char)*q) && n < 3) { q++; n++; }
        if (n >= 1) return 1;
    }
    return 0;
}

static int has_direct_target(const char *s, char *out, size_t outsz) {
    const char *p = s;
    while ((p = strstr(p, "L_")) != NULL) {
        const char *q = p + 2;
        const char *start = p;
        size_t n;
        if (!isxdigit((unsigned char)*q)) { p += 2; continue; }
        while (isxdigit((unsigned char)*q)) q++;
        n = (size_t)(q - start);
        if (n >= outsz) n = outsz - 1;
        if (out) {
            memcpy(out, start, n);
            out[n] = '\0';
        }
        return 1;
    }
    return 0;
}

static int has_direct_call(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "L_")) != NULL) {
        const char *q = p + 2;
        if (!isxdigit((unsigned char)*q)) { p += 2; continue; }
        while (isxdigit((unsigned char)*q)) q++;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q == '(') return 1;
        p += 2;
    }
    return 0;
}

static int has_wc3_call_or_tail(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "WC3_")) != NULL) {
        const char *q = p;
        char token[256];
        size_t n = 0;
        while (*q && ident_char((unsigned char)*q)) {
            if (n + 1 < sizeof(token)) token[n++] = *q;
            q++;
        }
        token[n] = '\0';
        if (strstr(token, "CALL") || strstr(token, "TAIL")) return 1;
        p += 4;
    }
    return 0;
}

static int has_call(const char *s) {
    if (has_wc3_call_or_tail(s)) return 1;
    if (strstr(s, "dispatch(") || strstr(s, "dispatch_jmp(") ||
        strstr(s, "hle_call(") || strstr(s, "wc3_clean_call(")) return 1;
    if (has_direct_call(s)) return 1;
    return 0;
}

static int has_other_flags_helper(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "flags_")) != NULL) {
        const char *q = p + 6;
        if (!isalpha((unsigned char)*q) && *q != '_') { p += 6; continue; }
        while (ident_char((unsigned char)*q)) q++;
        while (*q && isspace((unsigned char)*q)) q++;
        if (*q == '(') return 1;
        p += 6;
    }
    return 0;
}

static Barrier classify_barrier(const char *code) {
    Barrier b;
    const char *p;
    b.kind = 0;
    b.reason = "";
    p = skip_ws_c(code);
    if (!*p) return b;
    if (*p == '#' || strstr(p, "asm")) {
        b.kind = 1; b.reason = "preprocessor-or-asm"; return b;
    }
    if (has_label(p)) {
        b.kind = 1; b.reason = "label"; return b;
    }
    if (has_control(p)) {
        b.kind = 1; b.reason = "control-flow"; return b;
    }
    if (has_flag_read(p)) {
        b.kind = 1; b.reason = "flag-read"; return b;
    }
    if (has_other_flags_helper(p)) {
        b.kind = 1; b.reason = "other-flags-helper"; return b;
    }
    if (*p == '}') {
        b.kind = 1; b.reason = "inner-block-end"; return b;
    }
    if (contains_word(p, "return") || contains_word(p, "ret")) {
        b.kind = 1; b.reason = "function-end"; return b;
    }
    if (has_call(p)) {
        b.kind = 2; b.reason = "call"; return b;
    }
    return b;
}

static int match_candidate(const char *raw, Candidate *c) {
    const char *p = raw;
    const char *start;
    size_t n;
    memset(c, 0, sizeof(*c));
    start = p;
    while (*p == ' ' || *p == '\t') p++;
    c->indent = (int)(p - start);
    if (strncmp(p, "c->", 3) == 0) { c->ptr = 1; p += 3; }
    if (strncmp(p, "esp", 3) != 0) return 0;
    p += 3;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '=') return 0;
    p++;
    while (*p && isspace((unsigned char)*p)) p++;
    if (strncmp(p, "flags_", 6) != 0) return 0;
    p += 6;
    if (strncmp(p, "sub", 3) == 0) { c->op = '-'; p += 3; }
    else if (strncmp(p, "add", 3) == 0) { c->op = '+'; p += 3; }
    else return 0;
    while (*p && isspace((unsigned char)*p)) p++;
    if (*p != '(') return 0;
    p++;
    p = skip_ws_c(p);
    if (*p != 'c') return 0;
    p++;
    p = skip_ws_c(p);
    if (*p != ',') return 0;
    p++;
    p = skip_ws_c(p);
    if (strncmp(p, "c->", 3) == 0) p += 3;
    if (strncmp(p, "esp", 3) != 0) return 0;
    p += 3;
    p = skip_ws_c(p);
    if (*p != ',') return 0;
    p++;
    p = skip_ws_c(p);
    start = p;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
        if (!isxdigit((unsigned char)*p)) return 0;
        while (isxdigit((unsigned char)*p)) p++;
    } else {
        if (!isdigit((unsigned char)*p)) return 0;
        while (isdigit((unsigned char)*p)) p++;
    }
    if (*p == 'u' || *p == 'U') p++;
    n = (size_t)(p - start);
    if (n >= sizeof(c->imm)) return 0;
    memcpy(c->imm, start, n);
    c->imm[n] = '\0';
    p = skip_ws_c(p);
    if (*p != ',') return 0;
    p++;
    p = skip_ws_c(p);
    if (*p != '4') return 0;
    p++;
    if (*p == 'u' || *p == 'U') p++;
    p = skip_ws_c(p);
    if (*p != ')') return 0;
    p++;
    p = skip_ws_c(p);
    if (*p != ';') return 0;
    p++;
    p = skip_ws_c(p);
    if (*p == '/' && p[1] == '*') {
        const char *e = strstr(p + 2, "*/");
        if (!e) return 0;
        n = (size_t)(e + 2 - p);
        if (n >= sizeof(c->tail)) n = sizeof(c->tail) - 1;
        memcpy(c->tail, p, n);
        c->tail[n] = '\0';
        p = e + 2;
        while (*p && isspace((unsigned char)*p)) p++;
    }
    return *p == '\0';
}

static int next_call(const char **codes, int start, int end,
                     int *out_index, char *target, size_t target_sz) {
    int i;
    for (i = start; i < end; i++) {
        char t[64];
        if (!has_call(codes[i])) continue;
        if (out_index) *out_index = i;
        if (has_direct_target(codes[i], t, sizeof(t))) {
            snprintf(target, target_sz, "%s", t);
        } else {
            target[0] = '\0';
        }
        return 1;
    }
    return 0;
}

static uint32_t helper_write_mask(const char *op) {
    if (strcmp(op, "add") == 0 || strcmp(op, "sub") == 0 ||
        strcmp(op, "adc") == 0 || strcmp(op, "sbb") == 0 ||
        strcmp(op, "add32") == 0 || strcmp(op, "sub32") == 0 ||
        strcmp(op, "neg32") == 0 || strcmp(op, "adc32") == 0 ||
        strcmp(op, "sbb32") == 0) return FLAG_ALL;
    if (strcmp(op, "logicz") == 0 || strcmp(op, "logic32") == 0 ||
        strcmp(op, "logic8") == 0) return 0x2Fu;
    if (strcmp(op, "incs") == 0 || strcmp(op, "decs") == 0 ||
        strcmp(op, "inc32") == 0 || strcmp(op, "dec32") == 0) return 0x3Eu;
    return FLAG_ALL;
}

/* Returns 1 when a recognized helper is found.  mask is set for *_mask. */
static int find_helper(const char *s, char *op, size_t op_sz, int *mask) {
    static const char *ops[] = {
        "add", "sub", "logicz", "adc", "sbb", "incs", "decs",
        "logic32", "logic8", "add32", "sub32", "inc32", "dec32",
        "neg32", "adc32", "sbb32", NULL
    };
    const char *p = s;
    *mask = 0;
    while ((p = strstr(p, "flags_")) != NULL) {
        const char *q = p + 6;
        int i;
        for (i = 0; ops[i]; i++) {
            size_t n = strlen(ops[i]);
            if (strncmp(q, ops[i], n) == 0 &&
                !ident_char((unsigned char)q[n])) {
                const char *r = q + n;
                if (strncmp(r, "_mask", 5) == 0) {
                    *mask = 1;
                    r += 5;
                }
                while (*r && isspace((unsigned char)*r)) r++;
                if (*r == '(') {
                    snprintf(op, op_sz, "%s", ops[i]);
                    return 1;
                }
            }
        }
        p += 6;
    }
    return 0;
}

static int is_flag_reading_helper(const char *s) {
    char op[32];
    int mask;
    if (!find_helper(s, op, sizeof(op), &mask)) return 0;
    return strcmp(op, "adc") == 0 || strcmp(op, "sbb") == 0 ||
           strcmp(op, "incs") == 0 || strcmp(op, "decs") == 0 ||
           strcmp(op, "adc32") == 0 || strcmp(op, "sbb32") == 0;
}

static uint32_t strip_flag_writes(const char *s, char *out, size_t out_sz) {
    size_t i = 0, o = 0;
    uint32_t written = 0;
    while (s[i] && o + 1 < out_sz) {
        if (s[i] == 'c' && s[i + 1] == '-' && s[i + 2] == '>') {
            size_t base = i + 3;
            size_t n = 0;
            int bit = 0;
            if (strncmp(s + base, "cf", 2) == 0) { n = 2; bit = FLAG_CF; }
            else if (strncmp(s + base, "zf", 2) == 0) { n = 2; bit = FLAG_ZF; }
            else if (strncmp(s + base, "sf", 2) == 0) { n = 2; bit = FLAG_SF; }
            else if (strncmp(s + base, "of", 2) == 0) { n = 2; bit = FLAG_OF; }
            else if (strncmp(s + base, "af", 2) == 0) { n = 2; bit = FLAG_AF; }
            else if (strncmp(s + base, "pf", 2) == 0) { n = 2; bit = FLAG_PF; }
            if (n) {
                size_t r = base + n;
                size_t prefix_end;
                while (s[r] && isspace((unsigned char)s[r])) r++;
                if (s[r] == '=' && s[r + 1] != '=') {
                    written |= (uint32_t)bit;
                    prefix_end = r + 1;
                    while (i < prefix_end && o + 1 < out_sz) out[o++] = ' ';
                    i = prefix_end;
                    continue;
                }
            }
        }
        out[o++] = s[i++];
    }
    out[o] = '\0';
    return written;
}

static int post_call_effect(const char **codes, int start, int end,
                            MaskMap *entry, int depth, uint32_t track,
                            int *read_all, uint32_t *residual) {
    uint32_t written = 0;
    int i;
    if (depth > 8) { *read_all = 1; *residual = 0; return 0; }
    track &= FLAG_ALL;
    if (track == 0) { *read_all = 0; *residual = 0; return 0; }
    for (i = start; i < end; i++) {
        const char *code = codes[i];
        const char *p = skip_ws_c(code);
        char cleaned[4096];
        uint32_t w;
        char op[32];
        int has_mask;
        if (!*p) continue;
        if (*p == '#' || strstr(p, "asm")) { *read_all = 1; *residual = 0; return 0; }
        if (has_label(p) || has_control(p)) { *read_all = 1; *residual = 0; return 0; }
        if (is_flag_reading_helper(p)) { *read_all = 1; *residual = 0; return 0; }
        w = strip_flag_writes(p, cleaned, sizeof(cleaned));
        if (w || strstr(p, "WC3_SET_PF") || strstr(p, "WC3_SET_AF")) {
            if (has_flag_read(cleaned)) { *read_all = 1; *residual = 0; return 0; }
            if (strstr(p, "WC3_SET_PF")) w |= FLAG_PF;
            if (strstr(p, "WC3_SET_AF")) w |= FLAG_AF;
            written |= w;
            if ((written & track) == track) { *read_all = 0; *residual = 0; return 0; }
            p = skip_ws_c(cleaned);
            if (!*p) continue;
        }
        if (find_helper(p, op, sizeof(op), &has_mask)) {
            uint32_t hw;
            if (has_mask) { *read_all = 1; *residual = 0; return 0; }
            hw = helper_write_mask(op);
            if ((hw & track) == track) { *read_all = 0; *residual = 0; return 0; }
            written |= hw;
            continue;
        }
        if (has_other_flags_helper(p)) { *read_all = 1; *residual = 0; return 0; }
        if (has_flag_read(p)) { *read_all = 1; *residual = 0; return 0; }
        if (contains_word(p, "return") || contains_word(p, "ret")) {
            *read_all = 0;
            *residual = track & ~written;
            return 0;
        }
        if (has_call(p)) {
            char target[64];
            uint32_t em = FLAG_ALL;
            if (!has_direct_target(p, target, sizeof(target)) ||
                !mask_find(entry, target, &em)) {
                *read_all = 1; *residual = 0; return 0;
            }
            if (em & track) { *read_all = 1; *residual = 0; return 0; }
            return post_call_effect(codes, i + 1, end, entry, depth + 1,
                                    track, read_all, residual);
        }
    }
    *read_all = 0;
    *residual = track & ~written;
    return 0;
}

static int cmp_stat(const void *a, const void *b) {
    const StatRow *x = (const StatRow *)a;
    const StatRow *y = (const StatRow *)b;
    double xs = x->weight * (double)x->rewrites;
    double ys = y->weight * (double)y->rewrites;
    if (xs != ys) return xs < ys ? 1 : -1;
    if (x->rewrites != y->rewrites) return x->rewrites < y->rewrites ? 1 : -1;
    if (x->candidates != y->candidates) return x->candidates < y->candidates ? 1 : -1;
    return strcmp(x->name, y->name);
}

static void stat_append(StatVec *v, const StatRow *row) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 64;
        v->v = (StatRow *)realloc(v->v, v->cap * sizeof(*v->v));
        if (!v->v) die("out of memory");
    }
    v->v[v->n++] = *row;
}

static void reason_add(ReasonVec *v, const char *reason) {
    size_t i;
    for (i = 0; i < v->n; i++) {
        if (strcmp(v->v[i].reason, reason) == 0) {
            v->v[i].count++;
            return;
        }
    }
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->v = (ReasonRow *)realloc(v->v, v->cap * sizeof(*v->v));
        if (!v->v) die("out of memory");
    }
    v->v[v->n].reason = reason;
    v->v[v->n].count = 1;
    v->n++;
}

static void finding_append(FindingVec *v, const Finding *f) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 256;
        v->v = (Finding *)realloc(v->v, v->cap * sizeof(*v->v));
        if (!v->v) die("out of memory");
    }
    v->v[v->n++] = *f;
}

static char *code_only(const char *raw, int *in_block) {
    size_t n = strlen(raw);
    char *out = (char *)malloc(n + 1);
    size_t i = 0, o = 0;
    char quote = 0;
    if (!out) die("out of memory");
    while (i < n) {
        char ch = raw[i];
        if (*in_block) {
            const char *close = strstr(raw + i, "*/");
            if (!close) { i = n; break; }
            i = (size_t)(close - raw) + 2;
            *in_block = 0;
            continue;
        }
        if (quote) {
            if (ch == '\\') { i += 2; continue; }
            if (ch == quote) { quote = 0; }
            i++;
            continue;
        }
        if (ch == '/' && i + 1 < n && raw[i + 1] == '/') break;
        if (ch == '/' && i + 1 < n && raw[i + 1] == '*') {
            *in_block = 1; i += 2; continue;
        }
        if (ch == '"' || ch == '\'') { quote = ch; i++; continue; }
        out[o++] = ch;
        i++;
    }
    out[o] = '\0';
    return out;
}

static void free_lines(SourceLines *L) {
    int i;
    for (i = 0; i < L->n; i++) {
        free(L->v[i].raw);
        free(L->v[i].code);
    }
    free(L->v);
    L->v = NULL;
    L->n = 0;
}

static int read_lines(const char *path, SourceLines *L) {
    size_t len = 0;
    char *buf = read_file(path, &len);
    size_t pos = 0;
    int in_block = 0;
    if (!buf) return 0;
    L->v = NULL;
    L->n = 0;
    while (pos < len) {
        size_t e = pos;
        size_t l;
        SourceLine line;
        while (e < len && buf[e] != '\n') e++;
        l = e - pos;
        if (l && buf[pos + l - 1] == '\r') l--;
        line.raw = (char *)malloc(l + 1);
        if (!line.raw) die("out of memory");
        memcpy(line.raw, buf + pos, l);
        line.raw[l] = '\0';
        line.code = code_only(line.raw, &in_block);
        L->v = (SourceLine *)realloc(L->v, (size_t)(L->n + 1) * sizeof(*L->v));
        if (!L->v) die("out of memory");
        L->v[L->n++] = line;
        pos = (e < len) ? e + 1 : len;
    }
    free(buf);
    return 1;
}

static int is_func_header(const char *raw, char *name, size_t name_sz) {
    const char *p = skip_ws_c(raw);
    const char *start;
    size_t n;
    if (strncmp(p, "void", 4) != 0 || ident_char((unsigned char)p[4])) return 0;
    p = skip_ws_c(p + 4);
    if (strncmp(p, "L_", 2) != 0) return 0;
    start = p;
    p += 2;
    if (!isxdigit((unsigned char)*p)) return 0;
    while (isxdigit((unsigned char)*p)) p++;
    n = (size_t)(p - start);
    if (n >= name_sz) return 0;
    memcpy(name, start, n);
    name[n] = '\0';
    p = skip_ws_c(p);
    if (*p != '(') return 0;
    if (!strstr(p, "CPU")) return 0;
    if (strchr(p, ';')) return 0;
    return 1;
}

static int count_braces(const char *s) {
    int d = 0;
    for (; *s; s++) {
        if (*s == '{') d++;
        else if (*s == '}') d--;
    }
    return d;
}

static Function *parse_functions(SourceLines *L, size_t *out_count) {
    Function *v = NULL;
    size_t n = 0, cap = 0;
    int i = 0;
    while (i < L->n) {
        char fn[64];
        if (!is_func_header(L->v[i].raw, fn, sizeof(fn))) { i++; continue; }
        {
            int j = i + 1;
            int body_start = -1, end = -1, depth = 0;
            while (j < L->n) {
                const char *code = L->v[j].code;
                if (body_start < 0) {
                    if (strchr(code, '{')) {
                        body_start = j + 1;
                        depth = count_braces(code);
                    }
                } else {
                    depth += count_braces(code);
                    if (depth <= 0) { end = j; break; }
                }
                j++;
            }
            if (body_start >= 0 && end >= 0) {
                if (n == cap) {
                    cap = cap ? cap * 2 : 128;
                    v = (Function *)realloc(v, cap * sizeof(*v));
                    if (!v) die("out of memory");
                }
                snprintf(v[n].name, sizeof(v[n].name), "%s", fn);
                v[n].body_start = body_start;
                v[n].body_end = end;
                n++;
            }
            i = (j + 1 > i + 1) ? j + 1 : i + 1;
        }
    }
    *out_count = n;
    return v;
}

static void scan_file(const CorpusFile *file, MaskMap *entry, MaskMap *exit,
                      int trust_exit, ProfileEntry *prof, size_t prof_n,
                      StatVec *stats, ReasonVec *reasons, FindingVec *findings,
                      size_t *total_candidates, size_t *total_rewrites,
                      size_t *total_skipped) {
    SourceLines L;
    Function *funcs;
    size_t func_n = 0, fi;
    if (!read_lines(file->path, &L)) return;
    funcs = parse_functions(&L, &func_n);
    for (fi = 0; fi < func_n; fi++) {
        Function *f = &funcs[fi];
        Barrier *suffix;
        int i;
        StatRow st;
        int has_candidate = 0;
        memset(&st, 0, sizeof(st));
        snprintf(st.name, sizeof(st.name), "%s", f->name);
        snprintf(st.file, sizeof(st.file), "%s", file->name);
        suffix = (Barrier *)malloc((size_t)(f->body_end + 1) * sizeof(*suffix));
        if (!suffix) die("out of memory");
        for (i = f->body_end; i >= f->body_start; i--) {
            if (i == f->body_end) {
                suffix[i].kind = 1;
                suffix[i].reason = "function-end";
            } else {
                Barrier own = classify_barrier(L.v[i].code);
                if (own.kind) suffix[i] = own;
                else suffix[i] = suffix[i + 1];
            }
        }
        if (f->body_end >= 0) {
            suffix[f->body_end].kind = 1;
            suffix[f->body_end].reason = "function-end";
        }
        for (i = f->body_start; i < f->body_end; i++) {
            Candidate cand;
            Barrier b;
            const char *status = "skip";
            const char *reason;
            char replacement[1024];
            if (!match_candidate(L.v[i].raw, &cand)) continue;
            has_candidate = 1;
            st.candidates++;
            (*total_candidates)++;
            b = suffix[i + 1];
            status = (b.kind == 2) ? "would-rewrite" : "skip";
            reason = b.reason;
            if (b.kind == 1 && strcmp(b.reason, "function-end") == 0 &&
                exit && exit->n) {
                uint32_t em = FLAG_ALL;
                if (!trust_exit) {
                    reason = "exit-map-untrusted";
                } else if (mask_find(exit, f->name, &em) && em == 0) {
                    status = "would-rewrite";
                    reason = "exit-flags-dead";
                } else {
                    reason = "exit-flags-needed";
                }
            }
            if (b.kind == 2 && strcmp(b.reason, "call") == 0 && entry &&
                entry->n) {
                int call_i = -1;
                char target[64];
                {
                    const char **codes = (const char **)malloc(
                        (size_t)L.n * sizeof(*codes));
                    int k;
                    if (!codes) die("out of memory");
                    for (k = 0; k < L.n; k++) codes[k] = L.v[k].code;
                    if (!next_call(codes, i + 1, f->body_end, &call_i,
                                   target, sizeof(target))) {
                        status = "skip";
                        reason = "call-entry-unknown";
                    } else if (!target[0]) {
                        status = "skip";
                        reason = "call-entry-unknown";
                    } else {
                        uint32_t em = FLAG_ALL;
                        int read_all = 0;
                        uint32_t residual = 0;
                        if (!mask_find(entry, target, &em)) em = FLAG_ALL;
                        post_call_effect(codes, call_i + 1, f->body_end, entry,
                                         0, FLAG_ALL, &read_all, &residual);
                        if (em != 0) {
                            status = "skip";
                            reason = "call-entry-flag-read";
                        } else if (read_all) {
                            status = "skip";
                            reason = "call-post-flags-live";
                        } else if (!exit || exit->n == 0) {
                            if (residual) {
                                status = "skip";
                                reason = "call-exit-flags-unknown";
                            }
                        } else {
                            uint32_t need = FLAG_ALL;
                            if (!mask_find(exit, f->name, &need)) need = FLAG_ALL;
                            if (residual & need) {
                                status = "skip";
                                reason = "call-exit-flags-live";
                            }
                        }
                    }
                    free(codes);
                }
            }
            if (strcmp(status, "would-rewrite") == 0) {
                st.rewrites++;
                (*total_rewrites)++;
            } else {
                st.skipped++;
                (*total_skipped)++;
                reason_add(reasons, reason);
            }
            replacement[0] = '\0';
            if (strcmp(status, "would-rewrite") == 0) {
                char tail[256];
                int ind = cand.indent > 256 ? 256 : cand.indent;
                snprintf(tail, sizeof(tail), "%s", cand.tail);
                snprintf(replacement, sizeof(replacement),
                         "%.*s%sesp %c= %s;%s%s",
                         ind, L.v[i].raw, cand.ptr ? "c->" : "",
                         cand.op, cand.imm, tail[0] ? "  " : "", tail);
            }
            if (findings) {
                Finding fd;
                memset(&fd, 0, sizeof(fd));
                snprintf(fd.file, sizeof(fd.file), "%s", file->name);
                snprintf(fd.function, sizeof(fd.function), "%s", f->name);
                fd.line = i + 1;
                snprintf(fd.kind, sizeof(fd.kind), "flags_%s",
                         cand.op == '-' ? "sub" : "add");
                snprintf(fd.imm, sizeof(fd.imm), "%s", cand.imm);
                fd.status = status;
                fd.reason = reason;
                snprintf(fd.replacement, sizeof(fd.replacement), "%s", replacement);
                finding_append(findings, &fd);
            }
        }
        if (has_candidate) {
            ProfileEntry *pe = find_profile(prof, prof_n, f->name);
            if (pe) {
                st.weight = pe->weight;
                stat_append(stats, &st);
            }
        }
        free(suffix);
    }
    free(funcs);
    free_lines(&L);
}

static int cmp_finding(const void *a, const void *b) {
    const Finding *x = (const Finding *)a;
    const Finding *y = (const Finding *)b;
    int c = strcmp(x->file, y->file);
    if (c) return c;
    c = strcmp(x->function, y->function);
    if (c) return c;
    return x->line - y->line;
}

int main(int argc, char **argv) {
    const char *corpus = NULL;
    const char *call_effects = NULL;
    const char *profile = NULL;
    const char *out_path = NULL;
    const char *cand_path = NULL;
    const char *only = NULL;
    int trust_exit = 0;
    int top = 40;
    CorpusFile *files;
    ProfileEntry *prof = NULL;
    MaskMap entry;
    MaskMap exit;
    size_t count = 0, prof_n = 0, i;
    StatVec stats;
    ReasonVec reasons;
    FindingVec findings;
    size_t total_candidates = 0, total_rewrites = 0, total_skipped = 0;
    FILE *out = stdout;

    memset(&entry, 0, sizeof(entry));
    memset(&exit, 0, sizeof(exit));
    memset(&stats, 0, sizeof(stats));
    memset(&reasons, 0, sizeof(reasons));
    memset(&findings, 0, sizeof(findings));

    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--corpus") == 0 && i + 1 < (size_t)argc) {
            corpus = argv[++i];
        } else if (strcmp(argv[i], "--call-effects") == 0 && i + 1 < (size_t)argc) {
            call_effects = argv[++i];
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < (size_t)argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < (size_t)argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--candidates") == 0 && i + 1 < (size_t)argc) {
            cand_path = argv[++i];
        } else if (strcmp(argv[i], "--only") == 0 && i + 1 < (size_t)argc) {
            only = argv[++i];
        } else if (strcmp(argv[i], "--trust-exit-map") == 0) {
            trust_exit = 1;
        } else if (strcmp(argv[i], "--top") == 0 && i + 1 < (size_t)argc) {
            top = atoi(argv[++i]);
        } else {
            fprintf(stderr,
                    "usage: %s --corpus <dir> [--call-effects <json>] "
                    "[--profile <flat>] [--out hot.tsv] [--candidates all.tsv] "
                    "[--trust-exit-map] [--top N] [--only file.c]\n",
                    argv[0]);
            return 2;
        }
    }
    if (!corpus) {
        fprintf(stderr, "corpus_stack_scan: --corpus is required\n");
        return 2;
    }
    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "corpus_stack_scan: cannot write %s: %s\n",
                    out_path, strerror(errno));
            return 2;
        }
    }
    if (profile) prof = load_profile(profile, &prof_n);
    if (call_effects) {
        if (!load_mask_section(call_effects, "\"entry_reads\"", &entry) ||
            !load_mask_section(call_effects, "\"exit_flags_needed\"", &exit)) {
            return 1;
        }
        fprintf(stderr, "corpus_stack_scan: entry=%zu exit=%zu trust_exit=%d\n",
                entry.n, exit.n, trust_exit);
    }
    if (prof) fprintf(stderr, "corpus_stack_scan: profile=%zu\n", prof_n);

    files = list_corpus(corpus, &count);
    if (!files || count == 0) {
        fprintf(stderr, "corpus_stack_scan: corpus files=0 for %s\n", corpus);
        if (out_path) fclose(out);
        return 1;
    }
    fprintf(stderr, "corpus_stack_scan: corpus files=%zu\n", count);

    for (i = 0; i < count; i++) {
        if (only && strcmp(files[i].name, only) != 0) {
            free(files[i].path);
            free(files[i].name);
            continue;
        }
        scan_file(&files[i], &entry, &exit, trust_exit, prof, prof_n,
                  &stats, &reasons, cand_path ? &findings : NULL,
                  &total_candidates, &total_rewrites, &total_skipped);
        free(files[i].path);
        free(files[i].name);
    }
    free(files);

    fprintf(stderr,
            "corpus_stack_scan: candidates=%zu rewrites=%zu skipped=%zu\n",
            total_candidates, total_rewrites, total_skipped);
    for (i = 0; i < reasons.n; i++) {
        fprintf(stderr, "  skip[%s]=%zu\n", reasons.v[i].reason,
                reasons.v[i].count);
    }

    if (out_path) {
        fprintf(out,
                "function\tself_percent\tcandidates\trewrites\tskipped\tfile\n");
        qsort(stats.v, stats.n, sizeof(*stats.v), cmp_stat);
        for (i = 0; i < stats.n && (int)i < top; i++) {
            fprintf(out, "%s\t%.2f\t%zu\t%zu\t%zu\t%s\n",
                    stats.v[i].name, stats.v[i].weight,
                    stats.v[i].candidates, stats.v[i].rewrites,
                    stats.v[i].skipped, stats.v[i].file);
        }
        if (fclose(out) != 0) {
            fprintf(stderr, "corpus_stack_scan: close failed\n");
            return 2;
        }
    } else {
        /* No hot artifact requested: print the top rows to stdout. */
        fprintf(out,
                "function\tself_percent\tcandidates\trewrites\tskipped\tfile\n");
        qsort(stats.v, stats.n, sizeof(*stats.v), cmp_stat);
        for (i = 0; i < stats.n && (int)i < top; i++) {
            fprintf(out, "%s\t%.2f\t%zu\t%zu\t%zu\t%s\n",
                    stats.v[i].name, stats.v[i].weight,
                    stats.v[i].candidates, stats.v[i].rewrites,
                    stats.v[i].skipped, stats.v[i].file);
        }
    }

    if (cand_path) {
        FILE *cf = fopen(cand_path, "wb");
        if (!cf) {
            fprintf(stderr, "corpus_stack_scan: cannot write %s: %s\n",
                    cand_path, strerror(errno));
            return 2;
        }
        fprintf(cf, "file\tfunction\tline\tkind\timm\tstatus\treason\treplacement\n");
        qsort(findings.v, findings.n, sizeof(*findings.v), cmp_finding);
        for (i = 0; i < findings.n; i++) {
            fprintf(cf, "%s\t%s\t%d\t%s\t%s\t%s\t%s\t%s\n",
                    findings.v[i].file, findings.v[i].function,
                    findings.v[i].line, findings.v[i].kind,
                    findings.v[i].imm, findings.v[i].status,
                    findings.v[i].reason, findings.v[i].replacement);
        }
        fclose(cf);
    }

    free(entry.v);
    free(exit.v);
    free(prof);
    free(stats.v);
    free(reasons.v);
    free(findings.v);
    return 0;
}
