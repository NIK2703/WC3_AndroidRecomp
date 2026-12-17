/*
 * string_hle.c - target-side MSVCR80 string/memory/ctype/numeric subset.
 *
 * The as-built handlers were host-libc wrappers around guest pointers.  Most
 * were correct, but two contracts were not:
 *
 *   - strncpy must pad the destination with zeros through n when the source is
 *     shorter; the old loop stopped at the first NUL;
 *   - strstr("", "") must return the haystack, not NULL.
 *
 * Both are fixed here and covered by T0.  The character classifiers are
 * explicit ASCII predicates, not host-locale libc calls: CP1251 bytes above
 * 0x7F are neither letters nor whitespace in the CRT's C locale.  _mbsstr is
 * the byte search because the guest code page has no lead bytes.
 */
#include "crt_string_hle.h"

#include <stdint.h>
#include <string.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "guest_memory.h"

/* A chunked reader over guest memory (CP-5).
 *
 * Every byte used to cost one call into the range validator, and that call
 * consults two tables.  A 200-byte string therefore cost 200 validator calls
 * on the guest's hot UI path.  The reader validates a BSTR_WINDOW-byte run
 * once and then answers from it.
 *
 * The per-byte contract is unchanged.  A byte that is not mapped still reads
 * as 0 (or reports "not readable" through bstr_read), and an address that
 * wraps the 32-bit space is still not readable.  The window is only trusted
 * after wc3_guest_ok_fast() accepted the whole run, so a window never spans
 * into an unmapped page.  When the run is rejected, the readable prefix is
 * found with exponential + binary search: wc3_guest_ok_fast(a, n) is
 * monotone in n (ok(a, 8) implies ok(a, k) for every k < 8), so the first
 * unreadable byte costs O(log window) validator calls instead of one call per
 * byte.  That is what makes a 512-byte window safe: a string that ends at a
 * committed-region edge used to walk the prefix one byte at a time, and a
 * larger window would have made that walk eight times longer. */
#define BSTR_WINDOW 512u

typedef struct {
    uint32_t base;  /* 0 means "null pointer": nothing is readable */
    uint32_t at;    /* offset of the validated window */
    uint32_t len;   /* bytes validated at `at` */
} BStr;

static void bstr_init(BStr *s, uint32_t base)
{
    s->base = base;
    s->at = 0;
    s->len = 0;
}

/* Bytes from base+off to the end of the address space, 0 when the sum wraps. */
static uint32_t bstr_room(uint32_t base, uint32_t off)
{
    if (off > UINT32_MAX - base) return 0;
    return (uint32_t)(0x100000000ull - (uint64_t)(base + off));
}

/* A window miss runs an exponential + binary search over the range
 * validator.  Keeping it out of line leaves byte scanners with a small frame
 * and one copy of the search instead of duplicating it per byte loop; the
 * call happens only when a 512-byte window is entered or an edge is hit. */
static __attribute__((noinline)) void bstr_load(BStr *s, uint32_t off)
{
    const uint32_t room = bstr_room(s->base, off);
    uint32_t want = room < BSTR_WINDOW ? room : BSTR_WINDOW;
    uint32_t got = 0;
    if (want && wc3_guest_ok_fast(s->base + off, want)) {
        got = want;
    } else if (want) {
        /* Longest readable prefix, in O(log want) validator calls.  The
         * predicate is monotone: if a run of n bytes is fully readable then
         * every shorter run at the same address is readable too.  Grow the
         * known-good prefix exponentially, then binary-search the window in
         * which the first unreadable byte sits. */
        uint32_t step = 1;
        while (got + step <= want &&
               wc3_guest_ok_fast(s->base + off + got, step)) {
            got += step;
            step <<= 1;
        }
        if (got < want) {
            uint32_t bad = got + step <= want ? got + step : want;
            if (bad == want &&
                wc3_guest_ok_fast(s->base + off + got, want - got)) {
                /* The exponential step overshot before the edge; the tail
                 * is readable as a whole. */
                got = want;
            } else {
                while (got + 1 < bad) {
                    uint32_t mid = got + (bad - got) / 2;
                    if (wc3_guest_ok_fast(s->base + off + got, mid - got))
                        got = mid;
                    else
                        bad = mid;
                }
            }
        }
    }
    s->at = off;
    s->len = got;
}

