/* bolt_cache.c - content-addressed cache for the BOLT post-link pass.
 *
 * C replacement for tools/android/bolt_cache.py.  Commands and output
 * contract are unchanged:
 *   key --input-sha .. --profile-sha .. --tool-id .. --relocs-id ..
 *       --args-id .. --mode .. --variant .. --name ..
 *   lookup --dir DIR --key KEY [--input-sha SHA]
 *   store  --dir DIR --key KEY --input-sha SHA [--output-sha SHA]
 *          --profile-sha SHA --tool-id ID --relocs-id ID --args-id ID
 *          --mode M --variant V --name N --image PATH [--link PATH]
 *          [--budget-mb N]
 *   prune  --dir DIR [--budget-mb N]
 *   drop   --dir DIR --key KEY
 *   show   --dir DIR [--budget-mb N]
 *   args-id [--] ARGS...   (hash NUL-joined args, skipping -data=*; replaces
 *                           the inline Python hash in build_app.sh)
 */
#include "jval.h"
#include "sha256.h"
#include "tool_path.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define BC_SCHEMA "bolt-cache-v1"

typedef struct {
    const char *input_sha;
    const char *profile_sha;
    const char *tool_id;
    const char *relocs_id;
    const char *args_id;
    const char *mode;
    const char *variant;
    const char *name;
    const char *dir;
    const char *key;
    const char *output_sha;
    const char *image;
    const char *link;
    long long budget_mb;
} bc_args;

static long long now_secs(void)
{
    return (long long)time(NULL);
}

static long long jget_int(const Jv *obj, const char *key, long long def)
{
    const Jv *v = jv_get(obj, key);
    if (v && v->type == JV_INT) return v->integer;
    if (v && v->type == JV_DOUBLE) return (long long)v->dbl;
    return def;
}

static const char *jget_str(const Jv *obj, const char *key, const char *def)
{
    const Jv *v = jv_get(obj, key);
    return (v && v->type == JV_STR) ? v->str : def;
}

static long long entry_bytes(const Jv *entry)
{
    return jget_int(entry, "bytes", 0) + jget_int(entry, "link_bytes", 0);
}

static int index_path(const char *cache, char *out, size_t cap)
{
    return wc3_path_join(cache, "index.json", out, cap);
}

/* Jv has no public "new object"; parse an empty object once. */
static Jv *new_obj(void)
{
    return jv_parse("{}", 2, NULL, 0);
}

static Jv *load_index(const char *cache)
{
    char path[4096], err[256];
    Jv *data = NULL;
    char *text;
    size_t len = 0;
    if (index_path(cache, path, sizeof path) == 0) {
        text = wc3_read_file(path, &len);
        if (text) {
            data = jv_parse(text, len, err, sizeof err);
            free(text);
        }
    }
    if (!data || data->type != JV_OBJ) {
        jv_free(data);
        return NULL;
    }
    {
        const Jv *schema = jv_get(data, "schema");
        if (!schema || schema->type != JV_STR ||
            strcmp(schema->str, BC_SCHEMA) != 0) {
            jv_free(data);
            return NULL;
        }
    }
    {
        const Jv *entries = jv_get(data, "entries");
        if (!entries || entries->type != JV_OBJ) {
            jv_obj_del(data, "entries");
            jv_set(data, "entries", new_obj());
        }
    }
    return data;
}

static Jv *load_or_default(const char *cache)
{
    Jv *data = load_index(cache);
    if (data) return data;
    data = new_obj();
    jv_set_str(data, "schema", BC_SCHEMA);
    jv_set(data, "entries", new_obj());
    return data;
}

