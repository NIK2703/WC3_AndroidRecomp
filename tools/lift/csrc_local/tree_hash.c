/* tree_hash.c - deterministic SHA-256 tree identity and A/B comparison.
 *
 * Optimization and LiftPass work repeatedly needs two cheap checks:
 *
 *   1. an idempotence check: rerun the same pass over its own output and prove
 *      that every generated file is byte-identical;
 *   2. a corpus fingerprint independent of directory order, CRLF handling or
 *      the machine that produced the files.
 *
 * The hash is over a sorted relative-path list.  Each entry contributes its
 * normalised path, file size and SHA-256 digest, so a renamed or truncated
 * file cannot be hidden by an unchanged aggregate.  Only regular files are
 * visited; symlinks are not followed by dir_walk.
 *
 * Usage:
 *   tree_hash hash --dir DIR [--suffix .c] [--out FILE] [--json FILE]
 *   tree_hash compare --a DIR --b DIR [--suffix .c] [--json FILE]
 *                       [--max-details N] [--quiet]
 *   tree_hash --self-test
 *
 * Exit codes: 0 equal/success, 1 trees differ, 2 usage or I/O error.
 */
#include "dirwalk.h"
#include "sha256.h"

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <unistd.h>
#endif

typedef struct {
    char *path;
    char sha[65];
    uint64_t size;
} Entry;

typedef struct {
    Entry *v;
    size_t n;
    size_t cap;
} Entries;

typedef struct {
    char root[DIR_MAX_PATH];
    size_t root_len;
    const char *suffix;
    Entries *out;
} WalkCtx;

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fputs("tree_hash: ", stderr);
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

static void entries_push(Entries *e, const char *path, uint64_t size,
                         const char *sha)
{
    if (e->n == e->cap) {
        e->cap = e->cap ? e->cap * 2 : 256;
        e->v = (Entry *)xrealloc(e->v, e->cap * sizeof *e->v);
    }
    e->v[e->n].path = xstrdup(path);
    e->v[e->n].size = size;
    memcpy(e->v[e->n].sha, sha, 65);
    e->n++;
}

static void entries_free(Entries *e)
{
    size_t i;
    for (i = 0; i < e->n; i++) free(e->v[i].path);
    free(e->v);
    memset(e, 0, sizeof *e);
}

static int cmp_entry(const void *a, const void *b)
{
    const Entry *x = (const Entry *)a;
    const Entry *y = (const Entry *)b;
    return strcmp(x->path, y->path);
}

static int visit_file(const char *path, void *user)
{
    WalkCtx *w = (WalkCtx *)user;
    char norm[DIR_MAX_PATH];
    char rel[DIR_MAX_PATH];
    const char *p;
    struct stat st;
    char sha[65];

    if (strlen(path) >= sizeof norm) {
        fprintf(stderr, "tree_hash: path too long: %s\n", path);
        return 1;
    }
    strcpy(norm, path);
    path_slash(norm);

    if (strncmp(norm, w->root, w->root_len) == 0) {
        p = norm + w->root_len;
        while (*p == '/') p++;
    } else {
        p = norm;
    }
    if (!*p) return 0;
    if (w->suffix && !path_ends_with(p, w->suffix)) return 0;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return 0;
    if (strlen(p) >= sizeof rel) {
        fprintf(stderr, "tree_hash: relative path too long: %s\n", p);
        return 1;
    }
    strcpy(rel, p);
    if (sha256_file(path, sha) != 0) {
        fprintf(stderr, "tree_hash: cannot hash %s\n", path);
        return 1;
    }
    entries_push(w->out, rel, (uint64_t)st.st_size, sha);
    return 0;
}

static int load_tree(const char *root, const char *suffix, Entries *out)
{
    WalkCtx w;
    size_t i;

    memset(out, 0, sizeof *out);
    if (strlen(root) >= sizeof w.root) {
        fprintf(stderr, "tree_hash: root path too long: %s\n", root);
        return -1;
    }
    strcpy(w.root, root);
    path_slash(w.root);
    while (strlen(w.root) > 1 && w.root[strlen(w.root) - 1] == '/')
        w.root[strlen(w.root) - 1] = 0;
    w.root_len = strlen(w.root);
    w.suffix = suffix;
    w.out = out;
    if (dir_walk(root, visit_file, &w) != 0) {
        entries_free(out);
        return -1;
    }
    qsort(out->v, out->n, sizeof *out->v, cmp_entry);
    for (i = 1; i < out->n; i++) {
        if (strcmp(out->v[i - 1].path, out->v[i].path) == 0) {
            fprintf(stderr, "tree_hash: duplicate path: %s\n", out->v[i].path);
            entries_free(out);
            return -1;
        }
    }
    return 0;
}