/* Number of consecutive readable bytes starting at off, loading a new window
 * when off is outside the cached one.  Zero means off itself is unreadable
 * (or base is NULL). */
static uint32_t bstr_run(BStr *s, uint32_t off)
{
    if (!s->base) return 0;
    if (off < s->at || off - s->at >= s->len) bstr_load(s, off);
    const uint32_t rel = off - s->at;
    return rel < s->len ? s->len - rel : 0;
}

/* 1 when the byte is readable, with the value in *out.  Equivalent to
 * byte_ok(base, off) followed by wc3_legacy_rd8g(base + off). */
static int bstr_read(BStr *s, uint32_t off, uint8_t *out)
{
    if (!s->base) return 0;
    if (off < s->at || off - s->at >= s->len) bstr_load(s, off);
    if (off - s->at >= s->len) return 0;
    /* The window above already proved the byte readable, so this is the
     * same volatile load wc3_legacy_rd8g performs, without the call:
     * the boot/menu run made 28.8M bstr_read calls (one per character
     * of the case-insensitive compares) and each paid that frame. */
    *out = guest_ld8(s->base + off);
    return 1;
}

/* The byte, or 0 when it is not readable.  Equivalent to the common
 * `byte_ok(base, off) ? wc3_legacy_rd8g(base + off) : 0`. */
static uint8_t bstr_at(BStr *s, uint32_t off)
{
    uint8_t ch = 0;
    (void)bstr_read(s, off, &ch);
    return ch;
}

static void h_memcpy(CPU *c)
{
    const uint32_t dst = wc3_legacy_arg32(c, 0);
    const uint32_t src = wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    wc3_legacy_guest_copy(dst, src, n);
    c->eax = dst;
}

static void h_memmove(CPU *c)
{
    const uint32_t dst = wc3_legacy_arg32(c, 0);
    const uint32_t src = wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    wc3_legacy_guest_move(dst, src, n);
    c->eax = dst;
}

static void h_memset(CPU *c)
{
    const uint32_t dst = wc3_legacy_arg32(c, 0);
    const uint8_t value = (uint8_t)wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    wc3_legacy_guest_fill(dst, value, n);
    c->eax = dst;
}

static void h_strncpy(CPU *c)
{
    const uint32_t dst = wc3_legacy_arg32(c, 0);
    const uint32_t src = wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    if (n && dst && wc3_guest_ok_fast(dst, n)) {
        /* The destination range was accepted above, so its host address is
         * writable for all n bytes; keep the per-byte source readability rule
         * from BStr unchanged. */
        uint8_t *out = (uint8_t *)(uintptr_t)guest_host_ptr(dst);
        BStr s;
        bstr_init(&s, src);
        uint32_t i = 0;
        for (; i < n; i++) {
            const uint8_t ch = bstr_at(&s, i);
            *((volatile uint8_t *)(out + i)) = ch;
            if (!ch) {
                i++;
                break;
            }
        }
        if (i < n) memset(out + i, 0, n - i);
    }
    c->eax = dst;
}

static void h_strncmp(CPU *c)
{
    const uint32_t a = wc3_legacy_arg32(c, 0);
    const uint32_t b = wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    int r = 0;
    BStr sa, sb;
    bstr_init(&sa, a);
    bstr_init(&sb, b);
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t ca = bstr_at(&sa, i);
        const uint8_t cb = bstr_at(&sb, i);
        if (ca != cb) {
            r = (int)ca - (int)cb;
            break;
        }
        if (!ca) break;
    }
    c->eax = (uint32_t)(int32_t)r;
}

static uint8_t ascii_upper(uint8_t ch)
{
    if (ch >= 'a' && ch <= 'z') return (uint8_t)(ch - ('a' - 'A'));
    return ch;
}

