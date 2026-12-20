/* corpus_ensure.c - C replacement for tools/lift/corpus_ensure.py.
 *
 * Reuse a current relifted corpus, or rebuild it without leaving stale copies.
 *
 *   corpus_ensure [--check | --ensure | --relift | --no-relift]
 *                 [--adopt] [--root DIR] [--corpus DIR]
 *                 [--keep-work] [--keep-old]
 */
#include "dirwalk.h"
#include "jval.h"
#include "sha256.h"
#include "subproc.h"
#include "tool_path.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#define STAMP_NAME ".corpus_stamp.json"

static void fail(const char *msg, int code)
{
    fprintf(stderr, "corpus_ensure: %s\n", msg);
    fflush(stderr);
    exit(code);
}

static char *trim_dup(const char *s)
{
    size_t len = strlen(s), a = 0, b = len;
    char *out;
    while (a < len && (s[a] == ' ' || s[a] == '\t' || s[a] == '\n' ||
                       s[a] == '\r' || s[a] == '\f' || s[a] == '\v'))
        a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' ||
                     s[b - 1] == '\n' || s[b - 1] == '\r' ||
                     s[b - 1] == '\f' || s[b - 1] == '\v'))
        b--;
    out = malloc(b - a + 1);
    if (!out) fail("out of memory", 2);
    memcpy(out, s + a, b - a);
    out[b - a] = 0;
    return out;
}

static void path_rel(const char *root, const char *path, char *out, size_t cap)
{
    char rroot[4096], rpath[4096];
    size_t rl;
    wc3_path_resolve(root, rroot, sizeof rroot);
    if (wc3_path_resolve(path, rpath, sizeof rpath) != 0)
        snprintf(rpath, sizeof rpath, "%s", path);
    rl = strlen(rroot);
    if (strncmp(rpath, rroot, rl) == 0 && rpath[rl] == '/')
        snprintf(out, cap, "%s", rpath + rl + 1);
    else
        snprintf(out, cap, "%s", rpath);
}

/* ---------------- directory listing ---------------- */

typedef struct {
    char **items;
    size_t n, cap;
} strlist;

static void sl_push(strlist *l, const char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->items = realloc(l->items, l->cap * sizeof *l->items);
        if (!l->items) fail("out of memory", 2);
    }
    l->items[l->n] = malloc(strlen(s) + 1);
    if (!l->items[l->n]) fail("out of memory", 2);
    strcpy(l->items[l->n], s);
    l->n++;
}

static void sl_free(strlist *l)
{
    size_t i;
    for (i = 0; i < l->n; i++) free(l->items[i]);
    free(l->items);
    l->items = NULL;
    l->n = l->cap = 0;
}

static int cmp_str(const void *a, const void *b)
{
    const char *const *sa = a, *const *sb = b;
    return strcmp(*sa, *sb);
}

static void list_dir(const char *path, strlist *out)
{
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    char pat[4096];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof pat, "%s/*", path);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (strcmp(fd.cFileName, ".") == 0 ||
            strcmp(fd.cFileName, "..") == 0)
            continue;
        sl_push(out, fd.cFileName);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(path);
    struct dirent *de;
    if (!d) return;
    while ((de = readdir(d)) != NULL) {
        if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
            continue;
        sl_push(out, de->d_name);
    }
    closedir(d);
#endif
    qsort(out->items, out->n, sizeof *out->items, cmp_str);
}

/* ---------------- lifter hash ---------------- */

typedef struct {
    char **keys;
    char **paths;
    size_t n, cap;
} entrylist;

/* Simpler: one walker capturing root once, filtering two paths. */
typedef struct {
    entrylist *l;
    char root[4096];
    char skip1[4096];
    char skip2[4096];
} lifter_ctx;