static void feed(sha256_ctx *s, const void *p, size_t n)
{
    sha256_update(s, p, n);
}

static void feedf(sha256_ctx *s, const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    feed(s, buf, strlen(buf));
}

static void tree_digest(const Entries *e, char out[65])
{
    sha256_ctx s;
    unsigned char digest[32];
    size_t i;

    sha256_init(&s);
    feed(&s, "tree_hash-v1\n", 13u);
    for (i = 0; i < e->n; i++) {
        feed(&s, e->v[i].path, strlen(e->v[i].path));
        feed(&s, "\0", 1u);
        feed(&s, e->v[i].sha, 64u);
        feed(&s, "\0", 1u);
        feedf(&s, "%llu\n", (unsigned long long)e->v[i].size);
    }
    feedf(&s, "files=%llu\n", (unsigned long long)e->n);
    sha256_final(&s, digest);
    sha256_hex(digest, out);
}

typedef struct {
    size_t missing_a;
    size_t extra_a;
    size_t different;
    size_t same;
} CompareStats;

static int compare_trees(const Entries *a, const Entries *b, CompareStats *st,
                         size_t max_details)
{
    size_t i = 0, j = 0;
    size_t shown_missing = 0, shown_extra = 0, shown_diff = 0;

    memset(st, 0, sizeof *st);
    while (i < a->n || j < b->n) {
        int cmp;
        if (i >= a->n) cmp = 1;
        else if (j >= b->n) cmp = -1;
        else cmp = strcmp(a->v[i].path, b->v[j].path);
        if (cmp < 0) {
            st->missing_a++;
            if (shown_missing < max_details) {
                printf("missing in B: %s\n", a->v[i].path);
                shown_missing++;
            }
            i++;
        } else if (cmp > 0) {
            st->extra_a++;
            if (shown_extra < max_details) {
                printf("extra in B: %s\n", b->v[j].path);
                shown_extra++;
            }
            j++;
        } else {
            if (a->v[i].size != b->v[j].size ||
                memcmp(a->v[i].sha, b->v[j].sha, 65) != 0) {
                st->different++;
                if (shown_diff < max_details) {
                    printf("different: %s (A %llu B %llu bytes)\n",
                           a->v[i].path,
                           (unsigned long long)a->v[i].size,
                           (unsigned long long)b->v[j].size);
                    shown_diff++;
                }
            } else {
                st->same++;
            }
            i++;
            j++;
        }
    }
    if (max_details &&
        (shown_missing == max_details || shown_extra == max_details ||
         shown_diff == max_details))
        printf("(details truncated at %llu)\n",
               (unsigned long long)max_details);
    return (st->missing_a || st->extra_a || st->different) ? 1 : 0;
}

static void write_json(const char *path, const char *a_root, const char *b_root,
                       const Entries *a, const Entries *b, const char *sha_a,
                       const char *sha_b, const CompareStats *st, int identical)
{
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot write %s", path);
    fprintf(f,
            "{\n"
            "  \"schema\": 1,\n"
            "  \"a\": {\"files\": %llu, \"sha256\": \"%s\"},\n"
            "  \"b\": {\"files\": %llu, \"sha256\": \"%s\"},\n"
            "  \"identical\": %s,\n"
            "  \"same\": %llu,\n"
            "  \"different\": %llu,\n"
            "  \"missing_in_b\": %llu,\n"
            "  \"extra_in_b\": %llu\n"
            "}\n",
            (unsigned long long)a->n, sha_a,
            (unsigned long long)b->n, sha_b,
            identical ? "true" : "false",
            (unsigned long long)st->same,
            (unsigned long long)st->different,
            (unsigned long long)st->missing_a,
            (unsigned long long)st->extra_a);
    fclose(f);
    (void)a_root;
    (void)b_root;
}