static void h_strnicmp(CPU *c)
{
    const uint32_t a = wc3_legacy_arg32(c, 0);
    const uint32_t b = wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    BStr sa, sb;
    bstr_init(&sa, a);
    bstr_init(&sb, b);
    uint32_t i = 0;
    while (i < n) {
        const uint32_t arun = bstr_run(&sa, i);
        const uint32_t brun = bstr_run(&sb, i);
        if (!arun || !brun) {
            /* An unreadable byte reads as 0, exactly like bstr_at().  Once
             * it appears both strings either match at NUL or differ here. */
            const uint8_t ca =
                arun ? ascii_upper(guest_ld8(sa.base + i)) : 0;
            const uint8_t cb =
                brun ? ascii_upper(guest_ld8(sb.base + i)) : 0;
            c->eax = ca == cb ? 0u
                              : (uint32_t)(int32_t)((int)ca - (int)cb);
            return;
        }
        uint32_t count = n - i;
        if (arun < count) count = arun;
        if (brun < count) count = brun;
        for (uint32_t j = 0; j < count; j++) {
            const uint8_t ca = ascii_upper(guest_ld8(sa.base + i + j));
            const uint8_t cb = ascii_upper(guest_ld8(sb.base + i + j));
            if (ca != cb) {
                c->eax = (uint32_t)(int32_t)((int)ca - (int)cb);
                return;
            }
            if (!ca) {
                c->eax = 0;
                return;
            }
        }
        i += count;
    }
    c->eax = 0;
}

static void h_strchr(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 1);
    c->eax = 0;
    if (!s) return;
    BStr r;
    bstr_init(&r, s);
    for (uint32_t i = 0;; i++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, i, &cur)) return;
        if (cur == ch) {
            c->eax = s + i;
            return;
        }
        if (!cur) return;
    }
}

static void h_strrchr(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 1);
    uint32_t found = 0;
    if (!s) {
        c->eax = 0;
        return;
    }
    BStr r;
    bstr_init(&r, s);
    for (uint32_t i = 0;; i++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, i, &cur)) break;
        if (cur == ch) found = s + i;
        if (!cur) break;
    }
    c->eax = found;
}

static int match_at(BStr *h, BStr *n, uint32_t offset)
{
    for (uint32_t j = 0;; j++) {
        if (j > UINT32_MAX - offset) return 0;
        const uint32_t ho = offset + j;
        uint8_t hc = 0, nc = 0;
        if (!bstr_read(h, ho, &hc)) return 0;
        if (!bstr_read(n, j, &nc)) return 0;
        if (!nc) return 1;
        if (hc != nc) return 0;
    }
}

static void h_strstr(CPU *c)
{
    const uint32_t hay = wc3_legacy_arg32(c, 0);
    const uint32_t needle = wc3_legacy_arg32(c, 1);
    c->eax = 0;
    if (!hay) return;
    if (!needle || !wc3_guest_ok_fast(needle, 1) ||
        !guest_ld8(needle)) {
        c->eax = hay; /* empty needle, including the empty haystack */
        return;
    }
    /* One reader per string keeps the validated window across attempts;
     * rebuilding BStr at every haystack position revalidated the same bytes
     * on each step. */
    BStr h, n;
    bstr_init(&h, hay);
    bstr_init(&n, needle);
    for (uint32_t i = 0;; i++) {
        uint8_t cur = 0;
        if (!bstr_read(&h, i, &cur)) return;
        if (match_at(&h, &n, i)) {
            c->eax = hay + i;
            return;
        }
        if (!cur) return;
    }
}

/* A character-set scan built once per call instead of once per haystack
 * character.  The readable-prefix rule is the same: a NUL or unreadable byte
 * ends the set. */
static void accept_build(BStr *set, uint32_t bits[8])
{
    for (unsigned i = 0; i < 8; i++) bits[i] = 0;
    if (!set->base) return;
    for (uint32_t i = 0;; i++) {
        uint8_t cur = 0;
        if (!bstr_read(set, i, &cur)) return;
        if (!cur) return;
        bits[cur >> 5] |= 1u << (cur & 31u);
    }
}

static int accept_has(const uint32_t bits[8], uint8_t ch)
{
    return (bits[ch >> 5] & (1u << (ch & 31u))) != 0;
}

static void h_strpbrk(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint32_t accept = wc3_legacy_arg32(c, 1);
    c->eax = 0;
    if (!s || !accept) return;
    BStr r, set;
    bstr_init(&r, s);
    bstr_init(&set, accept);
    uint32_t bits[8];
    accept_build(&set, bits);
    for (uint32_t i = 0;; i++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, i, &cur)) return;
        if (!cur) return;
        if (accept_has(bits, cur)) {
            c->eax = s + i;
            return;
        }
    }
}

