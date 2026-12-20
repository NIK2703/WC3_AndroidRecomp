/* jval.c - minimal JSON parser/writer for host-side build tools. */
#include "jval.h"
#include "sha256.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char *data;
    size_t len, cap;
} sbuf;

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "jval: out of memory\n");
        exit(2);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (!q) {
        fprintf(stderr, "jval: out of memory\n");
        exit(2);
    }
    return q;
}

static char *xstrdup(const char *s)
{
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void sb_init(sbuf *b)
{
    b->cap = 128;
    b->len = 0;
    b->data = xmalloc(b->cap);
    b->data[0] = 0;
}

static void sb_reserve(sbuf *b, size_t extra)
{
    if (b->len + extra + 1 > b->cap) {
        while (b->len + extra + 1 > b->cap) b->cap *= 2;
        b->data = xrealloc(b->data, b->cap);
    }
}

static void sb_putn(sbuf *b, const char *s, size_t n)
{
    sb_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void sb_putcn(sbuf *b, char c, size_t n)
{
    sb_reserve(b, n);
    memset(b->data + b->len, c, n);
    b->len += n;
    b->data[b->len] = 0;
}

static void sb_puts(sbuf *b, const char *s)
{
    sb_putn(b, s, strlen(s));
}

static void sb_putc(sbuf *b, char c)
{
    sb_putcn(b, c, 1);
}

static Jv *jv_new(JvType type)
{
    Jv *v = xmalloc(sizeof *v);
    memset(v, 0, sizeof *v);
    v->type = type;
    return v;
}

Jv *jv_null(void) { return jv_new(JV_NULL); }

Jv *jv_bool(int value)
{
    Jv *v = jv_new(JV_BOOL);
    v->boolean = value ? 1 : 0;
    return v;
}

Jv *jv_int(long long value)
{
    Jv *v = jv_new(JV_INT);
    v->integer = value;
    return v;
}

Jv *jv_double(double value)
{
    Jv *v = jv_new(JV_DOUBLE);
    v->dbl = value;
    return v;
}

Jv *jv_strn(const char *s, size_t len)
{
    Jv *v = jv_new(JV_STR);
    v->str = xmalloc(len + 1);
    if (len) memcpy(v->str, s, len);
    v->str[len] = 0;
    v->len = len;
    return v;
}

Jv *jv_str(const char *s) { return jv_strn(s ? s : "", s ? strlen(s) : 0); }

void jv_free(Jv *v)
{
    size_t i;
    if (!v) return;
    switch (v->type) {
    case JV_STR:
        free(v->str);
        break;
    case JV_ARR:
        for (i = 0; i < v->n; i++) jv_free(v->items[i]);
        free(v->items);
        break;
    case JV_OBJ:
        for (i = 0; i < v->on; i++) {
            free(v->keys[i]);
            jv_free(v->vals[i]);
        }
        free(v->keys);
        free(v->vals);
        break;
    default:
        break;
    }
    free(v);
}

void jv_push(Jv *arr, Jv *value)
{
    if (arr->n == arr->cap) {
        arr->cap = arr->cap ? arr->cap * 2 : 8;
        arr->items = xrealloc(arr->items, arr->cap * sizeof *arr->items);
    }
    arr->items[arr->n++] = value;
}

void jv_set(Jv *obj, const char *key, Jv *value)
{
    size_t i;
    for (i = 0; i < obj->on; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            jv_free(obj->vals[i]);
            obj->vals[i] = value;
            return;
        }
    }
    if (obj->on == obj->ocap) {
        obj->ocap = obj->ocap ? obj->ocap * 2 : 8;
        obj->keys = xrealloc(obj->keys, obj->ocap * sizeof *obj->keys);
        obj->vals = xrealloc(obj->vals, obj->ocap * sizeof *obj->vals);
    }
    obj->keys[obj->on] = xstrdup(key);
    obj->vals[obj->on] = value;
    obj->on++;
}

void jv_set_str(Jv *obj, const char *key, const char *value)
{
    jv_set(obj, key, jv_str(value));
}

void jv_set_int(Jv *obj, const char *key, long long value)
{
    jv_set(obj, key, jv_int(value));
}

void jv_obj_del(Jv *obj, const char *key)
{
    size_t i;
    if (!obj || obj->type != JV_OBJ) return;
    for (i = 0; i < obj->on; i++) {
        if (strcmp(obj->keys[i], key) == 0) {
            free(obj->keys[i]);
            jv_free(obj->vals[i]);
            memmove(obj->keys + i, obj->keys + i + 1,
                    (obj->on - i - 1) * sizeof *obj->keys);
            memmove(obj->vals + i, obj->vals + i + 1,
                    (obj->on - i - 1) * sizeof *obj->vals);
            obj->on--;
            return;
        }
    }
}

const Jv *jv_get(const Jv *obj, const char *key)
{
    size_t i;
    if (!obj || obj->type != JV_OBJ) return NULL;
    for (i = 0; i < obj->on; i++)
        if (strcmp(obj->keys[i], key) == 0) return obj->vals[i];
    return NULL;
}

const Jv *jv_at(const Jv *arr, size_t index)
{
    if (!arr || arr->type != JV_ARR || index >= arr->n) return NULL;
    return arr->items[index];
}

int jv_is_str(const Jv *v) { return v && v->type == JV_STR; }
int jv_is_int(const Jv *v) { return v && v->type == JV_INT; }
int jv_is_arr(const Jv *v) { return v && v->type == JV_ARR; }
int jv_is_obj(const Jv *v) { return v && v->type == JV_OBJ; }

const char *jv_cstr(const Jv *v)
{
    return (v && v->type == JV_STR) ? v->str : "";
}

/* ---------------- parser ---------------- */

typedef struct {
    const char *s;
    size_t len, pos;
    char *err;
    size_t errlen;
    int failed;
    int depth;
} parser;

static void perr(parser *p, const char *msg)
{
    if (!p->failed) {
        p->failed = 1;
        if (p->err && p->errlen)
            snprintf(p->err, p->errlen, "%s at offset %zu", msg, p->pos);
    }
}

static void pskip(parser *p)
{
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') p->pos++;
        else break;
    }
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int parse_u4(parser *p, unsigned *out)
{
    unsigned v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        int h;
        if (p->pos >= p->len) return 0;
        h = hexval((unsigned char)p->s[p->pos++]);
        if (h < 0) return 0;
        v = (v << 4) | (unsigned)h;
    }
    *out = v;
    return 1;
}

