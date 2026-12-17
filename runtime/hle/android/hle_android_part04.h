static void cr_free(CPU *c) { hle_guest_free(arg32(c, 0)); c->eax = 0; }
static void cr_realloc(CPU *c)
{
    uint32_t old = arg32(c, 0), n = arg32(c, 1);
    if (!old) { c->eax = hle_guest_alloc(n ? n : 1); return; }
    if (!n) { hle_guest_free(old); c->eax = 0; return; }
    /* The heap header sits 8 bytes below the payload, so the old capacity is
     * readable - copying `n` bytes blind would walk off the block. */
    uint32_t oldsz = guest_ok(old - 8, 8) ? rd32g(old - 8) : 0;
    if (oldsz > HLE_HEAP_SIZE) oldsz = 0;
    uint32_t p = hle_guest_alloc(n);
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), (void *)(uintptr_t)guest_host_ptr(old),
                  oldsz < n ? oldsz : n);
    hle_guest_free(old);
    c->eax = p;
}
static void cr_strncpy(CPU *c)
{
    const uint32_t d = arg32(c, 0), s = arg32(c, 1), n = arg32(c, 2);
    uint32_t i = 0;
    while (i < n) {
        const uint32_t dat = d + i;
        const uint32_t sat = s + i;
        const uint32_t remaining = n - i;
        uint32_t chunk = remaining < 64u ? remaining : 64u;
        const uint32_t dchunk = guest_validate_window(dat, chunk);
        const uint32_t schunk = guest_validate_window(sat, chunk);
        if (dchunk < chunk) chunk = dchunk;
        if (schunk < chunk) chunk = schunk;
        if (guest_ok(dat, chunk) && guest_ok(sat, chunk)) {
            const volatile uint8_t *in =
                (const volatile uint8_t *)(uintptr_t)guest_host_ptr(sat);
            volatile uint8_t *out =
                (volatile uint8_t *)(uintptr_t)guest_host_ptr(dat);
            for (uint32_t j = 0; j < chunk; j++) {
                const uint8_t ch = in[j];
                out[j] = ch;
                if (!ch) { c->eax = d; return; }
            }
        } else {
            for (uint32_t j = 0; j < chunk; j++) {
                const uint32_t da = dat + j;
                const uint32_t sa = sat + j;
                if (!guest_ok(da, 1)) { c->eax = d; return; }
                const uint8_t ch = guest_ok(sa, 1) ? rd8g(sa) : 0;
                wr8g(da, ch);
                if (!ch) { c->eax = d; return; }
            }
        }
        i += chunk;
    }
    c->eax = d;
}
static void cr_calloc(CPU *c)
{
    uint32_t n = arg32(c, 0) * arg32(c, 1);
    c->eax = hle_alloc0(n ? n : 1);
}

/* strncmp/_strnicmp: a stub returns 0, i.e. "these strings are equal", which
 * is the worst possible default for a case-insensitive compare - 435 calls in
 * one run were silently reporting every pair of names as identical. */
static void cr_strnicmp(CPU *c)
{
    const char *a = gstr(arg32(c, 0)), *b = gstr(arg32(c, 1));
    int n = (int)arg32(c, 2), r = 0;
    while (n-- > 0) {
        int ca = toupper((unsigned char)*a++), cb = toupper((unsigned char)*b++);
        if (ca != cb) { r = ca - cb; break; }
        if (!ca) break;
    }
    c->eax = (uint32_t)r;
}
static void cr_strncmp(CPU *c)
{
    c->eax = (uint32_t)strncmp(gstr(arg32(c, 0)), gstr(arg32(c, 1)),
                               (size_t)arg32(c, 2));
}

/* _libm_sse2_sqrt_precise: double in xmm0, result in xmm0.  The x87 _CIsqrt
 * above is a different ABI (it pops the FPU stack) and cannot be reused. */
static void cr_sqrt_sse2(CPU *c)
{
    c->xmm[0].f64[0] = sqrt(c->xmm[0].f64[0]);
}

static void cr_tan_sse2(CPU *c)
{
    c->xmm[0].f64[0] = tan(c->xmm[0].f64[0]);
}

/* The rest of the SSE2 libm family.  Same ABI as _libm_sse2_sqrt_precise -
 * argument in xmm0 (xmm1 for the binary ones), result in xmm0 - and they were
 * registered as null stubs, which returns 0.0 where the guest expects a real
 * number.  game.dll asks for pow() while it builds a movie path; with 0.0 back
 * it passed Storm the bare format "%sMovies\%s.mpg" as a file name and then
 * died on the object it got. */
#define CR_SSE2_1(fn, expr)                                             \
    static void cr_##fn##_sse2(CPU *c)                                  \
    {                                                                   \
        double x = c->xmm[0].f64[0];                                    \
        c->xmm[0].f64[0] = (expr);                                      \
    }
#define CR_SSE2_2(fn, expr)                                             \
    static void cr_##fn##_sse2(CPU *c)                                  \
    {                                                                   \
        double x = c->xmm[0].f64[0], y = c->xmm[1].f64[0];              \
        c->xmm[0].f64[0] = (expr);                                      \
    }

CR_SSE2_1(log10, log10(x))
CR_SSE2_1(log,   log(x))
CR_SSE2_1(exp,   exp(x))
CR_SSE2_1(sin,   sin(x))
CR_SSE2_1(cos,   cos(x))
CR_SSE2_1(atan,  atan(x))
CR_SSE2_1(asin,  asin(x))
CR_SSE2_1(acos,  acos(x))
CR_SSE2_2(pow,   pow(x, y))
CR_SSE2_2(atan2, atan2(x, y))

/* vsprintf(dst, fmt, va) - cdecl and unbounded.  Same va_list-as-pointer
 * convention as _vsnprintf above; the old body copied the format string
 * verbatim, which is fine for a diagnostic but wrong for every caller that
 * formats a path. */
static void cr_vsprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0), fmt = arg32(c, 1), va = arg32(c, 2);
    const char *f = gstr(fmt);
    if (!dst || !f[0]) { c->eax = 0; return; }

    char out[8192];
    size_t n = guest_format(out, sizeof out, f, va);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

/* _snprintf(dst, cap, fmt, ...) and _snprintf_s(dst, cap, count, fmt, ...):
 * the same body with the varargs one word further along.  Storm and game.dll
 * both import them and neither was bound, so a call became a null stub that
 * returned 0 and left the destination holding whatever was there - the exact
 * shape of a "the name is a stale format string" failure. */
static void snprintf_common(CPU *c, unsigned argbase, uint32_t dst, uint32_t cap,
                            const char *f)
{
    if (!dst || !cap || !f[0]) { c->eax = 0; return; }
    char out[8192];
    size_t n = guest_format(out, sizeof out, f, c->esp + 4 + argbase * 4);
    uint32_t room = guest_clamp(dst, cap);
    if (room) {
        size_t w = (n < (size_t)room) ? n : (size_t)room - 1;
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, w);
        ((char *)(uintptr_t)guest_host_ptr(dst))[w] = 0;
    }
    c->eax = (uint32_t)n;
}

static void cr_snprintf(CPU *c)
{
    snprintf_common(c, 3, arg32(c, 0), arg32(c, 1), gstr(arg32(c, 2)));
}

static void cr_snprintf_s(CPU *c)
{
    snprintf_common(c, 4, arg32(c, 0), arg32(c, 1), gstr(arg32(c, 3)));
}

/* The CRT's logger.  stderr is `__iob_func() + 2 * sizeof(FILE)`, so a null
 * return makes every diagnostic - including _invalid_parameter's own report -
 * dereference 0 and fast-fail through __report_gsfailure.  Hand out a real
 * three-entry array of zeroed FILE structs (MSVCR80's FILE is 32 bytes);
 * vfprintf stays a stub, so nothing is written, but nothing dies either. */
static void cr_iob_func(CPU *c)
{
    static uint32_t iob;
    if (!iob) {
        iob = hle_alloc0(3 * 32);
        if (iob) {
            pthread_mutex_lock(&g_cr_file_lock);
            g_cr_file[0] = stdin;
            g_cr_file[1] = stdout;
            g_cr_file[2] = stderr;
            pthread_mutex_unlock(&g_cr_file_lock);
            for (uint32_t i = 0; i < 3; i++) {
                wr32g(iob + i * 32, CR_FILE_MAGIC);
                wr32g(iob + i * 32 + 4, i);
            }
        }
    }
    c->eax = iob;
}

static void cr_strerror(CPU *c)
{
    static uint32_t msg;
    if (!msg) {
        msg = hle_alloc0(32);
        if (msg) strcpy((char *)(uintptr_t)guest_host_ptr(msg), "error");
    }
    c->eax = msg;
}

/* The game is trying to *tell us* something when it calls this.  The varargs
 * cannot be formatted without the guest's va_list, but the literal text of the
 * format string is usually the whole message. */
static void cr_vfprintf(CPU *c)
{
    const char *fmt = gstr(arg32(c, 1));
#if WC3_DEBUG
    fprintf(stderr, "[crt] vfprintf: %s", fmt);
#endif
    c->eax = (uint32_t)strlen(fmt);
}

static void h_get_std_handle(CPU *c)
{
    c->eax = 0x00000010u + arg32(c, 0) * 4u;   /* pseudo-handles, nonzero */
}
static void h_get_file_type(CPU *c) { (void)c; c->eax = 1; }   /* FILE_TYPE_DISK */

/* The main window's procedure is what turns a queued WM_LBUTTONDOWN into a
 * menu selection.  The class registration carries it, so remember it here;
 * CreateWindowExA below remembers the handle the game will pass back to
 * GetMessage/PeekMessage/DispatchMessage. */
static uint32_t g_wndproc;
/* The Android input thread reads the target while the guest thread creates,
 * activates or destroys windows, so the handles it reads are volatile. */
static volatile uint32_t g_main_hwnd;
static uint32_t g_main_userdata;
/* The guest only has fake handles.  Track the ones it explicitly activates or
 * focuses so GetActiveWindow/GetFocus can answer with the same value instead
 * of a hard-coded handle that never matches g_main_hwnd. */
static volatile uint32_t g_active_hwnd, g_focus_hwnd;
/* Main-window handle that already received the activation/focus a real first
 * click implies.  Tracked per handle because a campaign mission creates a
 * replacement top-level window; the first native input posted to that window
 * must carry WM_ACTIVATEAPP/WM_ACTIVATE/WM_SETFOCUS ahead of the mouse
 * messages. */