static int save_index(const char *cache, Jv *data)
{
    char path[4096], tmp[4096];
    char *text;
    FILE *f;
    if (wc3_mkdir_p(cache) != 0) return -1;
    if (index_path(cache, path, sizeof path) != 0) return -1;
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    text = jv_dump(data, 1, 1);
    f = fopen(tmp, "wb");
    if (!f) {
        free(text);
        return -1;
    }
    fwrite(text, 1, strlen(text), f);
    fclose(f);
    free(text);
#ifdef _WIN32
    remove(path);
#endif
    if (rename(tmp, path) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

static int cmd_key(const bc_args *a)
{
    char *buf;
    size_t cap = 4096, len;
    sha256_ctx ctx;
    unsigned char digest[32];
    char hex[65];
    const char *names[8] = {"input", "profile", "tool", "relocs",
                            "args", "mode", "variant", "name"};
    const char *vals[8] = {a->input_sha, a->profile_sha, a->tool_id,
                           a->relocs_id, a->args_id, a->mode, a->variant,
                           a->name};
    int i;
    if (!a->input_sha || !a->profile_sha || !a->tool_id || !a->relocs_id ||
        !a->args_id || !a->mode || !a->variant || !a->name) {
        fprintf(stderr, "bolt_cache: key requires all fields\n");
        return 2;
    }
    buf = malloc(cap);
    if (!buf) return 2;
    len = (size_t)snprintf(buf, cap, BC_SCHEMA);
    for (i = 0; i < 8; i++) {
        size_t need = strlen(names[i]) + strlen(vals[i]) + 4;
        if (len + need > cap) {
            cap = (len + need) * 2;
            buf = realloc(buf, cap);
            if (!buf) return 2;
        }
        len += (size_t)snprintf(buf + len, cap - len, "\n%s=%s", names[i], vals[i]);
    }
    sha256_init(&ctx);
    sha256_update(&ctx, buf, len);
    sha256_final(&ctx, digest);
    sha256_hex(digest, hex);
    printf("%s\n", hex);
    free(buf);
    return 0;
}

static int cmd_args_id(int argc, char **argv)
{
    sha256_ctx ctx;
    unsigned char digest[32];
    char hex[65];
    int i;
    sha256_init(&ctx);
    {
        int first = 1;
        for (i = 0; i < argc; i++) {
            size_t n;
            if (strncmp(argv[i], "-data=", 6) == 0) continue;
            if (!first) sha256_update(&ctx, "\0", 1);
            first = 0;
            n = strlen(argv[i]);
            sha256_update(&ctx, argv[i], n);
        }
    }
    sha256_final(&ctx, digest);
    sha256_hex(digest, hex);
    printf("%s\n", hex);
    return 0;
}

static int cmd_lookup(const bc_args *a)
{
    char path[4096];
    Jv *data;
    const Jv *entries, *entry;
    char actual[65], msg[128];
    if (!a->dir || !a->key) {
        fprintf(stderr, "bolt_cache: lookup needs --dir and --key\n");
        return 2;
    }
    snprintf(path, sizeof path, "%s/%s.so", a->dir, a->key);
    if (!wc3_is_file(path)) return 1;
    data = load_index(a->dir);
    if (!data) return 1;
    entries = jv_get(data, "entries");
    entry = jv_get(entries, a->key);
    if (!entry || entry->type != JV_OBJ) {
        jv_free(data);
        return 1;
    }
    if (a->input_sha && a->input_sha[0]) {
        const char *in = jget_str(entry, "input", "");
        if (strcmp(in, a->input_sha) != 0) {
            jv_free(data);
            return 1;
        }
    }
    if (sha256_file(path, actual) != 0) {
        jv_free(data);
        return 1;
    }
    {
        const char *out = jget_str(entry, "output", "");
        if (strcmp(actual, out) != 0) {
            snprintf(msg, sizeof msg,
                     "bolt_cache: dropping corrupt entry %.12s", a->key);
            fprintf(stderr, "%s\n", msg);
            jv_free(data);
            return 1;
        }
    }
    jv_set_int((Jv *)entry, "last_used", jget_int(entry, "last_used", 0) + 1);
    jv_set_int((Jv *)entry, "touched", now_secs());
    save_index(a->dir, data);
    printf("%s\n", jget_str(entry, "output", ""));
    jv_free(data);
    return 0;
}

static int install_file(const char *dst, const char *src)
{
    char tmp[4096];
    FILE *in, *out;
    char buf[65536];
    size_t n;
    snprintf(tmp, sizeof tmp, "%s.tmp", dst);
    remove(tmp);
    in = fopen(src, "rb");
    if (!in) return -1;
    out = fopen(tmp, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }
    while ((n = fread(buf, 1, sizeof buf, in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in);
            fclose(out);
            remove(tmp);
            return -1;
        }
    }
    fclose(in);
    if (fclose(out) != 0) {
        remove(tmp);
        return -1;
    }
#ifdef _WIN32
    remove(dst);
#endif
    if (rename(tmp, dst) != 0) {
        remove(tmp);
        return -1;
    }
    return 0;
}

static long long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    long long n;
    if (!f) return 0;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return 0;
    }
    n = ftell(f);
    fclose(f);
    return n;
}