static void h_strspn(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint32_t accept = wc3_legacy_arg32(c, 1);
    uint32_t n = 0;
    if (!s || !accept) {
        c->eax = 0;
        return;
    }
    BStr r, set;
    bstr_init(&r, s);
    bstr_init(&set, accept);
    uint32_t bits[8];
    accept_build(&set, bits);
    for (;; n++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, n, &cur)) break;
        if (!cur || !accept_has(bits, cur)) break;
    }
    c->eax = n;
}

static void h_strcspn(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint32_t reject = wc3_legacy_arg32(c, 1);
    uint32_t n = 0;
    if (!s) {
        c->eax = 0;
        return;
    }
    BStr r, set;
    bstr_init(&r, s);
    bstr_init(&set, reject);
    uint32_t bits[8];
    accept_build(&set, bits);
    for (;; n++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, n, &cur)) break;
        if (!cur || accept_has(bits, cur)) break;
    }
    c->eax = n;
}

static void h_strnlen(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint32_t max = wc3_legacy_arg32(c, 1);
    uint32_t n = 0;
    if (s) {
        BStr r;
        bstr_init(&r, s);
        for (; n < max; n++) {
            uint8_t cur = 0;
            if (!bstr_read(&r, n, &cur) || !cur) break;
        }
    }
    c->eax = n;
}

static void h_strupr(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    if (s) {
        BStr r;
        bstr_init(&r, s);
        uint8_t *p = (uint8_t *)(uintptr_t)guest_host_ptr(s);
        for (uint32_t i = 0;; i++) {
            uint8_t cur = 0;
            if (!bstr_read(&r, i, &cur)) break;
            if (!cur) break;
            *((volatile uint8_t *)(p + i)) = ascii_upper(cur);
        }
    }
    c->eax = s;
}

static void h_strlwr(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    if (s) {
        BStr r;
        bstr_init(&r, s);
        uint8_t *p = (uint8_t *)(uintptr_t)guest_host_ptr(s);
        for (uint32_t i = 0;; i++) {
            uint8_t cur = 0;
            if (!bstr_read(&r, i, &cur)) break;
            if (!cur) break;
            if (cur >= 'A' && cur <= 'Z') cur = (uint8_t)(cur + ('a' - 'A'));
            *((volatile uint8_t *)(p + i)) = cur;
        }
    }
    c->eax = s;
}

static void h_isdigit(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch >= '0' && ch <= '9') ? 1u : 0u;
}

static void h_isalpha(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z')) ? 1u : 0u;
}

static void h_isspace(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' ||
              ch == '\f' || ch == '\r')
                 ? 1u
                 : 0u;
}

static void h_iswspace(CPU *c)
{
    const uint32_t ch = wc3_legacy_arg32(c, 0);
    c->eax = (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' ||
              ch == '\f' || ch == '\r')
                 ? 1u
                 : 0u;
}

static void h_toupper(CPU *c)
{
    c->eax = ascii_upper((uint8_t)wc3_legacy_arg32(c, 0));
}

static void h_tolower(CPU *c)
{
    uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    if (ch >= 'A' && ch <= 'Z') ch = (uint8_t)(ch + ('a' - 'A'));
    c->eax = ch;
}

static void h_strdup(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    c->eax = 0;
    if (!s) return;

    uint32_t len = 0;
    BStr r;
    bstr_init(&r, s);
    for (;; len++) {
        uint8_t cur = 0;
        if (!bstr_read(&r, len, &cur)) return;
        if (!cur) break;
    }
    if (len == UINT32_MAX) return;

    const uint32_t p = wc3_legacy_guest_alloc(len + 1u);
    if (!p) return;
    /* BStr read every byte through the terminator, so the source run and the
     * freshly allocated destination are both mapped for len + 1 bytes. */
    memcpy((void *)(uintptr_t)guest_host_ptr(p),
           (const void *)(uintptr_t)guest_host_ptr(s), len + 1u);
    c->eax = p;
}