static volatile uint32_t g_input_activated_hwnd;

/* Win32 dispatches a message to the procedure registered by the window's
 * class, not to one global procedure.  The engine registers "Warcraft III"
 * for the game window and "BlizPlay" for the campaign movie window; the movie
 * graph is created from BlizPlay's WM_CREATE and torn down from its
 * WM_DESTROY.  Keep the small class and window tables the guest actually
 * uses.  The main window stays on g_wndproc so the existing input path is
 * unchanged. */
#define HLE_CLASS_MAX  16
#define HLE_WINDOW_MAX 32

typedef struct {
    char name[64];
    uint32_t proc;
} HleClassEntry;

typedef struct {
    uint32_t hwnd;
    uint32_t proc;
    uint32_t userdata;
} HleWindowEntry;

static HleClassEntry g_classes[HLE_CLASS_MAX];
static int g_class_count;
static HleWindowEntry g_windows[HLE_WINDOW_MAX];
static int g_window_count;
/* Name of the game's top-level window class.  The engine destroys and
 * re-creates that window when a campaign mission starts, and the new window
 * must take over g_main_hwnd; otherwise GetForegroundWindow/GetActiveWindow
 * keep reporting the old handle and the rebuilt window procedure cannot find
 * its UI object through GWL_USERDATA. */
static char g_main_class[64];
/* Set once the first top-level window exists.  A later main-class window must
 * still receive WM_CREATE even when the old main was destroyed first; only the
 * very first window uses the legacy "no WM_CREATE" path. */
static int g_main_seen;
/* The Android input thread resolves its target through hle_window_proc()
 * while a guest thread binds or unbinds the movie window.  The critical
 * sections copy or scan a few words and never call into the guest. */
static pthread_mutex_t g_window_lock = PTHREAD_MUTEX_INITIALIZER;

static void hle_class_add(const char *name, uint32_t proc)
{
    if (!name || !name[0] || !proc) return;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_class_count; i++) {
        if (strcasecmp(g_classes[i].name, name) == 0) {
            g_classes[i].proc = proc;
            pthread_mutex_unlock(&g_window_lock);
            return;
        }
    }
    if (g_class_count < HLE_CLASS_MAX) {
        snprintf(g_classes[g_class_count].name,
                 sizeof g_classes[g_class_count].name, "%s", name);
        g_classes[g_class_count].proc = proc;
        g_class_count++;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static uint32_t hle_class_proc(const char *name)
{
    if (!name || !name[0]) return 0;
    uint32_t proc = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_class_count; i++) {
        if (strcasecmp(g_classes[i].name, name) == 0) {
            proc = g_classes[i].proc;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return proc;
}

static void hle_window_bind(uint32_t hwnd, uint32_t proc, uint32_t userdata)
{
    if (!hwnd || !proc) return;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            g_windows[i].proc = proc;
            g_windows[i].userdata = userdata;
            pthread_mutex_unlock(&g_window_lock);
            return;
        }
    }
    if (g_window_count < HLE_WINDOW_MAX) {
        g_windows[g_window_count].hwnd = hwnd;
        g_windows[g_window_count].proc = proc;
        g_windows[g_window_count].userdata = userdata;
        g_window_count++;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static uint32_t hle_window_proc(uint32_t hwnd)
{
    uint32_t proc = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            proc = g_windows[i].proc;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return proc;
}

/* GWL_USERDATA belongs to the window, not to the process.  The engine
 * re-creates its top-level window when a campaign mission starts and the new
 * window procedure stores a different UI object in that slot; a single global
 * slot leaves every message on the rebuilt window without its object. */
static int hle_window_userdata(uint32_t hwnd, uint32_t *value)
{
    int found = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            if (value) *value = g_windows[i].userdata;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return found;
}

static int hle_window_set_userdata(uint32_t hwnd, uint32_t value,
                                   uint32_t *old)
{
    int found = 0;
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd == hwnd) {
            if (old) *old = g_windows[i].userdata;
            g_windows[i].userdata = value;
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_window_lock);
    return found;
}

static void hle_window_unbind(uint32_t hwnd)
{
    pthread_mutex_lock(&g_window_lock);
    for (int i = 0; i < g_window_count; i++) {
        if (g_windows[i].hwnd != hwnd) continue;
        g_windows[i] = g_windows[--g_window_count];
        break;
    }
    pthread_mutex_unlock(&g_window_lock);
}

static void h_register_class_ex(CPU *c)
{
    uint32_t p = arg32(c, 0);
    if (p && guest_ok(p, 48)) {
        const char *name = gstr(rd32g(p + 40));
        g_wndproc = rd32g(p + 8);
        hle_class_add(name, g_wndproc);
#if WC3_DEBUG
        fprintf(stderr, "[ui] RegisterClassExA(\"%s\") wndproc=%08X\n",
                name, g_wndproc);
#endif
    } else {
        fprintf(stderr, "[ui] RegisterClassExA(%08X): bad pointer\n", p);
    }
    c->eax = 0x0000C001u;
}

/* _strdup: a stub returns 0, and the caller then walks a null string. */
static void cr_strdup(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    size_t n = strlen(s) + 1;
    uint32_t p = hle_guest_alloc((uint32_t)n);
    if (p) memcpy((void *)(uintptr_t)guest_host_ptr(p), s, n);
    c->eax = p;
}

/* Toolhelp process enumeration (L_6F01B5F0): the game walks the process list
 * looking for another instance of itself.  Returning INVALID_HANDLE_VALUE ends
 * the walk at once - but the *arg count* is what matters here.  An unknown
 * import is registered with argc 0, so hle_call pops 4 bytes instead of 12 and
 * esp drifts 8 bytes lower on every call; one run ended with esp=2FFFFFFC,
 * i.e. below the whole guest stack.  Bind the arity, not just the answer. */
static void h_toolhelp_snapshot(CPU *c) { (void)c; c->eax = 0xFFFFFFFFu; }
static void h_process32_next(CPU *c) { (void)c; c->eax = 0; }

/* GetWindowInfo(HWND, PWINDOWINFO): WINDOWINFO is 60 bytes and the game reads
 * it straight back, so leaving it untouched hands it stack garbage. */
static void h_get_window_info(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 60)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 60);
        wr32g(p + 0, 60);        /* cbSize */
        wr32g(p + 36, 0x04CF0000u); /* dwStyle: WS_OVERLAPPEDWINDOW-ish */
        wr32g(p + 40, 0x00000100u); /* dwExStyle: WS_EX_WINDOWEDGE */
    }
    c->eax = 1;
}

/* SHGetFolderPathA(hwnd, csidl, hToken, dwFlags, pszPath): five arguments, and
 * the arity is the point - see the toolhelp note above.  Failing cleanly lets
 * the game fall back to its own directory. */
static void h_sh_get_folder_path(CPU *c)
{
    uint32_t buf = arg32(c, 4);
    if (buf && guest_ok(buf, 260)) wr8g(buf, 0);
    c->eax = 0x80004005u;        /* E_FAIL */
}

/* strchr: a stub returns NULL, i.e. "this character is not in the string",
 * which silently changes the control flow of every parser that uses it. */
static void cr_strchr(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    const char *p = strchr(s, (int)(arg32(c, 1) & 0xFFu));
    c->eax = p ? guest_host_va(p) : 0;
}

/* sscanf.  The game parses config and data text with it, so "return 0 and write
 * nothing" is not survivable - and an unbound import is also a stack imbalance,
 * because argc comes from the decorated name and an undecorated one gets 0.
 * Handles the subset that appears in practice: %d %i %u %x %s %c %f %lf, with
 * field widths, the `h` modifier, and `*` suppression. */
static void cr_sscanf(CPU *c)
{
    const char *s = gstr(arg32(c, 0));
    const char *f = gstr(arg32(c, 1));
    unsigned ai = 2, got = 0;
    char *end;

    while (*f) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*s)) s++;
            f++;
            continue;
        }
        if (*f != '%') { if (*s != *f) break; s++; f++; continue; }
        f++;
        if (*f == '%') { if (*s != '%') break; s++; f++; continue; }
        int suppress = 0;
        if (*f == '*') { suppress = 1; f++; }
        unsigned width = 0;
        while (*f >= '0' && *f <= '9') width = width * 10u + (unsigned)(*f++ - '0');
        int lng = 0, shrt = 0;
        if (*f == 'l') { lng = 1; f++; }
        else if (*f == 'h') { shrt = 1; f++; }
        char conv = *f ? *f++ : 0;
        (void)lng;
        if (conv != 'c') while (isspace((unsigned char)*s)) s++;
        if (!*s) break;

        uint32_t p = suppress ? 0 : arg32(c, ai);
        if (conv == 's') {
            char tmp[256];
            unsigned n = 0;
            while (*s && !isspace((unsigned char)*s) && (!width || n < width)) {
                if (n + 1 < sizeof tmp) tmp[n] = *s;
                n++; s++;
            }
            unsigned k = n < sizeof tmp - 1 ? n : sizeof tmp - 1;
            tmp[k] = 0;
            if (!suppress && guest_ok(p, k + 1)) memcpy((void *)(uintptr_t)guest_host_ptr(p), tmp, k + 1);
        } else if (conv == 'c') {
            if (!suppress && guest_ok(p, 1)) wr8g(p, (uint8_t)*s);
            s++;
        } else if (conv == 'd' || conv == 'i' || conv == 'u' || conv == 'x' || conv == 'X') {
            long v = (conv == 'x' || conv == 'X') ? strtol(s, &end, 16)
                   : (conv == 'i') ? strtol(s, &end, 0)
                                   : strtol(s, &end, 10);
            if (end == s) break;
            s = end;
            if (!suppress) {
                if (shrt) { if (guest_ok(p, 2)) wr16g(p, (uint16_t)v); }
                else if (guest_ok(p, 4)) wr32g(p, (uint32_t)v);
            }
        } else if (conv == 'f' || conv == 'e' || conv == 'g') {
            double d = strtod(s, &end);
            if (end == s) break;
            s = end;
            if (!suppress) {
                if (lng) {
                    if (guest_ok(p, 8)) {
                        memcpy((void *)(uintptr_t)guest_host_ptr(p), &d, 8);
                    }
                } else {
                    float fv = (float)d;
                    if (guest_ok(p, 4)) memcpy((void *)(uintptr_t)guest_host_ptr(p), &fv, 4);
                }
            }
        } else {
            break;
        }
        if (!suppress) { ai++; got++; }
    }
    c->eax = got;
}

