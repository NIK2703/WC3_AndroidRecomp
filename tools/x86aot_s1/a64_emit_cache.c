/* a64_emit_cache.c - content-addressed cache for one A64 module emission.
 *
 * The emission of a module is a pure function of its inputs: the emitter
 * binary, the PE image, the closed seed file, the reference images and the
 * command line (spans and flags).  Re-running it after an unrelated change is
 * wasted hours, so this tool keys the output by exactly those inputs, the way
 * ccache keys an object file by the compiler binary and its arguments.
 *
 * Cache layout, one directory per key:
 *
 *   <cache>/<key>/COMPLETE        written last
 *   <cache>/<key>/manifest.txt    inputs, command and output digests
 *   <cache>/<key>/out.<i>         one file per --out/--extra, in order
 *
 * A hit verifies every stored output digest and copies it into place; it does
 * not run the emitter.  A miss runs the command, and only a zero exit with
 * all outputs present is published.  The key is conservative on purpose: any
 * change to the emitter binary invalidates every module, so a stale corpus
 * can never be mixed with a new code generator.  Changes outside the emitter
 * (runtime, app, docs, tests) leave the binary intact and hit the cache.
 *
 * Outputs are copied, not hardlinked: a later direct emitter run on the same
 * path would truncate a hardlinked inode and silently corrupt the store.
 *
 * Build (host tool, ccache-friendly two step):
 *   cc -c -O2 -I tools/lift/csrc_local tools/x86aot_s1/a64_emit_cache.c
 *   cc -c -O2 -I tools/lift/csrc_local tools/lift/csrc_local/sha256.c
 *   cc -o build/tmp/a64_emit_cache.exe a64_emit_cache.o sha256.o
 *
 * Usage:
 *   a64_emit_cache emit --cache-dir DIR --out PATH [--extra PATH]...
 *                      [--input FILE]... -- COMMAND [ARG]...
 *   a64_emit_cache list --cache-dir DIR
 *
 * Exit codes: 0 success/hit, 1 command failed, 2 usage or I/O error.
 */
#include "sha256.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <direct.h>
#include <windows.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif

#define EMIT_CACHE_SCHEMA "wc3-a64-emit-cache-1"
#define MAX_OUTPUTS 8
#define MAX_INPUTS 64

static void die(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "a64_emit_cache: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(2);
}

static int file_size(const char *path, unsigned long long *size)
{
    struct stat st;
    if (stat(path, &st) != 0) {
        return -1;
    }
    *size = (unsigned long long)st.st_size;
    return 0;
}

static int path_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

static int is_dir(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & S_IFDIR) != 0;
}

static int make_dir(const char *path)
{
#if defined(_WIN32)
    if (_mkdir(path) == 0) {
        return 0;
    }
#else
    if (mkdir(path, 0777) == 0) {
        return 0;
    }
#endif
    return errno == EEXIST && is_dir(path) ? 0 : -1;
}

/* Creates `path` including every missing parent.  Both separators are
 * accepted because the pipeline runs on Windows and CI hosts. */
static void make_dirs(const char *path)
{
    char buffer[1024];
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(buffer)) {
        die("cache directory path is too long: %s", path);
    }
    memcpy(buffer, path, length + 1);
    for (size_t i = 1; i < length; ++i) {
        if (buffer[i] == '/' || buffer[i] == '\\') {
            /* Never try to create a drive designator such as "E:". */
            if (i == 2 && buffer[1] == ':') {
                continue;
            }
            char saved = buffer[i];
            buffer[i] = '\0';
            if (!is_dir(buffer) && make_dir(buffer) != 0) {
                die("cannot create directory %s: %s", buffer,
                    strerror(errno));
            }
            buffer[i] = saved;
        }
    }
    if (!is_dir(buffer) && make_dir(buffer) != 0) {
        die("cannot create directory %s: %s", buffer, strerror(errno));
    }
}

