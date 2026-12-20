/* build_reports.c - small build-script helpers that used inline Python.
 *
 *   build_reports sha256 <file>
 *   build_reports sha256-stdin
 *   build_reports required-fixes <report.json>
 *   build_reports lift-tools <report.json> <bindir> <compiler> <names...>
 *   build_reports adrenotools <out.json> <commit> <lcommit> <ndk> <host>
 *                         <main-sha> <linker-sha>
 */
#include "jval.h"
#include "sha256.h"
#include "tool_path.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int cmd_sha256(const char *path)
{
    char hex[65];
    if (sha256_file(path, hex) != 0) {
        fprintf(stderr, "sha256: cannot read %s\n", path);
        return 1;
    }
    printf("%s\n", hex);
    return 0;
}

static int cmd_sha256_stdin(void)
{
    sha256_ctx ctx;
    unsigned char buf[65536], digest[32];
    char hex[65];
    size_t n;
    sha256_init(&ctx);
    while ((n = fread(buf, 1, sizeof buf, stdin)) > 0)
        sha256_update(&ctx, buf, n);
    sha256_final(&ctx, digest);
    sha256_hex(digest, hex);
    printf("%s\n", hex);
    return 0;
}

static int cmd_required_fixes(const char *path)
{
    char err[256];
    Jv *data = jv_parse_file(path, err, sizeof err);
    const Jv *fixes, *s, *sites, *overlapped;
    if (!data) {
        fprintf(stderr, "required-fixes: %s: %s\n", path, err);
        return 1;
    }
    fixes = jv_get(data, "fixes");
    s = jv_get(fixes, "save_list_display");
    sites = jv_get(s, "sites");
    if (!s || s->type != JV_OBJ ||
        (!sites || ((sites->type != JV_INT && sites->type != JV_DOUBLE) ||
                    (sites->type == JV_INT ? sites->integer : sites->dbl) < 1))) {
        fprintf(stderr,
                "[app] required-fix report lacks the save-list fix\n");
        jv_free(data);
        return 1;
    }
    overlapped = jv_get(fixes, "overlapped_save_io");
    if (!overlapped || overlapped->type == JV_NULL) {
        fprintf(stderr,
                "[app] required-fix report lacks the overlapped save-I/O fix\n");
        jv_free(data);
        return 1;
    }
    jv_free(data);
    return 0;
}

static int cmd_lift_tools(int argc, char **argv)
{
    const char *report, *bindir, *compiler;
    Jv *root, *tools;
    int i;
    if (argc < 4) {
        fprintf(stderr,
                "usage: build_reports lift-tools <report> <bindir> <compiler> <names...>\n");
        return 2;
    }
    report = argv[0];
    bindir = argv[1];
    compiler = argv[2];
    root = jv_parse("{}", 2, NULL, 0);
    tools = jv_parse("[]", 2, NULL, 0);
    jv_set_int(root, "schema", 1);
    jv_set_str(root, "compiler", compiler);
    jv_set(root, "tools", tools);
    for (i = 3; i < argc; i++) {
        const char *name = argv[i];
        char path[4096], hex[65];
        Jv *entry;
        char *data;
        size_t len = 0;
        if (wc3_path_join(bindir, name, path, sizeof path) != 0) {
            fprintf(stderr, "lift-tools: path too long for %s\n", name);
            jv_free(root);
            return 2;
        }
        if (sha256_file(path, hex) != 0) {
            fprintf(stderr, "lift-tools: cannot hash %s\n", path);
            jv_free(root);
            return 2;
        }
        data = wc3_read_file(path, &len);
        if (!data) {
            fprintf(stderr, "lift-tools: cannot read %s\n", path);
            jv_free(root);
            return 2;
        }
        free(data);
        entry = jv_parse("{}", 2, NULL, 0);
        jv_set_str(entry, "name", name);
        jv_set_int(entry, "bytes", (long long)len);
        jv_set_str(entry, "sha256", hex);
        jv_push(tools, entry);
    }
    if (jv_write_file(root, report, 2, 0) != 0) {
        fprintf(stderr, "lift-tools: cannot write %s\n", report);
        jv_free(root);
        return 2;
    }
    jv_free(root);
    return 0;
}

static int cmd_adrenotools(int argc, char **argv)
{
    Jv *root, *archives;
    if (argc != 7) {
        fprintf(stderr,
                "usage: build_reports adrenotools <out.json> <commit> <lcommit> <ndk> <host> <main> <linker>\n");
        return 2;
    }
    root = jv_parse("{}", 2, NULL, 0);
    jv_set_int(root, "schema", 1);
    jv_set_str(root, "source", "tools/android/build_adrenotools.sh");
    jv_set_str(root, "libadrenotools_commit", argv[1]);
    jv_set_str(root, "liblinkernsbypass_commit", argv[2]);
    jv_set_str(root, "ndk_revision", argv[3]);
    jv_set_str(root, "host_tag", argv[4]);
    archives = jv_parse("{}", 2, NULL, 0);
    jv_set_str(archives, "libadrenotools.a", argv[5]);
    jv_set_str(archives, "liblinkernsbypass.a", argv[6]);
    jv_set(root, "archives", archives);
    if (jv_write_file(root, argv[0], 2, 0) != 0) {
        fprintf(stderr, "adrenotools: cannot write %s\n", argv[0]);
        jv_free(root);
        return 2;
    }
    jv_free(root);
    return 0;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: build_reports <sha256|sha256-stdin|required-fixes|lift-tools|adrenotools> ...\n");
        return 2;
    }
    if (strcmp(argv[1], "sha256") == 0 && argc == 3)
        return cmd_sha256(argv[2]);
    if (strcmp(argv[1], "sha256-stdin") == 0 && argc == 2)
        return cmd_sha256_stdin();
    if (strcmp(argv[1], "required-fixes") == 0 && argc == 3)
        return cmd_required_fixes(argv[2]);
    if (strcmp(argv[1], "lift-tools") == 0)
        return cmd_lift_tools(argc - 2, argv + 2);
    if (strcmp(argv[1], "adrenotools") == 0)
        return cmd_adrenotools(argc - 2, argv + 2);
    fprintf(stderr, "build_reports: bad arguments\n");
    return 2;
}