/* WS2_32 imports are ordinal-only, so they cannot be matched by name.  The one
 * that matters here is 115 = WSAStartup(0x0202, &WSADATA): the CRT calls it
 * from L_6F79F440 with a 0x190-byte stack buffer and checks the cookie at
 * [esp+0x190] on the way out.  A stub registered with argc == 0 leaves esp 8
 * bytes high, so the cookie read lands on the wrong slot and the epilogue
 * fast-fails through __report_gsfailure - which looks exactly like a stack
 * smash in the caller. */
/* The byte-order helpers are ordinary functions, not socket calls, so they can
 * be answered exactly.  9 = htons is reached from L_6F0A2590 in game.dll,
 * which fills a sockaddr_in: it writes 2 (AF_INET) to +0, calls htons(port) and
 * stores the 16-bit result at +2.  With argc 0 the four bytes of argument stay
 * on the guest stack and the epilogue returns into garbage. */
static void h_htons(CPU *c) { uint32_t v = arg32(c, 0) & 0xFFFFu;
                              c->eax = ((v & 0xFFu) << 8) | ((v >> 8) & 0xFFu); }
static void h_ntohs(CPU *c) { h_htons(c); }
static void h_htonl(CPU *c) { uint32_t v = arg32(c, 0);
                              c->eax = (v << 24) | ((v & 0xFF00u) << 8) |
                                       ((v >> 8) & 0xFF00u) | (v >> 24); }
static void h_ntohl(CPU *c) { h_htonl(c); }

static void h_wsa_startup(CPU *c)
{
    uint32_t p = arg32(c, 1);
    if (p && guest_ok(p, 0x190)) {
        memset((void *)(uintptr_t)guest_host_ptr(p), 0, 0x190);
        wr16g(p + 0, 0x0202);      /* wVersion     */
        wr16g(p + 2, 0x0202);      /* wHighVersion */
    }
    c->eax = 0;
}

/* ------------------------------------------------------------------ */
/* USER32 / GDI32 / ADVAPI32 / SHELL32 / others                        */
/* ------------------------------------------------------------------ */

static void u_message_box(CPU *c)
{
    const uint32_t text_ptr = arg32(c, 1);
    const uint32_t caption_ptr = arg32(c, 2);
    const uint32_t type = arg32(c, 3);
    char message[1024];
    char caption[256];

    copy_guest_text(text_ptr, message, sizeof message);
    copy_guest_text(caption_ptr, caption, sizeof caption);
    wc3_crash_note_message_box(message, caption, type,
                               guest_ok(c->esp, 4) ? rd32g(c->esp) : 0);
#if WC3_DEBUG
    fprintf(stderr, "[ui] MessageBoxA(hwnd=%08X, text=%08X \"%s\", caption=%08X \"%s\", type=%u) ra=%08X\n",
            arg32(c, 0), text_ptr, gstr(text_ptr), caption_ptr, gstr(caption_ptr),
            type, rd32g(c->esp));
    /* A pointer that is valid but whose first byte is 0 usually means the
     * producer wrote nothing; dump the head so an empty message can be told
     * apart from a message built somewhere else. */
    if (text_ptr && guest_ok(text_ptr, 32)) {
        fprintf(stderr, "[ui]   text bytes:");
        for (int i = 0; i < 32; i++)
            fprintf(stderr, " %02X", rd8g(text_ptr + (uint32_t)i));
        fprintf(stderr, "\n");
    }
    /* The caller chain is the only way to tell which check failed: the text
     * buffer is empty, so the message itself names nothing. */
    {
        uint32_t ebp = c->ebp;
        fprintf(stderr, "[ui]   callers:");
        for (int i = 0; i < 12 && ebp && guest_ok(ebp, 8); i++) {
            uint32_t ret = rd32g(ebp + 4), next = rd32g(ebp);
            if (!ret || ret < 0x00400000u) break;
            fprintf(stderr, " %08X", ret);
            if (next <= ebp) break;
            ebp = next;
        }
        fprintf(stderr, "\n");
    }
    uint32_t sp = c->esp + 4;
    /* The two globals the fatal path decides on: 0x6FCD52F4 caches "which
     * archive index is usable" (-1 = none) and 0x6FD3C650 is the per-archive
     * flag array it is derived from. */
    fprintf(stderr, "[ui]   archive-pick: cache=%08X flags=%08X %08X\n",
            rd32g(0x6FCD52F4u), rd32g(0x6FD3C650u), rd32g(0x6FD3C654u));
    /* The body of the message is a global, not the caller's buffer: 6F08B3B0
     * copies [0x6FD3D3E0] into the caption slot, so an empty `text` above only
     * means the caller passed nothing.  Read the global too before concluding
     * the message is lost. */
    fprintf(stderr, "[ui]   text global [6FD3D3E0]=%08X \"%s\"\n",
            rd32g(0x6FD3D3E0u), gstr(rd32g(0x6FD3D3E0u)));
    /* The last 48 dispatches are the only record of *how* the check failed. */
    fprintf(stderr, "[ui]   last dispatches:");
    for (unsigned i = 0; i < 48 && i < g_disp_len; i++) {
        unsigned p = (g_disp_pos + 64 - g_disp_len + i) % 64;
        fprintf(stderr, " %08X", g_disp_ring[p]);
    }
    fprintf(stderr, "\n");
    if (guest_ok(sp, 4 * 24)) {
        fprintf(stderr, "[ui]   stack:");
        for (int i = 0; i < 24; i++) {
            uint32_t v = rd32g(sp + (uint32_t)i * 4);
            fprintf(stderr, " %08X", v);
        }
        fprintf(stderr, "\n");
    }
#endif
    c->eax = 1;   /* IDOK */
}

/* The launcher's error text is a STRINGTABLE entry, so without this every
 * failure reads as MessageBoxA("") and the actual complaint is invisible. */
static void u_load_string(CPU *c)
{
    uint32_t hmod = arg32(c, 0), id = arg32(c, 1);
    uint32_t buf = arg32(c, 2), n = arg32(c, 3);
    char tmp[1024];
    int len = 0;
    HleMod *m = mod_by_base(hmod);
    if (m && m->img) len = pe_string_resource((const pe_image *)m->img, id, tmp, sizeof tmp);

    if (buf && n > 0 && guest_ok(buf, n)) {
        size_t k = (size_t)len < (size_t)n - 1 ? (size_t)len : (size_t)n - 1;
        if (k) memcpy((void *)(uintptr_t)guest_host_ptr(buf), tmp, k);
        ((char *)(uintptr_t)guest_host_ptr(buf))[k] = 0;
    }
#if WC3_DEBUG
    fprintf(stderr, "[ui] LoadStringA(%08X, %u) -> %d \"%s\"\n",
            hmod, id, len, len ? tmp : "");
#endif
    c->eax = len;
}

/* wsprintfA is USER32's variadic sprintf: cdecl, no destination size, and the
 * same format language as the CRT for every conversion the game uses.  It
 * shares guest_format() so a width or zero-pad specifier is honoured - the old
 * body stripped "-+ #0" and reformatted with a bare "%d", which turned
 * "TeamColor%02u" into "TeamColor7" and made every generated resource name
 * miss its lookup. */
static void u_wsprintf(CPU *c)
{
    uint32_t dst = arg32(c, 0);
    const char *f = gstr(arg32(c, 1));
    if (!dst || !guest_ok(dst, 1) || !f[0]) { c->eax = 0; return; }

    char out[2048];
    size_t n = guest_format(out, sizeof out, f, c->esp + 12);
    uint32_t room = guest_clamp(dst, (uint32_t)n + 1);
    if (room) {
        memcpy((void *)(uintptr_t)guest_host_ptr(dst), out, room - 1);
        ((char *)(uintptr_t)guest_host_ptr(dst))[room - 1] = 0;
    }
    c->eax = (uint32_t)n;
}

static void u_register_class(CPU *c)
{
    uint32_t p = arg32(c, 0);
    uint32_t proc = (p && guest_ok(p, 40)) ? rd32g(p + 4) : 0;
    const char *name = (p && guest_ok(p, 40)) ? gstr(rd32g(p + 36)) : "";
#if WC3_DEBUG
    fprintf(stderr, "[ui] RegisterClassA(\"%s\") wndproc=%08X\n", name, proc);
#endif
    hle_class_add(name, proc);
    if (proc && (!g_wndproc || strstr(name, "Warcraft")))
        g_wndproc = proc;
    c->eax = 1;
}

/* ---- window messages ----------------------------------------------------
 * The engine takes clicks from its window procedure, not from polling
 * GetKeyState: a run with touch input shows GetCursorPos() being polled but
 * no GetKeyState() calls at all.  Touch therefore has to become real
 * WM_LBUTTONDOWN/WM_LBUTTONUP messages.  The queue is small and shared with
 * the input thread, so every operation takes g_uq_lock. */
#define UMSG_MAX 64
#define WM_ACTIVATE    0x0006u
#define WM_SETFOCUS    0x0007u
#define WM_ACTIVATEAPP 0x001Cu
#define WM_KEYDOWN     0x0100u
#define WM_KEYUP       0x0101u
#define WM_CHAR        0x0102u
#define WM_SYSKEYDOWN  0x0104u
#define WM_SYSKEYUP    0x0105u
#define WM_MOUSEMOVE   0x0200u
#define WM_LBUTTONDOWN 0x0201u
#define WM_LBUTTONUP   0x0202u
#define WM_RBUTTONDOWN 0x0204u
#define WM_RBUTTONUP   0x0205u
#define WM_MBUTTONDOWN 0x0207u
#define WM_MBUTTONUP   0x0208u
#define WM_MOUSEWHEEL  0x020Au

/* The game calls ImmGetContext() from inside the window procedure when a
 * click focuses one of its edit fields.  Arm this for the duration of a left
 * button press: if ImmGetContext arrives, the click was a text field and the
 * soft keyboard stays up; otherwise the click was a button and it hides. */
static volatile int g_ime_click_pending;
/* Host-side session bit: set when we request a show, cleared when we request
 * a hide.  Platform visible=false must not clear it: the callback can be
 * missed after a Back dismissal, and a delayed false can arrive while the IME
 * is still usable.  Leaving it set at worst causes one redundant hide on the
 * next non-text click; clearing it early can leave the IME on screen after a
 * button click. */