static int copy_file(const char *source, const char *target)
{
    FILE *in = fopen(source, "rb");
    if (in == NULL) {
        return -1;
    }
    FILE *out = fopen(target, "wb");
    if (out == NULL) {
        fclose(in);
        return -1;
    }
    char buffer[1 << 16];
    size_t got = 0;
    int ok = 1;
    while ((got = fread(buffer, 1, sizeof(buffer), in)) > 0) {
        if (fwrite(buffer, 1, got, out) != got) {
            ok = 0;
            break;
        }
    }
    if (ferror(in)) {
        ok = 0;
    }
    if (fclose(out) != 0) {
        ok = 0;
    }
    fclose(in);
    if (!ok) {
        remove(target);
        return -1;
    }
    return 0;
}

static void join_path(char *out, size_t size, const char *dir,
                      const char *name)
{
    size_t length = strlen(dir);
    if (length + strlen(name) + 2 > size) {
        die("path too long: %s/%s", dir, name);
    }
    memcpy(out, dir, length);
    if (length > 0 && dir[length - 1] != '/' && dir[length - 1] != '\\') {
        out[length++] = '/';
    }
    strcpy(out + length, name);
}

static void remove_tree_files(const char *dir, int output_count)
{
    char path[1100];
    join_path(path, sizeof(path), dir, "COMPLETE");
    remove(path);
    join_path(path, sizeof(path), dir, "manifest.txt");
    remove(path);
    for (int i = 0; i < output_count; ++i) {
        snprintf(path, sizeof(path), "%s/out.%d", dir, i);
        remove(path);
    }
#if defined(_WIN32)
    _rmdir(dir);
#else
    rmdir(dir);
#endif
}

/* A failed publication must not leave a half-written temporary store behind:
 * the next run would see the entry directory as occupied and keep it. */
static void publish_die(const char *temp_dir, int output_count,
                        const char *fmt, ...)
{
    remove_tree_files(temp_dir, output_count);
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "a64_emit_cache: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    exit(2);
}

#if defined(_WIN32)
static void append_windows_quoted(char *out, size_t size, size_t *used,
                                  const char *arg)
{
    int quote = arg[0] == '\0' || strpbrk(arg, " \t\"") != NULL;
    if (quote && *used + 1 < size) {
        out[(*used)++] = '"';
    }
    for (const char *p = arg; *p != '\0'; ++p) {
        if (*p == '"' || *p == '\\') {
            if (*used + 1 < size) {
                out[(*used)++] = '\\';
            }
        }
        if (*used + 1 < size) {
            out[(*used)++] = *p;
        }
    }
    if (quote && *used + 1 < size) {
        out[(*used)++] = '"';
    }
    if (*used + 1 < size) {
        out[(*used)++] = ' ';
    }
    out[*used < size ? *used : size - 1] = '\0';
}
#endif

/* Records the command line for the manifest.  Windows quoting is used on
 * every host: the manifest is a diagnostic, not a replay contract. */
static void record_command_line(char *out, size_t size, int argc,
                                char **argv)
{
    size_t used = 0;
    out[0] = '\0';
#if defined(_WIN32)
    for (int i = 0; i < argc; ++i) {
        append_windows_quoted(out, size, &used, argv[i]);
    }
#else
    for (int i = 0; i < argc; ++i) {
        if (used + strlen(argv[i]) + 2 >= size) {
            break;
        }
        out[used++] = ' ';
        memcpy(out + used, argv[i], strlen(argv[i]));
        used += strlen(argv[i]);
        out[used] = '\0';
    }
    if (used > 0) {
        memmove(out, out + 1, used);
        out[used - 1] = '\0';
    }
#endif
    if (used > 0) {
        out[used - 1] = '\0'; /* drop the trailing separator */
    }
}