static int lifter_visit(const char *path, void *user)
{
    lifter_ctx *c = user;
    entrylist *l = c->l;
    size_t rl = strlen(c->root);
    const char *rel;
    if (strcmp(path, c->skip1) == 0 || strcmp(path, c->skip2) == 0)
        return 0;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 256;
        l->keys = realloc(l->keys, l->cap * sizeof *l->keys);
        l->paths = realloc(l->paths, l->cap * sizeof *l->paths);
        if (!l->keys || !l->paths) fail("out of memory", 2);
    }
    l->paths[l->n] = malloc(strlen(path) + 1);
    if (!l->paths[l->n]) fail("out of memory", 2);
    strcpy(l->paths[l->n], path);
    {
        char resolved[4096];
        if (wc3_path_resolve(path, resolved, sizeof resolved) != 0)
            snprintf(resolved, sizeof resolved, "%s", path);
        rel = resolved;
        if (strncmp(resolved, c->root, rl) == 0 && resolved[rl] == '/')
            rel = resolved + rl + 1;
        l->keys[l->n] = malloc(strlen(rel) + 1);
        if (!l->keys[l->n]) fail("out of memory", 2);
        strcpy(l->keys[l->n], rel);
    }
    l->n++;
    return 0;
}

typedef struct {
    char key[4096];
    char digest[65];
} hash_entry;

static int cmp_hash_entry(const void *a, const void *b)
{
    const hash_entry *ha = a, *hb = b;
    return strcmp(ha->key, hb->key);
}

static void lifter_sha256(const char *root, char out[65])
{
    entrylist l;
    lifter_ctx c;
    hash_entry *entries;
    size_t i, j, nkept = 0;
    sha256_ctx ctx;
    unsigned char digest[32];
    char rootres[4096];
    const char *dirs[] = {"csrc", "csrc_local", "patches", "posix_shim"};
    const char *files[] = {
        "build_tools.sh", "build_tools.ps1", "gen_state_hooks.py",
        "patch_pipeline.py", "state_hooks.py", "upstream_splits.json"
    };
    const char *rootfiles[] = {
        "runtime/guest/guest_layout.h", "config/corpus.1.27b.json",
        "config/layout.1.27b.json"
    };
    memset(&l, 0, sizeof l);
    memset(&c, 0, sizeof c);
    if (wc3_path_resolve(root, rootres, sizeof rootres) != 0)
        snprintf(rootres, sizeof rootres, "%s", root);
    snprintf(c.root, sizeof c.root, "%s", rootres);
    snprintf(c.skip1, sizeof c.skip1, "%s/%s", rootres,
             "tools/lift/csrc_local/dxvk_android_probe.c");
    snprintf(c.skip2, sizeof c.skip2, "%s/%s", rootres,
             "tools/lift/csrc_local/dxvk_isolate_archive_elf.c");
    c.l = &l;
    for (i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char dir[4096];
        snprintf(dir, sizeof dir, "%s/tools/lift/%s", rootres, dirs[i]);
        if (wc3_is_dir(dir)) dir_walk(dir, lifter_visit, &c);
    }
    for (i = 0; i < sizeof files / sizeof files[0]; i++) {
        char p[4096];
        snprintf(p, sizeof p, "%s/tools/lift/%s", rootres, files[i]);
        if (wc3_is_file(p)) lifter_visit(p, &c);
    }
    for (i = 0; i < sizeof rootfiles / sizeof rootfiles[0]; i++) {
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", rootres, rootfiles[i]);
        if (wc3_is_file(p)) lifter_visit(p, &c);
    }
    if (l.n == 0) fail("no lifter inputs found; run from the repository root", 2);
    entries = malloc(l.n * sizeof *entries);
    if (!entries) fail("out of memory", 2);
    /* Deduplicate by key, keeping the first path seen. */
    for (i = 0; i < l.n; i++) {
        int dup = 0;
        for (j = 0; j < nkept; j++)
            if (strcmp(entries[j].key, l.keys[i]) == 0) { dup = 1; break; }
        if (dup) continue;
        snprintf(entries[nkept].key, sizeof entries[nkept].key, "%s", l.keys[i]);
        if (sha256_file(l.paths[i], entries[nkept].digest) != 0) {
            char msg[512];
            snprintf(msg, sizeof msg, "cannot hash lifter input %s", l.keys[i]);
            fail(msg, 2);
        }
        nkept++;
    }
    qsort(entries, nkept, sizeof *entries, cmp_hash_entry);
    sha256_init(&ctx);
    for (i = 0; i < nkept; i++) {
        sha256_update(&ctx, entries[i].key, strlen(entries[i].key));
        sha256_update(&ctx, "\0", 1);
        sha256_update(&ctx, entries[i].digest, strlen(entries[i].digest));
        sha256_update(&ctx, "\n", 1);
    }
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
    free(entries);
    for (i = 0; i < l.n; i++) {
        free(l.keys[i]);
        free(l.paths[i]);
    }
    free(l.keys);
    free(l.paths);
}

