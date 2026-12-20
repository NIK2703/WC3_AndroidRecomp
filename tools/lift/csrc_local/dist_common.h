/* Shared small helpers for the host-side distribution tools. */
#ifndef DIST_COMMON_H
#define DIST_COMMON_H

#include <stddef.h>

/* POSIX-style shell quoting (matches Python shlex.quote). Returns malloc'd. */
char *wc3_shlex_quote_dup(const char *s);

/* First word of Python shlex.split (POSIX mode).
 * Returns 1 when a word was produced (possibly empty from ""), 0 when the
 * input has no word, and -1 on a shlex error (unclosed quote/escape). */
int wc3_shlex_first(const char *s, char *out, size_t cap);

/* JSON string literal with quotes (UTF-8 bytes passed through). malloc'd. */
char *wc3_json_quote_dup(const char *s, size_t len);

/* Python json.dumps(..., ensure_ascii=True) string literal for raw bytes
 * decoded as UTF-8 with replacement. malloc'd. */
char *wc3_json_quote_ascii_dup(const char *s, size_t len);

/* Resolve a program through PATH (checks .exe on Windows). Returns 1 found. */
int wc3_which(const char *name, char *out, size_t cap);

/* Clock helpers. */
double wc3_monotonic(void);
void wc3_sleep_ms(int ms);
long wc3_pid(void);
int wc3_cpu_count(void);

/* File helpers. */
int wc3_rename_replace(const char *src, const char *dst);
int wc3_file_mtime_sec(const char *path, long long *mtime);
char *wc3_read_stdin_all(size_t *len);

/* Environment value; empty is treated as unset when def is non-NULL. */
const char *wc3_env(const char *name, const char *def);

/* Build a path prefix/name; returns malloc'd. */
char *wc3_path_join_dup(const char *a, const char *b);

/* Normalise a slash string in place. */
void wc3_slashes(char *p);

/* True when s is an absolute POSIX or Windows path. */
int wc3_path_is_abs(const char *s);

#endif /* DIST_COMMON_H */
