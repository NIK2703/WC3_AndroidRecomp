/* tool_path.h - path helpers shared by host-side build tools. */
#ifndef TOOL_PATH_H
#define TOOL_PATH_H

#include <stddef.h>

/* Resolve an existing or not-yet-existing path (like pathlib.Path.resolve()):
 * absolute, symlinks resolved for existing components, '.'/'..' collapsed,
 * forward slashes. Returns 0 on success. */
int wc3_path_resolve(const char *input, char *out, size_t cap);

/* Absolute path of the running executable. */
int wc3_exe_path(const char *argv0, char *out, size_t cap);

/* Repository root inferred from the tool location (<root>/build/lift-tools). */
int wc3_repo_root(const char *argv0, char *out, size_t cap);

/* Join two paths with '/'. */
int wc3_path_join(const char *a, const char *b, char *out, size_t cap);

/* Basename pointer. */
const char *wc3_path_basename(const char *path);

/* 1 when path is a regular file. */
int wc3_is_file(const char *path);
/* 1 when path is a directory. */
int wc3_is_dir(const char *path);

/* mkdir -p. Returns 0 on success. */
int wc3_mkdir_p(const char *path);

/* Recursive remove; returns 0 if absent or removed, -1 on failure. */
int wc3_remove_tree(const char *path);
/* Remove a file, ignore absence. */
int wc3_unlink(const char *path);

/* Read whole file; returns malloc'd buffer (NUL terminated) and length. */
char *wc3_read_file(const char *path, size_t *len);

#endif /* TOOL_PATH_H */
