/*
 * corpus_hot_helpers.c - fast hotness-weighted helper-site screen.
 *
 * This is the C replacement for the corpus-wide part of the old Python
 * hot-rank pass.  It reads the fixed simpleperf flat profile and the generated
 * corpus, and reports, for every profiled guest function, how many flags_*
 * helper sites are present, how many are stack-adjust shaped, and how many
 * guest flag reads occur.  The result is a screen (an upper bound on rewrite
 * candidates), not a replacement for state_boundary_flags' proof.  It exists
 * so a 300 MiB scan does not need Python.
 *
 * Build (MSYS2/UCRT64 gcc through ccache, BP-12):
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       -std=c11 -O2 -Wall -Wextra -c tools/analysis/corpus_hot_helpers.c \
 *       -o build/tmp/corpus_hot_helpers.o
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       build/tmp/corpus_hot_helpers.o -o build/tmp/corpus_hot_helpers.exe
 *
 * Usage:
 *   build/tmp/corpus_hot_helpers.exe --corpus <dir> \
 *       --profile <simpleperf-flat.txt> [--call-effects <json>] \
 *       [--out hot.tsv] [--top 40]
 *
 * Output columns:
 *   function, self_percent, entry_mask, helper_sites, stack_sites, flag_reads,
 *   body_lines, file
 *
 * This tool is analysis-only: it does not edit generated C and is not wired
 * into a build.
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

typedef struct {
    char *path;
    char *name;
} CorpusFile;

typedef struct {
    char name[64];
    double weight;
} ProfileEntry;

typedef struct {
    char name[64];
    uint32_t mask;
} EntryEntry;

typedef struct {
    char name[64];
    double weight;
    uint32_t entry;
    int has_entry;
    size_t helper_sites;
    size_t stack_sites;
    size_t flag_reads;
    size_t body_lines;
    char file[64];
} HotRow;

static void die(const char *msg) {
    fprintf(stderr, "corpus_hot_helpers: %s\n", msg);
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
        fprintf(stderr, "corpus_hot_helpers: cannot open %s: %s\n",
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
        fprintf(stderr, "corpus_hot_helpers: no game_closed_*.c in %s\n", dir);
        *out_count = 0;
        return NULL;
    }
    do {
        char full[PATH_MAX_LEN];
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        if (!has_prefix(fd.cFileName, "game_closed_") ||
            !has_suffix(fd.cFileName, ".c")) {
            continue;
        }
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
        fprintf(stderr, "corpus_hot_helpers: cannot open %s: %s\n",
                dir, strerror(errno));
        *out_count = 0;
        return NULL;
    }
    while ((ent = readdir(d)) != NULL) {
        char full[PATH_MAX_LEN];
        if (!has_prefix(ent->d_name, "game_closed_") ||
            !has_suffix(ent->d_name, ".c")) {
            continue;
        }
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

static int cmp_entry(const void *a, const void *b) {
    const EntryEntry *x = (const EntryEntry *)a;
    const EntryEntry *y = (const EntryEntry *)b;
    return strcmp(x->name, y->name);
}

static ProfileEntry *load_profile(const char *path, size_t *out_count) {
    FILE *f = fopen(path, "r");
    ProfileEntry *rows = NULL;
    size_t count = 0, cap = 0;
    char line[4096];
    if (!f) {
        fprintf(stderr, "corpus_hot_helpers: cannot open profile %s: %s\n",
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

static EntryEntry *load_entry_map(const char *path, size_t *out_count) {
    FILE *f = fopen(path, "r");
    EntryEntry *rows = NULL;
    size_t count = 0, cap = 0;
    char line[4096];
    int in_entry = 0;
    if (!f) {
        fprintf(stderr, "corpus_hot_helpers: cannot open call effects %s: %s\n",
                path, strerror(errno));
        *out_count = 0;
        return NULL;
    }
    while (fgets(line, sizeof(line), f)) {
        char *p, *q, *colon, *end;
        if (!in_entry) {
            if (strstr(line, "\"entry_reads\"")) in_entry = 1;
            continue;
        }
        p = strchr(line, '"');
        if (!p) {
            if (strchr(line, '}')) break;
            continue;
        }
        q = strchr(p + 1, '"');
        if (!q) {
            if (strchr(line, '}')) break;
            continue;
        }
        colon = strchr(q + 1, ':');
        if (!colon) continue;
        {
            size_t n = (size_t)(q - (p + 1));
            if (n == 0 || n >= 64) continue;
            if (count == cap) {
                cap = cap ? cap * 2 : 1024;
                rows = (EntryEntry *)realloc(rows, cap * sizeof(*rows));
                if (!rows) die("out of memory");
            }
            memcpy(rows[count].name, p + 1, n);
            rows[count].name[n] = '\0';
            rows[count].mask = (uint32_t)strtoul(colon + 1, &end, 0);
            count++;
        }
        if (strchr(line, '}')) break;
    }
    fclose(f);
    if (count) qsort(rows, count, sizeof(*rows), cmp_entry);
    *out_count = count;
    return rows;
}

static EntryEntry *find_entry(EntryEntry *rows, size_t n, const char *name) {
    EntryEntry key;
    if (n == 0) return NULL;
    snprintf(key.name, sizeof(key.name), "%s", name);
    key.mask = 0;
    return (EntryEntry *)bsearch(&key, rows, n, sizeof(*rows), cmp_entry);
}

static void split_comments(char *line) {
    char *src = line, *dst = line;
    int in_block = 0;
    while (*src) {
        if (!in_block && src[0] == '/' && src[1] == '*') {
            in_block = 1;
            src += 2;
            continue;
        }
        if (in_block && src[0] == '*' && src[1] == '/') {
            in_block = 0;
            src += 2;
            continue;
        }
        if (in_block) {
            src++;
            continue;
        }
        if (src[0] == '/' && src[1] == '/') break;
        *dst++ = *src++;
    }
    *dst = '\0';
}

static char *trim(char *s) {
    char *e;
    while (*s && isspace((unsigned char)*s)) s++;
    e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = '\0';
    return s;
}

static int has_flag_read(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "c->")) != NULL) {
        p += 3;
        if (strncmp(p, "cf", 2) == 0 || strncmp(p, "zf", 2) == 0 ||
            strncmp(p, "sf", 2) == 0 || strncmp(p, "of", 2) == 0 ||
            strncmp(p, "af", 2) == 0 || strncmp(p, "pf", 2) == 0 ||
            strncmp(p, "flags", 5) == 0) {
            return 1;
        }
    }
    return strstr(s, "lahf") != NULL || strstr(s, "pushfd") != NULL ||
           strstr(s, "popfd") != NULL || strstr(s, "eflags_pack") != NULL;
}

static int count_braces(const char *s, int *depth) {
    for (; *s; s++) {
        if (*s == '{') (*depth)++;
        else if (*s == '}') (*depth)--;
    }
    return 0;
}

static int cmp_hot_sites(const void *a, const void *b) {
    const HotRow *x = (const HotRow *)a;
    const HotRow *y = (const HotRow *)b;
    if (x->helper_sites != y->helper_sites) {
        return x->helper_sites < y->helper_sites ? 1 : -1;
    }
    if (x->weight != y->weight) return x->weight < y->weight ? 1 : -1;
    return strcmp(x->name, y->name);
}

static void scan_one(const CorpusFile *file, ProfileEntry *prof, size_t prof_n,
                     EntryEntry *entries, size_t entry_n,
                     HotRow **rows, size_t *row_count, size_t *row_cap,
                     size_t *total_helpers, size_t *total_stack) {
    size_t len = 0;
    char *buf = read_file(file->path, &len);
    char *p, *end;
    int line_no = 0;
    (void)line_no;
    if (!buf) return;
    p = buf;
    end = buf + strlen(buf);

    while (p < end) {
        char *line_end = strchr(p, '\n');
        char *line;
        if (!line_end) line_end = end;
        *line_end = '\0';
        line = p;

        if (has_prefix(line, "void L_") &&
            strstr(line, "(CPU *restrict c)") != NULL &&
            strchr(line, ';') == NULL) {
            char fn[64];
            const char *lp = line + 5;
            size_t fi = 0;
            ProfileEntry *pe;
            while (*lp && *lp != '(' && fi + 1 < sizeof(fn)) fn[fi++] = *lp++;
            fn[fi] = '\0';
            p = line_end + 1;

            /* Find the opening brace. */
            while (p < end) {
                char *bend = strchr(p, '\n');
                char *b;
                if (!bend) bend = end;
                *bend = '\0';
                b = p;
                while (*b && isspace((unsigned char)*b)) b++;
                if (*b == '{') {
                    p = bend + 1;
                    break;
                }
                p = bend + 1;
            }

            if (p < end) {
                int depth = 1;
                size_t helpers = 0, stack = 0, reads = 0, body = 0;
                while (p < end && depth > 0) {
                    char *bend = strchr(p, '\n');
                    char *code;
                    char *t;
                    if (!bend) bend = end;
                    *bend = '\0';
                    code = (char *)malloc(strlen(p) + 1);
                    if (!code) die("out of memory");
                    strcpy(code, p);
                    split_comments(code);
                    t = trim(code);
                    if (*t) {
                        body++;
                        count_braces(t, &depth);
                        {
                            const char *s = t;
                            while ((s = strstr(s, "flags_")) != NULL) {
                                helpers++;
                                s += 6;
                            }
                        }
                        if (strstr(t, "esp") != NULL &&
                            strstr(t, "flags_") != NULL) {
                            stack++;
                        }
                        if (has_flag_read(t)) reads++;
                    }
                    free(code);
                    p = bend + 1;
                }
                *total_helpers += helpers;
                *total_stack += stack;
                pe = find_profile(prof, prof_n, fn);
                if (pe) {
                    HotRow *r;
                    EntryEntry *ee;
                    if (*row_count == *row_cap) {
                        *row_cap = *row_cap ? *row_cap * 2 : 64;
                        *rows = (HotRow *)realloc(*rows,
                                                  *row_cap * sizeof(**rows));
                        if (!*rows) die("out of memory");
                    }
                    r = &(*rows)[(*row_count)++];
                    memset(r, 0, sizeof(*r));
                    snprintf(r->name, sizeof(r->name), "%s", fn);
                    r->weight = pe->weight;
                    r->helper_sites = helpers;
                    r->stack_sites = stack;
                    r->flag_reads = reads;
                    r->body_lines = body;
                    snprintf(r->file, sizeof(r->file), "%s", file->name);
                    ee = find_entry(entries, entry_n, fn);
                    if (ee) {
                        r->entry = ee->mask;
                        r->has_entry = 1;
                    }
                }
            }
        } else {
            p = line_end + 1;
        }
    }
    free(buf);
}