static void put_utf8(sbuf *b, unsigned cp)
{
    if (cp < 0x80) {
        sb_putc(b, (char)cp);
    } else if (cp < 0x800) {
        sb_putc(b, (char)(0xC0 | (cp >> 6)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        sb_putc(b, (char)(0xE0 | (cp >> 12)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    } else {
        sb_putc(b, (char)(0xF0 | (cp >> 18)));
        sb_putc(b, (char)(0x80 | ((cp >> 12) & 0x3F)));
        sb_putc(b, (char)(0x80 | ((cp >> 6) & 0x3F)));
        sb_putc(b, (char)(0x80 | (cp & 0x3F)));
    }
}

static char *parse_string(parser *p, size_t *out_len)
{
    sbuf b;
    if (p->pos >= p->len || p->s[p->pos] != '"') {
        perr(p, "expected string");
        return NULL;
    }
    p->pos++;
    sb_init(&b);
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') {
            *out_len = b.len;
            return b.data;
        }
        if (c < 0x20) {
            perr(p, "control character in string");
            free(b.data);
            return NULL;
        }
        if (c == '\\') {
            if (p->pos >= p->len) {
                perr(p, "unterminated escape");
                free(b.data);
                return NULL;
            }
            c = (unsigned char)p->s[p->pos++];
            switch (c) {
            case '"': sb_putc(&b, '"'); break;
            case '\\': sb_putc(&b, '\\'); break;
            case '/': sb_putc(&b, '/'); break;
            case 'b': sb_putc(&b, '\b'); break;
            case 'f': sb_putc(&b, '\f'); break;
            case 'n': sb_putc(&b, '\n'); break;
            case 'r': sb_putc(&b, '\r'); break;
            case 't': sb_putc(&b, '\t'); break;
            case 'u': {
                unsigned cp;
                if (!parse_u4(p, &cp)) {
                    perr(p, "bad unicode escape");
                    free(b.data);
                    return NULL;
                }
                if (cp >= 0xD800 && cp <= 0xDBFF) {
                    unsigned lo;
                    if (p->pos + 2 > p->len || p->s[p->pos] != '\\' ||
                        p->s[p->pos + 1] != 'u') {
                        perr(p, "lone high surrogate");
                        free(b.data);
                        return NULL;
                    }
                    p->pos += 2;
                    if (!parse_u4(p, &lo) || lo < 0xDC00 || lo > 0xDFFF) {
                        perr(p, "bad surrogate pair");
                        free(b.data);
                        return NULL;
                    }
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                    perr(p, "lone low surrogate");
                    free(b.data);
                    return NULL;
                }
                put_utf8(&b, cp);
                break;
            }
            default:
                perr(p, "bad escape");
                free(b.data);
                return NULL;
            }
        } else {
            sb_putc(&b, (char)c);
        }
    }
    perr(p, "unterminated string");
    free(b.data);
    return NULL;
}

static Jv *parse_value(parser *p);

static Jv *parse_array(parser *p)
{
    Jv *arr = jv_new(JV_ARR);
    p->pos++; /* [ */
    pskip(p);
    if (p->pos < p->len && p->s[p->pos] == ']') {
        p->pos++;
        return arr;
    }
    for (;;) {
        Jv *item;
        pskip(p);
        item = parse_value(p);
        if (!item) {
            jv_free(arr);
            return NULL;
        }
        jv_push(arr, item);
        pskip(p);
        if (p->pos >= p->len) {
            perr(p, "unterminated array");
            jv_free(arr);
            return NULL;
        }
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == ']') {
            p->pos++;
            return arr;
        }
        perr(p, "expected ',' or ']'");
        jv_free(arr);
        return NULL;
    }
}

static Jv *parse_object(parser *p)
{
    Jv *obj = jv_new(JV_OBJ);
    p->pos++; /* { */
    pskip(p);
    if (p->pos < p->len && p->s[p->pos] == '}') {
        p->pos++;
        return obj;
    }
    for (;;) {
        size_t klen = 0;
        char *key;
        Jv *val;
        pskip(p);
        key = parse_string(p, &klen);
        if (!key) {
            jv_free(obj);
            return NULL;
        }
        pskip(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            perr(p, "expected ':'");
            free(key);
            jv_free(obj);
            return NULL;
        }
        p->pos++;
        pskip(p);
        val = parse_value(p);
        if (!val) {
            free(key);
            jv_free(obj);
            return NULL;
        }
        jv_set(obj, key, val);
        free(key);
        pskip(p);
        if (p->pos >= p->len) {
            perr(p, "unterminated object");
            jv_free(obj);
            return NULL;
        }
        if (p->s[p->pos] == ',') {
            p->pos++;
            continue;
        }
        if (p->s[p->pos] == '}') {
            p->pos++;
            return obj;
        }
        perr(p, "expected ',' or '}'");
        jv_free(obj);
        return NULL;
    }
}

static Jv *parse_number(parser *p)
{
    size_t start = p->pos;
    int is_float = 0;
    char buf[128];
    size_t n;
    if (p->s[p->pos] == '-') p->pos++;
    if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
        perr(p, "bad number");
        return NULL;
    }
    if (p->s[p->pos] == '0') {
        p->pos++;
    } else {
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos]))
            p->pos++;
    }
    if (p->pos < p->len && p->s[p->pos] == '.') {
        is_float = 1;
        p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
            perr(p, "bad number fraction");
            return NULL;
        }
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos]))
            p->pos++;
    }
    if (p->pos < p->len &&
        (p->s[p->pos] == 'e' || p->s[p->pos] == 'E')) {
        is_float = 1;
        p->pos++;
        if (p->pos < p->len &&
            (p->s[p->pos] == '+' || p->s[p->pos] == '-'))
            p->pos++;
        if (p->pos >= p->len || !isdigit((unsigned char)p->s[p->pos])) {
            perr(p, "bad number exponent");
            return NULL;
        }
        while (p->pos < p->len && isdigit((unsigned char)p->s[p->pos]))
            p->pos++;
    }
    n = p->pos - start;
    if (n >= sizeof buf) {
        perr(p, "number too long");
        return NULL;
    }
    memcpy(buf, p->s + start, n);
    buf[n] = 0;
    if (is_float) {
        char *end = NULL;
        double d = strtod(buf, &end);
        if (!end || *end) {
            perr(p, "bad number");
            return NULL;
        }
        return jv_double(d);
    }
    {
        char *end = NULL;
        long long i = strtoll(buf, &end, 10);
        if (!end || *end) {
            perr(p, "bad integer");
            return NULL;
        }
        return jv_int(i);
    }
}

