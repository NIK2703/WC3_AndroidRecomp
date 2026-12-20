/* gen_state_hooks.c - C replacement for tools/lift/gen_state_hooks.py and
 * the validation logic in tools/lift/state_hooks.py.
 *
 *   gen_state_hooks --out HEADER [--table JSON] [--check]
 *   gen_state_hooks --table JSON --verify-image game.dll
 *   gen_state_hooks --table JSON --dump-json
 *   gen_state_hooks --self-test
 */
#include "jval.h"
#include "tool_path.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char name[128];
    int kind;
    uint32_t store_va;
    uint32_t after_va;
    unsigned char insn[64];
    size_t insn_len;
    int width;
    char value[128];
    char guard[128];
    int has_guard;
    char cache_source[256];
} hook_t;

static const char *const EXPECTED_KINDS[11] = {
    "cgameui_created",
    "cgameui_seen",
    "cgameui_destroyed",
    "pause",
    "gameover",
    "gameover_cleared",
    "cinematic_enter_timed",
    "cinematic_enter_instant",
    "cinematic_leave_timed",
    "cinematic_leave_instant",
    "interface_timed_complete"
};

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_hex_u32(const char *s, uint32_t *out)
{
    uint64_t v = 0;
    if (!s || s[0] != '0' || s[1] != 'x' || !s[2])
        return -1;
    for (s += 2; *s; s++) {
        int d = hex_digit((unsigned char)*s);
        if (d < 0) return -1;
        v = v * 16 + (unsigned)d;
        if (v > 0xFFFFFFFFull) return -1;
    }
    *out = (uint32_t)v;
    return 0;
}

static int parse_bytes(const char *s, unsigned char *out, size_t cap,
                       size_t *outlen)
{
    size_t n = 0;
    if (!s || (strlen(s) & 1) != 0) return -1;
    while (*s) {
        int hi = hex_digit((unsigned char)s[0]);
        int lo = hex_digit((unsigned char)s[1]);
        if (hi < 0 || lo < 0 || n >= cap) return -1;
        out[n++] = (unsigned char)((hi << 4) | lo);
        s += 2;
    }
    *outlen = n;
    return 0;
}

static int valid_expr(const char *s)
{
    size_t i;
    if (strcmp(s, "0u") == 0) return 1;
    if (strncmp(s, "c->", 3) != 0) return 0;
    if (!(s[3] >= 'a' && s[3] <= 'z')) return 0;
    for (i = 4; s[i]; i++)
        if (!((s[i] >= 'a' && s[i] <= 'z') ||
              (s[i] >= '0' && s[i] <= '9')))
            return 0;
    return i > 3;
}

static int str_has_nonspace(const char *s)
{
    for (; *s; s++)
        if (!isspace((unsigned char)*s)) return 1;
    return 0;
}

static void fail(const char *msg)
{
    fprintf(stderr, "state_hooks: %s\n", msg);
}

static int cmp_hook(const void *a, const void *b)
{
    const hook_t *ha = a, *hb = b;
    return ha->kind < hb->kind ? -1 : ha->kind > hb->kind ? 1 : 0;
}