int main(int argc, char **argv) {
    const char *corpus = NULL;
    const char *profile = NULL;
    const char *call_effects = NULL;
    const char *out_path = NULL;
    int top = 40;
    CorpusFile *files;
    ProfileEntry *prof;
    EntryEntry *entries = NULL;
    size_t count = 0, prof_n = 0, entry_n = 0, i;
    size_t row_count = 0, row_cap = 0;
    size_t total_helpers = 0, total_stack = 0;
    HotRow *rows = NULL;
    FILE *out = stdout;

    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--corpus") == 0 && i + 1 < (size_t)argc) {
            corpus = argv[++i];
        } else if (strcmp(argv[i], "--profile") == 0 && i + 1 < (size_t)argc) {
            profile = argv[++i];
        } else if (strcmp(argv[i], "--call-effects") == 0 && i + 1 < (size_t)argc) {
            call_effects = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < (size_t)argc) {
            out_path = argv[++i];
        } else if (strcmp(argv[i], "--top") == 0 && i + 1 < (size_t)argc) {
            top = atoi(argv[++i]);
        } else {
            fprintf(stderr,
                    "usage: %s --corpus <dir> --profile <flat> "
                    "[--call-effects <json>] [--out file] [--top N]\n",
                    argv[0]);
            return 2;
        }
    }
    if (!corpus || !profile) {
        fprintf(stderr, "corpus and profile are required\n");
        return 2;
    }
    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "corpus_hot_helpers: cannot write %s: %s\n",
                    out_path, strerror(errno));
            return 2;
        }
    }

    prof = load_profile(profile, &prof_n);
    if (!prof || prof_n == 0) {
        fprintf(stderr, "corpus_hot_helpers: no L_ symbols parsed from %s\n",
                profile);
        if (out_path) fclose(out);
        return 1;
    }
    fprintf(stderr, "corpus_hot_helpers: profile entries=%zu\n", prof_n);
    if (call_effects) entries = load_entry_map(call_effects, &entry_n);

    files = list_corpus(corpus, &count);
    if (!files || count == 0) {
        fprintf(stderr, "corpus_hot_helpers: corpus files=0 for %s\n", corpus);
        if (out_path) fclose(out);
        return 1;
    }
    fprintf(stderr, "corpus_hot_helpers: corpus files=%zu\n", count);

    for (i = 0; i < count; i++) {
        scan_one(&files[i], prof, prof_n, entries, entry_n,
                 &rows, &row_count, &row_cap, &total_helpers, &total_stack);
        free(files[i].path);
        free(files[i].name);
    }
    free(files);
    free(prof);
    free(entries);
    fprintf(stderr, "corpus_hot_helpers: scan done rows=%zu helpers=%zu\n",
            row_count, total_helpers);

    fprintf(out,
            "function\tself_percent\tentry_mask\thelper_sites\t"
            "stack_sites\tflag_reads\tbody_lines\tfile\n");
    qsort(rows, row_count, sizeof(*rows), cmp_hot_sites);
    for (i = 0; i < row_count && (int)i < top; i++) {
        if (rows[i].has_entry) {
            fprintf(out, "%s\t%.2f\t0x%02X\t%zu\t%zu\t%zu\t%zu\t%s\n",
                    rows[i].name, rows[i].weight, rows[i].entry,
                    rows[i].helper_sites, rows[i].stack_sites,
                    rows[i].flag_reads, rows[i].body_lines, rows[i].file);
        } else {
            fprintf(out, "%s\t%.2f\t-\t%zu\t%zu\t%zu\t%zu\t%s\n",
                    rows[i].name, rows[i].weight,
                    rows[i].helper_sites, rows[i].stack_sites,
                    rows[i].flag_reads, rows[i].body_lines, rows[i].file);
        }
    }
    if (out_path && fclose(out) != 0) {
        fprintf(stderr, "corpus_hot_helpers: close failed\n");
        return 2;
    }
    fprintf(stderr,
            "corpus_hot_helpers: profiled=%zu hot_rows=%zu "
            "total_helper_sites=%zu total_stack_sites=%zu\n",
            prof_n, row_count, total_helpers, total_stack);
    free(rows);
    return 0;
}