/* ---------------- identity / state ---------------- */

typedef struct {
    char sha[65];
    int rev;
} identity;

static void load_json_or_null(const char *path, Jv **out)
{
    char err[256];
    *out = jv_parse_file(path, err, sizeof err);
}

static identity expected_identity(const char *root)
{
    char layout_path[4096];
    Jv *layout = NULL;
    const Jv *manifest, *digest, *rev;
    identity id;
    snprintf(layout_path, sizeof layout_path, "%s/config/layout.1.27b.json",
             root);
    load_json_or_null(layout_path, &layout);
    if (!layout || !jv_is_obj(layout))
        fail("cannot read config/layout.1.27b.json", 2);
    manifest = jv_get(layout, "corpus_manifest");
    if (!manifest || !jv_is_obj(manifest))
        fail("layout has no corpus_manifest", 2);
    digest = jv_get(manifest, "sha256");
    rev = jv_get(manifest, "lift_rev");
    if (!jv_is_str(digest) || strlen(digest->str) != 64)
        fail("layout corpus_manifest.sha256 is not a sha256", 2);
    if (!jv_is_int(rev))
        fail("layout corpus_manifest.lift_rev is not an integer", 2);
    snprintf(id.sha, sizeof id.sha, "%s", digest->str);
    id.rev = (int)rev->integer;
    jv_free(layout);
    return id;
}

static int find_tool(const char *tools_dir, const char *name, char *out,
                     size_t cap)
{
    char p[4096];
    if (wc3_path_join(tools_dir, name, p, sizeof p) == 0 && wc3_is_file(p)) {
        snprintf(out, cap, "%s", p);
        return 1;
    }
    snprintf(p, sizeof p, "%s/%s.exe", tools_dir, name);
    if (wc3_is_file(p)) {
        snprintf(out, cap, "%s", p);
        return 1;
    }
    return 0;
}

static void ensure_hash_file(const char *root, const identity *id,
                             char *out_path, size_t cap)
{
    char path[4096], tmp[4096];
    char *cur = NULL, *got = NULL;
    snprintf(path, sizeof path, "%s/reports/generated/corpus.sha256", root);
    if (wc3_is_file(path)) {
        size_t len = 0;
        char *raw = wc3_read_file(path, &len);
        if (raw) {
            cur = trim_dup(raw);
            free(raw);
        }
    }
    if (cur && strcmp(cur, id->sha) == 0) {
        snprintf(out_path, cap, "%s", path);
        free(cur);
        return;
    }
    free(cur);
    {
        char tools[4096], corpus_tool[4096];
        char inputs[4096], layout[4096];
        char revbuf[32];
        char *argv[20];
        int argc = 0, rc;
        snprintf(tools, sizeof tools, "%s/build/lift-tools", root);
        snprintf(inputs, sizeof inputs, "%s/build/corpus-inputs/inputs.txt",
                 root);
        snprintf(layout, sizeof layout, "%s/runtime/guest/guest_layout.h",
                 root);
        if (!find_tool(tools, "corpus", corpus_tool, sizeof corpus_tool))
            fail("corpus tool is missing; run tools/lift/build_tools.sh", 2);
        if (!wc3_is_file(inputs))
            fail("build/corpus-inputs/inputs.txt is missing; run corpusinput prepare",
                 2);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        {
            char dir[4096];
            snprintf(dir, sizeof dir, "%s/reports/generated", root);
            wc3_mkdir_p(dir);
        }
        snprintf(revbuf, sizeof revbuf, "%d", id->rev);
        argv[argc++] = corpus_tool;
        argv[argc++] = "hash";
        argv[argc++] = "--inputs";
        argv[argc++] = inputs;
        argv[argc++] = "--root";
        argv[argc++] = (char *)root;
        argv[argc++] = "--generator";
        argv[argc++] = "wc3lift";
        argv[argc++] = "--lift-rev";
        argv[argc++] = revbuf;
        argv[argc++] = "--layout-file";
        argv[argc++] = layout;
        argv[argc++] = "--out";
        argv[argc++] = tmp;
        argv[argc] = NULL;
        fprintf(stderr, "[corpus] refreshing the input identity file\n");
        rc = wc3_run_inherit(argv);
        if (rc != 0) {
            wc3_unlink(tmp);
            fail("corpus hash failed", 2);
        }
        {
            size_t len = 0;
            char *raw = wc3_read_file(tmp, &len);
            if (!raw) {
                wc3_unlink(tmp);
                fail("corpus hash failed", 2);
            }
            got = trim_dup(raw);
            free(raw);
        }
        if (strcmp(got, id->sha) != 0) {
            char msg[1024];
            snprintf(msg, sizeof msg,
                     "sealed corpus identity does not match the current "
                     "inputs/layout (layout %s, computed %s); reseal it with "
                     "corpus.exe hash and corpusinput seal instead of relifting",
                     id->sha, got);
            wc3_unlink(tmp);
            free(got);
            fail(msg, 2);
        }
        free(got);
#ifdef _WIN32
        remove(path);
#endif
        if (rename(tmp, path) != 0) {
            wc3_unlink(tmp);
            fail("cannot install refreshed identity file", 2);
        }
        snprintf(out_path, cap, "%s", path);
    }
}