static int run_command(int argc, char **argv)
{
#if defined(_WIN32)
    static char command_line[1 << 15];
    size_t used = 0;
    command_line[0] = '\0';
    for (int i = 0; i < argc; ++i) {
        append_windows_quoted(command_line, sizeof(command_line), &used,
                              argv[i]);
    }
    STARTUPINFOA startup;
    PROCESS_INFORMATION process;
    memset(&startup, 0, sizeof(startup));
    startup.cb = sizeof(startup);
    memset(&process, 0, sizeof(process));
    if (!CreateProcessA(NULL, command_line, NULL, NULL, FALSE, 0, NULL, NULL,
                        &startup, &process)) {
        fprintf(stderr, "a64_emit_cache: CreateProcess failed (%lu): %s\n",
                (unsigned long)GetLastError(), command_line);
        return -1;
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hProcess);
    CloseHandle(process.hThread);
    return (int)code;
#else
    pid_t pid = 0;
    if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0) {
        return -1;
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        return -1;
    }
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    return 128 + WTERMSIG(status);
#endif
}

static void digest_bytes(sha256_ctx *ctx, const char *text)
{
    sha256_update(ctx, text, strlen(text) + 1);
}

static void compute_key(const char *cache_dir, int argc, char **argv,
                        const char **inputs, int input_count, char out[65])
{
    (void)cache_dir;
    sha256_ctx ctx;
    sha256_init(&ctx);
    digest_bytes(&ctx, EMIT_CACHE_SCHEMA);

    /* The emitter binary is the code generator: its digest invalidates every
     * module when the recompiler changes. */
    char exe_sha[65];
    if (sha256_file(argv[0], exe_sha) != 0) {
        die("cannot hash the emitter binary %s: %s", argv[0],
            strerror(errno));
    }
    digest_bytes(&ctx, exe_sha);

    for (int i = 0; i < argc; ++i) {
        digest_bytes(&ctx, argv[i]);
    }
    for (int i = 0; i < input_count; ++i) {
        char sha[65];
        unsigned long long size = 0;
        if (sha256_file(inputs[i], sha) != 0 || file_size(inputs[i], &size)) {
            die("cannot hash input %s: %s", inputs[i], strerror(errno));
        }
        digest_bytes(&ctx, inputs[i]);
        digest_bytes(&ctx, sha);
        char size_text[32];
        snprintf(size_text, sizeof(size_text), "%llu", size);
        digest_bytes(&ctx, size_text);
    }
    unsigned char digest[32];
    sha256_final(&ctx, digest);
    sha256_hex(digest, out);
}

static int verify_store(const char *entry_dir, char out_sha[MAX_OUTPUTS][65],
                        int output_count)
{
    for (int i = 0; i < output_count; ++i) {
        char file[1100];
        snprintf(file, sizeof(file), "%s/out.%d", entry_dir, i);
        char sha[65];
        if (sha256_file(file, sha) != 0) {
            return 0;
        }
        if (strcmp(sha, out_sha[i]) != 0) {
            return 0;
        }
    }
    return 1;
}