static void prune_cache(const char *cache, long long budget_mb,
                        const char *keep)
{
    Jv *data;
    Jv *entries;
    long long total = 0;
    long long budget;
    if (budget_mb <= 0) return;
    data = load_index(cache);
    if (!data) return;
    entries = (Jv *)jv_get(data, "entries");
    if (!entries) {
        jv_free(data);
        return;
    }
    {
        size_t i;
        for (i = 0; i < entries->on; i++)
            total += entry_bytes(entries->vals[i]);
    }
    budget = budget_mb * 1024ll * 1024ll;
    if (total <= budget) {
        jv_free(data);
        return;
    }
    for (;;) {
        const char *best_key = NULL;
        long long best_used = 0;
        size_t i;
        char path[4096];
        if (total <= budget) break;
        for (i = 0; i < entries->on; i++) {
            const char *k = entries->keys[i];
            long long used = jget_int(entries->vals[i], "last_used", 0);
            if (keep && strcmp(k, keep) == 0) continue;
            if (!best_key || used < best_used) {
                best_key = k;
                best_used = used;
            }
        }
        if (!best_key) break;
        {
            /* Copy key because deleting shifts keys. */
            char keybuf[512];
            const Jv *entry = jv_get(entries, best_key);
            snprintf(keybuf, sizeof keybuf, "%s", best_key);
            total -= entry_bytes(entry);
            snprintf(path, sizeof path, "%s/%s.so", cache, keybuf);
            remove(path);
            snprintf(path, sizeof path, "%s/%s.link", cache, keybuf);
            remove(path);
            jv_obj_del(entries, keybuf);
            fprintf(stderr, "bolt_cache: pruned %.12s\n", keybuf);
        }
    }
    save_index(cache, data);
    jv_free(data);
}

static int cmd_store(const bc_args *a)
{
    char path[4096];
    char output_sha[65];
    Jv *data, *entries, *entry, *prev;
    long long link_bytes = 0;
    long long now = now_secs();
    if (!a->dir || !a->key || !a->input_sha || !a->profile_sha ||
        !a->tool_id || !a->relocs_id || !a->args_id || !a->mode ||
        !a->variant || !a->name || !a->image) {
        fprintf(stderr, "bolt_cache: store missing required argument\n");
        return 2;
    }
    if (!wc3_is_file(a->image)) {
        fprintf(stderr, "bolt_cache: no image to store: %s\n", a->image);
        return 2;
    }
    if (sha256_file(a->image, output_sha) != 0) {
        fprintf(stderr, "bolt_cache: cannot hash image %s\n", a->image);
        return 2;
    }
    if (a->output_sha && a->output_sha[0] &&
        strcmp(a->output_sha, output_sha) != 0) {
        fprintf(stderr, "bolt_cache: image %.12s != recorded %.12s\n",
                output_sha, a->output_sha);
        return 2;
    }
    if (wc3_mkdir_p(a->dir) != 0) return 2;
    data = load_or_default(a->dir);
    entries = (Jv *)jv_get(data, "entries");
    snprintf(path, sizeof path, "%s/%s.so", a->dir, a->key);
    if (install_file(path, a->image) != 0) {
        fprintf(stderr, "bolt_cache: cannot store image\n");
        jv_free(data);
        return 2;
    }
    if (a->link && a->link[0] && wc3_is_file(a->link)) {
        snprintf(path, sizeof path, "%s/%s.link", a->dir, a->key);
        if (install_file(path, a->link) != 0) {
            fprintf(stderr, "bolt_cache: cannot store link image\n");
            jv_free(data);
            return 2;
        }
        link_bytes = file_size(a->link);
    }
    prev = (Jv *)jv_get(entries, a->key);
    entry = new_obj();
    jv_set_str(entry, "input", a->input_sha);
    jv_set_str(entry, "output", output_sha);
    jv_set_str(entry, "profile", a->profile_sha);
    jv_set_str(entry, "tool", a->tool_id);
    jv_set_str(entry, "relocs", a->relocs_id);
    jv_set_str(entry, "args", a->args_id);
    jv_set_str(entry, "mode", a->mode);
    jv_set_str(entry, "variant", a->variant);
    jv_set_str(entry, "name", a->name);
    jv_set_int(entry, "bytes", file_size(a->image));
    jv_set_int(entry, "link_bytes", link_bytes);
    jv_set_int(entry, "created",
               prev && prev->type == JV_OBJ ? jget_int(prev, "created", now)
                                            : now);
    jv_set_int(entry, "touched", now);
    jv_set_int(entry, "last_used",
               prev && prev->type == JV_OBJ ? jget_int(prev, "last_used", 0) + 1
                                            : 1);
    jv_set(entries, a->key, entry);
    if (save_index(a->dir, data) != 0) {
        jv_free(data);
        return 2;
    }
    prune_cache(a->dir, a->budget_mb, a->key);
    printf("%s\n", output_sha);
    jv_free(data);
    return 0;
}

static int cmd_prune(const bc_args *a)
{
    if (!a->dir) return 2;
    prune_cache(a->dir, a->budget_mb, "");
    return 0;
}