/* Returns NULL when current, otherwise a malloc'd reason string. */
static char *corpus_state(const char *root, const char *corpus,
                          const identity *id, int require_stamp)
{
    char path[4096], msg[1024], want[65];
    Jv *manifest;
    char err[256];
    snprintf(path, sizeof path, "%s/corpus_manifest.json", corpus);
    manifest = jv_parse_file(path, err, sizeof err);
    if (!manifest || !jv_is_obj(manifest)) {
        jv_free(manifest);
        return strdup("corpus_manifest.json is missing or invalid");
    }
    {
        const Jv *v = jv_get(manifest, "corpus_sha256");
        if (!jv_is_str(v) || strcmp(v->str, id->sha) != 0) {
            jv_free(manifest);
            return strdup("corpus_sha256 does not match the sealed identity");
        }
    }
    {
        const Jv *v = jv_get(manifest, "lift_rev");
        long long got = -1;
        if (v && v->type == JV_INT) got = v->integer;
        else if (v && v->type == JV_DOUBLE) got = (long long)v->dbl;
        if (got != id->rev) {
            snprintf(msg, sizeof msg, "lift_rev %lld does not match %d", got,
                     id->rev);
            jv_free(manifest);
            return strdup(msg);
        }
    }
    {
        const Jv *v = jv_get(manifest, "verdict");
        if (v && !(v->type == JV_NULL ||
                   (v->type == JV_STR && strcmp(v->str, "pass") == 0))) {
            snprintf(msg, sizeof msg, "corpus verdict is %s",
                     v->type == JV_STR ? v->str : "?");
            jv_free(manifest);
            return strdup(msg);
        }
    }
    jv_free(manifest);
    snprintf(path, sizeof path, "%s/wc3_all_list.h", corpus);
    if (!wc3_is_file(path)) return strdup("wc3_all_list.h is missing");
    if (!require_stamp) return NULL;
    snprintf(path, sizeof path, "%s/%s", corpus, STAMP_NAME);
    {
        Jv *stamp = jv_parse_file(path, err, sizeof err);
        const Jv *v;
        if (!stamp || !jv_is_obj(stamp)) {
            jv_free(stamp);
            return strdup(STAMP_NAME " is missing");
        }
        v = jv_get(stamp, "corpus_sha256");
        if (!jv_is_str(v) || strcmp(v->str, id->sha) != 0) {
            jv_free(stamp);
            return strdup(STAMP_NAME " has a different corpus_sha256");
        }
        v = jv_get(stamp, "lift_rev");
        if (!v || v->type != JV_INT || v->integer != id->rev) {
            jv_free(stamp);
            return strdup(STAMP_NAME " has a different lift_rev");
        }
        v = jv_get(stamp, "lifter_sha256");
        lifter_sha256(root, want);
        if (!jv_is_str(v) || strcmp(v->str, want) != 0) {
            jv_free(stamp);
            return strdup("lifter sources/tools changed");
        }
        jv_free(stamp);
    }
    return NULL;
}