static int publish(const char *cache_dir, const char *key,
                   const char *command_line, const char **outputs,
                   int output_count, const char **inputs, int input_count)
{
    char entry_dir[1024];
    join_path(entry_dir, sizeof(entry_dir), cache_dir, key);
    char temp_dir[1024];
    const int temp_length =
        snprintf(temp_dir, sizeof(temp_dir), "%s.tmp.%lu", entry_dir,
                 (unsigned long)
#if defined(_WIN32)
                     GetCurrentProcessId()
#else
                     getpid()
#endif
        );
    if (temp_length < 0 || (size_t)temp_length >= sizeof(temp_dir)) {
        die("cache path is too long: %s", entry_dir);
    }
    remove(temp_dir);
    make_dirs(temp_dir);

    char manifest_path[1100];
    join_path(manifest_path, sizeof(manifest_path), temp_dir, "manifest.txt");
    FILE *manifest = fopen(manifest_path, "wb");
    if (manifest == NULL) {
        publish_die(temp_dir, output_count, "cannot write %s: %s",
                    manifest_path, strerror(errno));
    }
    fprintf(manifest, "schema %s\n", EMIT_CACHE_SCHEMA);
    fprintf(manifest, "key %s\n", key);
    fprintf(manifest, "inputs %d\n", input_count);
    for (int i = 0; i < input_count; ++i) {
        char sha[65];
        unsigned long long size = 0;
        if (sha256_file(inputs[i], sha) != 0 ||
            file_size(inputs[i], &size) != 0) {
            fclose(manifest);
            publish_die(temp_dir, output_count,
                        "cannot re-hash input %s: %s", inputs[i],
                        strerror(errno));
        }
        fprintf(manifest, "input %s %llu %s\n", sha, size, inputs[i]);
    }
    fprintf(manifest, "outputs %d\n", output_count);
    fprintf(manifest, "command %s\n", command_line);

    char *out_sha = malloc((size_t)output_count * 65);
    if (out_sha == NULL) {
        fclose(manifest);
        publish_die(temp_dir, output_count, "out of memory");
    }
    for (int i = 0; i < output_count; ++i) {
        char sha[65];
        unsigned long long size = 0;
        if (sha256_file(outputs[i], sha) != 0 ||
            file_size(outputs[i], &size) != 0) {
            fclose(manifest);
            free(out_sha);
            publish_die(temp_dir, output_count,
                        "command produced no readable output %s: %s",
                        outputs[i], strerror(errno));
        }
        fprintf(manifest, "output %d %s %llu %s\n", i, sha, size, outputs[i]);
        memcpy(out_sha + (size_t)i * 65, sha, 65);
        char source[1100];
        char destination[1100];
        snprintf(source, sizeof(source), "%s", outputs[i]);
        snprintf(destination, sizeof(destination), "%s/out.%d", temp_dir, i);
        if (copy_file(source, destination) != 0) {
            fclose(manifest);
            free(out_sha);
            publish_die(temp_dir, output_count, "cannot store %s: %s", source,
                        strerror(errno));
        }
    }
    if (fclose(manifest) != 0) {
        free(out_sha);
        publish_die(temp_dir, output_count, "cannot close %s: %s",
                    manifest_path, strerror(errno));
    }
    char complete_path[1100];
    join_path(complete_path, sizeof(complete_path), temp_dir, "COMPLETE");
    FILE *complete = fopen(complete_path, "wb");
    if (complete == NULL) {
        free(out_sha);
        publish_die(temp_dir, output_count, "cannot write %s: %s",
                    complete_path, strerror(errno));
    }
    fputs(EMIT_CACHE_SCHEMA "\n", complete);
    fclose(complete);

    if (path_exists(entry_dir)) {
        /* Another process published the same key first; keep its store. */
        remove_tree_files(temp_dir, output_count);
        free(out_sha);
        return 0;
    }
    if (rename(temp_dir, entry_dir) != 0) {
        free(out_sha);
        publish_die(temp_dir, output_count, "cannot publish %s: %s",
                    entry_dir, strerror(errno));
    }
    free(out_sha);
    return 0;
}

static int materialize(const char *entry_dir, const char *key,
                       const char **outputs, int output_count,
                       char out_sha[MAX_OUTPUTS][65])
{
    char complete[1100];
    join_path(complete, sizeof(complete), entry_dir, "COMPLETE");
    if (!path_exists(complete)) {
        return 0;
    }
    if (!verify_store(entry_dir, out_sha, output_count)) {
        fprintf(stderr,
                "a64_emit_cache: store %s does not match its manifest; "
                "treating it as a miss\n", key);
        return -1;
    }
    for (int i = 0; i < output_count; ++i) {
        char source[1100];
        snprintf(source, sizeof(source), "%s/out.%d", entry_dir, i);
        remove(outputs[i]);
        if (copy_file(source, outputs[i]) != 0) {
            die("cannot restore %s: %s", outputs[i], strerror(errno));
        }
    }
    return 1;
}