static Jv *parse_value(parser *p)
{
    pskip(p);
    if (p->pos >= p->len) {
        perr(p, "unexpected end of input");
        return NULL;
    }
    if (++p->depth > 512) {
        perr(p, "nesting too deep");
        return NULL;
    }
    {
        char c = p->s[p->pos];
        Jv *v = NULL;
        if (c == '{') v = parse_object(p);
        else if (c == '[') v = parse_array(p);
        else if (c == '"') {
            size_t n = 0;
            char *s = parse_string(p, &n);
            if (s) {
                v = jv_new(JV_STR);
                v->str = s;
                v->len = n;
            }
        } else if (c == 't' && p->len - p->pos >= 4 &&
                   memcmp(p->s + p->pos, "true", 4) == 0) {
            p->pos += 4;
            v = jv_bool(1);
        } else if (c == 'f' && p->len - p->pos >= 5 &&
                   memcmp(p->s + p->pos, "false", 5) == 0) {
            p->pos += 5;
            v = jv_bool(0);
        } else if (c == 'n' && p->len - p->pos >= 4 &&
                   memcmp(p->s + p->pos, "null", 4) == 0) {
            p->pos += 4;
            v = jv_null();
        } else if (c == '-' || isdigit((unsigned char)c)) {
            v = parse_number(p);
        } else {
            perr(p, "unexpected character");
        }
        p->depth--;
        return v;
    }
}