static void write_stamp(const char *root, const char *corpus, const identity *id)
{
    char tmp[4096], path[4096];
    Jv *data;
    if (wc3_mkdir_p(corpus) != 0) fail("cannot create corpus directory", 1);
    data = jv_parse("{}", 2, NULL, 0);
    if (!data) fail("out of memory", 1);
    jv_set_int(data, "schema", 1);
    jv_set_str(data, "corpus_sha256", id->sha);
    jv_set_int(data, "lift_rev", id->rev);
    {
        char h[65];
        lifter_sha256(root, h);
        jv_set_str(data, "lifter_sha256", h);
    }
    snprintf(path, sizeof path, "%s/%s", corpus, STAMP_NAME);
    snprintf(tmp, sizeof tmp, "%s/%s.tmp", corpus, STAMP_NAME);
    {
        char *text = jv_dump(data, 2, 1);
        FILE *f = fopen(tmp, "wb");
        size_t len = strlen(text);
        if (!f || fwrite(text, 1, len, f) != len || fputc('\n', f) == EOF) {
            if (f) fclose(f);
            free(text);
            jv_free(data);
            fail("cannot write corpus stamp", 1);
        }
        fclose(f);
        free(text);
    }
    jv_free(data);
#ifdef _WIN32
    remove(path);
#endif
    if (rename(tmp, path) != 0) fail("cannot install corpus stamp", 1);
}

static void remove_tree_verbose(const char *root, const char *path)
{
    char rel[4096];
    if (!wc3_is_file(path) && !wc3_is_dir(path)) return;
    path_rel(root, path, rel, sizeof rel);
    fprintf(stderr, "[corpus] remove %s\n", rel);
    wc3_remove_tree(path);
}

static void clean_build_copies(const char *root)
{
    char app[4096];
    strlist variants;
    size_t i;
    snprintf(app, sizeof app, "%s/build/android_app", root);
    if (!wc3_is_dir(app)) return;
    memset(&variants, 0, sizeof variants);
    list_dir(app, &variants);
    for (i = 0; i < variants.n; i++) {
        char cmake[4096], p[4096];
        snprintf(cmake, sizeof cmake, "%s/%s/cmake", app, variants.items[i]);
        snprintf(p, sizeof p, "%s/patch-overlay", cmake);
        remove_tree_verbose(root, p);
        snprintf(p, sizeof p, "%s/save_list_display", cmake);
        remove_tree_verbose(root, p);
        snprintf(p, sizeof p, "%s/relifted", cmake);
        remove_tree_verbose(root, p);
        snprintf(p, sizeof p, "%s/patch-index.tsv", cmake);
        if (wc3_is_file(p)) remove_tree_verbose(root, p);
        snprintf(p, sizeof p, "%s/libwc3_corpus_relifted.a", cmake);
        if (wc3_is_file(p)) remove_tree_verbose(root, p);
    }
    sl_free(&variants);
}

static void clean_stale_patch_work(const char *root, int keep_work)
{
    char app[4096];
    strlist variants;
    size_t i;
    if (keep_work) return;
    snprintf(app, sizeof app, "%s/build/android_app", root);
    if (!wc3_is_dir(app)) return;
    memset(&variants, 0, sizeof variants);
    list_dir(app, &variants);
    for (i = 0; i < variants.n; i++) {
        char work[4096];
        snprintf(work, sizeof work, "%s/%s/cmake/patch-overlay/.work", app,
                 variants.items[i]);
        if (wc3_is_dir(work)) remove_tree_verbose(root, work);
    }
    sl_free(&variants);
}