static void usage(void)
{
    fprintf(stderr,
            "usage: a64_emit_cache emit --cache-dir DIR --out PATH "
            "[--extra PATH]...\n"
            "                      [--input FILE]... -- COMMAND [ARG]...\n");
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage();
        return 2;
    }
    const char *mode = argv[1];
    const char *cache_dir = NULL;
    const char *outputs[MAX_OUTPUTS];
    const char *inputs[MAX_INPUTS];
    int output_count = 0;
    int input_count = 0;
    int command_at = -1;
    for (int i = 2; i < argc; ++i) {
        if (strcmp(argv[i], "--") == 0) {
            command_at = i + 1;
            break;
        }
        if (strcmp(argv[i], "--cache-dir") == 0 && i + 1 < argc) {
            cache_dir = argv[++i];
        } else if (strcmp(argv[i], "--out") == 0 && i + 1 < argc) {
            if (output_count >= MAX_OUTPUTS) {
                die("too many outputs");
            }
            outputs[output_count++] = argv[++i];
        } else if (strcmp(argv[i], "--extra") == 0 && i + 1 < argc) {
            if (output_count >= MAX_OUTPUTS) {
                die("too many outputs");
            }
            outputs[output_count++] = argv[++i];
        } else if (strcmp(argv[i], "--input") == 0 && i + 1 < argc) {
            if (input_count >= MAX_INPUTS) {
                die("too many inputs");
            }
            inputs[input_count++] = argv[++i];
        } else {
            fprintf(stderr, "a64_emit_cache: unknown argument %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    if (cache_dir == NULL) {
        usage();
        return 2;
    }
    make_dirs(cache_dir);

    if (strcmp(mode, "emit") != 0) {
        usage();
        return 2;
    }
    if (command_at < 0 || command_at >= argc) {
        die("missing command after --");
    }
    if (output_count == 0) {
        die("missing --out");
    }

    char key[65];
    compute_key(cache_dir, argc - command_at, argv + command_at, inputs,
                input_count, key);
    char entry_dir[1024];
    join_path(entry_dir, sizeof(entry_dir), cache_dir, key);

    char out_sha[MAX_OUTPUTS][65];
    memset(out_sha, 0, sizeof(out_sha));
    /* A hit still needs the manifest digests; read them from the store. */
    if (path_exists(entry_dir)) {
        char manifest_path[1100];
        join_path(manifest_path, sizeof(manifest_path), entry_dir,
                  "manifest.txt");
        FILE *manifest = fopen(manifest_path, "rb");
        if (manifest != NULL) {
            char line[2048];
            while (fgets(line, sizeof(line), manifest) != NULL) {
                int index = -1;
                char sha[65];
                if (sscanf(line, "output %d %64s", &index, sha) == 2 &&
                    index >= 0 && index < output_count) {
                    memcpy(out_sha[index], sha, 65);
                }
            }
            fclose(manifest);
        }
        const int state =
            materialize(entry_dir, key, outputs, output_count, out_sha);
        if (state > 0) {
            printf("A64_EMIT_CACHE hit %s\n", key);
            return 0;
        }
        if (state < 0) {
            /* A store that fails verification can never serve a hit; drop it
             * so the miss below publishes a fresh copy instead of keeping a
             * broken one forever. */
            remove_tree_files(entry_dir, output_count);
        }
    }

    printf("A64_EMIT_CACHE miss %s\n", key);
    fflush(stdout);
    const int command_argc = argc - command_at;
    char **command_argv = argv + command_at;
    const int code = run_command(command_argc, command_argv);
    if (code != 0) {
        fprintf(stderr, "a64_emit_cache: command failed with exit code %d\n",
                code);
        return 1;
    }

    char command_line[1 << 15];
    record_command_line(command_line, sizeof(command_line), command_argc,
                        command_argv);
    publish(cache_dir, key, command_line, outputs, output_count, inputs,
            input_count);
    printf("A64_EMIT_CACHE stored %s\n", key);
    return 0;
}
