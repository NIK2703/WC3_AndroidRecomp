/* Portable child-process execution for the distribution helpers. */
#ifndef PROC_H
#define PROC_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    int stdin_inherit;      /* 1: inherit parent stdin; 0: feed stdin_data */
    const char *stdin_data;
    size_t stdin_len;
    int stdout_inherit;     /* 1: inherit; 0: capture */
    int stderr_inherit;     /* 1: inherit; 0: capture */
    int timeout_ms;         /* <= 0: wait forever */
    const char *cwd;        /* optional working directory */
} Wc3ProcOptions;

typedef struct {
    int rc;                 /* exit code; 124 on timeout; -1 on spawn error */
    int timed_out;
    int spawn_failed;       /* 1 when the child could not be started */
    char *out;
    size_t out_len;
    char *err;
    size_t err_len;
} Wc3ProcResult;

/* Run argv with the current environment.  Captured buffers are malloc'd and
 * NUL-terminated when requested.  Free with wc3_proc_result_free(). */
int wc3_proc_run(char *const argv[], const Wc3ProcOptions *opt,
                 Wc3ProcResult *res);
void wc3_proc_result_free(Wc3ProcResult *res);

/* Set/unset an environment variable in the current process. */
void wc3_proc_set_env(const char *name, const char *value);

#endif /* PROC_H */