static int cmd_drop(const bc_args *a)
{
    char path[4096];
    Jv *data, *entries;
    int had;
    if (!a->dir || !a->key) return 2;
    data = load_index(a->dir);
    if (!data) {
        snprintf(path, sizeof path, "%s/%s.so", a->dir, a->key);
        remove(path);
        snprintf(path, sizeof path, "%s/%s.link", a->dir, a->key);
        remove(path);
        return 0;
    }
    entries = (Jv *)jv_get(data, "entries");
    had = entries && jv_get(entries, a->key) != NULL;
    if (had) jv_obj_del(entries, a->key);
    snprintf(path, sizeof path, "%s/%s.so", a->dir, a->key);
    remove(path);
    snprintf(path, sizeof path, "%s/%s.link", a->dir, a->key);
    remove(path);
    if (had) save_index(a->dir, data);
    jv_free(data);
    return 0;
}

static int cmd_show(const bc_args *a)
{
    Jv *data;
    const Jv *entries;
    long long total = 0;
    size_t i, j;
    if (!a->dir) return 2;
    data = load_or_default(a->dir);
    entries = jv_get(data, "entries");
    for (i = 0; i < entries->on; i++)
        total += entry_bytes(entries->vals[i]);
    printf("dir    %s\n", a->dir);
    printf("budget %lld MiB  used %.1f MiB  entries %zu\n",
           a->budget_mb, (double)total / (double)(1 << 20), entries->on);
    /* sorted by touched ascending */
    {
        size_t *order = malloc(entries->on * sizeof *order);
        if (!order) {
            jv_free(data);
            return 2;
        }
        for (i = 0; i < entries->on; i++) order[i] = i;
        for (i = 1; i < entries->on; i++) {
            size_t cur = order[i];
            long long cur_t = jget_int(entries->vals[cur], "touched", 0);
            j = i;
            while (j > 0 &&
                   jget_int(entries->vals[order[j - 1]], "touched", 0) >
                       cur_t) {
                order[j] = order[j - 1];
                j--;
            }
            order[j] = cur;
        }
        for (i = 0; i < entries->on; i++) {
            const char *key = entries->keys[order[i]];
            const Jv *e = entries->vals[order[i]];
            const char *name = jget_str(e, "name", "?");
            const char *mode = jget_str(e, "mode", "?");
            const char *input = jget_str(e, "input", "");
            const char *output = jget_str(e, "output", "");
            printf("  %.12s %-8s %-4s in=%.12s out=%.12s %7.1f MiB\n",
                   key, name, mode, input, output,
                   (double)entry_bytes(e) / (double)(1 << 20));
        }
        free(order);
    }
    jv_free(data);
    return 0;
}

int main(int argc, char **argv)
{
    const char *cmd;
    bc_args a;
    int i;
    memset(&a, 0, sizeof a);
    a.budget_mb = 1024;
    if (argc < 2) {
        fprintf(stderr, "usage: bolt_cache <key|lookup|store|prune|drop|show|args-id> ...\n");
        return 2;
    }
    cmd = argv[1];
    if (strcmp(cmd, "args-id") == 0)
        return cmd_args_id(argc - 2, argv + 2);
    for (i = 2; i < argc; i++) {
        const char *opt = argv[i];
        const char *val = (i + 1 < argc) ? argv[i + 1] : NULL;
#define TAKE(name, field) \
        if (strcmp(opt, name) == 0 && val) { a.field = val; i++; continue; }
        TAKE("--input-sha", input_sha)
        TAKE("--profile-sha", profile_sha)
        TAKE("--tool-id", tool_id)
        TAKE("--relocs-id", relocs_id)
        TAKE("--args-id", args_id)
        TAKE("--mode", mode)
        TAKE("--variant", variant)
        TAKE("--name", name)
        TAKE("--dir", dir)
        TAKE("--key", key)
        TAKE("--output-sha", output_sha)
        TAKE("--image", image)
        TAKE("--link", link)
#undef TAKE
        if (strcmp(opt, "--budget-mb") == 0 && val) {
            a.budget_mb = strtoll(val, NULL, 10);
            i++;
            continue;
        }
        fprintf(stderr, "bolt_cache: unknown argument %s\n", opt);
        return 2;
    }
    if (strcmp(cmd, "key") == 0) return cmd_key(&a);
    if (strcmp(cmd, "lookup") == 0) return cmd_lookup(&a);
    if (strcmp(cmd, "store") == 0) return cmd_store(&a);
    if (strcmp(cmd, "prune") == 0) return cmd_prune(&a);
    if (strcmp(cmd, "drop") == 0) return cmd_drop(&a);
    if (strcmp(cmd, "show") == 0) return cmd_show(&a);
    fprintf(stderr, "bolt_cache: unknown command %s\n", cmd);
    return 2;
}