static volatile int g_ime_shown;
/* The window rect the renderer asked for.  SetWindowPos is the call that sets
 * it, and GetClientRect/GetWindowRect must agree with it or the game sizes its
 * back buffer from a rectangle it did not choose.  The message dispatcher also
 * needs the client size to hit-test the active edit field. */
static int32_t  g_win_x, g_win_y;
static uint32_t g_win_w = 800, g_win_h = 600;

/* Defined next to the virtual mouse below; the dispatcher needs them earlier. */
static volatile int32_t g_mouse_x = 400, g_mouse_y = 300;
/* g_mouse_down is the logical left-button alias of g_mouse_buttons bit 0;
 * g_mouse_dispatched_down is set only while the guest handles a real
 * WM_LBUTTONDOWN.  Single definitions: the dispatcher below needs them
 * declared here, the virtual-mouse helpers are further down. */
static volatile int g_mouse_down, g_mouse_dispatched_down;
/* bit 0=left, bit 1=middle, bit 2=right.  g_mouse_down stays the left-button
 * alias used by the one-finger path and the wait hook. */
static volatile int g_mouse_buttons;
/* Updated only when WM_KEYDOWN/WM_KEYUP is dispatched, never at enqueue. */
static HleKeyState g_key_state;
/* The game can ask for the IME context just after DispatchMessage returns,
 * not inside the window procedure.  Remember when the last click happened so
 * ImmGetContext can still recognise it as a text-field focus. */
static volatile uint32_t g_ime_click_ms;
/* One show request per new left click.  A click number is enough here: the
 * visibility hint can lie, but the click stream cannot. */
static volatile uint32_t g_ime_click_seq;
static volatile uint32_t g_ime_focus_seq;
static volatile int g_ime_hide_pending;
/* Last CEditBox that asked for the IME.  The guest calls ImmGetContext when a
 * field gains focus, not when an already-focused field is tapped again, so the
 * dispatcher keeps this pointer to recognise a repeat tap against the field's
 * current CLayoutFrame.  The pointer survives a keyboard hide because hiding
 * does not blur the guest control; every use validates the exact CEditBox
 * vtable, the click-path style bit and the current rectangle first. */
static volatile uint32_t g_ime_field;
/* ImmAssociateContext(hwnd, NULL) is the guest's own "this window has no IME
 * context" signal.  CEditBox::OnKillFocus (0x6F103900) sends it before
 * CControl::SetFocus installs the next control, and CEditBox's destructor
 * sends it when the field goes away.  It is the exact opposite of the focus
 * acquisition reported through ImmGetContext, so a later acquisition must
 * open the keyboard even when it happens to repeat the same field and the
 * same last click (the Enter-opened in-game chat does exactly that).  The
 * marker survives until a field is actually shown. */
static volatile int g_ime_blurred;
/* Field whose OnSetFocus just associated an IME context through
 * ImmAssociateContext(hwnd, himc != 0).  The guest always follows that call
 * with the OnClick ImmGetContext, but the click that first opened the field
 * may be long gone; this marker proves the acquisition is new and must win
 * over the duplicate-click suppression.  A new button press, a blur, or a
 * completed show clears it. */
static volatile uint32_t g_ime_associate_field;
/* Deferred fallback for a tap inside g_ime_field when ImmGetContext does not
 * arrive for that click sequence. */
static volatile int g_ime_reopen_pending;
static volatile uint32_t g_ime_reopen_seq;
static volatile uint32_t g_ime_reopen_field;

typedef struct {
    uint32_t hwnd, msg, wp, lp, time;
    int32_t x, y;
} UMsg;

static UMsg g_uq[UMSG_MAX];
static int g_uq_head, g_uq_count;
/* Number of queued button messages, maintained under g_uq_lock and read
 * lock-free by the applied-input barrier.  Every mutation goes through
 * u_msg_remove_locked()/u_msg_push_locked(), so the count stays exact. */
static uint32_t g_uq_button_count;
/* Number of u_get_message() iterations registered as potential cond waiters.
 * It is incremented/decremented under g_uq_lock; the lock-free wake request
 * loads it after a SEQ_CST fence and only pays for the mutex + broadcast when
 * a waiter can actually be asleep. */
static uint32_t g_uq_waiters;
static pthread_mutex_t g_uq_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_uq_cond = PTHREAD_COND_INITIALIZER;
/* The pump waits on CLOCK_MONOTONIC: a wall-clock step must not turn the
 * idle wait into a spin (step back) or into a long sleep (step forward).
 * pthread_condattr_setclock is not available on every host, so a failed call
 * keeps the default clock and the wait falls back to CLOCK_REALTIME. */
static pthread_once_t g_uq_once = PTHREAD_ONCE_INIT;
static int g_uq_monotonic;

static void uq_init_cond(void)
{
    pthread_condattr_t attr;

    if (pthread_condattr_init(&attr) != 0) return;
    g_uq_monotonic = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC) == 0;
    pthread_cond_init(&g_uq_cond, &attr);
    pthread_condattr_destroy(&attr);
}

static void uq_cond_ready(void)
{
    pthread_once(&g_uq_once, uq_init_cond);
}
/* Monotonic user-input epoch.  Win32 inputs advance it in the same
 * g_uq_lock critical section that queues the message, so a deferred click
 * checking under that lock has a strict order against them.  Direct-touch
 * inputs bump it atomically before publishing their SPSC event and rely on
 * the service barrier for the same order.  Unsigned wrap is harmless:
 * consumers only compare for inequality. */
static uint32_t g_input_epoch;
/* 256-bit set of keys whose down transition was already reported.  A held
 * key that auto-repeats must not keep cancelling a deferred click; the bit is
 * cleared on key-up and by hle_android_release_all(). */
static uint32_t g_key_down_bits[8];
/* GetMessageA blocks, as it does on Windows.  The Mss32 mixer timer is pumped
 * from the same guest thread, so the wait loop calls this hook between slices;
 * the winmm module installs it. */
static void (*g_msg_wait_tick)(CPU *c);
/* Milliseconds until the next timer this thread owns is due (0 = due now,
 * UINT32_MAX = none).  Mss32 installs it so the pump sleeps until the 50 ms
 * mixer tick instead of re-checking every 10 ms. */
static uint32_t (*g_msg_wait_slice)(CPU *c);

void hle_android_set_message_wait_tick(void (*fn)(CPU *c))
{
    g_msg_wait_tick = fn;
}

void hle_android_set_message_wait_slice(uint32_t (*fn)(CPU *c))
{
    g_msg_wait_slice = fn;
}

static int u_msg_is_button(uint32_t msg)
{
    return msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
           msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
           msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP;
}

