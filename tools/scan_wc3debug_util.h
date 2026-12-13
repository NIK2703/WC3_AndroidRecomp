/*
 * Utility layer for scan_wc3debug.c: growable buffers, path filtering,
 * file collection and line preprocessing.  Split out to keep the tool under
 * R4; included exactly once after the platform/standard headers and the
 * SCAN_* limits in scan_wc3debug.c.
 */
#ifndef WC3_TOOLS_SCAN_WC3DEBUG_UTIL_H
#define WC3_TOOLS_SCAN_WC3DEBUG_UTIL_H

typedef struct {
    char *s;
    size_t len;
    size_t cap;
} Buf;
static void buf_init(Buf *b)
{
    b->s = NULL;
    b->len = 0;
    b->cap = 0;
}
static void buf_reserve(Buf *b, size_t need)
{
    if (need + 1 <= b->cap)
        return;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < need + 1)
        cap *= 2;
    char *p = (char *)realloc(b->s, cap);
    if (!p) {
        fprintf(stderr, "scan_wc3debug: out of memory\n");
        exit(2);
    }
    b->s = p;
    b->cap = cap;
}
static void buf_clear(Buf *b)
{
    b->len = 0;
    if (b->s)
        b->s[0] = '\0';
}
static void buf_putc(Buf *b, char c)
{
    buf_reserve(b, b->len + 1);
    b->s[b->len++] = c;
    b->s[b->len] = '\0';
}
static void buf_puts(Buf *b, const char *s)
{
    size_t n = strlen(s);
    buf_reserve(b, b->len + n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = '\0';
}
static void buf_vprintf(Buf *b, const char *fmt, va_list ap)
{
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (n < 0)
        return;
    buf_reserve(b, b->len + (size_t)n);
    vsnprintf(b->s + b->len, b->cap - b->len, fmt, ap);
    b->len += (size_t)n;
}
static void buf_free(Buf *b)
{
    free(b->s);
    b->s = NULL;
    b->len = b->cap = 0;
}
/* ------------------------------------------------------------------ */
/* string helpers                                                     */
/* ------------------------------------------------------------------ */

static int ascii_tolower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}
static int contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !*needle)
        return 0;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] &&
               ascii_tolower((unsigned char)p[i]) ==
               ascii_tolower((unsigned char)needle[i]))
            i++;
        if (i == n)
            return 1;
    }
    return 0;
}
static int equals_ci(const char *a, const char *b)
{
    if (!a || !b)
        return 0;
    while (*a && *b) {
        if (ascii_tolower((unsigned char)*a) !=
            ascii_tolower((unsigned char)*b))
            return 0;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}
static int ends_with_ci(const char *s, const char *suffix)
{
    if (!s || !suffix)
        return 0;
    size_t ns = strlen(s);
    size_t nf = strlen(suffix);
    if (nf > ns)
        return 0;
    return equals_ci(s + ns - nf, suffix);
}
static const char *skip_ws(const char *p)
{
    while (*p && isspace((unsigned char)*p))
        p++;
    return p;
}
static int is_ident_start(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}
static int is_ident_char(int c)
{
    return is_ident_start(c) || (c >= '0' && c <= '9');
}
static int has_word_ci(const char *s, const char *word)
{
    if (!s || !word || !*word)
        return 0;
    size_t n = strlen(word);
    for (const char *p = s; *p; p++) {
        if (p > s && (is_ident_char((unsigned char)p[-1]) || p[-1] == '_'))
            continue;
        size_t i = 0;
        while (i < n && p[i] &&
               ascii_tolower((unsigned char)p[i]) ==
               ascii_tolower((unsigned char)word[i]))
            i++;
        if (i == n && !is_ident_char((unsigned char)p[n]))
            return 1;
    }
    return 0;
}
static int is_excluded_path(const char *path, char **excludes, int n_excludes)
{
    for (int i = 0; i < n_excludes; i++) {
        if (contains_ci(path, excludes[i]))
            return 1;
    }
    return 0;
}
static int has_source_ext(const char *path)
{
    static const char *exts[] = {
        ".c", ".h", ".cc", ".cpp", ".cxx", ".hpp", ".hh", ".hxx"
    };
    const char *dot = strrchr(path, '.');
    if (!dot)
        return 0;
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (equals_ci(dot, exts[i]))
            return 1;
    }
    return 0;
}
static int is_header_path(const char *path)
{
    const char *dot = strrchr(path, '.');
    if (!dot)
        return 0;
    return equals_ci(dot, ".h") || equals_ci(dot, ".hpp") ||
           equals_ci(dot, ".hh") || equals_ci(dot, ".hxx");
}
static int is_training_only_path(const char *path)
{
    /* pgo_profile.c is compiled only for WC3_PGO_MODE=generate training
     * builds; it is never part of the release or profile-use product. */
    return contains_ci(path, "pgo_profile.c");
}
/* ------------------------------------------------------------------ */
/* file collection                                                    */
/* ------------------------------------------------------------------ */

