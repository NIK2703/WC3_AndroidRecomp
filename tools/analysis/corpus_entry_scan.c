/*
 * corpus_entry_scan.c - fast analysis-only scan for entry-flag candidates.
 *
 * The generated corpus is ~300 MiB.  This scanner is deliberately small and
 * single-purpose: it finds functions whose first flag-relevant operation is an
 * inline integer cmp/test (or sse_compare), before any control flow, call,
 * helper or explicit flag read.  Such a compare writes every guest flag, so the
 * function cannot observe caller entry flags; it is a candidate for a precise
 * entry_reads=0 result instead of the conservative 0x3F.
 *
 * This is not a lifter and not a product component.  It does not edit the
 * corpus and is not wired into the build.  It only reports addresses so a
 * separate, reviewed analysis pass can confirm the semantics.
 *
 * Build (MSYS2/UCRT64 gcc through ccache, BP-12):
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       -std=c11 -O2 -Wall -Wextra -c tools/analysis/corpus_entry_scan.c \
 *       -o build/tmp/corpus_entry_scan.o
 *   C:/msys64/usr/bin/ccache.exe C:/msys64/ucrt64/bin/gcc.exe \
 *       build/tmp/corpus_entry_scan.o -o build/tmp/corpus_entry_scan.exe
 *
 * Usage:
 *   build/tmp/corpus_entry_scan.exe --corpus <dir> [--out candidates.tsv]
 *
 * Output columns:
 *   file, function, line, kind
 * where kind is cmp, test or sse.
 *
 * Limits: generated C is assumed to keep the lifter's function shape
 * `void L_<hex>(CPU *restrict c)` and one-line source comments.  It is a
 * heuristic prefilter, not a replacement for call_exit_flags.py.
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
    const char *file;
    char function[64];
    int line;
    const char *kind;
} Candidate;

static void die(const char *msg) {
    fprintf(stderr, "corpus_entry_scan: %s\n", msg);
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
        fprintf(stderr, "corpus_entry_scan: cannot open %s: %s\n",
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
        fprintf(stderr, "corpus_entry_scan: no game_closed_*.c in %s\n", dir);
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
        fprintf(stderr, "corpus_entry_scan: cannot open %s: %s\n",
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

/* Remove comments from one line in place; retain the comment body in
 * `comment` so the caller can inspect the original opcode. */
static void split_comments(char *line, char *comment, size_t comment_cap) {
    char *src = line, *dst = line;
    size_t ci = 0;
    int in_block = 0;
    if (comment_cap) comment[0] = '\0';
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
            if (comment && ci + 1 < comment_cap) {
                comment[ci++] = *src;
                comment[ci] = '\0';
            }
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

static int line_is_label(const char *s) {
    if (!(isalpha((unsigned char)s[0]) || s[0] == '_')) return 0;
    while (*s && (isalnum((unsigned char)*s) || *s == '_')) s++;
    while (*s && isspace((unsigned char)*s)) s++;
    return *s == ':';
}

static int contains_word(const char *s, const char *word) {
    size_t n = strlen(word);
    const char *p = s;
    while ((p = strstr(p, word)) != NULL) {
        int left = (p == s) || !(isalnum((unsigned char)p[-1]) || p[-1] == '_');
        int right = !(isalnum((unsigned char)p[n]) || p[n] == '_');
        if (left && right) return 1;
        p += n;
    }
    return 0;
}

static int has_control(const char *s) {
    return contains_word(s, "if") || contains_word(s, "goto") ||
           contains_word(s, "switch") || contains_word(s, "while") ||
           contains_word(s, "for") || contains_word(s, "do") ||
           contains_word(s, "break") || contains_word(s, "continue") ||
           contains_word(s, "case") || contains_word(s, "return") ||
           contains_word(s, "else");
}

static int has_setcc(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "set")) != NULL) {
        const char *q = p + 3;
        int n = 0;
        while (*q && isalpha((unsigned char)*q) && n < 4) {
            q++;
            n++;
        }
        if (n > 0 && *q == '(') return 1;
        p += 3;
    }
    return 0;
}