static int32_t parse_decimal(uint32_t s)
{
    BStr r;
    bstr_init(&r, s);
    uint32_t i = 0;
    for (;; i++) {
        uint8_t ch = 0;
        if (!bstr_read(&r, i, &ch)) break;
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\v' ||
            ch == '\f' || ch == '\r')
            continue;
        break;
    }

    int negative = 0;
    uint8_t sign = 0;
    if (bstr_read(&r, i, &sign)) {
        if (sign == '+' || sign == '-') {
            negative = sign == '-';
            i++;
        }
    }

    uint64_t magnitude = 0;
    int any = 0;
    for (;; i++) {
        uint8_t ch = 0;
        if (!bstr_read(&r, i, &ch)) break;
        if (ch < '0' || ch > '9') break;
        any = 1;
        if (magnitude <= 2147483648ULL) {
            magnitude = magnitude * 10u + (uint32_t)(ch - '0');
            if (magnitude > 2147483648ULL) magnitude = 2147483648ULL;
        }
    }
    if (!any) return 0;
    if (negative)
        return magnitude >= 2147483648ULL ? INT32_MIN : -(int32_t)magnitude;
    return magnitude > 2147483647ULL ? INT32_MAX : (int32_t)magnitude;
}

static void h_atoi(CPU *c)
{
    c->eax = (uint32_t)parse_decimal(wc3_legacy_arg32(c, 0));
}

static void h_atol(CPU *c)
{
    c->eax = (uint32_t)parse_decimal(wc3_legacy_arg32(c, 0));
}

static void h_itoa(CPU *c)
{
    const int32_t value = (int32_t)wc3_legacy_arg32(c, 0);
    const uint32_t dst = wc3_legacy_arg32(c, 1);
    const int radix = (int)wc3_legacy_arg32(c, 2);
    if (radix < 2 || radix > 36 || !dst) {
        c->eax = 0;
        return;
    }

    char tmp[40];
    char *p = tmp + sizeof tmp;
    *--p = 0;
    uint32_t magnitude =
        value < 0 ? (uint32_t)(-(int64_t)value) : (uint32_t)value;
    do {
        const int digit = (int)(magnitude % (uint32_t)radix);
        *--p = (char)(digit < 10 ? '0' + digit : 'a' + digit - 10);
        magnitude /= (uint32_t)radix;
    } while (magnitude);
    if (value < 0) *--p = '-';

    const uint32_t len = (uint32_t)(tmp + sizeof tmp - p);
    if (!wc3_guest_ok_fast(dst, len)) {
        c->eax = 0;
        return;
    }
    memcpy((void *)(uintptr_t)guest_host_ptr(dst), p, len);
    c->eax = dst;
}

static void h_strcmp(CPU *c)
{
    const uint32_t a = wc3_legacy_arg32(c, 0);
    const uint32_t b = wc3_legacy_arg32(c, 1);
    int r = 0;
    BStr sa, sb;
    bstr_init(&sa, a);
    bstr_init(&sb, b);
    for (uint32_t i = 0;; i++) {
        const uint8_t ca = bstr_at(&sa, i);
        const uint8_t cb = bstr_at(&sb, i);
        if (ca != cb) {
            r = (int)ca - (int)cb;
            break;
        }
        if (!ca) break;
    }
    c->eax = (uint32_t)(int32_t)r;
}

static void h_stricmp(CPU *c)
{
    const uint32_t a = wc3_legacy_arg32(c, 0);
    const uint32_t b = wc3_legacy_arg32(c, 1);
    int r = 0;
    BStr sa, sb;
    bstr_init(&sa, a);
    bstr_init(&sb, b);
    for (uint32_t i = 0;; i++) {
        const uint8_t ca = ascii_upper(bstr_at(&sa, i));
        const uint8_t cb = ascii_upper(bstr_at(&sb, i));
        if (ca != cb) {
            r = (int)ca - (int)cb;
            break;
        }
        if (!ca) break;
    }
    c->eax = (uint32_t)(int32_t)r;
}