/* Remove one queued message by ring index.  The caller holds g_uq_lock. */
static void u_msg_remove_locked(int index)
{
    if (index < 0 || index >= g_uq_count) return;
    const uint32_t removed =
        g_uq[(g_uq_head + index) % UMSG_MAX].msg;
    if (u_msg_is_button(removed))
        __atomic_sub_fetch(&g_uq_button_count, 1u, __ATOMIC_RELEASE);
    for (int i = index; i < g_uq_count - 1; i++) {
        g_uq[(g_uq_head + i) % UMSG_MAX] =
            g_uq[(g_uq_head + i + 1) % UMSG_MAX];
    }
    g_uq_count--;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Debug probe: publish the HLE's own message ring next to the guest ring.
 * Never called with g_uq_lock held. */
static void u_probe_queue(const char *why)
{
    if (!wc3_hle_direct_touch_probe_active())
        return;

    UMsg copy[8];
    int head;
    int count;
    int n;

    pthread_mutex_lock(&g_uq_lock);
    head = g_uq_head;
    count = g_uq_count;
    n = count > (int)(sizeof copy / sizeof copy[0])
            ? (int)(sizeof copy / sizeof copy[0]) : count;
    for (int i = 0; i < n; i++)
        copy[i] = g_uq[(head + i) % UMSG_MAX];
    pthread_mutex_unlock(&g_uq_lock);

    wc3_hle_direct_touch_tracef("probe native-q %s head=%d count=%d",
                                why, head, count);
    for (int i = 0; i < n; i++)
        wc3_hle_direct_touch_tracef(
            "probe native-q[%d] msg=%04X hwnd=%08X wp=%08X lp=%08X",
            i, copy[i].msg, copy[i].hwnd, copy[i].wp, copy[i].lp);
}
#define U_PROBE_QUEUE(why) u_probe_queue(why)
#endif

/* Result of one queue push.  Only the debug probe distinguishes the cases;
 * callers that post a pair of messages ignore the result. */
enum {
    U_MSG_PUSHED = 0,
    U_MSG_COALESCED = 1,
    U_MSG_DROPPED = 2
};

/* Queue body.  The caller holds g_uq_lock.  Coalescing and eviction belong to
 * the queue itself so the epoch-checked click post below reuses exactly the
 * same ordering as an ordinary post. */
static int u_msg_push_locked(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp)
{
    int32_t x = (int16_t)(lp & 0xFFFF);
    int32_t y = (int16_t)((lp >> 16) & 0xFFFF);
    int dropped = 0;
    /* Coalesce only a move that is still at the tail.  Replacing an earlier
     * move could jump it over a click and make the wndproc see the button
     * press at the wrong position. */
    if (msg == WM_MOUSEMOVE && g_uq_count > 0) {
        UMsg *tail = &g_uq[(g_uq_head + g_uq_count - 1) % UMSG_MAX];
        if (tail->msg == WM_MOUSEMOVE && tail->hwnd == hwnd) {
            tail->wp = wp;
            tail->lp = lp;
            tail->x = x;
            tail->y = y;
            tail->time = hle_now_ms();
            return U_MSG_COALESCED;
        }
    }
    if (g_uq_count == UMSG_MAX) {
        /* A move burst must not evict a button transition.  Losing a move is
         * harmless because the next move or the button message carries the
         * position; losing WM_LBUTTONUP leaves the native minimap/camera drag
         * latched.  Drop the oldest move, and only fall back to the oldest
         * message when the queue holds no move at all. */
        int victim = -1;
        for (int i = 0; i < g_uq_count; i++) {
            if (g_uq[(g_uq_head + i) % UMSG_MAX].msg == WM_MOUSEMOVE) {
                victim = i;
                break;
            }
        }
        dropped = 1;
        u_msg_remove_locked(victim >= 0 ? victim : 0);
    }
    UMsg *m = &g_uq[(g_uq_head + g_uq_count) % UMSG_MAX];
    m->hwnd = hwnd;
    m->msg = msg;
    m->wp = wp;
    m->lp = lp;
    m->time = hle_now_ms();
    m->x = x;
    m->y = y;
    g_uq_count++;
    if (u_msg_is_button(msg))
        __atomic_add_fetch(&g_uq_button_count, 1u, __ATOMIC_RELEASE);
    /* The queue lock is held, so a waiter that incremented g_uq_waiters
     * cannot be between its pending recheck and pthread_cond_timedwait():
     * it either already released the lock inside the wait, or has not
     * acquired it yet.  No waiter means no broadcast syscall is needed. */
    if (__atomic_load_n(&g_uq_waiters, __ATOMIC_RELAXED) != 0u) {
        uq_cond_ready();
        pthread_cond_broadcast(&g_uq_cond);
    }
    return dropped ? U_MSG_DROPPED : U_MSG_PUSHED;
}

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* Never called with g_uq_lock held. */
static void u_msg_probe_post(int status, uint32_t msg, uint32_t lp)
{
    switch (status) {
    case U_MSG_COALESCED:
        U_PROBE_QUEUE("post-move-coalesced");
        wc3_hle_direct_touch_probe_mark("uq-post-move-coalesced", msg, lp);
        break;
    case U_MSG_DROPPED:
        U_PROBE_QUEUE("post-dropped");
        wc3_hle_direct_touch_probe_mark("uq-post-dropped", msg, lp);
        break;
    default:
        U_PROBE_QUEUE("post");
        wc3_hle_direct_touch_probe_mark("uq-post", msg, lp);
        break;
    }
}
#define U_MSG_PROBE_POST(status, msg, lp) u_msg_probe_post(status, msg, lp)
#else
#define U_MSG_PROBE_POST(status, msg, lp) ((void)0)
#endif

static void u_msg_post(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp)
{
    pthread_mutex_lock(&g_uq_lock);
    const int status = u_msg_push_locked(hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(status, msg, lp);
}

/* User input post.  When new_input is set, the input epoch advances in the
 * same critical section as the queue push.  A deferred click that checks the
 * epoch under this lock therefore either wins before the input or loses after
 * it; there is no gap between "epoch changed" and "message queued". */
static void u_msg_post_input(uint32_t hwnd, uint32_t msg, uint32_t wp,
                             uint32_t lp, int new_input)
{
    pthread_mutex_lock(&g_uq_lock);
    if (new_input)
        __atomic_add_fetch(&g_input_epoch, 1u, __ATOMIC_RELEASE);
    const int status = u_msg_push_locked(hwnd, msg, wp, lp);
    pthread_mutex_unlock(&g_uq_lock);
    U_MSG_PROBE_POST(status, msg, lp);
}

uint32_t hle_android_input_epoch(void)
{
    return __atomic_load_n(&g_input_epoch, __ATOMIC_ACQUIRE);
}

void hle_android_input_epoch_bump(void)
{
    /* Direct-touch enqueue advances the epoch before publishing its semantic
     * event into the lock-free SPSC queue.  No Win32 message enters g_uq
     * here, so the queue lock is not needed to order it against a deferred
     * click: hle_android_mouse_click_if_epoch() still checks the epoch and
     * posts the click under g_uq_lock, while the service loop's applied-input
     * barrier stops any newly queued direct event from resolving before that
     * posted click has been applied.  Keeping this lock-free also lets the
     * input thread publish a touch without ever blocking behind the guest. */
    __atomic_add_fetch(&g_input_epoch, 1u, __ATOMIC_RELEASE);
}

/* PUBLIC: post a Win32 message into the guest queue.  The DirectShow movie
 * bridge runs its completion callback on the Java UI thread and uses this
 * entry point; u_msg_post already owns the queue lock and is safe there. */
void hle_android_post_message(uint32_t hwnd, uint32_t msg, uint32_t wp,
                              uint32_t lp)
{
    u_msg_post(hwnd, msg, wp, lp);
}

/* Native Input Gateway state.  The guest refreshes its hot control only in
 * the idle GetCursorPos pass, so every native press is armed here and
 * published from that pass after its move was dispatched.  One action shape
 * serves the camera triplet and the universal press; mutual exclusion is
 * enforced when arming, so a single slot is enough. */
typedef enum {
    WC3_PENDING_NONE = 0,
    WC3_PENDING_CAMERA,
    WC3_PENDING_PRESS
} Wc3PendingKind;

/* Maximum sequence: DOWN + UP, or the camera triplet with its LEFT UP cleanup. */
#define WC3_PENDING_MSG_MAX 4

typedef struct {
    Wc3PendingKind kind;
    int button;             /* -1 for the camera triplet */
    uint32_t hwnd;
    uint32_t lp;
    uint32_t msg[WC3_PENDING_MSG_MAX];
    uint32_t wp[WC3_PENDING_MSG_MAX];
    uint32_t raise_mask;    /* logical button bits raised at flush time */
    int count;
    int raise_index;        /* raise_mask is set before posting msg[raise_index] */
    int move_dispatched;    /* WM_MOUSEMOVE ran through the guest wndproc */
    int move_ready;         /* guest had an idle GetCursorPos pass after it */
    pthread_t thread;
    int thread_valid;
} Wc3PendingAction;

static pthread_mutex_t g_pending_lock = PTHREAD_MUTEX_INITIALIZER;
/* Native Input Gateway.  There is no synchronous press path: every press is
 * published from the guest's idle GetCursorPos pass, after the move has been
 * dispatched.  This is the architectural reason a stale hot control or a
 * live CDragScrollManager+0xA0 can never swallow the first press of a gesture.
 * No flag, no caller decision, no exceptional path. */
static Wc3PendingAction g_pending_action;
/* Lock-free snapshot of the read-only gateway predicates.  It is published
 * under g_pending_lock exactly once after each state transition, so a direct
 * touch event boundary can test readiness/active/press without taking the
 * gateway mutex.  The bits are updated atomically as one word; readers never
 * observe an intermediate clear+arm state. */
enum {
    PENDING_FLAG_ACTIVE = 1u,
    PENDING_FLAG_READY  = 2u,
    PENDING_FLAG_PRESS  = 4u
};
static uint32_t g_pending_flags;

static void pending_publish_flags_locked(const Wc3PendingAction *a)
{
    uint32_t flags = 0;
    if (a->kind != WC3_PENDING_NONE) {
        flags |= PENDING_FLAG_ACTIVE;
        if (a->move_ready) flags |= PENDING_FLAG_READY;
        if (a->kind == WC3_PENDING_PRESS) flags |= PENDING_FLAG_PRESS;
    }
    __atomic_store_n(&g_pending_flags, flags, __ATOMIC_RELEASE);
}

static void pending_clear_locked(Wc3PendingAction *a)
{
    memset(a, 0, sizeof *a);
    a->kind = WC3_PENDING_NONE;
    a->button = -1;
}

static int pending_cancel_locked(Wc3PendingAction *a)
{
    const int was = a->kind != WC3_PENDING_NONE;
    if (was) {
        pending_clear_locked(a);
        pending_publish_flags_locked(a);
    }
    return was;
}

/* The gateway owns exactly one pending sequence.  Arming a new one replaces
 * the old (a new gesture supersedes the previous), and cancelling is atomic. */
static int pending_cancel_active(void)
{
    int was;
    pthread_mutex_lock(&g_pending_lock);
    was = pending_cancel_locked(&g_pending_action);
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (was)
        wc3_hle_direct_touch_tracef("probe native-down-cancel");
#endif
    return was;
}

static int pending_active(void)
{
    return (__atomic_load_n(&g_pending_flags, __ATOMIC_ACQUIRE) &
            PENDING_FLAG_ACTIVE) != 0u;
}

/* An armed press that is still waiting for its hover pass is not in the
 * queue yet.  It must not close the applied-input barrier, or a modal loop
 * without GetCursorPos would never read the matching pointer release and
 * could never publish the press. */
static int pending_ready(void)
{
    return (__atomic_load_n(&g_pending_flags, __ATOMIC_ACQUIRE) &
            PENDING_FLAG_READY) != 0u;
}

/* A release that resolved to a native UI click arms its DOWN at release
 * time.  The direct-touch pump uses this query to know whether that DOWN is
 * still waiting for the idle hover pass or has already been published; a
 * camera triplet is a different owner and is not a press. */
int hle_android_mouse_press_pending(void)
{
    return (__atomic_load_n(&g_pending_flags, __ATOMIC_ACQUIRE) &
            PENDING_FLAG_PRESS) != 0u;
}

/* A move posted by this thread replaces the pending sequence position.  A move
 * from another input path (the legacy overlay) must not drag it away from the
 * direct-touch point. */
static void pending_note_move_post(uint32_t lp)
{
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        g_pending_action.thread_valid &&
        pthread_equal(pthread_self(), g_pending_action.thread)) {
        g_pending_action.lp = lp;
        g_pending_action.move_dispatched = 0;
        g_pending_action.move_ready = 0;
        pending_publish_flags_locked(&g_pending_action);
    }
    pthread_mutex_unlock(&g_pending_lock);
}

/* Called after the guest window procedure returns from WM_MOUSEMOVE.  This
 * only records that the move ran: readiness belongs to the following idle
 * GetCursorPos pass, where the guest has actually refreshed its hot control.
 * A message-pump fallback must not publish the press before that pass. */
static void pending_note_move_dispatched(uint32_t lp)
{
    int dispatched = 0;
    pthread_mutex_lock(&g_pending_lock);
    if (g_pending_action.kind != WC3_PENDING_NONE &&
        lp == g_pending_action.lp) {
        g_pending_action.move_dispatched = 1;
        dispatched = 1;
    }
    pthread_mutex_unlock(&g_pending_lock);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (dispatched)
        wc3_hle_direct_touch_tracef("probe native-down-move lp=%08X", lp);
#else
    (void)dispatched;
#endif
}

static void pending_arm_locked(Wc3PendingAction *a, Wc3PendingKind kind,
                               int button, uint32_t hwnd, uint32_t lp,
                               const uint32_t *msgs, const uint32_t *wps,
                               int count, uint32_t raise_mask, int raise_index)
{
    pending_clear_locked(a);
    a->kind = kind;
    a->button = button;
    a->hwnd = hwnd;
    a->lp = lp;
    a->count = count;
    a->raise_mask = raise_mask;
    a->raise_index = raise_index;
    for (int i = 0; i < count; i++) {
        a->msg[i] = msgs[i];
        a->wp[i] = wps[i];
    }
    a->thread = pthread_self();
    a->thread_valid = 1;
    pending_publish_flags_locked(a);
}

/* Take and clear the armed sequence.  require_ready gates the idle pass;
 * require_thread keeps a GetCursorPos on another guest thread from posting a
 * press before the owning thread refreshed its hover. */
static int pending_take_locked(Wc3PendingAction *a, int button,
                               int require_ready, int require_thread,
                               Wc3PendingAction *out)
{
    if (a->kind == WC3_PENDING_NONE) return 0;
    if (button >= 0 && button != a->button) return 0;
    if (require_ready && !a->move_ready) return 0;
    if (require_thread &&
        !(a->thread_valid && pthread_equal(pthread_self(), a->thread)))
        return 0;
    *out = *a;
    pending_clear_locked(a);
    pending_publish_flags_locked(a);
    return 1;
}

static void pending_post(const Wc3PendingAction *a)
{
    for (int i = 0; i < a->count; i++) {
        /* Raise the logical button at post time, exactly like mouse_button_ex:
         * a poll between this post and the guest's dispatch of the DOWN must
         * observe a held button. */
        if (i == a->raise_index) g_mouse_buttons |= a->raise_mask;
        if (a->msg[i] == WM_LBUTTONDOWN) g_mouse_down = 1;
        u_msg_post(a->hwnd, a->msg[i], a->wp[i], a->lp);
    }
}

/* The guest polls the cursor in its idle pass before refreshing its hot
 * control.  Publishing the sequence here puts every button message behind
 * that refresh, so the first press of a gesture is never hit-tested against a
 * control from the previous contact.  GetCursorPos is the normal call site;
 * the direct-touch pump also calls this as a fallback because modal loops
 * (building placement) can stop polling the cursor entirely.  Without the
 * fallback an armed press would block the service forever. */
int hle_android_mouse_flush_pending_ready(void)
{
    Wc3PendingAction taken;
    memset(&taken, 0, sizeof taken);
    pthread_mutex_lock(&g_pending_lock);
    const int have = pending_take_locked(&g_pending_action, -1, 1, 1, &taken);
    pthread_mutex_unlock(&g_pending_lock);
    if (!have) return 0;

    pending_post(&taken);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (taken.kind == WC3_PENDING_CAMERA) {
        wc3_hle_direct_touch_tracef(
            "probe camera-start-flush at=%d,%d lp=%08X",
            (int)(int16_t)(taken.lp & 0xFFFF),
            (int)(int16_t)((taken.lp >> 16) & 0xFFFF), taken.lp);
    } else {
        wc3_hle_direct_touch_tracef(
            "probe barrier-flush msg=%04X at=%d,%d lp=%08X",
            taken.msg[0], (int)(int16_t)(taken.lp & 0xFFFF),
            (int)(int16_t)((taken.lp >> 16) & 0xFFFF), taken.lp);
    }
#endif
    return 1;
}

/* Queue lookup with g_uq_lock already held.  GetMessageA needs the atomic
 * "try then wait" pair, so the lock stays in the caller. */
static int u_msg_take_locked(uint32_t out, uint32_t hwnd_filter, uint32_t lo,
                             uint32_t hi, int remove)
{
    if (!out) return 0;
    int found = -1;
    for (int i = 0; i < g_uq_count; i++) {
        UMsg *m = &g_uq[(g_uq_head + i) % UMSG_MAX];
        if (hwnd_filter && m->hwnd != hwnd_filter) continue;
        if ((lo || hi) && (m->msg < lo || m->msg > hi)) continue;
        found = i;
        break;
    }
    if (found < 0) return 0;

    UMsg m = g_uq[(g_uq_head + found) % UMSG_MAX];
    if (remove) u_msg_remove_locked(found);

    wr32g(out + 0, m.hwnd);
    wr32g(out + 4, m.msg);
    wr32g(out + 8, m.wp);
    wr32g(out + 12, m.lp);
    wr32g(out + 16, m.time);
    wr32g(out + 20, (uint32_t)m.x);
    wr32g(out + 24, (uint32_t)m.y);
    return 1;
}

static int u_msg_take(uint32_t out, uint32_t hwnd_filter, uint32_t lo,
                      uint32_t hi, int remove)
{
    if (!out) return 0;
    pthread_mutex_lock(&g_uq_lock);
    int found = u_msg_take_locked(out, hwnd_filter, lo, hi, remove);
    pthread_mutex_unlock(&g_uq_lock);
    return found;
}

static uint32_t u_call_guest(CPU *c, uint32_t fn, int argc, const uint32_t *args);

static void u_create_window(CPU *c)
{
    uint32_t hwnd = 0x00020000u + (g_fake_next += 4);
    uint32_t param = arg32(c, 11);
    uint32_t class_ptr = arg32(c, 1);
    const char *class_name = gstr(class_ptr);
    uint32_t class_proc = hle_class_proc(class_name);
#if WC3_DEBUG
    fprintf(stderr, "[ui] CreateWindowExA(\"%s\", \"%s\", lp=%08X) -> %08X\n",
            class_name, gstr(arg32(c, 2)), param, hwnd);
#endif
    const int first_main = !g_main_seen;
    /* The engine re-creates its top-level "Warcraft III" window when a
     * campaign mission starts.  That window is the new input target and owns a
     * new UI object in GWL_USERDATA.  Treat a second window of the recorded
     * main class as the replacement main window; "BlizPlay" has a different
     * class and stays a normal secondary window. */
    const int new_main = !first_main && class_name && class_name[0] &&
        g_main_class[0] && strcasecmp(class_name, g_main_class) == 0 &&
        class_proc && (!g_wndproc || class_proc == g_wndproc);
    int main_window = first_main || new_main;
    uint32_t old_main = g_main_hwnd;
    uint32_t old_userdata = g_main_userdata;
    uint32_t old_active = g_active_hwnd;
    uint32_t old_focus = g_focus_hwnd;
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (new_main)
        fprintf(stderr, "[ui] main window replaced %08X -> %08X class=\"%s\"\n",
                old_main, hwnd, class_name);
#endif

    if (main_window) {
        g_main_hwnd = hwnd;
        g_main_userdata = param;
        if (first_main) {
            snprintf(g_main_class, sizeof g_main_class, "%s", class_name);
            g_main_seen = 1;
        } else {
            /* The replacement main window takes over host input now: its
             * procedure receives WM_CREATE below, and anything queued during
             * creation must already target the new window rather than the
             * old main or the movie window. */
            g_active_hwnd = hwnd;
            g_focus_hwnd = hwnd;
        }
        if (class_proc)
            hle_window_bind(hwnd, class_proc, first_main ? param : 0);
    } else if (class_proc) {
        hle_window_bind(hwnd, class_proc, 0);
    }

    if (!first_main && class_proc) {
        /* The campaign movie is a top-level "BlizPlay" window.  Its WM_CREATE
         * builds the DirectShow graph and calls Run; the matching WM_DESTROY
         * (sent by DestroyWindow below) is what lets the movie pump return.
         * The replacement main window also needs WM_CREATE: that is where its
         * procedure stores the new UI object as GWL_USERDATA.  Deliver the real
         * Win32 notification with a real CREATESTRUCTA. */
        uint32_t cs = hle_guest_alloc(48);
        if (!cs) {
            /* Without CREATESTRUCTA the movie window cannot build its graph,
             * and its pump would block forever on an empty queue.  Fail the
             * creation instead of returning a half-built window. */
            hle_window_unbind(hwnd);
            if (main_window) {
                g_main_hwnd = old_main;
                g_main_userdata = old_userdata;
                g_active_hwnd = old_active;
                g_focus_hwnd = old_focus;
            }
            c->eax = 0;
            return;
        }
        memset((void *)(uintptr_t)guest_host_ptr(cs), 0, 48);
        wr32g(cs + 0, param);            /* lpCreateParams */
        wr32g(cs + 4, arg32(c, 10));     /* hInstance */
        wr32g(cs + 8, arg32(c, 9));      /* hMenu */
        wr32g(cs + 12, arg32(c, 8));     /* hwndParent */
        wr32g(cs + 16, arg32(c, 7));     /* cy */
        wr32g(cs + 20, arg32(c, 6));     /* cx */
        wr32g(cs + 24, arg32(c, 5));     /* y */
        wr32g(cs + 28, arg32(c, 4));     /* x */
        wr32g(cs + 32, arg32(c, 3));     /* style */
        wr32g(cs + 36, arg32(c, 2));     /* lpszName */
        wr32g(cs + 40, class_ptr);       /* lpszClass */
        wr32g(cs + 44, arg32(c, 0));     /* dwExStyle */
        uint32_t args[4] = { hwnd, 1u /* WM_CREATE */, 0u, cs };
        int32_t r = (int32_t)u_call_guest(c, class_proc, 4, args);
        hle_guest_free(cs);
        if (r == -1) {
            /* The window procedure rejected the window. */
            hle_window_unbind(hwnd);
            if (main_window) {
                g_main_hwnd = old_main;
                g_main_userdata = old_userdata;
                g_active_hwnd = old_active;
                g_focus_hwnd = old_focus;
            }
            c->eax = 0;
            return;
        }
    }
    if (new_main) {
        /* Real USER32 starts GWL_USERDATA at zero and WM_CREATE stores the
         * object from CREATESTRUCT.lpCreateParams.  If this procedure does not
         * do that, fall back to the creation parameter so the rebuilt window
         * still has the UI object its message handler expects. */
        uint32_t ud = 0;
        if (hle_window_userdata(hwnd, &ud) && !ud) {
            hle_window_set_userdata(hwnd, param, NULL);
            g_main_userdata = param;
#if WC3_DEBUG && WC3_DEBUG_INPUT
            fprintf(stderr, "[ui] main window %08X had no GWL_USERDATA; using lp=%08X\n",
                    hwnd, param);
#endif
        }
    }
    if (new_main && old_main && old_main != hwnd) {
        /* The replacement is live.  The old top-level window is no longer the
         * input target; drop its binding so a later DestroyWindow on it keeps
         * the pre-existing "no WM_DESTROY for the game window" behaviour. */
        hle_window_unbind(old_main);
    }
    c->eax = hwnd;
}

/* Call a guest function from an HLE import, preserving the caller's CPU
 * state.  The return slot is a sentinel: dispatch() returns control here, it
 * is never jumped to. */
static uint32_t u_call_guest(CPU *c, uint32_t fn, int argc, const uint32_t *args)
{
    uint32_t sbx = c->ebx, ssi = c->esi, sdi = c->edi, sbp = c->ebp;
    uint32_t sesp = c->esp;
    for (int i = argc - 1; i >= 0; i--) push32(c, args[i]);
    push32(c, 0x7EFFFFF6u);
    dispatch(c, fn);
    uint32_t r = c->eax;
    c->ebx = sbx;
    c->esi = ssi;
    c->edi = sdi;
    c->ebp = sbp;
    c->esp = sesp;
    return r;
}

/* Same contract as u_call_guest(), exported for the direct-touch executor
 * that lives in its own translation unit.  The caller must be at the message
 * pump boundary and must set ecx immediately before a __thiscall. */
uint32_t wc3_hle_call_guest(CPU *c, uint32_t fn, int argc,
                            const uint32_t *args)
{
    return u_call_guest(c, fn, argc, args);
}

/* The game writes its preference store only when the options dialog is
 * applied or when it exits through its own quit path.  Android can pause or
 * finish the activity without either path, so the host asks for one save at
 * the next message-pump boundary.  The guest is already inside this thread
 * when the request is serviced; u_call_guest keeps the nested call from
 * corrupting the outer import's stack. */
static volatile int g_settings_save_requested;

/* Defined in the registry HLE module.  The save writes all 79 preference
 * values, so bracket it and let the registry rewrite the file once. */
void wc3_hle_registry_begin_batch(void);
void wc3_hle_registry_end_batch(void);

void wc3_android_request_settings_save(void)
{
    g_settings_save_requested = 1;
}

/* The producer has already published a direct-touch event.  Wake a blocking
 * GetMessageA so the next iteration reaches the service before the idle
 * timeout.  In game the guest pumps PeekMessage and there is no waiter on
 * g_uq_cond, so the common case only executes a fence and a load and never
 * takes the guest's message-queue lock or broadcasts.  The SEQ_CST fence
 * pairs with the waiter's g_uq_waiters increment/fence/pending recheck in
 * u_get_message(): either this load observes the waiter and wakes it, or the
 * waiter rechecks after the event push and does not sleep.  The queue remains
 * the source of truth in either case. */
void wc3_android_request_direct_touch(void)
{
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_uq_waiters, __ATOMIC_RELAXED) == 0u)
        return;
    uq_cond_ready();
    pthread_mutex_lock(&g_uq_lock);
    if (__atomic_load_n(&g_uq_waiters, __ATOMIC_RELAXED) != 0u)
        pthread_cond_broadcast(&g_uq_cond);
    pthread_mutex_unlock(&g_uq_lock);
}