static int has_flag_read(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "c->")) != NULL) {
        p += 3;
        if (strncmp(p, "cf", 2) == 0 || strncmp(p, "zf", 2) == 0 ||
            strncmp(p, "sf", 2) == 0 || strncmp(p, "of", 2) == 0 ||
            strncmp(p, "af", 2) == 0 || strncmp(p, "pf", 2) == 0) {
            return 1;
        }
    }
    return strstr(s, "WC3_PF_VALUE") != NULL ||
           strstr(s, "WC3_AF_VALUE") != NULL ||
           strstr(s, "sse_compare_lahf") != NULL ||
           strstr(s, "lahf") != NULL ||
           strstr(s, "pushfd") != NULL ||
           strstr(s, "popfd") != NULL ||
           strstr(s, "eflags_pack") != NULL ||
           has_setcc(s) ||
           strstr(s, "cmov") != NULL;
}

static int has_direct_call(const char *s) {
    const char *p = s;
    while ((p = strstr(p, "L_")) != NULL) {
        const char *q = p + 2;
        int n = 0;
        while (isxdigit((unsigned char)*q)) {
            q++;
            n++;
        }
        if (n > 0 && *q == '(') return 1;
        p += 2;
    }
    return 0;
}

static int has_call_or_helper(const char *s) {
    return strstr(s, "WC3_") != NULL ||
           strstr(s, "dispatch(") != NULL ||
           strstr(s, "dispatch_jmp(") != NULL ||
           strstr(s, "hle_call(") != NULL ||
           strstr(s, "wc3_clean_call(") != NULL ||
           strstr(s, "flags_") != NULL ||
           has_direct_call(s);
}

static int is_inline_cmp(const char *code, const char *comment,
                         const char **kind) {
    if (strstr(code, "sse_compare(") != NULL) {
        *kind = "sse";
        return 1;
    }
    if (strstr(code, "_fr_") == NULL ||
        strstr(code, "_fa_") == NULL ||
        strstr(code, "_fb_") == NULL) {
        return 0;
    }
    if (strstr(comment, ": cmp ") != NULL) {
        *kind = "cmp";
        return 1;
    }
    if (strstr(comment, ": test ") != NULL) {
        *kind = "test";
        return 1;
    }
    return 0;
}

static int has_flag_write(const char *s) {
    /* An explicit write before the compare means entry flags are not the
     * first observable state; the simple prefilter stops there. */
    const char *p = s;
    while ((p = strstr(p, "c->")) != NULL) {
        p += 3;
        if ((strncmp(p, "cf", 2) == 0 || strncmp(p, "zf", 2) == 0 ||
             strncmp(p, "sf", 2) == 0 || strncmp(p, "of", 2) == 0 ||
             strncmp(p, "af", 2) == 0 || strncmp(p, "pf", 2) == 0) &&
            strchr(p, '=') != NULL) {
            return 1;
        }
    }
    return strstr(s, "WC3_SET_PF") != NULL ||
           strstr(s, "WC3_SET_AF") != NULL;
}

static int count_braces(const char *s, int *depth) {
    int changed = 0;
    for (; *s; s++) {
        if (*s == '{') { (*depth)++; changed = 1; }
        else if (*s == '}') { (*depth)--; changed = 1; }
    }
    return changed;
}