Jv *jv_parse(const char *text, size_t len, char *err, size_t errlen)
{
    parser p;
    Jv *v;
    if (err && errlen) err[0] = 0;
    memset(&p, 0, sizeof p);
    p.s = text;
    p.len = len;
    p.err = err;
    p.errlen = errlen;
    /* Tolerate a UTF-8 BOM like Python's json.loads does on str input. */
    if (len >= 3 && (unsigned char)text[0] == 0xEF &&
        (unsigned char)text[1] == 0xBB && (unsigned char)text[2] == 0xBF)
        p.pos = 3;
    v = parse_value(&p);
    if (!v) return NULL;
    pskip(&p);
    if (p.pos != p.len) {
        perr(&p, "trailing data");
        jv_free(v);
        return NULL;
    }
    return v;
}

Jv *jv_parse_file(const char *path, char *err, size_t errlen)
{
    FILE *f;
    long size;
    char *buf;
    size_t got;
    Jv *v;
    if (err && errlen) err[0] = 0;
    f = fopen(path, "rb");
    if (!f) {
        if (err && errlen)
            snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        if (err && errlen) snprintf(err, errlen, "cannot seek %s", path);
        return NULL;
    }
    size = ftell(f);
    if (size < 0) {
        fclose(f);
        if (err && errlen) snprintf(err, errlen, "cannot size %s", path);
        return NULL;
    }
    rewind(f);
    buf = xmalloc((size_t)size + 1);
    got = fread(buf, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        free(buf);
        if (err && errlen) snprintf(err, errlen, "cannot read %s", path);
        return NULL;
    }
    buf[got] = 0;
    v = jv_parse(buf, got, err, errlen);
    free(buf);
    return v;
}

/* ---------------- writer ---------------- */

static void put_escaped(sbuf *b, const char *s, size_t len)
{
    size_t i;
    static const char hex[] = "0123456789abcdef";
    sb_putc(b, '"');
    for (i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"': sb_puts(b, "\\\""); break;
        case '\\': sb_puts(b, "\\\\"); break;
        case '\b': sb_puts(b, "\\b"); break;
        case '\f': sb_puts(b, "\\f"); break;
        case '\n': sb_puts(b, "\\n"); break;
        case '\r': sb_puts(b, "\\r"); break;
        case '\t': sb_puts(b, "\\t"); break;
        default:
            if (c < 0x20) {
                char u[7] = {'\\', 'u', '0', '0', 0, 0, 0};
                u[4] = hex[(c >> 4) & 15];
                u[5] = hex[c & 15];
                sb_puts(b, u);
            } else {
                sb_putc(b, (char)c);
            }
            break;
        }
    }
    sb_putc(b, '"');
}

static int cmp_member(const void *a, const void *b)
{
    const char *const *ka = a;
    const char *const *kb = b;
    return strcmp(*ka, *kb);
}