static void service_settings_save(CPU *c)
{
    if (!g_settings_save_requested) return;

    /* The activity can be paused before the guest has loaded its preference
     * store.  Saving then would write a fresh default map over the player's
     * file.  The game loads the store before it registers its window class,
     * so g_wndproc is a safe "preferences are live" boundary. */
    if (!g_wndproc) return;

    /* game.dll 1.27, image base 0x6f000000.  CPreferencesWar3::Get() returns
     * the in-memory preference map; CPreferencesWar3::Save(0x50) walks every
     * known value and writes it through Storm/ADVAPI32.  Keep the addresses
     * here rather than in the host: this is the same pinned game image the
     * rest of the legacy path already targets. */
    const uint32_t saved_ecx = c->ecx;
    const uint32_t saved_edx = c->edx;
    const uint32_t prefs = u_call_guest(c, 0x6f040ed0u, 0, NULL);
    if (prefs) {
        uint32_t all = 0x50u;
        c->ecx = prefs;
        wc3_hle_registry_begin_batch();
        (void)u_call_guest(c, 0x6f042620u, 1, &all);
        wc3_hle_registry_end_batch();
        g_settings_save_requested = 0;
#if WC3_DEBUG
        fprintf(stderr, "[settings] saved in-memory preferences via game.dll\n");
#endif
    }
    c->ecx = saved_ecx;
    c->edx = saved_edx;
}