static void clean_old_corpora(const char *root, const char *corpus)
{
    char build[4096], corpus_res[4096], default_res[4096];
    strlist entries;
    size_t i;
    snprintf(build, sizeof build, "%s/build", root);
    wc3_path_resolve(root, default_res, sizeof default_res);
    {
        char tmp[4096];
        snprintf(tmp, sizeof tmp, "%s/build/corpus-full", root);
        wc3_path_resolve(tmp, default_res, sizeof default_res);
    }
    wc3_path_resolve(corpus, corpus_res, sizeof corpus_res);
    if (strcmp(corpus_res, default_res) != 0) return;
    if (!wc3_is_dir(build)) return;
    memset(&entries, 0, sizeof entries);
    list_dir(build, &entries);
    for (i = 0; i < entries.n; i++) {
        const char *name = entries.items[i];
        char p[4096], pres[4096];
        int match = strcmp(name, "corpus-full-work") == 0 ||
                    strncmp(name, "corpus-full-work.", 17) == 0 ||
                    strncmp(name, "corpus-full-rev", 15) == 0;
        if (!match) continue;
        snprintf(p, sizeof p, "%s/%s", build, name);
        wc3_path_resolve(p, pres, sizeof pres);
        if (strcmp(pres, corpus_res) != 0) remove_tree_verbose(root, p);
    }
    sl_free(&entries);
}

static void relift(const char *root, const char *corpus, const char *work,
                   const char *hash_path, int keep_work, int keep_old)
{
    char tools[4096], closure[4096], inputs[4096], layout[4096], report[4096];
    char revbuf[32];
    identity id;
    char *reason;
    char *argv[24];
    int argc = 0, rc;
    snprintf(tools, sizeof tools, "%s/build/lift-tools", root);
    if (!find_tool(tools, "corpusclosure", closure, sizeof closure))
        fail("corpusclosure is missing; run tools/lift/build_tools.sh", 2);
    remove_tree_verbose(root, corpus);
    remove_tree_verbose(root, work);
    clean_build_copies(root);
    snprintf(report, sizeof report, "%s/reports/generated/corpus_closure.json",
             root);
    snprintf(inputs, sizeof inputs, "%s/build/corpus-inputs/inputs.txt", root);
    snprintf(layout, sizeof layout, "%s/runtime/guest/guest_layout.h", root);
    argv[argc++] = closure;
    argv[argc++] = "--input-list";
    argv[argc++] = inputs;
    argv[argc++] = "--out-root";
    argv[argc++] = (char *)corpus;
    argv[argc++] = "--work-root";
    argv[argc++] = (char *)work;
    argv[argc++] = "--corpus-hash";
    argv[argc++] = (char *)hash_path;
    argv[argc++] = "--layout-file";
    argv[argc++] = layout;
    argv[argc++] = "--report";
    argv[argc++] = report;
    argv[argc++] = "--tools";
    argv[argc++] = tools;
    argv[argc] = NULL;
    fprintf(stderr, "[corpus] relifting from the pinned inputs\n");
    rc = wc3_run_inherit(argv);
    if (rc != 0) {
        if (!keep_work) remove_tree_verbose(root, work);
        {
            char msg[64];
            snprintf(msg, sizeof msg, "corpusclosure failed");
            fail(msg, rc);
        }
    }
    id = expected_identity(root);
    reason = corpus_state(root, corpus, &id, 0);
    if (reason) {
        char msg[1024];
        snprintf(msg, sizeof msg, "relifted corpus is still stale: %s", reason);
        free(reason);
        fail(msg, 1);
    }
    (void)revbuf;
    write_stamp(root, corpus, &id);
    if (!keep_work) remove_tree_verbose(root, work);
    if (!keep_old) clean_old_corpora(root, corpus);
    {
        char rel[4096];
        path_rel(root, corpus, rel, sizeof rel);
        fprintf(stderr, "[corpus] ready: %s\n", rel);
    }
}