typedef struct {
    char **v;
    int n;
    int cap;
} StrList;
typedef struct {
    int verbose;
    int symbols;
    int all;
    int max_size_mb;
    int jobs;
    char **excludes;
    int n_excludes;
} Options;
static void strlist_add(StrList *l, const char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        char **p = (char **)realloc(l->v, (size_t)l->cap * sizeof(char *));
        if (!p) {
            fprintf(stderr, "scan_wc3debug: out of memory\n");
            exit(2);
        }
        l->v = p;
    }
    l->v[l->n] = (char *)malloc(strlen(s) + 1);
    if (!l->v[l->n]) {
        fprintf(stderr, "scan_wc3debug: out of memory\n");
        exit(2);
    }
    strcpy(l->v[l->n], s);
    l->n++;
}
static int strlist_cmp(const void *a, const void *b)
{
    const char *const *pa = (const char *const *)a;
    const char *const *pb = (const char *const *)b;
    return strcmp(*pa, *pb);
}
static int skip_dir_name(const char *name, const Options *opt)
{
    if (opt->all)
        return 0;
    static const char *skip[] = {
        ".git", ".svn", ".hg", "node_modules", "__pycache__",
        "build", "build27", "build32", "third_party", "refs",
        ".workbuddy-ai",
        /* Verification target, not part of the APK product.  --all includes
         * it when the headless DUT itself needs a hygiene pass. */
        "headless"
    };
    for (size_t i = 0; i < sizeof(skip) / sizeof(skip[0]); i++) {
        if (equals_ci(name, skip[i]))
            return 1;
    }
    return 0;
}
#ifdef _WIN32
static void gather_path(const char *path, StrList *files, const Options *opt)
{
    DWORD attr = GetFileAttributesA(path);
    if (attr == INVALID_FILE_ATTRIBUTES) {
        fprintf(stderr, "scan_wc3debug: cannot stat %s\n", path);
        return;
    }
    if (attr & FILE_ATTRIBUTE_DIRECTORY) {
        char pattern[SCAN_PATH_MAX];
        snprintf(pattern, sizeof(pattern), "%s\\*", path);
        WIN32_FIND_DATAA fd;
        HANDLE h = FindFirstFileA(pattern, &fd);
        if (h == INVALID_HANDLE_VALUE)
            return;
        do {
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))
                continue;
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                skip_dir_name(fd.cFileName, opt))
                continue;
            char full[SCAN_PATH_MAX];
            snprintf(full, sizeof(full), "%s\\%s", path, fd.cFileName);
            if (is_excluded_path(full, opt->excludes, opt->n_excludes))
                continue;
            gather_path(full, files, opt);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    } else if (has_source_ext(path) &&
               !is_excluded_path(path, opt->excludes, opt->n_excludes)) {
        strlist_add(files, path);
    }
}
#else
static void gather_path(const char *path, StrList *files, const Options *opt)
{
    DIR *d = opendir(path);
    if (!d) {
        fprintf(stderr, "scan_wc3debug: cannot open %s\n", path);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, ".."))
            continue;
        char full[SCAN_PATH_MAX];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            if (skip_dir_name(e->d_name, opt))
                continue;
            gather_path(full, files, opt);
        } else if (S_ISREG(st.st_mode) && has_source_ext(full) &&
                   !is_excluded_path(full, opt->excludes, opt->n_excludes)) {
            strlist_add(files, full);
        }
    }
    closedir(d);
}
#endif

