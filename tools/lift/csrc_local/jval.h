/* jval.h - minimal JSON parser/writer for host-side build tools.
 *
 * The canonical writer matches Python's json.dumps(ensure_ascii=False,
 * sort_keys=True, separators=(",", ":")) for the value types the build
 * manifests and reports use (strings, integers, booleans, null, arrays and
 * objects).  That keeps pipeline provenance hashes stable across the C
 * rewrite without depending on a Python runtime.
 */
#ifndef JVAL_H
#define JVAL_H

#include <stddef.h>

typedef enum {
    JV_NULL,
    JV_BOOL,
    JV_INT,
    JV_DOUBLE,
    JV_STR,
    JV_ARR,
    JV_OBJ
} JvType;

typedef struct Jv Jv;

struct Jv {
    JvType type;
    int boolean;
    long long integer;
    double dbl;
    char *str;
    size_t len;
    Jv **items;
    size_t n, cap;
    char **keys;
    Jv **vals;
    size_t on, ocap;
};

Jv *jv_null(void);
Jv *jv_bool(int value);
Jv *jv_int(long long value);
Jv *jv_double(double value);
Jv *jv_str(const char *s);
Jv *jv_strn(const char *s, size_t len);
void jv_free(Jv *v);

/* Parse a JSON document.  Returns NULL and fills err (when given) on error. */
Jv *jv_parse(const char *text, size_t len, char *err, size_t errlen);
Jv *jv_parse_file(const char *path, char *err, size_t errlen);

const Jv *jv_get(const Jv *obj, const char *key);
const Jv *jv_at(const Jv *arr, size_t index);
void jv_push(Jv *arr, Jv *value);
void jv_set(Jv *obj, const char *key, Jv *value); /* replaces existing */
void jv_set_str(Jv *obj, const char *key, const char *value);
void jv_set_int(Jv *obj, const char *key, long long value);
void jv_obj_del(Jv *obj, const char *key);
int jv_is_str(const Jv *v);
int jv_is_int(const Jv *v);
int jv_is_arr(const Jv *v);
int jv_is_obj(const Jv *v);
const char *jv_cstr(const Jv *v);

/* Render to a malloc'd NUL-terminated string.  indent < 0 selects compact
 * separators; sort_keys sorts object members.  No trailing newline. */
char *jv_dump(const Jv *v, int indent, int sort_keys);
/* Canonical compact sorted rendering (Python canonical_bytes equivalent). */
char *jv_canonical(const Jv *v);
void jv_canonical_sha256(const Jv *v, char out[65]);
/* Write dump + '\n'; returns 0 on success. */
int jv_write_file(const Jv *v, const char *path, int indent, int sort_keys);

#endif /* JVAL_H */