static void dump_value(sbuf *b, const Jv *v, int indent, int sort_keys,
                       int depth)
{
    size_t i;
    char num[64];
    if (!v) {
        sb_puts(b, "null");
        return;
    }
    switch (v->type) {
    case JV_NULL:
        sb_puts(b, "null");
        break;
    case JV_BOOL:
        sb_puts(b, v->boolean ? "true" : "false");
        break;
    case JV_INT:
        snprintf(num, sizeof num, "%lld", v->integer);
        sb_puts(b, num);
        break;
    case JV_DOUBLE: {
        int p;
        /* Python's json encoder uses repr(float): shortest round-trip
         * formatting, with a trailing ".0" for integral values. */
        for (p = 1; p <= 17; p++) {
            char *end = NULL;
            snprintf(num, sizeof num, "%.*g", p, v->dbl);
            if (strtod(num, &end) == v->dbl && end && *end == 0) break;
        }
        if (!strchr(num, '.') && !strchr(num, 'e') && !strchr(num, 'E') &&
            strcmp(num, "nan") != 0 && strcmp(num, "inf") != 0 &&
            strcmp(num, "-inf") != 0) {
            size_t n = strlen(num);
            if (n + 2 < sizeof num) {
                num[n] = '.';
                num[n + 1] = '0';
                num[n + 2] = 0;
            }
        }
        sb_puts(b, num);
        break;
    }
    case JV_STR:
        put_escaped(b, v->str, v->len);
        break;
    case JV_ARR:
        if (v->n == 0) {
            sb_puts(b, "[]");
            break;
        }
        sb_putc(b, '[');
        if (indent >= 0) sb_putc(b, '\n');
        for (i = 0; i < v->n; i++) {
            if (indent >= 0) sb_putcn(b, ' ', (size_t)indent * (depth + 1));
            dump_value(b, v->items[i], indent, sort_keys, depth + 1);
            if (i + 1 < v->n) sb_putc(b, ',');
            if (indent >= 0) sb_putc(b, '\n');
        }
        if (indent >= 0) sb_putcn(b, ' ', (size_t)indent * depth);
        sb_putc(b, ']');
        break;
    case JV_OBJ: {
        size_t *order;
        if (v->on == 0) {
            sb_puts(b, "{}");
            break;
        }
        order = xmalloc(v->on * sizeof *order);
        for (i = 0; i < v->on; i++) order[i] = i;
        if (sort_keys) {
            /* sort indices by key using a small insertion sort (stage counts
             * are tiny) to avoid needing a qsort_r context. */
            size_t a, c;
            for (a = 1; a < v->on; a++) {
                size_t cur = order[a];
                c = a;
                while (c > 0 && strcmp(v->keys[order[c - 1]], v->keys[cur]) > 0) {
                    order[c] = order[c - 1];
                    c--;
                }
                order[c] = cur;
            }
        }
        sb_putc(b, '{');
        if (indent >= 0) sb_putc(b, '\n');
        for (i = 0; i < v->on; i++) {
            size_t idx = order[i];
            if (indent >= 0) sb_putcn(b, ' ', (size_t)indent * (depth + 1));
            put_escaped(b, v->keys[idx], strlen(v->keys[idx]));
            sb_putc(b, ':');
            if (indent >= 0) sb_putc(b, ' ');
            dump_value(b, v->vals[idx], indent, sort_keys, depth + 1);
            if (i + 1 < v->on) sb_putc(b, ',');
            if (indent >= 0) sb_putc(b, '\n');
        }
        if (indent >= 0) sb_putcn(b, ' ', (size_t)indent * depth);
        sb_putc(b, '}');
        free(order);
        break;
    }
    }
    (void)cmp_member;
}

char *jv_dump(const Jv *v, int indent, int sort_keys)
{
    sbuf b;
    sb_init(&b);
    dump_value(&b, v, indent, sort_keys, 0);
    return b.data;
}

char *jv_canonical(const Jv *v)
{
    return jv_dump(v, -1, 1);
}

void jv_canonical_sha256(const Jv *v, char out[65])
{
    char *s = jv_canonical(v);
    unsigned char digest[32];
    sha256_ctx sctx;
    sha256_init(&sctx);
    sha256_update(&sctx, s, strlen(s));
    sha256_final(&sctx, digest);
    sha256_hex(digest, out);
    free(s);
}

int jv_write_file(const Jv *v, const char *path, int indent, int sort_keys)
{
    char *s = jv_dump(v, indent, sort_keys);
    FILE *f = fopen(path, "wb");
    size_t len = strlen(s);
    if (!f) {
        free(s);
        return -1;
    }
    if (fwrite(s, 1, len, f) != len || fputc('\n', f) == EOF) {
        fclose(f);
        free(s);
        return -1;
    }
    free(s);
    if (fclose(f) != 0) return -1;
    return 0;
}