/* ------------------------------------------------------------------ */
/* line preprocessing                                                 */
/* ------------------------------------------------------------------ */

typedef struct {
    int block_comment;
    int in_string;
    int in_char;
} LexState;
typedef struct {
    Buf clean;    /* comments removed, string contents kept */
    Buf tokens;   /* comments and string/char contents replaced by spaces */
    Buf literals; /* string literal contents, newline separated */
} LineInfo;
static void strip_line(const char *line, size_t len, LexState *st, LineInfo *li)
{
    buf_clear(&li->clean);
    buf_clear(&li->tokens);
    buf_clear(&li->literals);
    for (size_t i = 0; i < len;) {
        unsigned char c = (unsigned char)line[i];
        if (st->block_comment) {
            if (c == '*' && i + 1 < len && line[i + 1] == '/') {
                buf_puts(&li->clean, "  ");
                buf_puts(&li->tokens, "  ");
                i += 2;
                st->block_comment = 0;
            } else {
                buf_putc(&li->clean, ' ');
                buf_putc(&li->tokens, ' ');
                i++;
            }
            continue;
        }
        if (st->in_string) {
            if (c == '\\' && i + 1 < len) {
                char esc = line[i + 1];
                buf_putc(&li->clean, (char)c);
                buf_putc(&li->tokens, ' ');
                buf_putc(&li->clean, esc);
                buf_putc(&li->tokens, ' ');
                buf_putc(&li->literals,
                         (esc == 'n' || esc == 'r' || esc == 't') ? ' ' : esc);
                i += 2;
                continue;
            }
            if (c == '"') {
                buf_putc(&li->clean, '"');
                buf_putc(&li->tokens, ' ');
                st->in_string = 0;
                i++;
                continue;
            }
            buf_putc(&li->clean, (char)c);
            buf_putc(&li->tokens, ' ');
            buf_putc(&li->literals, (char)c);
            i++;
            continue;
        }
        if (st->in_char) {
            if (c == '\\' && i + 1 < len) {
                buf_putc(&li->clean, (char)c);
                buf_putc(&li->tokens, ' ');
                buf_putc(&li->clean, line[i + 1]);
                buf_putc(&li->tokens, ' ');
                i += 2;
                continue;
            }
            if (c == '\'') {
                buf_putc(&li->clean, '\'');
                buf_putc(&li->tokens, ' ');
                st->in_char = 0;
                i++;
                continue;
            }
            buf_putc(&li->clean, (char)c);
            buf_putc(&li->tokens, ' ');
            i++;
            continue;
        }
        if (c == '/' && i + 1 < len && line[i + 1] == '/') {
            while (i < len) {
                buf_putc(&li->clean, ' ');
                buf_putc(&li->tokens, ' ');
                i++;
            }
            break;
        }
        if (c == '/' && i + 1 < len && line[i + 1] == '*') {
            buf_puts(&li->clean, "  ");
            buf_puts(&li->tokens, "  ");
            st->block_comment = 1;
            i += 2;
            continue;
        }
        if (c == '"') {
            buf_putc(&li->clean, '"');
            buf_putc(&li->tokens, ' ');
            st->in_string = 1;
            i++;
            continue;
        }
        if (c == '\'') {
            buf_putc(&li->clean, '\'');
            buf_putc(&li->tokens, ' ');
            st->in_char = 1;
            i++;
            continue;
        }
        buf_putc(&li->clean, (char)c);
        buf_putc(&li->tokens, (char)c);
        i++;
    }

    /* A normal C string cannot cross a newline without a backslash.  Reset
       otherwise so a malformed string does not hide the rest of the file. */
    if (st->in_string && (len == 0 || line[len - 1] != '\\'))
        st->in_string = 0;
    if (st->in_char && (len == 0 || line[len - 1] != '\\'))
        st->in_char = 0;
    buf_putc(&li->literals, '\n');
}

/* ------------------------------------------------------------------ */

#endif /* WC3_TOOLS_SCAN_WC3DEBUG_UTIL_H */