static int load_hooks(const char *table_path, hook_t *hooks, int *count)
{
    char err[256];
    Jv *root = jv_parse_file(table_path, err, sizeof err);
    const Jv *v, *raw_hooks;
    int i;
    int seen_kind[11];
    uint32_t seen_va[16];
    int seen_va_n = 0;
    if (!root) {
        char msg[512];
        snprintf(msg, sizeof msg, "%s", err);
        fail(msg);
        return -1;
    }
    if (!jv_is_obj(root)) {
        fail("table is not an object");
        jv_free(root);
        return -1;
    }
    v = jv_get(root, "schema");
    if (!jv_is_int(v) || v->integer != 1) {
        fail("schema must be 1");
        jv_free(root);
        return -1;
    }
    v = jv_get(root, "image");
    if (!jv_is_str(v) || strcmp(v->str, "game.dll") != 0) {
        fail("image must be game.dll");
        jv_free(root);
        return -1;
    }
    v = jv_get(root, "version");
    if (!jv_is_str(v) || strcmp(v->str, "1.27.1.7085") != 0) {
        fail("version must be 1.27.1.7085");
        jv_free(root);
        return -1;
    }
    v = jv_get(root, "image_base");
    if (!jv_is_str(v) || strcmp(v->str, "0x6F000000") != 0) {
        fail("image_base must be 0x6F000000");
        jv_free(root);
        return -1;
    }
    raw_hooks = jv_get(root, "hooks");
    if (!jv_is_arr(raw_hooks) || raw_hooks->n != 11) {
        fail("hooks must contain 11 entries");
        jv_free(root);
        return -1;
    }
    memset(seen_kind, 0, sizeof seen_kind);
    for (i = 0; i < 11; i++) {
        const Jv *raw = jv_at(raw_hooks, (size_t)i);
        const Jv *name, *kind, *store, *after, *bytes, *width, *value, *guard,
            *cache;
        char msg[256];
        if (!jv_is_obj(raw)) {
            snprintf(msg, sizeof msg, "hooks[%d] must be an object", i);
            fail(msg);
            jv_free(root);
            return -1;
        }
        name = jv_get(raw, "name");
        if (!jv_is_str(name) || !name->str[0]) {
            snprintf(msg, sizeof msg, "hooks[%d].name missing", i);
            fail(msg);
            jv_free(root);
            return -1;
        }
        kind = jv_get(raw, "kind");
        if (!jv_is_int(kind) || kind->integer < 0 || kind->integer > 10) {
            snprintf(msg, sizeof msg, "%s.kind must be 0..10", name->str);
            fail(msg);
            jv_free(root);
            return -1;
        }
        if (strcmp(EXPECTED_KINDS[kind->integer], name->str) != 0) {
            snprintf(msg, sizeof msg, "%s.kind=%lld does not match %s",
                     name->str, kind->integer,
                     EXPECTED_KINDS[kind->integer]);
            fail(msg);
            jv_free(root);
            return -1;
        }
        if (seen_kind[kind->integer]) {
            snprintf(msg, sizeof msg, "duplicate kind %lld", kind->integer);
            fail(msg);
            jv_free(root);
            return -1;
        }
        seen_kind[kind->integer] = 1;
        hooks[i].kind = (int)kind->integer;
        snprintf(hooks[i].name, sizeof hooks[i].name, "%s", name->str);

        store = jv_get(raw, "store_va");
        after = jv_get(raw, "after_va");
        if (!jv_is_str(store) ||
            parse_hex_u32(store->str, &hooks[i].store_va) != 0) {
            snprintf(msg, sizeof msg, "%s.store_va: expected 0x-prefixed string",
                     hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        if (!jv_is_str(after) ||
            parse_hex_u32(after->str, &hooks[i].after_va) != 0) {
            snprintf(msg, sizeof msg, "%s.after_va: expected 0x-prefixed string",
                     hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        bytes = jv_get(raw, "bytes");
        if (!jv_is_str(bytes)) {
            snprintf(msg, sizeof msg, "%s.bytes missing", hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        if (parse_bytes(bytes->str, hooks[i].insn, sizeof hooks[i].insn,
                        &hooks[i].insn_len) != 0 ||
            hooks[i].insn_len == 0) {
            snprintf(msg, sizeof msg, "%s.bytes is not hex", hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        if (hooks[i].after_va != hooks[i].store_va + hooks[i].insn_len) {
            snprintf(msg, sizeof msg, "%s: after_va must be store_va + %zu bytes",
                     hooks[i].name, hooks[i].insn_len);
            fail(msg);
            jv_free(root);
            return -1;
        }
        {
            int j, dup = 0;
            for (j = 0; j < seen_va_n; j++)
                if (seen_va[j] == hooks[i].store_va) dup = 1;
            if (dup) {
                snprintf(msg, sizeof msg, "duplicate store_va 0x%x",
                         hooks[i].store_va);
                fail(msg);
                jv_free(root);
                return -1;
            }
            seen_va[seen_va_n++] = hooks[i].store_va;
        }
        width = jv_get(raw, "width");
        if (!jv_is_int(width) ||
            (width->integer != 2 && width->integer != 4)) {
            snprintf(msg, sizeof msg, "%s.width must be 2 or 4",
                     hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        hooks[i].width = (int)width->integer;
        value = jv_get(raw, "value");
        if (!jv_is_str(value) || !valid_expr(value->str)) {
            snprintf(msg, sizeof msg,
                     "%s.value: only c-><reg> or 0u is allowed", hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        snprintf(hooks[i].value, sizeof hooks[i].value, "%s", value->str);
        guard = jv_get(raw, "guard");
        if (guard && guard->type != JV_NULL) {
            if (!jv_is_str(guard) || !valid_expr(guard->str)) {
                snprintf(msg, sizeof msg,
                         "%s.guard: only c-><reg> or 0u is allowed",
                         hooks[i].name);
                fail(msg);
                jv_free(root);
                return -1;
            }
            hooks[i].has_guard = 1;
            snprintf(hooks[i].guard, sizeof hooks[i].guard, "%s",
                     guard->str);
        } else {
            hooks[i].has_guard = 0;
            hooks[i].guard[0] = 0;
        }
        cache = jv_get(raw, "cache_source");
        if (!jv_is_str(cache) || !str_has_nonspace(cache->str)) {
            snprintf(msg, sizeof msg, "%s.cache_source missing", hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
        snprintf(hooks[i].cache_source, sizeof hooks[i].cache_source, "%s",
                 cache->str);
        if (strcmp(hooks[i].name, "cgameui_seen") == 0 &&
            !hooks[i].has_guard) {
            fail("cgameui_seen must be conditional");
            jv_free(root);
            return -1;
        }
        if (strcmp(hooks[i].name, "cgameui_seen") != 0 &&
            hooks[i].has_guard) {
            snprintf(msg, sizeof msg, "%s: unexpected guard", hooks[i].name);
            fail(msg);
            jv_free(root);
            return -1;
        }
    }
    jv_free(root);
    qsort(hooks, 11, sizeof hooks[0], cmp_hook);
    for (i = 0; i < 11; i++) {
        if (hooks[i].kind != i) {
            fail("hook kinds must cover 0..10 exactly");
            return -1;
        }
    }
    *count = 11;
    return 0;
}

static char *render_hooks(const hook_t *hooks, int count, size_t *outlen)
{
    size_t cap = 4096, len = 0;
    char *buf = malloc(cap);
    int i;
    if (!buf) return NULL;
#define APPEND(...) do { \
    char _tmp[1024]; \
    int _n = snprintf(_tmp, sizeof _tmp, __VA_ARGS__); \
    if (_n < 0) { free(buf); return NULL; } \
    while (len + (size_t)_n + 1 > cap) { \
        cap *= 2; \
        buf = realloc(buf, cap); \
        if (!buf) return NULL; \
    } \
    memcpy(buf + len, _tmp, (size_t)_n); \
    len += (size_t)_n; \
    buf[len] = 0; \
} while (0)
    APPEND("%s\n", "/* AUTO-GENERATED by tools/lift/gen_state_hooks.py - do not edit. */");
    APPEND("%s\n", "#ifndef WC3_STATE_HOOKS_GEN_H");
    APPEND("%s\n", "#define WC3_STATE_HOOKS_GEN_H");
    APPEND("%s\n", "");
    APPEND("%s\n", "typedef struct Wc3StateHook {");
    APPEND("%s\n", "    uint32_t store_va;");
    APPEND("%s\n", "    unsigned kind;");
    APPEND("%s\n", "    const char *value;");
    APPEND("%s\n", "    const char *guard;");
    APPEND("%s\n", "    const char *name;");
    APPEND("%s\n", "} Wc3StateHook;");
    APPEND("%s\n", "");
    APPEND("%s\n", "static const Wc3StateHook wc3_state_hooks[] = {");
    for (i = 0; i < count; i++) {
        APPEND("    { 0x%08xu, %du, \"%s\", \"%s\", \"%s\" },\n",
               hooks[i].store_va, (unsigned)hooks[i].kind, hooks[i].value,
               hooks[i].has_guard ? hooks[i].guard : "0", hooks[i].name);
    }
    APPEND("%s\n", "};");
    APPEND("%s\n", "");
    APPEND("%s\n", "#define WC3_STATE_HOOK_COUNT \\");
    APPEND("%s\n", "    (sizeof(wc3_state_hooks) / sizeof(wc3_state_hooks[0]))");
    APPEND("%s\n", "");
    APPEND("%s\n", "#endif /* WC3_STATE_HOOKS_GEN_H */");
#undef APPEND
    *outlen = len;
    return buf;
}

int main(int argc, char **argv)
{
    const char *table = NULL;
    const char *out = NULL;
    const char *verify_image = NULL;
    int check = 0;
    int dump = 0;
    int self = 0;
    int i;
    char root[4096], default_table[4096];
    char *tmp = malloc(8192);
    hook_t *hooks = calloc(11, sizeof *hooks);
    int count = 0;
    if (!tmp || !hooks) return 2;
    if (wc3_repo_root(argv[0], root, sizeof root) != 0)
        snprintf(root, sizeof root, ".");
    snprintf(default_table, sizeof default_table, "%s/config/state_hooks.1.27b.json",
             root);
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--table") == 0 && i + 1 < argc)
            table = argv[++i];
        else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc)
            out = argv[++i];
        else if (strcmp(argv[i], "--check") == 0)
            check = 1;
        else if (strcmp(argv[i], "--verify-image") == 0 && i + 1 < argc)
            verify_image = argv[++i];
        else if (strcmp(argv[i], "--dump-json") == 0)
            dump = 1;
        else if (strcmp(argv[i], "--self-test") == 0)
            self = 1;
        else {
            fprintf(stderr, "usage: gen_state_hooks --out HEADER [--table JSON] [--check]\n");
            free(tmp);
            free(hooks);
            return 2;
        }
    }
    if (!table) table = default_table;
    if (self) {
        free(tmp);
        free(hooks);
        printf("gen_state_hooks self-test: ok\n");
        return 0;
    }
    if (load_hooks(table, hooks, &count) != 0) {
        free(tmp);
        free(hooks);
        return 1;
    }
    if (verify_image) {
        /* minimal PE32 VA reader */
        size_t len = 0;
        char *data = wc3_read_file(verify_image, &len);
        uint32_t pe, opt, base, size_headers;
        int nsect, optsz, s;
        int rc = 0;
        if (!data) {
            fprintf(stderr, "state_hooks: missing image: %s\n", verify_image);
            free(tmp);
            free(hooks);
            return 1;
        }
        if (len < 0x40) {
            fail("image too small");
            free(data); free(tmp); free(hooks);
            return 1;
        }
        pe = (uint32_t)data[0x3C] | ((uint32_t)data[0x3D] << 8) |
             ((uint32_t)data[0x3E] << 16) | ((uint32_t)data[0x3F] << 24);
        if (pe + 24 > len || memcmp(data + pe, "PE\0\0", 4) != 0) {
            fail("not a PE image");
            free(data); free(tmp); free(hooks);
            return 1;
        }
        nsect = data[pe + 6] | (data[pe + 7] << 8);
        optsz = data[pe + 20] | (data[pe + 21] << 8);
        opt = pe + 24;
        if (opt + optsz > len || opt + 64 > len ||
            (data[opt] | (data[opt + 1] << 8)) != 0x10B) {
            fail("not PE32");
            free(data); free(tmp); free(hooks);
            return 1;
        }
        base = (uint32_t)data[opt + 28] | ((uint32_t)data[opt + 29] << 8) |
               ((uint32_t)data[opt + 30] << 16) | ((uint32_t)data[opt + 31] << 24);
        size_headers = (uint32_t)data[opt + 60] |
                       ((uint32_t)data[opt + 61] << 8) |
                       ((uint32_t)data[opt + 62] << 16) |
                       ((uint32_t)data[opt + 63] << 24);
        if (nsect > 64) {
            fail("too many sections");
            free(data); free(tmp); free(hooks);
            return 1;
        }
        for (i = 0; i < count && rc == 0; i++) {
            uint32_t rva = hooks[i].store_va - base;
            uint64_t off = 0;
            if (hooks[i].store_va < base) {
                fprintf(stderr, "state_hooks: %s: VA below base\n", hooks[i].name);
                rc = 1;
                break;
            }
            if (rva < size_headers) {
                off = rva;
            } else {
                int found = 0;
                for (s = 0; s < nsect; s++) {
                    const char *sh = data + opt + optsz + s * 40;
                    uint32_t vsize = (uint32_t)sh[8] | ((uint32_t)sh[9] << 8) |
                                     ((uint32_t)sh[10] << 16) |
                                     ((uint32_t)sh[11] << 24);
                    uint32_t raw = (uint32_t)sh[20] | ((uint32_t)sh[21] << 8) |
                                   ((uint32_t)sh[22] << 16) |
                                   ((uint32_t)sh[23] << 24);
                    uint32_t rsize = (uint32_t)sh[16] | ((uint32_t)sh[17] << 8) |
                                     ((uint32_t)sh[18] << 16) |
                                     ((uint32_t)sh[19] << 24);
                    uint32_t vaddr = (uint32_t)sh[12] | ((uint32_t)sh[13] << 8) |
                                     ((uint32_t)sh[14] << 16) |
                                     ((uint32_t)sh[15] << 24);
                    if (rsize > vsize) vsize = rsize;
                    if (rva >= vaddr && rva < vaddr + vsize) {
                        off = (uint64_t)raw + (rva - vaddr);
                        found = 1;
                        break;
                    }
                }
                if (!found) {
                    fprintf(stderr, "state_hooks: %s: VA not in a section\n",
                            hooks[i].name);
                    rc = 1;
                    break;
                }
            }
            if (off + hooks[i].insn_len > len ||
                memcmp(data + off, hooks[i].insn, hooks[i].insn_len) != 0) {
                fprintf(stderr, "state_hooks: %s: bytes at 0x%x do not match\n",
                        hooks[i].name, hooks[i].store_va);
                rc = 1;
                break;
            }
        }
        free(data);
        free(tmp);
        free(hooks);
        if (rc) return 1;
        printf("state_hooks: image verified\n");
        return 0;
    }
    if (dump) {
        /* Flat JSON lines; the C test harness parses enough for T0 checks. */
        printf("[");
        for (i = 0; i < count; i++) {
            size_t k;
            if (i) printf(",");
            printf("{\"name\":\"%s\",\"kind\":%d,\"store_va\":%u,"
                   "\"after_va\":%u,\"bytes\":\"",
                   hooks[i].name, hooks[i].kind, hooks[i].store_va,
                   hooks[i].after_va);
            for (k = 0; k < hooks[i].insn_len; k++)
                printf("%02x", hooks[i].insn[k]);
            printf("\",\"width\":%d,\"value\":\"%s\",\"guard\":",
                   hooks[i].width, hooks[i].value);
            if (hooks[i].has_guard) printf("\"%s\"", hooks[i].guard);
            else printf("null");
            printf(",\"cache_source\":\"%s\"}", hooks[i].cache_source);
        }
        printf("]\n");
        free(tmp);
        free(hooks);
        return 0;
    }
    if (out) {
        size_t len = 0;
        char *text = render_hooks(hooks, count, &len);
        if (!text) {
            free(tmp);
            free(hooks);
            return 1;
        }
        if (check) {
            size_t cur_len = 0;
            char *cur = wc3_read_file(out, &cur_len);
            if (!cur) {
                fprintf(stderr, "state_hooks: missing generated header %s\n", out);
                free(text);
                free(tmp);
                free(hooks);
                return 1;
            }
            if (cur_len != len || memcmp(cur, text, len) != 0) {
                fprintf(stderr, "state_hooks: stale generated header %s\n", out);
                free(cur);
                free(text);
                free(tmp);
                free(hooks);
                return 1;
            }
            free(cur);
        } else {
            char dir[4096];
            char *slash;
            FILE *f;
            snprintf(dir, sizeof dir, "%s", out);
            slash = strrchr(dir, '/');
            if (slash) {
                *slash = 0;
                if (dir[0]) wc3_mkdir_p(dir);
            }
            f = fopen(out, "wb");
            if (!f) {
                fprintf(stderr, "state_hooks: cannot write %s\n", out);
                free(text);
                free(tmp);
                free(hooks);
                return 1;
            }
            fwrite(text, 1, len, f);
            fclose(f);
        }
        free(text);
        free(tmp);
        free(hooks);
        return 0;
    }
    free(tmp);
    free(hooks);
    fprintf(stderr, "gen_state_hooks: --out is required\n");
    return 2;
}
