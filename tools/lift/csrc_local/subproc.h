/* subproc.h - portable child-process execution for host build tools. */
#ifndef SUBPROC_H
#define SUBPROC_H

/* Run argv (NUL-terminated, argv[0] executed as a path or via PATH) with
 * inherited stdout/stderr.  Returns the exit code, or -1 on spawn error. */
int wc3_run_inherit(char *const argv[]);

/* Run argv capturing stdout and stderr into malloc'd NUL-terminated buffers
 * (may be NULL when not requested).  Returns the exit code, or -1 on spawn
 * error.  Caller frees captured buffers. */
int wc3_run_capture(char *const argv[], char **out_stdout, char **out_stderr);

/* Set an environment variable (1) or unset it (0). */
void wc3_set_env(const char *name, const char *value);

#endif /* SUBPROC_H */