static int cmd_hash(int argc, char **argv)
{
    const char *dir = NULL;
    const char *suffix = NULL;
    const char *out_path = NULL;
    const char *json_path = NULL;
    int quiet = 0;
    Entries e;
    char sha[65];
    FILE *f;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--dir") == 0 && i + 1 < argc) dir = argv[++i];
        else if (strcmp(argv[i], "--suffix") == 0 && i + 1 < argc) suffix = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) out_path = argv[++i];
        else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_path = argv[++i];
        else if (strcmp(argv[i], "--quiet") == 0) quiet = 1;
        else die("unknown argument: %s", argv[i]);
    }
    if (!dir) die("hash requires --dir");
    if (load_tree(dir, suffix, &e) != 0) return 2;
    tree_digest(&e, sha);
    if (!quiet) {
        printf("tree_hash: files=%llu sha256=%s\n",
               (unsigned long long)e.n, sha);
    }
    if (out_path) {
        f = fopen(out_path, "wb");
        if (!f) die("cannot write %s", out_path);
        fprintf(f, "%s\n", sha);
        fclose(f);
    }
    if (json_path) {
        f = fopen(json_path, "wb");
        if (!f) die("cannot write %s", json_path);
        fprintf(f,
                "{\"schema\":1,\"files\":%llu,\"sha256\":\"%s\"}\n",
                (unsigned long long)e.n, sha);
        fclose(f);
    }
    entries_free(&e);
    return 0;
}

static int cmd_compare(int argc, char **argv)
{
    const char *a_root = NULL;
    const char *b_root = NULL;
    const char *suffix = NULL;
    const char *json_path = NULL;
    size_t max_details = 20;
    int quiet = 0;
    Entries a, b;
    CompareStats st;
    char sha_a[65], sha_b[65];
    int differ;
    int i;

    for (i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--a") == 0 && i + 1 < argc) a_root = argv[++i];
        else if (strcmp(argv[i], "--b") == 0 && i + 1 < argc) b_root = argv[++i];
        else if (strcmp(argv[i], "--suffix") == 0 && i + 1 < argc) suffix = argv[++i];
        else if (strcmp(argv[i], "--json") == 0 && i + 1 < argc) json_path = argv[++i];
        else if (strcmp(argv[i], "--max-details") == 0 && i + 1 < argc) {
            char *end;
            unsigned long v = strtoul(argv[++i], &end, 10);
            if (*end || v > 1000000u) die("bad --max-details");
            max_details = (size_t)v;
        } else if (strcmp(argv[i], "--quiet") == 0) quiet = 1;
        else die("unknown argument: %s", argv[i]);
    }
    if (!a_root || !b_root) die("compare requires --a and --b");
    if (load_tree(a_root, suffix, &a) != 0) return 2;
    if (load_tree(b_root, suffix, &b) != 0) {
        entries_free(&a);
        return 2;
    }
    tree_digest(&a, sha_a);
    tree_digest(&b, sha_b);
    differ = compare_trees(&a, &b, &st, quiet ? 0 : max_details);
    if (!quiet) {
        printf("tree_hash: A files=%llu sha256=%s\n",
               (unsigned long long)a.n, sha_a);
        printf("tree_hash: B files=%llu sha256=%s\n",
               (unsigned long long)b.n, sha_b);
        printf("tree_hash: %s (same=%llu different=%llu missing=%llu extra=%llu)\n",
               differ ? "DIFFER" : "identical",
               (unsigned long long)st.same,
               (unsigned long long)st.different,
               (unsigned long long)st.missing_a,
               (unsigned long long)st.extra_a);
    }
    if (json_path)
        write_json(json_path, a_root, b_root, &a, &b, sha_a, sha_b, &st,
                   !differ);
    entries_free(&a);
    entries_free(&b);
    return differ ? 1 : 0;
}

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fputs(text, f);
    fclose(f);
    return 0;
}

static int join_path(char *out, size_t cap, const char *dir, const char *name)
{
    size_t a = strlen(dir), b = strlen(name);
    if (a + 1 + b >= cap) return -1;
    memcpy(out, dir, a);
    out[a] = '/';
    memcpy(out + a + 1, name, b + 1);
    return 0;
}