static void keyboard_service(void);
static int  keyboard_field_contains(uint32_t field, int x, int y);
static int  keyboard_field_valid(uint32_t field);
static void keyboard_show_field(uint32_t field);

#if WC3_DEBUG && WC3_DEBUG_INPUT
/* CP-6 reports one pump per frame, but the two pump entry points differ in
 * exactly the way that can cap a frame: u_get_message() waits on the queue
 * with a timeout when it is empty, u_peek_message() returns at once.  Counted
 * apart so the wait is visible instead of hidden in the combined number. */
static unsigned long long g_pump_get_calls, g_pump_peek_calls;
#endif

static void u_get_message(CPU *c)
{
    uint32_t out = arg32(c, 0);
    uint32_t hwnd = arg32(c, 1), lo = arg32(c, 2), hi = arg32(c, 3);
    uq_cond_ready();
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_pump_get_calls++;
#endif
    WC3_TRACE_SCOPE("wc3.msg.get");
    if (!out) { c->eax = 0xFFFFFFFFu; return; }

    for (;;) {
        service_settings_save(c);
        wc3_hle_direct_touch_service(c, g_win_w, g_win_h);
        keyboard_service();

        int got;
        pthread_mutex_lock(&g_uq_lock);
        got = u_msg_take_locked(out, hwnd, lo, hi, 1);
        if (!got) {
            const int can_service = wc3_hle_direct_touch_can_service();
            if (wc3_direct_touch_pending() == 0 || !can_service) {
                /* Real GetMessage blocks until a message arrives.  The movie
                 * window's own pump depends on that: a zero return means
                 * WM_QUIT, and returning it for an empty queue made the pump
                 * exit before the graph had played a frame.  Host input and
                 * the movie completion wake the wait immediately through
                 * g_uq_cond.
                 *
                 * The slice is the time to the next timer this thread owns
                 * (the Mss32 mixer ticks every 50 ms), capped at 100 ms as a
                 * liveness net for services that have no timer.  A timer that
                 * is already due ticks at once instead of sleeping. */
                uint32_t slice =
                    g_msg_wait_slice ? g_msg_wait_slice(c) : 100u;
                if (slice != 0u) {
                    /* Register before the final pending recheck.  The
                     * SEQ_CST fence pairs with the producer's fence/load in
                     * wc3_android_request_direct_touch(): a wake either sees
                     * g_uq_waiters and broadcasts, or this recheck observes
                     * the event the producer already published. */
                    __atomic_add_fetch(&g_uq_waiters, 1u,
                                       __ATOMIC_RELAXED);
                    __atomic_thread_fence(__ATOMIC_SEQ_CST);
                    if (can_service &&
                        wc3_direct_touch_pending() != 0) {
                        __atomic_sub_fetch(&g_uq_waiters, 1u,
                                           __ATOMIC_RELAXED);
                    } else {
                        struct timespec ts;
                        if (slice > 100u) slice = 100u;
                        clock_gettime(g_uq_monotonic ? CLOCK_MONOTONIC
                                                     : CLOCK_REALTIME, &ts);
                        ts.tv_sec += (time_t)(slice / 1000u);
                        ts.tv_nsec +=
                            (long)(slice % 1000u) * 1000000L;
                        if (ts.tv_nsec >= 1000000000L) {
                            ts.tv_sec++;
                            ts.tv_nsec -= 1000000000L;
                        }
                        pthread_cond_timedwait(&g_uq_cond, &g_uq_lock,
                                               &ts);
                        __atomic_sub_fetch(&g_uq_waiters, 1u,
                                           __ATOMIC_RELAXED);
                    }
                }
            }
        }
        pthread_mutex_unlock(&g_uq_lock);

        if (got) {
            c->eax = rd32g(out + 4) == 0x0012u ? 0 : 1;   /* WM_QUIT */
#if WC3_DEBUG && WC3_DEBUG_INPUT
            U_PROBE_QUEUE("take");
            if (out && guest_ok(out, 28))
                wc3_hle_direct_touch_probe_mark("uq-take", rd32g(out + 4),
                                                rd32g(out + 12));
#endif
#if WC3_DEBUG
            {
                static unsigned n;
                if (n++ < 16)
                    fprintf(stderr, "[input] GetMessage -> %04X hwnd=%08X at %d,%d\n",
                            rd32g(out + 4), hwnd,
                            (int)(int16_t)(rd32g(out + 12) & 0xFFFF),
                            (int)(int16_t)((rd32g(out + 12) >> 16) & 0xFFFF));
            }
#endif
            return;
        }
        if (g_msg_wait_tick) g_msg_wait_tick(c);
    }
}

static void u_peek_message(CPU *c)
{
    uint32_t out = arg32(c, 0);
    uint32_t hwnd = arg32(c, 1), lo = arg32(c, 2), hi = arg32(c, 3);
    int remove = (arg32(c, 4) & 1) != 0;             /* PM_REMOVE */
#if WC3_DEBUG && WC3_DEBUG_INPUT
    g_pump_peek_calls++;
#endif
    WC3_TRACE_SCOPE("wc3.msg.peek");
    service_settings_save(c);
    wc3_hle_direct_touch_service(c, g_win_w, g_win_h);
    keyboard_service();
    c->eax = (uint32_t)u_msg_take(out, hwnd, lo, hi, remove);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    if (c->eax && remove && out && guest_ok(out, 28)) {
        U_PROBE_QUEUE("take");
        wc3_hle_direct_touch_probe_mark("uq-take", rd32g(out + 4),
                                        rd32g(out + 12));
    }
#endif
#if WC3_DEBUG
    {
        static unsigned n;
        if (!c->eax && n++ < 12)
            fprintf(stderr, "[input] PeekMessage call hwnd=%08X range=%u..%u remove=%d empty\n",
                    hwnd, lo, hi, remove);
        else if (c->eax)
            fprintf(stderr, "[input] PeekMessage -> %04X hwnd=%08X at %d,%d\n",
                    rd32g(out + 4), hwnd,
                    (int)(int16_t)(rd32g(out + 12) & 0xFFFF),
                    (int)(int16_t)((rd32g(out + 12) >> 16) & 0xFFFF));
    }
#endif
}