int main(int argc, char **argv)
{
    const char *mode = "ensure";
    int adopt = 0, keep_work = 0, keep_old = 0;
    const char *root_arg = NULL;
    const char *corpus_arg = NULL;
    char root[4096], corpus[4096], work[4096], hash_path[4096];
    char default_corpus[4096], default_work[4096];
    identity id;
    int i;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--check") == 0) mode = "check";
        else if (strcmp(argv[i], "--ensure") == 0) mode = "ensure";
        else if (strcmp(argv[i], "--relift") == 0) mode = "relift";
        else if (strcmp(argv[i], "--no-relift") == 0) mode = "no-relift";
        else if (strcmp(argv[i], "--adopt") == 0) adopt = 1;
        else if (strcmp(argv[i], "--keep-work") == 0) keep_work = 1;
        else if (strcmp(argv[i], "--keep-old") == 0) keep_old = 1;
        else if (strcmp(argv[i], "--root") == 0 && i + 1 < argc)
            root_arg = argv[++i];
        else if (strcmp(argv[i], "--corpus") == 0 && i + 1 < argc)
            corpus_arg = argv[++i];
        else {
            fprintf(stderr, "corpus_ensure: unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (root_arg) {
        if (wc3_path_resolve(root_arg, root, sizeof root) != 0) return 2;
    } else {
        if (wc3_repo_root(argv[0], root, sizeof root) != 0) return 2;
    }
    if (corpus_arg) {
        if (corpus_arg[0] == '/') {
            snprintf(corpus, sizeof corpus, "%s", corpus_arg);
        } else {
            snprintf(corpus, sizeof corpus, "%s/%s", root, corpus_arg);
        }
    } else {
        snprintf(corpus, sizeof corpus, "%s/build/corpus-full", root);
    }
    wc3_path_resolve(corpus, corpus, sizeof corpus);
    snprintf(default_corpus, sizeof default_corpus, "%s/build/corpus-full", root);
    wc3_path_resolve(default_corpus, default_corpus, sizeof default_corpus);
    if (strcmp(corpus, default_corpus) == 0) {
        snprintf(work, sizeof work, "%s/build/corpus-full-work", root);
    } else {
        const char *base = wc3_path_basename(corpus);
        size_t dirlen = (size_t)(base - corpus);
        snprintf(work, sizeof work, "%.*s%s-work", (int)dirlen, corpus, base);
    }
    wc3_path_resolve(work, work, sizeof work);
    (void)default_work;
    id = expected_identity(root);
    if (strcmp(mode, "ensure") == 0 && 0) {
        /* placeholder to keep structure explicit */
    }
    if (strcmp(mode, "ensure") == 0 || strcmp(mode, "relift") == 0) {
        ensure_hash_file(root, &id, hash_path, sizeof hash_path);
    } else {
        snprintf(hash_path, sizeof hash_path,
                 "%s/reports/generated/corpus.sha256", root);
    }
    if (!adopt && strcmp(mode, "check") != 0)
        clean_stale_patch_work(root, keep_work);
    {
        char *reason = corpus_state(root, corpus, &id, 1);
        if (!reason && strcmp(mode, "check") != 0 && !keep_work)
            clean_old_corpora(root, corpus);
        if (adopt) {
            char *adopt_reason = corpus_state(root, corpus, &id, 0);
            if (adopt_reason) {
                char msg[1024];
                snprintf(msg, sizeof msg, "cannot adopt a stale corpus: %s",
                         adopt_reason);
                free(adopt_reason);
                free(reason);
                fail(msg, 1);
            }
            write_stamp(root, corpus, &id);
            if (!keep_work) clean_old_corpora(root, corpus);
            {
                char rel[4096];
                path_rel(root, corpus, rel, sizeof rel);
                printf("corpus_ensure: adopted %s\n", rel);
            }
            free(reason);
            return 0;
        }
        if (strcmp(mode, "check") == 0) {
            char rel[4096];
            path_rel(root, corpus, rel, sizeof rel);
            if (reason) {
                printf("corpus_ensure: stale: %s\n", reason);
                free(reason);
                return 1;
            }
            printf("corpus_ensure: current: %s\n", rel);
            return 0;
        }
        if (strcmp(mode, "no-relift") == 0) {
            char rel[4096];
            path_rel(root, corpus, rel, sizeof rel);
            if (reason) {
                char msg[1024];
                snprintf(msg, sizeof msg,
                         "corpus is stale: %s (run with --relift to rebuild)",
                         reason);
                free(reason);
                fail(msg, 1);
            }
            printf("corpus_ensure: reuse %s\n", rel);
            return 0;
        }
        if (strcmp(mode, "ensure") == 0 && !reason) {
            char rel[4096];
            path_rel(root, corpus, rel, sizeof rel);
            printf("corpus_ensure: reuse %s\n", rel);
            return 0;
        }
        if (reason) {
            printf("corpus_ensure: stale: %s\n", reason);
            free(reason);
        } else {
            printf("[corpus] relift requested\n");
        }
        relift(root, corpus, work, hash_path, keep_work, keep_old);
    }
    return 0;
}