static void h_memchr(CPU *c)
{
    const uint32_t s = wc3_legacy_arg32(c, 0);
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 1);
    const uint32_t n = wc3_legacy_arg32(c, 2);
    c->eax = 0;
    if (!s || !n || !wc3_guest_ok_fast(s, n)) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)guest_host_ptr(s);
    const uint8_t *hit = memchr(p, (int)ch, n);
    if (hit) c->eax = s + (uint32_t)(hit - p);
}

static void h_isalnum(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= 'a' && ch <= 'z'))
                 ? 1u
                 : 0u;
}

static void h_isgraph(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch >= 0x21u && ch <= 0x7Eu) ? 1u : 0u;
}

static void h_islower(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch >= 'a' && ch <= 'z') ? 1u : 0u;
}

static void h_isprint(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch >= 0x20u && ch <= 0x7Eu) ? 1u : 0u;
}

static void h_isupper(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = (ch >= 'A' && ch <= 'Z') ? 1u : 0u;
}

static void h_isxdigit(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = ((ch >= '0' && ch <= '9') || (ch >= 'A' && ch <= 'F') ||
              (ch >= 'a' && ch <= 'f'))
                 ? 1u
                 : 0u;
}

/* Guest wchar_t is the 16-bit Windows unit, not the host's 32-bit wchar_t.
 *
 * Same chunked reader as BStr, in units: 32 units (64 bytes) per validator
 * call.  wcsstr used to validate four times per compared unit (needle, text,
 * and both again for the values), which made a wide scan the most expensive
 * loop in this file. */
#define WSTR_WINDOW 32u

typedef struct {
    uint32_t base;  /* 0 means "null pointer": nothing is readable */
    uint32_t at;    /* unit index of the validated window */
    uint32_t len;   /* units validated at `at` */
} WStr;

static void wstr_init(WStr *s, uint32_t base)
{
    s->base = base;
    s->at = 0;
    s->len = 0;
}

static void wstr_load(WStr *s, uint32_t index)
{
    const uint32_t off = index * 2u;   /* callers bound index first */
    const uint32_t room = bstr_room(s->base, off) / 2u;
    uint32_t want = room < WSTR_WINDOW ? room : WSTR_WINDOW;
    uint32_t got = 0;
    if (want && wc3_guest_ok_fast(s->base + off, want * 2u)) {
        got = want;
    } else if (want) {
        /* Same readable-prefix rule as bstr_load(), in 2-byte units: find the
         * longest validated prefix of the window with O(log want) validator
         * calls instead of one call per unit. */
        uint32_t step = 1;
        while (got + step <= want &&
               wc3_guest_ok_fast(s->base + off + got * 2u, step * 2u)) {
            got += step;
            step <<= 1;
        }
        if (got < want) {
            uint32_t bad = got + step <= want ? got + step : want;
            if (bad == want &&
                wc3_guest_ok_fast(s->base + off + got * 2u,
                                    (want - got) * 2u)) {
                got = want;
            } else {
                while (got + 1 < bad) {
                    uint32_t mid = got + (bad - got) / 2u;
                    if (wc3_guest_ok_fast(s->base + off + got * 2u,
                                            (mid - got) * 2u))
                        got = mid;
                    else
                        bad = mid;
                }
            }
        }
    }
    s->at = index;
    s->len = got;
}

/* 1 when the unit is readable, with the value in *out. */
static int wstr_read(WStr *s, uint32_t index, uint16_t *out)
{
    if (!s->base || index > UINT32_MAX / 2u) return 0;
    if (index < s->at || index - s->at >= s->len) wstr_load(s, index);
    if (index - s->at >= s->len) return 0;
    /* The window above already proved both bytes readable; this is the same
     * volatile 16-bit load wc3_legacy_rd16g() performs. */
    *out = *(volatile uint16_t *)(uintptr_t)guest_host_ptr(s->base + index * 2u);
    return 1;
}

static void h_wcsrchr(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint16_t ch = (uint16_t)wc3_legacy_arg32(c, 1);
    uint32_t found = 0;
    WStr r;
    wstr_init(&r, text);

    for (uint32_t i = 0;; i++) {
        uint16_t unit = 0;
        if (!wstr_read(&r, i, &unit)) break;
        if (unit == ch) found = text + i * 2u;
        if (!unit) break;
    }
    c->eax = found;
}

