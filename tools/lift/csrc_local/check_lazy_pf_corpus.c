/* check_lazy_pf_corpus.c - P-23/W9 gate: the relifted corpus must read PF
 * only through WC3_PF(c).
 *
 * C replacement for tools/analysis/check_lazy_pf_corpus.py, called from
 * cmake/Wc3ReliftedCorpus.cmake when WC3_LAZY_PF=ON.
 *
 * Exit codes: 0 pass/unavailable, 1 fail, 2 bad usage.
 */
#include "dirwalk.h"
#include "tool_path.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <direct.h>
#define CLP_MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define CLP_MKDIR(p) mkdir((p), 0775)
#endif

static const char RAW[] = "->pf";
static const char READER[] = "WC3_PF(";

typedef struct {
    long files;
    long readers;
    long long scanned;
    int hit_count;
    char hits[40][512];
    int stop;
} scan_state;

static long count_occ(const char *data, size_t len, const char *needle)
{
    size_t n = strlen(needle);
    long count = 0;
    size_t i;
    if (n == 0) return 0;
    for (i = 0; i + n <= len; i++) {
        if (memcmp(data + i, needle, n) == 0) {
            count++;
            i += n - 1;
        }
    }
    return count;
}

static size_t find_occ(const char *data, size_t len, const char *needle,
                       size_t start)
{
    size_t n = strlen(needle);
    size_t i;
    if (n == 0 || start >= len) return (size_t)-1;
    for (i = start; i + n <= len; i++)
        if (memcmp(data + i, needle, n) == 0) return i;
    return (size_t)-1;
}