static int make_temp_dir(char *dir, size_t cap)
{
#if defined(_WIN32)
    char tmp[MAX_PATH];
    char file[MAX_PATH];
    DWORD n = GetTempPathA(MAX_PATH, tmp);
    if (!n || n >= MAX_PATH) return -1;
    if (GetTempFileNameA(tmp, "th", 0, file) == 0) return -1;
    DeleteFileA(file);
    if (!CreateDirectoryA(file, NULL)) return -1;
    if (strlen(file) >= cap) {
        RemoveDirectoryA(file);
        return -1;
    }
    strcpy(dir, file);
    return 0;
#else
    const char *tmp = getenv("TMPDIR");
    char tmpl[DIR_MAX_PATH];
    if (!tmp || !*tmp) tmp = getenv("HOME");
    if (!tmp || !*tmp) tmp = ".";
    if (snprintf(tmpl, sizeof tmpl, "%s/tree_hash_XXXXXX", tmp) >=
        (int)sizeof tmpl)
        return -1;
    if (!mkdtemp(tmpl)) return -1;
    if (strlen(tmpl) >= cap) {
        rmdir(tmpl);
        return -1;
    }
    strcpy(dir, tmpl);
    return 0;
#endif
}

static int remove_file(const char *path)
{
#if defined(_WIN32)
    return DeleteFileA(path) ? 0 : -1;
#else
    return unlink(path);
#endif
}

static int remove_dir(const char *path)
{
#if defined(_WIN32)
    return RemoveDirectoryA(path) ? 0 : -1;
#else
    return rmdir(path);
#endif
}

static int self_test(void)
{
    char dir[DIR_MAX_PATH];
    char a_path[DIR_MAX_PATH];
    char b_path[DIR_MAX_PATH];
    Entries a1, a2, b;
    char s1[65], s2[65], sb[65];
    CompareStats st;

    if (make_temp_dir(dir, sizeof dir) != 0) {
        fprintf(stderr, "tree_hash self-test: cannot create temp dir\n");
        return 1;
    }
    if (join_path(a_path, sizeof a_path, dir, "a.txt") != 0 ||
        join_path(b_path, sizeof b_path, dir, "b.txt") != 0) {
        fprintf(stderr, "tree_hash self-test: temp path too long\n");
        remove_dir(dir);
        return 1;
    }
    if (write_text(a_path, "alpha\n") != 0 ||
        write_text(b_path, "beta\n") != 0) {
        fprintf(stderr, "tree_hash self-test: cannot write fixture\n");
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    if (load_tree(dir, ".txt", &a1) != 0 ||
        load_tree(dir, ".txt", &a2) != 0) {
        fprintf(stderr, "tree_hash self-test: load failed\n");
        entries_free(&a1);
        entries_free(&a2);
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    tree_digest(&a1, s1);
    tree_digest(&a2, s2);
    if (strcmp(s1, s2) != 0 || a1.n != 2u) {
        fprintf(stderr, "tree_hash self-test: hash is not deterministic\n");
        entries_free(&a1);
        entries_free(&a2);
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    if (write_text(b_path, "beta changed\n") != 0) {
        fprintf(stderr, "tree_hash self-test: cannot modify fixture\n");
        entries_free(&a1);
        entries_free(&a2);
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    if (load_tree(dir, ".txt", &b) != 0) {
        entries_free(&a1);
        entries_free(&a2);
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    tree_digest(&b, sb);
    if (compare_trees(&a1, &b, &st, 0) == 0 || st.different != 1u ||
        strcmp(s1, sb) == 0) {
        fprintf(stderr, "tree_hash self-test: changed tree was not detected\n");
        entries_free(&a1);
        entries_free(&a2);
        entries_free(&b);
        remove_file(a_path);
        remove_file(b_path);
        remove_dir(dir);
        return 1;
    }
    entries_free(&a1);
    entries_free(&a2);
    entries_free(&b);
    remove_file(a_path);
    remove_file(b_path);
    if (remove_dir(dir) != 0)
        fprintf(stderr, "tree_hash self-test: warning: cannot remove %s\n", dir);
    puts("tree_hash self-test: OK");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0)
        return self_test();
    if (argc >= 2 && strcmp(argv[1], "hash") == 0)
        return cmd_hash(argc - 2, argv + 2);
    if (argc >= 2 && strcmp(argv[1], "compare") == 0)
        return cmd_compare(argc - 2, argv + 2);
    fprintf(stderr,
            "usage:\n"
            "  tree_hash hash --dir DIR [--suffix .c] [--out FILE] [--json FILE]\n"
            "  tree_hash compare --a DIR --b DIR [--suffix .c] [--json FILE]\n"
            "                     [--max-details N] [--quiet]\n"
            "  tree_hash --self-test\n");
    return 2;
}