static int wide_prefix_at(WStr *t, WStr *n, uint32_t offset)
{
    for (uint32_t i = 0;; i++) {
        uint16_t want = 0, got = 0;
        if (!wstr_read(n, i, &want)) return 0;
        if (offset > UINT32_MAX - i) return 0;
        if (!wstr_read(t, offset + i, &got)) return 0;
        if (got != want) return 0;
        if (!want) return 1;
    }
}

static void h_wcsstr(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t needle = wc3_legacy_arg32(c, 1);
    WStr t, n;
    wstr_init(&t, text);
    wstr_init(&n, needle);

    uint16_t first_t = 0, first_n = 0;
    if (!text || !needle || !wstr_read(&t, 0, &first_t) ||
        !wstr_read(&n, 0, &first_n)) {
        c->eax = 0;
        return;
    }
    if (!first_n) {
        c->eax = text;
        return;
    }

    for (uint32_t i = 0;; i++) {
        uint16_t unit = 0;
        if (!wstr_read(&t, i, &unit)) break;
        if (wide_prefix_at(&t, &n, i)) {
            c->eax = text + i * 2u;
            return;
        }
        if (!unit) break;
    }
    c->eax = 0;
}

typedef struct CrtStringOverride {
    const char *name;
    void (*impl)(CPU *c);
} CrtStringOverride;

static const CrtStringOverride g_overrides[] = {
    { "memcpy", h_memcpy },
    { "memmove", h_memmove },
    { "memset", h_memset },
    { "strncpy", h_strncpy },
    { "strncmp", h_strncmp },
    { "_strnicmp", h_strnicmp },
    { "strchr", h_strchr },
    { "strrchr", h_strrchr },
    { "strstr", h_strstr },
    { "strpbrk", h_strpbrk },
    { "strspn", h_strspn },
    { "strcspn", h_strcspn },
    { "strnlen", h_strnlen },
    { "_strupr", h_strupr },
    { "_strlwr", h_strlwr },
    { "_strdup", h_strdup },
    { "_itoa", h_itoa },
    { "atoi", h_atoi },
    { "atol", h_atol },
    { "isdigit", h_isdigit },
    { "isalpha", h_isalpha },
    { "isspace", h_isspace },
    { "iswspace", h_iswspace },
    { "toupper", h_toupper },
    { "tolower", h_tolower },
};

/* Game imports that the as-built table never defined.  The resolver used to
 * install a guessed-arity no-op stub for these; strcmp and memchr in
 * particular returned whatever happened to be in eax, and every is* predicate
 * returned false. */
typedef struct CrtStringAddition {
    const char *name;
    uint16_t argc;
    void (*impl)(CPU *c);
} CrtStringAddition;

static const CrtStringAddition g_additions[] = {
    { "strcmp", 2, h_strcmp },
    { "_stricmp", 2, h_stricmp },
    { "memchr", 3, h_memchr },
    { "isalnum", 1, h_isalnum },
    { "isgraph", 1, h_isgraph },
    { "islower", 1, h_islower },
    { "isprint", 1, h_isprint },
    { "isupper", 1, h_isupper },
    { "isxdigit", 1, h_isxdigit },
    { "wcsrchr", 2, h_wcsrchr },
    { "wcsstr", 2, h_wcsstr },
    /* _mbsstr only differs from strstr on a code page with lead bytes.  The
     * guest runs CP1251, which is SBCS, so the byte search is exact. */
    { "_mbsstr", 2, h_strstr },
};

int wc3_hle_msvcr80_string_install(void)
{
    for (unsigned i = 0; i < sizeof g_overrides / sizeof g_overrides[0]; i++) {
        if (wc3_legacy_hle_override("MSVCR80.dll", g_overrides[i].name,
                                    g_overrides[i].impl) != 0)
            return -1;
    }
    for (unsigned i = 0; i < sizeof g_additions / sizeof g_additions[0]; i++) {
        if (wc3_legacy_hle_add("MSVCR80.dll", g_additions[i].name,
                               (int)g_additions[i].argc, 1,
                               g_additions[i].impl) != 0)
            return -1;
    }
    return (int)(sizeof g_overrides / sizeof g_overrides[0] +
                 sizeof g_additions / sizeof g_additions[0]);
}