static int visit_c(const char *path, void *user)
{
    scan_state *st = user;
    size_t len = 0;
    char *data;
    size_t start = 0;
    if (st->stop) return 0;
    if (!path_ends_with(path, ".c")) return 0;
    data = wc3_read_file(path, &len);
    if (!data) return 0;
    st->files++;
    st->scanned += (long long)len;
    st->readers += count_occ(data, len, READER);
    while (st->hit_count < 40) {
        size_t at = find_occ(data, len, RAW, start);
        size_t line = 1, head, tail, i;
        char text[512];
        size_t n, outn = 0;
        if (at == (size_t)-1) break;
        for (i = 0; i < at; i++)
            if (data[i] == '\n') line++;
        head = at;
        while (head > 0 && data[head - 1] != '\n') head--;
        tail = at;
        while (tail < len && data[tail] != '\n') tail++;
        n = tail - head;
        while (n > 0 && (data[head] == ' ' || data[head] == '\t' ||
                         data[head] == '\r' || data[head] == '\n')) {
            head++;
            n--;
        }
        while (n > 0 && (data[head + n - 1] == ' ' ||
                         data[head + n - 1] == '\t' ||
                         data[head + n - 1] == '\r')) {
            n--;
        }
        if (n > 120) n = 120;
        for (i = 0; i < n && outn + 1 < sizeof text; i++) {
            unsigned char c = (unsigned char)data[head + i];
            text[outn++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
        text[outn] = 0;
        snprintf(st->hits[st->hit_count], sizeof st->hits[0],
                 "%s:%zu: %s", path, line, text);
        st->hit_count++;
        start = at + strlen(RAW);
    }
    if (st->hit_count >= 40) st->stop = 1;
    free(data);
    return 0;
}

static int check_corpus(const char *corpus, int quiet)
{
    scan_state st;
    char path[4096];
    memset(&st, 0, sizeof st);
    if (!path_is_dir(corpus)) {
        if (!quiet) printf("lazy PF corpus: unavailable (no %s)\n", corpus);
        return 0;
    }
    dir_walk(corpus, visit_c, &st);
    if (st.files == 0) {
        if (!quiet)
            printf("lazy PF corpus: unavailable (no *.c under %s)\n", corpus);
        return 0;
    }
    if (st.hit_count > 0) {
        int i;
        fprintf(stderr,
                "lazy PF corpus: FAILED (%d%s raw CPU.pf access(es); "
                "WC3_LAZY_PF=1 needs WC3_PF(c) readers)\n",
                st.hit_count, st.hit_count >= 40 ? "+" : "");
        for (i = 0; i < st.hit_count; i++)
            fprintf(stderr, "  %s\n", st.hits[i]);
        return 1;
    }
    if (st.readers == 0) {
        fprintf(stderr,
                "lazy PF corpus: FAILED (no WC3_PF( reader; the corpus was not "
                "lifted with the WC3_PF(c) emitter)\n");
        return 1;
    }
    if (!quiet) {
        snprintf(path, sizeof path, "%s", "");
        printf("lazy PF corpus: OK (%ld file(s), %.0f MiB, %ld WC3_PF( "
               "reader(s), 0 raw CPU.pf access(es))\n",
               st.files, (double)st.scanned / 1048576.0, st.readers);
    }
    return 0;
}

static int write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    fputs(text, f);
    fclose(f);
    return 0;
}

static const char GOOD[] =
    "void L_1(CPU *c)\n"
    "{\n"
    "    WC3_SET_PF(c, r);\n"
    "    if (WC3_PF(c)) goto L_2;\n"
    "    WC3_PF_STORE_BIT(c, 1);\n"
    "}\n";
static const char BAD_READ[] =
    "void L_1(CPU *c)\n"
    "{\n"
    "    if (c->pf) goto L_2;\n"
    "}\n";
static const char BAD_WRITE[] =
    "void L_1(CPU *c)\n"
    "{\n"
    "    c->pf = parity8((uint8_t)r);\n"
    "    WC3_PF(c);\n"
    "}\n";
static const char NO_READER[] =
    "void L_1(CPU *c)\n"
    "{\n"
    "    c->cf = 1u;\n"
    "}\n";

static int self_test(void)
{
    char tmp[4096];
    const char *base_tmp = getenv("TMPDIR");
    int failures = 0;
    char p1[4096], p2[4096], p3[4096];
    if (!base_tmp || !*base_tmp) base_tmp = "/tmp";
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (!base_tmp || !*base_tmp) base_tmp = ".";
#endif
    snprintf(tmp, sizeof tmp, "%s/lazy_pf_corpus_XXXXXX", base_tmp);
#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
    if (!_mktemp(tmp)) {
        fprintf(stderr, "self-test: mkdtemp failed\n");
        return 1;
    }
    CLP_MKDIR(tmp);
#else
    if (!mkdtemp(tmp)) {
        fprintf(stderr, "self-test: mkdtemp failed\n");
        return 1;
    }
#endif
    {
        struct {
            const char *name;
            const char *text;
            int want;
        } cases[] = {
            {"good", GOOD, 0},
            {"bad_read", BAD_READ, 1},
            {"bad_write", BAD_WRITE, 1},
            {"no_reader", NO_READER, 1},
        };
        size_t i;
        for (i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            int got;
            snprintf(p1, sizeof p1, "%s/%s/game", tmp, cases[i].name);
            wc3_mkdir_p(p1);
            snprintf(p2, sizeof p2, "%s/seed.c", p1);
            write_text(p2, cases[i].text);
            {
                char base[4096];
                snprintf(base, sizeof base, "%s/%s", tmp, cases[i].name);
                got = check_corpus(base, 1);
            }
            if (got != cases[i].want) {
                fprintf(stderr, "self-test: %s: expected %d, got %d\n",
                        cases[i].name, cases[i].want, got);
                failures++;
            }
        }
        /* mixed */
        snprintf(p1, sizeof p1, "%s/mixed/game", tmp);
        wc3_mkdir_p(p1);
        snprintf(p2, sizeof p2, "%s/seed.c", p1);
        write_text(p2, GOOD);
        snprintf(p1, sizeof p1, "%s/mixed/storm", tmp);
        wc3_mkdir_p(p1);
        snprintf(p2, sizeof p2, "%s/closed.c", p1);
        write_text(p2, BAD_READ);
        snprintf(p3, sizeof p3, "%s/mixed", tmp);
        if (check_corpus(p3, 1) != 1) {
            fprintf(stderr, "self-test: mixed: expected 1\n");
            failures++;
        }
        snprintf(p3, sizeof p3, "%s/absent", tmp);
        if (check_corpus(p3, 1) != 0) {
            fprintf(stderr, "self-test: absent corpus: expected 0\n");
            failures++;
        }
        /* non-.c files must not be scanned */
        snprintf(p1, sizeof p1, "%s/header/game", tmp);
        wc3_mkdir_p(p1);
        snprintf(p2, sizeof p2, "%s/seed.c", p1);
        write_text(p2, GOOD);
        snprintf(p2, sizeof p2, "%s/extra.h", p1);
        write_text(p2, BAD_READ);
        snprintf(p3, sizeof p3, "%s/header", tmp);
        if (check_corpus(p3, 1) != 0) {
            fprintf(stderr, "self-test: header: expected 0\n");
            failures++;
        }
    }
    wc3_remove_tree(tmp);
    if (failures) {
        fprintf(stderr, "lazy_pf_corpus self-test: %d FAILURE(S)\n", failures);
        return 1;
    }
    printf("lazy_pf_corpus self-test: OK (6 cases)\n");
    return 0;
}

int main(int argc, char **argv)
{
    char root[4096], corpus[4096];
    int quiet = 0;
    int i;
    const char *corpus_arg = NULL;
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) return self_test();
    if (wc3_repo_root(argv[0], root, sizeof root) != 0)
        snprintf(root, sizeof root, ".");
    if (wc3_path_join(root, "build/corpus-full", corpus, sizeof corpus) != 0)
        return 2;
    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--quiet") == 0) {
            quiet = 1;
        } else if (strcmp(argv[i], "--corpus") == 0 && i + 1 < argc) {
            corpus_arg = argv[++i];
        } else {
            fprintf(stderr, "usage: check_lazy_pf_corpus [--corpus DIR] [--quiet] [--self-test]\n");
            return 2;
        }
    }
    if (corpus_arg) {
        if (wc3_path_resolve(corpus_arg, corpus, sizeof corpus) != 0)
            return 2;
    }
    return check_corpus(corpus, quiet);
}