static void scan_one(const CorpusFile *file, FILE *out,
                     size_t *out_functions, size_t *out_candidates) {
    size_t len = 0;
    char *buf = read_file(file->path, &len);
    char *p, *end;
    int line_no = 0;
    (void)len;

    if (!buf) return;
    p = buf;
    end = buf + strlen(buf);

    while (p < end) {
        char *line_end = strchr(p, '\n');
        char *line;
        char comment[512];
        char *trimmed;
        int is_header;

        if (!line_end) line_end = end;
        *line_end = '\0';
        line = p;
        line_no++;

        /* Function header: void L_<hex>(CPU *restrict c) */
        is_header = has_prefix(line, "void L_") &&
                    strstr(line, "(CPU *restrict c)") != NULL &&
                    strchr(line, ';') == NULL;
        if (!is_header) {
            p = line_end + 1;
            continue;
        }

        {
            char fn[64];
            const char *lp = line + 5; /* after "void " */
            size_t fi = 0;
            while (*lp && *lp != '(' && fi + 1 < sizeof(fn)) {
                fn[fi++] = *lp++;
            }
            fn[fi] = '\0';

            /* Find the opening brace. */
            p = line_end + 1;
            line_no++;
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
                line_no++;
            }
            if (p >= end) {
                free(buf);
                return;
            }

            (*out_functions)++;
            {
                int depth = 1;
                int first = 1;
                while (p < end && depth > 0) {
                    char *bend = strchr(p, '\n');
                    char *code_copy;
                    int before;
                    if (!bend) bend = end;
                    *bend = '\0';
                    line_no++;

                    code_copy = xstrdup(p);
                    split_comments(code_copy, comment, sizeof(comment));
                    trimmed = trim(code_copy);
                    before = depth;
                    count_braces(trimmed, &depth);

                    if (first && depth <= 0) {
                        first = 0;
                    } else if (*trimmed) {
                        const char *kind = NULL;
                        first = 0;
                        if (is_inline_cmp(trimmed, comment, &kind)) {
                            /* The compare must be the only flag-relevant
                             * operation on the line.  A call or helper before
                             * the compare could observe entry flags. */
                            if (!has_control(trimmed) &&
                                !has_flag_read(trimmed) &&
                                !has_call_or_helper(trimmed) &&
                                !has_flag_write(trimmed)) {
                                fprintf(out, "%s\t%s\t%d\t%s\n",
                                        file->name, fn, line_no, kind);
                                (*out_candidates)++;
                            }
                            free(code_copy);
                            p = bend + 1;
                            break;
                        }
                        if (line_is_label(trimmed) || has_control(trimmed) ||
                            has_flag_read(trimmed) || has_call_or_helper(trimmed) ||
                            has_flag_write(trimmed)) {
                            free(code_copy);
                            p = bend + 1;
                            break;
                        }
                    }
                    free(code_copy);
                    p = bend + 1;
                    (void)before;
                }
            }
        }
    }
    free(buf);
}

int main(int argc, char **argv) {
    const char *corpus = NULL;
    const char *out_path = NULL;
    CorpusFile *files;
    size_t count = 0, i;
    size_t functions = 0, candidates = 0;
    FILE *out = stdout;

    for (i = 1; i < (size_t)argc; i++) {
        if (strcmp(argv[i], "--corpus") == 0 && i + 1 < (size_t)argc) {
            corpus = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < (size_t)argc) {
            out_path = argv[++i];
        } else {
            fprintf(stderr, "usage: %s --corpus <dir> [--out file]\n", argv[0]);
            return 2;
        }
    }
    if (!corpus) {
        fprintf(stderr, "usage: %s --corpus <dir> [--out file]\n", argv[0]);
        return 2;
    }
    if (out_path) {
        out = fopen(out_path, "wb");
        if (!out) {
            fprintf(stderr, "corpus_entry_scan: cannot write %s: %s\n",
                    out_path, strerror(errno));
            return 2;
        }
    }

    files = list_corpus(corpus, &count);
    if (!files || count == 0) {
        if (out_path) fclose(out);
        return 1;
    }

    fprintf(out, "file\tfunction\tline\tkind\n");
    for (i = 0; i < count; i++) {
        scan_one(&files[i], out, &functions, &candidates);
        free(files[i].path);
        free(files[i].name);
    }
    free(files);
    if (out_path && fclose(out) != 0) {
        fprintf(stderr, "corpus_entry_scan: close failed\n");
        return 2;
    }
    fprintf(stderr,
            "corpus_entry_scan: files=%zu functions=%zu first_compare=%zu\n",
            count, functions, candidates);
    return 0;
}