static void u_dispatch_message(CPU *c)
{
    uint32_t p = arg32(c, 0);
    WC3_TRACE_SCOPE("wc3.msg.dispatch");
    if (!p || !guest_ok(p, 28) || !g_wndproc) { c->eax = 0; return; }

    uint32_t hwnd = rd32g(p), msg = rd32g(p + 4);
    uint32_t wp = rd32g(p + 8), lp = rd32g(p + 12);
    uint32_t click_seq = 0;

    /* Only the messages this HLE itself produces are dispatched.  Injecting
     * the game's own posted messages here changed startup behaviour, so the
     * queue is deliberately mouse, key, activation/focus, soft-keyboard chars,
     * the synthetic movie click and the DirectShow completion notification
     * only. */
    if (msg != WM_MOUSEMOVE && msg != WM_LBUTTONDOWN && msg != WM_LBUTTONUP &&
        msg != WM_RBUTTONDOWN && msg != WM_RBUTTONUP &&
        msg != WM_MBUTTONDOWN && msg != WM_MBUTTONUP && msg != WM_MOUSEWHEEL &&
        msg != WM_KEYDOWN && msg != WM_KEYUP &&
        msg != WM_SYSKEYDOWN && msg != WM_SYSKEYUP && msg != WM_CHAR &&
        msg != WM_ACTIVATE && msg != WM_ACTIVATEAPP && msg != WM_SETFOCUS &&
        msg != 0x8001u /* WMU_CALL: DirectShow graph notification */) {
        c->eax = 0;
        return;
    }
    if (!hwnd) {
        hwnd = g_main_hwnd;
        /* The engine may destroy the old top-level window before it creates
         * the replacement.  There is no window to dispatch an input message
         * to in that gap; drop it instead of calling g_wndproc with hwnd 0. */
        if (!hwnd) { c->eax = 0; return; }
    }

    /* The movie is a separate top-level "BlizPlay" window with its own
     * window procedure.  Its WMU_CALL handler reads the DirectShow event and
     * posts the 0x202 that destroys the window; the main game procedure must
     * not receive either message.  A message addressed to any other window
     * that has already been destroyed is dropped, as USER32 drops messages
     * for invalid windows: the shared queue can still hold a tap or a graph
     * notification that lost the race with DestroyWindow. */
    uint32_t wndproc = hle_window_proc(hwnd);
    if (!wndproc) {
        if (hwnd != g_main_hwnd) {
            c->eax = 0;
            return;
        }
        wndproc = g_wndproc;
    }

    /* The button and key state belongs to the message being dispatched, not
     * to the moment the finger was queued.  A tap can enqueue DOWN and UP in
     * the same game tick; if UP clears the state at enqueue time, the window
     * procedure sees the button already released while handling DOWN and
     * GetKeyState(VK_LBUTTON) returns 0.  Switching here makes the state the
     * guest observes match the message it is handling. */
    if (msg == WM_LBUTTONDOWN) {
        g_mouse_buttons |= 0x1;
        g_mouse_down = 1;
        g_mouse_dispatched_down = 1;
        g_ime_click_pending = 1;
        g_ime_click_ms = hle_now_ms();
        click_seq = ++g_ime_click_seq;
        g_ime_hide_pending = 0;
        g_ime_associate_field = 0;

        /* The guest asks IMM for a context when a field gains focus.  Tapping
         * the same field again after the platform dismissed the IME does not
         * change focus, so it may never call ImmGetContext.  Remember a tap
         * inside the last field's current layout rectangle; if the window
         * procedure does not claim the click, show that field again below. */
        g_ime_reopen_pending = 0;
        const int click_x = (int)(int16_t)(lp & 0xFFFF);
        const int click_y = (int)(int16_t)((lp >> 16) & 0xFFFF);
        if (g_ime_field &&
            keyboard_field_contains(g_ime_field, click_x, click_y)) {
            g_ime_reopen_pending = 1;
            g_ime_reopen_seq = click_seq;
            g_ime_reopen_field = g_ime_field;
        }
    } else if (msg == WM_LBUTTONUP) {
        g_mouse_buttons &= ~0x1;
        g_mouse_down = 0;
        g_mouse_dispatched_down = 0;
    } else if (msg == WM_MBUTTONDOWN) {
        g_mouse_buttons |= 0x2;
    } else if (msg == WM_MBUTTONUP) {
        g_mouse_buttons &= ~0x2;
    } else if (msg == WM_RBUTTONDOWN) {
        g_mouse_buttons |= 0x4;
    } else if (msg == WM_RBUTTONUP) {
        g_mouse_buttons &= ~0x4;
    }
    if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN ||
        msg == WM_KEYUP || msg == WM_SYSKEYUP) {
        int key_down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        hle_key_state_set_message(&g_key_state, (int)wp, lp, key_down);
        /* TranslateMessage produces WM_CHAR for printable key presses.  The
         * guest never sees the HLE's WM_KEYDOWN unless it goes through this
         * dispatcher, so generate the character here, after the key state is
         * current.  Without this the overlay's 1..8 buttons are hotkeys only
         * and cannot type into a focused edit field. */
        if (key_down) {
            uint16_t ch = hle_key_char_for_state(&g_key_state, (int)wp);
            if (ch)
                u_msg_post(hwnd, WM_CHAR, ch, 1u);
        }
    }
    if (msg == WM_MOUSEMOVE ||
        msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP) {
        g_mouse_x = (int32_t)(int16_t)(lp & 0xFFFF);
        g_mouse_y = (int32_t)(int16_t)((lp >> 16) & 0xFFFF);
    }

    RES_LOG("dispatch msg=%04X hwnd=%08X wndproc=%08X at=%d,%d buttons=%d",
            msg, hwnd, wndproc, g_mouse_x, g_mouse_y, g_mouse_buttons);

    /* Two lines per click, and they answer the only question a synthetic
     * click raises: did the guest's window procedure ever see it? */
#if WC3_DEBUG
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
        msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
        msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP)
        fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X wp=%08X at %d,%d\n",
                wndproc, hwnd, msg, wp,
                (int)(int16_t)(lp & 0xFFFF),
                (int)(int16_t)((lp >> 16) & 0xFFFF));
    else if (msg == WM_ACTIVATE || msg == WM_ACTIVATEAPP ||
             msg == WM_SETFOCUS)
        fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X wp=%08X\n",
                wndproc, hwnd, msg, wp);
    else if (msg == WM_KEYDOWN || msg == WM_KEYUP ||
             msg == WM_SYSKEYDOWN || msg == WM_SYSKEYUP) {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X vk=%02X lp=%08X\n",
                    wndproc, hwnd, msg, wp, lp);
    } else {
        static unsigned n;
        if (n++ < 12)
            fprintf(stderr, "[input] wndproc %08X hwnd=%08X move at %d,%d\n",
                    wndproc, hwnd,
                    (int)(int16_t)(lp & 0xFFFF),
                    (int)(int16_t)((lp >> 16) & 0xFFFF));
    }
#endif

    uint32_t args[4] = { hwnd, msg, wp, lp };
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("uq-dispatch-pre", msg, lp);
#endif
    c->eax = u_call_guest(c, wndproc, 4, args);
#if WC3_DEBUG && WC3_DEBUG_INPUT
    wc3_hle_direct_touch_probe_mark("uq-dispatch-post", msg, c->eax);
#endif
    /* The move has now run through the guest's window procedure.  A deferred
     * menu press may be released by the next GetCursorPos, which runs in the
     * idle pass after this dispatch and refreshes the hot control first. */
    if (msg == WM_MOUSEMOVE)
        pending_note_move_dispatched(lp);
#if WC3_DEBUG
    fprintf(stderr, "[input] wndproc %08X hwnd=%08X msg=%04X returned\n",
            wndproc, hwnd, msg);
#endif
    if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP)
        RES_LOG("dispatch msg=%04X returned eax=%08X buttons=%d",
                msg, c->eax, g_mouse_buttons);

    /* A left click that did not reach ImmGetContext inside the window
     * procedure can still do so just after DispatchMessage returns.  Do not
     * hide here: mark the click as possibly-a-button and let keyboard_service
     * hide only if no ImmGetContext arrives shortly afterwards.  A click that
     * hit the last active text field is different: CEditBox does not ask for
     * an IME context again on a repeat tap, so show it directly. */
    if (msg == WM_LBUTTONDOWN) {
        if (g_ime_click_pending) {
            g_ime_click_pending = 0;
            if (g_ime_reopen_pending &&
                g_ime_reopen_seq == click_seq &&
                g_ime_reopen_field == g_ime_field) {
                g_ime_reopen_pending = 0;
                g_ime_hide_pending = 0;
                g_ime_focus_seq = click_seq;
                keyboard_show_field(g_ime_field);
#if WC3_DEBUG && WC3_DEBUG_INPUT
                fprintf(stderr,
                        "[input] repeat tap in field %08X; keyboard shown\n",
                        g_ime_field);
#endif
            } else {
                g_ime_hide_pending = 1;
            }
        } else {
            /* ImmGetContext handled this click and already showed the field.
             * Its request is authoritative, including a switch to another
             * field inside the same window procedure. */
            g_ime_reopen_pending = 0;
        }
    }
}

/* Hide the soft keyboard a little after a click that did not turn out to be
 * a text-field focus.  The game sometimes calls ImmGetContext immediately
 * after DispatchMessage returns, so hiding inside the dispatch would race
 * with the show. */
static void keyboard_service(void)
{
    if (!g_ime_hide_pending) return;
    if ((uint32_t)(hle_now_ms() - g_ime_click_ms) < 300u) return;
    g_ime_hide_pending = 0;
    /* Keep g_ime_field: hiding the keyboard does not blur the guest's edit
     * control, so the game does not call ImmGetContext() again when the player
     * taps the same field.  keyboard_field_contains() validates the CEditBox
     * vtable, its style bit and its current CLayoutFrame before the remembered
     * pointer is used, so a destroyed field normally fails validation. */
    g_ime_reopen_pending = 0;
    if (g_ime_shown) {
        g_ime_shown = 0;
#if WC3_DEBUG && WC3_DEBUG_INPUT
        fprintf(stderr, "[input] click was not a text field; keyboard hidden\n");
#endif
        if (g_keyboard_hide) g_keyboard_hide();
    }
}

/* Called by the Android front end when the IME window appears or disappears.
 * visible=true arms the deferred hide if the platform opened the IME on its
 * own.  visible=false is ignored for the input lifetime: the callback can be
 * missed after a Back dismissal and can also be delayed while the IME is still
 * usable, so it must not drive either the show request or the input lifetime.
 * Showing is driven per text-field click. */
void hle_android_set_keyboard_visible(int visible)
{
    if (visible) g_ime_shown = 1;
}
