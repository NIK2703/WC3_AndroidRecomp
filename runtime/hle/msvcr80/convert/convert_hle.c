/*
 * convert_hle.c - target-side MSVCR80 numeric conversion and multibyte ctype.
 *
 * The as-built strtol/strtoul called the host conversion routines.  On the
 * arm64 host `long` is 64 bits, so a value above LONG_MAX no longer saturated
 * the way the 32-bit MSVC CRT does: it was truncated by the uint32_t cast
 * instead.  The as-built atof was a stub returning zero, and _ismbcspace was
 * an unconditional zero.  This module replaces those five rows with explicit
 * 32-bit parsing and the CP1251 classification the guest actually runs under.
 *
 * The guest uses CP1251 (GetACP returns 1251), which is a single-byte code
 * page.  _ismbblead therefore reports zero for every byte; a nonzero answer
 * would make the CRT treat the following byte as a trail byte and split text
 * at the wrong place.  _ismbcspace is the ASCII whitespace set.
 *
 * The as-built table also lacked the 64-bit integer conversions and strtod.
 * They follow the same MSVCRT grammar as the 32-bit pair, with 64-bit
 * saturation in EDX:EAX; strtod copies the guest string into a bounded host
 * buffer because the host parser cannot read guest memory.  C's conversion
 * routines set errno on overflow.  The as-built handlers never mapped errno
 * into guest memory, and there is no target seam for the guest CRT's errno,
 * so this slice preserves the value-only behaviour rather than inventing a
 * guest errno write.
 *
 * wcstombs runs in the default "C" locale, where MSVCRT maps each wide unit
 * 0x00..0xFF to the same byte and fails on anything above 0xFF.  The count
 * form returns the required length with a null destination, stops after n
 * produced bytes without a terminator when the buffer is exactly full, and
 * returns (size_t)-1 without a terminator on the first unrepresentable unit.
 * The guest's 16-bit units are read with the wide parser boundary checks, so
 * a bad range fails the conversion instead of faulting the host.
 */
#include "convert_hle.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "guest_memory.h"

#define ATOF_BUFFER 1024u

/* Wide numeric strings are ASCII in the C locale.  Convert guest UTF-16LE
 * units into a host buffer, mapping anything above 0x7F to a byte the parser
 * cannot consume, so the conversion stops at the first non-ASCII unit. */
#define WIDE_BUFFER 1024u

#define WIDE_FAIL UINT32_MAX

typedef struct ParsedInteger {
    uint32_t end;       /* first byte that was not part of the number */
    uint64_t magnitude; /* valid when overflow is clear */
    int negative;
    int overflow;
    int digits;
} ParsedInteger;

static void set_edx_eax(CPU *c, uint64_t value);

/* Chunked readers over guest memory.  The per-byte contract is the same as
 * byte_at()/the old rd8g/rd16g loop: an unreadable byte ends the run, a
 * wrapping address is rejected, and a window is trusted only after the range
 * validator accepted the whole run.  A rejected window finds its readable
 * prefix with exponential + binary search, so a string ending at a mapping
 * edge still costs O(log window) validator calls instead of one per byte. */
#define CONVERT_BYTE_WINDOW 64u
#define CONVERT_WIDE_WINDOW 32u

typedef struct ByteReader {
    uint32_t base;
    uint32_t at;
    uint32_t len;
} ByteReader;

typedef struct WideReader {
    uint32_t base;
    uint32_t at;
    uint32_t len;
} WideReader;

static void byte_reader_init(ByteReader *r, uint32_t base)
{
    r->base = base;
    r->at = 0;
    r->len = 0;
}

static uint32_t byte_reader_room(uint32_t base, uint32_t off)
{
    if (off > UINT32_MAX - base) return 0;
    return (uint32_t)(0x100000000ull - (uint64_t)(base + off));
}

static void byte_reader_load(ByteReader *r, uint32_t off)
{
    const uint32_t room = byte_reader_room(r->base, off);
    uint32_t want = room < CONVERT_BYTE_WINDOW ? room : CONVERT_BYTE_WINDOW;
    uint32_t got = 0;
    if (want && wc3_guest_ok_fast(r->base + off, want)) {
        got = want;
    } else if (want) {
        uint32_t step = 1;
        while (got + step <= want &&
               wc3_guest_ok_fast(r->base + off + got, step)) {
            got += step;
            step <<= 1;
        }
        if (got < want) {
            uint32_t bad = got + step <= want ? got + step : want;
            if (bad == want &&
                wc3_guest_ok_fast(r->base + off + got, want - got)) {
                got = want;
            } else {
                while (got + 1 < bad) {
                    uint32_t mid = got + (bad - got) / 2u;
                    if (wc3_guest_ok_fast(r->base + off + got, mid - got))
                        got = mid;
                    else
                        bad = mid;
                }
            }
        }
    }
    r->at = off;
    r->len = got;
}

static int byte_reader_read(ByteReader *r, uint32_t off, uint8_t *out)
{
    if (!r->base) return 0;
    if (off < r->at || off - r->at >= r->len) byte_reader_load(r, off);
    if (off - r->at >= r->len) return 0;
    *out = guest_ld8(r->base + off);
    return 1;
}

static void wide_reader_init(WideReader *r, uint32_t base)
{
    r->base = base;
    r->at = 0;
    r->len = 0;
}

static uint32_t wide_reader_room(uint32_t base, uint32_t off)
{
    if (off > UINT32_MAX - base) return 0;
    const uint32_t bytes =
        (uint32_t)(0x100000000ull - (uint64_t)(base + off));
    return bytes / 2u;
}

static void wide_reader_load(WideReader *r, uint32_t index)
{
    const uint32_t off = index * 2u;
    const uint32_t room = wide_reader_room(r->base, off);
    uint32_t want = room < CONVERT_WIDE_WINDOW ? room : CONVERT_WIDE_WINDOW;
    uint32_t got = 0;
    if (want && wc3_guest_ok_fast(r->base + off, want * 2u)) {
        got = want;
    } else if (want) {
        uint32_t step = 1;
        while (got + step <= want &&
               wc3_guest_ok_fast(r->base + off + got * 2u, step * 2u)) {
            got += step;
            step <<= 1;
        }
        if (got < want) {
            uint32_t bad = got + step <= want ? got + step : want;
            if (bad == want &&
                wc3_guest_ok_fast(r->base + off + got * 2u,
                                    (want - got) * 2u)) {
                got = want;
            } else {
                while (got + 1 < bad) {
                    uint32_t mid = got + (bad - got) / 2u;
                    if (wc3_guest_ok_fast(r->base + off + got * 2u,
                                            (mid - got) * 2u))
                        got = mid;
                    else
                        bad = mid;
                }
            }
        }
    }
    r->at = index;
    r->len = got;
}

static int wide_reader_read(WideReader *r, uint32_t index, uint16_t *out)
{
    if (!r->base || index > UINT32_MAX / 2u) return 0;
    if (index < r->at || index - r->at >= r->len)
        wide_reader_load(r, index);
    if (index - r->at >= r->len) return 0;
    *out = *(volatile uint16_t *)(uintptr_t)guest_host_ptr(r->base + index * 2u);
    return 1;
}

static int byte_at(ByteReader *r, uint32_t offset, uint8_t *out)
{
    return byte_reader_read(r, offset, out);
}

static int ascii_space(uint8_t ch)
{
    return ch == 0x20u || (ch >= 0x09u && ch <= 0x0Du);
}

static int digit_value(uint8_t ch)
{
    if (ch >= '0' && ch <= '9') return (int)(ch - '0');
    if (ch >= 'a' && ch <= 'z') return (int)(ch - 'a') + 10;
    if (ch >= 'A' && ch <= 'Z') return (int)(ch - 'A') + 10;
    return -1;
}

/* strtol/strtoul share the subject-sequence rules.  `base` is the signed
 * third argument; 0 selects base 8/10/16 from the prefix, 2..36 is explicit,
 * and anything else is an invalid argument with no conversion. */
static ParsedInteger parse_integer(uint32_t text, int base)
{
    ParsedInteger r = { text, 0u, 0, 0, 0 };
    ByteReader reader;
    byte_reader_init(&reader, text);
    uint32_t offset = 0;
    uint8_t ch;

    while (byte_at(&reader, offset, &ch) && ascii_space(ch)) offset++;

    if (byte_at(&reader, offset, &ch) && (ch == '+' || ch == '-')) {
        r.negative = ch == '-';
        offset++;
    }

    int radix = base;
    if (radix < 0 || radix == 1 || radix > 36) {
        r.end = text;
        return r;
    }

    if (radix == 0 || radix == 16) {
        uint8_t zero, marker, digit;
        if (byte_at(&reader, offset, &zero) && zero == '0' &&
            byte_at(&reader, offset + 1u, &marker) &&
            (marker == 'x' || marker == 'X') &&
            byte_at(&reader, offset + 2u, &digit) &&
            digit_value(digit) >= 0 && digit_value(digit) < 16) {
            radix = 16;
            offset += 2u;
        } else if (radix == 0) {
            radix = (byte_at(&reader, offset, &zero) && zero == '0') ? 8 : 10;
        }
    }

    uint64_t value = 0;
    for (;;) {
        if (!byte_at(&reader, offset, &ch)) break;
        const int digit = digit_value(ch);
        if (digit < 0 || digit >= radix) break;
        if (!r.overflow) {
            if (value > (UINT64_MAX - (uint64_t)digit) / (uint64_t)radix)
                r.overflow = 1;
            else
                value = value * (uint64_t)radix + (uint64_t)digit;
        }
        r.digits = 1;
        offset++;
    }

    if (!r.digits) {
        /* No conversion: strtol points endptr at the original string, not at
         * the whitespace or sign it skipped. */
        r.end = text;
        return r;
    }

    r.end = text + offset;
    r.magnitude = value;
    return r;
}

static uint32_t copy_guest_text(uint32_t text, char *buffer, uint32_t capacity)
{
    ByteReader reader;
    byte_reader_init(&reader, text);
    uint32_t length = 0;

    while (length + 1u < capacity) {
        uint8_t ch;
        if (!byte_at(&reader, length, &ch)) break;
        buffer[length++] = (char)ch;
        if (!ch) break;
    }
    buffer[length] = 0;
    return length;
}

static uint32_t copy_guest_wide(uint32_t text, char *buffer, uint32_t capacity)
{
    uint32_t units = 0;

    if (!text || !capacity) {
        if (capacity) buffer[0] = 0;
        return 0;
    }
    WideReader reader;
    wide_reader_init(&reader, text);
    while (units + 1u < capacity) {
        uint16_t ch;
        if (!wide_reader_read(&reader, units, &ch)) break;
        if (!ch) break;
        buffer[units] = ch <= 0x7Fu ? (char)ch : (char)0xFF;
        units++;
    }
    buffer[units] = 0;
    return units;
}

/* Copy the ASCII form into the guest heap so the existing byte parser can
 * return an end pointer in guest address space.  The conversion is capped at
 * WIDE_BUFFER units; a longer number stops at the same boundary as strtod. */
static int parse_wide_integer(uint32_t text, int base, ParsedInteger *parsed)
{
    char buffer[WIDE_BUFFER];
    const uint32_t units = copy_guest_wide(text, buffer, WIDE_BUFFER);
    const uint32_t scratch = wc3_legacy_guest_alloc(units + 1u);
    if (!scratch) {
        parsed->end = text;
        parsed->digits = 0;
        return 0;
    }
    /* The scratch allocation carries units + 1 bytes; copy the ASCII form
     * in one run instead of one volatile guest store per byte. */
    memcpy((void *)(uintptr_t)guest_host_ptr(scratch), buffer, units + 1u);

    *parsed = parse_integer(scratch, base);
    if (parsed->digits) {
        const uint32_t consumed = parsed->end - scratch;
        parsed->end = text + consumed * 2u;
    } else {
        parsed->end = text;
    }
    wc3_legacy_guest_free(scratch);
    return 1;
}

static void h_wcstol(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    ParsedInteger r;

    (void)parse_wide_integer(text, (int)wc3_legacy_arg32(c, 2), &r);
    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);
    if (!r.digits) {
        c->eax = 0;
        return;
    }

    const uint32_t limit = r.negative ? 0x80000000u : 0x7FFFFFFFu;
    if (r.overflow || r.magnitude > limit) {
        c->eax = r.negative ? 0x80000000u : 0x7FFFFFFFu;
        return;
    }
    c->eax = r.negative ? (uint32_t)(-(int64_t)(uint32_t)r.magnitude)
                        : (uint32_t)r.magnitude;
}

static void h_wcstoul(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    ParsedInteger r;

    (void)parse_wide_integer(text, (int)wc3_legacy_arg32(c, 2), &r);
    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);
    if (!r.digits) {
        c->eax = 0;
        return;
    }
    if (r.overflow || r.magnitude > 0xFFFFFFFFull) {
        c->eax = 0xFFFFFFFFu;
        return;
    }
    c->eax = r.negative ? (uint32_t)(0u - r.magnitude) : (uint32_t)r.magnitude;
}

static void h_wcstoll(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    ParsedInteger r;

    (void)parse_wide_integer(text, (int)wc3_legacy_arg32(c, 2), &r);
    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);
    if (!r.digits) {
        set_edx_eax(c, 0u);
        return;
    }

    const uint64_t limit = r.negative ? 0x8000000000000000ull
                                      : 0x7FFFFFFFFFFFFFFFull;
    if (r.overflow || r.magnitude > limit) {
        set_edx_eax(c, r.negative ? 0x8000000000000000ull
                                  : 0x7FFFFFFFFFFFFFFFull);
        return;
    }
    set_edx_eax(c, r.negative ? 0u - r.magnitude : r.magnitude);
}

static void h_wcstoull(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    ParsedInteger r;

    (void)parse_wide_integer(text, (int)wc3_legacy_arg32(c, 2), &r);
    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);
    if (!r.digits) {
        set_edx_eax(c, 0u);
        return;
    }
    if (r.overflow) {
        set_edx_eax(c, UINT64_MAX);
        return;
    }
    set_edx_eax(c, r.negative ? 0u - r.magnitude : r.magnitude);
}

static void h_wcstod(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    char buffer[WIDE_BUFFER];
    char *host_end = NULL;

    const uint32_t units = copy_guest_wide(text, buffer, WIDE_BUFFER);
    const double value = strtod(buffer, &host_end);

    if (endptr && wc3_guest_ok_fast(endptr, 4)) {
        uint32_t consumed = 0;
        if (host_end && host_end >= buffer) {
            const size_t offset = (size_t)(host_end - buffer);
            if (offset > units) consumed = units;
            else consumed = (uint32_t)offset;
        }
        guest_st32(endptr, text + consumed * 2u);
    }
    fpush(c, x87_from_f64(value));
}

static void h_atof(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    char buffer[ATOF_BUFFER];

    copy_guest_text(text, buffer, ATOF_BUFFER);

    /* Host strtod has the same decimal grammar in the C locale and performs
     * correct rounding.  The legacy handler returned zero for every input. */
    const double value = strtod(buffer, NULL);
    fpush(c, x87_from_f64(value));
}

static void h_strtod(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    char buffer[ATOF_BUFFER];
    char *host_end = NULL;

    const uint32_t length = copy_guest_text(text, buffer, ATOF_BUFFER);
    const double value = strtod(buffer, &host_end);

    if (endptr && wc3_guest_ok_fast(endptr, 4)) {
        uint32_t consumed = 0;
        if (host_end && host_end >= buffer) {
            const size_t offset = (size_t)(host_end - buffer);
            if (offset > length) consumed = length;
            else consumed = (uint32_t)offset;
        }
        guest_st32(endptr, text + consumed);
    }

    fpush(c, x87_from_f64(value));
}

static void h_strtol(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    const ParsedInteger r = parse_integer(text, (int)wc3_legacy_arg32(c, 2));

    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);

    if (!r.digits) {
        c->eax = 0;
        return;
    }

    const uint32_t limit = r.negative ? 0x80000000u : 0x7FFFFFFFu;
    if (r.overflow || r.magnitude > limit) {
        c->eax = r.negative ? 0x80000000u : 0x7FFFFFFFu;
        return;
    }
    c->eax = r.negative ? (uint32_t)(-(int64_t)(uint32_t)r.magnitude)
                        : (uint32_t)r.magnitude;
}

static void set_edx_eax(CPU *c, uint64_t value)
{
    c->eax = (uint32_t)value;
    c->edx = (uint32_t)(value >> 32);
}

static void h_strtoll(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    const ParsedInteger r = parse_integer(text, (int)wc3_legacy_arg32(c, 2));

    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);

    if (!r.digits) {
        set_edx_eax(c, 0u);
        return;
    }

    const uint64_t limit = r.negative ? 0x8000000000000000ull
                                      : 0x7FFFFFFFFFFFFFFFull;
    if (r.overflow || r.magnitude > limit) {
        set_edx_eax(c, r.negative ? 0x8000000000000000ull
                                  : 0x7FFFFFFFFFFFFFFFull);
        return;
    }
    set_edx_eax(c, r.negative ? 0u - r.magnitude : r.magnitude);
}

static void h_strtoull(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    const ParsedInteger r = parse_integer(text, (int)wc3_legacy_arg32(c, 2));

    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);

    if (!r.digits) {
        set_edx_eax(c, 0u);
        return;
    }
    if (r.overflow) {
        set_edx_eax(c, UINT64_MAX);
        return;
    }
    set_edx_eax(c, r.negative ? 0u - r.magnitude : r.magnitude);
}

static void h_strtoul(CPU *c)
{
    const uint32_t text = wc3_legacy_arg32(c, 0);
    const uint32_t endptr = wc3_legacy_arg32(c, 1);
    const ParsedInteger r = parse_integer(text, (int)wc3_legacy_arg32(c, 2));

    if (endptr && wc3_guest_ok_fast(endptr, 4))
        guest_st32(endptr, r.end);

    if (!r.digits) {
        c->eax = 0;
        return;
    }
    if (r.overflow || r.magnitude > 0xFFFFFFFFull) {
        c->eax = 0xFFFFFFFFu;
        return;
    }
    c->eax = r.negative ? (uint32_t)(0u - r.magnitude) : (uint32_t)r.magnitude;
}

static void h_wcstombs(CPU *c)
{
    const uint32_t dst = wc3_legacy_arg32(c, 0);
    const uint32_t src = wc3_legacy_arg32(c, 1);
    const uint32_t count = wc3_legacy_arg32(c, 2);

    /* A null destination asks only for the C-locale length.  The count is
     * ignored in that form, matching the CRT. */
    if (!dst) {
        WideReader reader;
        wide_reader_init(&reader, src);
        uint32_t units = 0;
        for (;;) {
            uint16_t wc;
            if (!wide_reader_read(&reader, units, &wc)) {
                c->eax = WIDE_FAIL;
                return;
            }
            if (!wc) {
                c->eax = units;
                return;
            }
            if (wc > 0xFFu) {
                c->eax = WIDE_FAIL;
                return;
            }
            units++;
        }
    }

    WideReader reader;
    wide_reader_init(&reader, src);
    uint32_t dst_window_end = 0;
    int dst_per_byte = 0;
    for (uint32_t i = 0; i < count; i++) {
        uint16_t wc;
        if (!wide_reader_read(&reader, i, &wc)) {
            c->eax = WIDE_FAIL;
            return;
        }
        if (wc > 0xFFu) {
            c->eax = WIDE_FAIL;
            return;
        }
        if (dst > UINT32_MAX - i) {
            c->eax = WIDE_FAIL;
            return;
        }
        const uint32_t dst_at = dst + i;
        if (!dst_per_byte) {
            if (i >= dst_window_end) {
                uint32_t chunk = count - i;
                if (chunk > CONVERT_BYTE_WINDOW)
                    chunk = CONVERT_BYTE_WINDOW;
                if (wc3_guest_ok_fast(dst_at, chunk)) {
                    dst_window_end = i + chunk;
                } else {
                    dst_per_byte = 1;
                    if (!wc3_guest_ok_fast(dst_at, 1u)) {
                        c->eax = WIDE_FAIL;
                        return;
                    }
                }
            }
        } else if (!wc3_guest_ok_fast(dst_at, 1u)) {
            c->eax = WIDE_FAIL;
            return;
        }
        volatile uint8_t *out =
            (volatile uint8_t *)guest_host_ptr(dst_at);
        if (!wc) {
            *out = 0u;
            c->eax = i;
            return;
        }
        *out = (uint8_t)wc;
    }
    c->eax = count;
}

static void h_ismbblead(CPU *c)
{
    /* CP1251 is SBCS; every byte stands alone. */
    (void)c;
    c->eax = 0;
}

static void h_ismbcspace(CPU *c)
{
    const uint8_t ch = (uint8_t)wc3_legacy_arg32(c, 0);
    c->eax = ascii_space(ch) ? 1u : 0u;
}

typedef struct ConvertOverride {
    const char *name;
    void (*impl)(CPU *c);
} ConvertOverride;

static const ConvertOverride g_overrides[] = {
    { "atof", h_atof },
    { "strtol", h_strtol },
    { "strtoul", h_strtoul },
    { "_ismbblead", h_ismbblead },
    { "_ismbcspace", h_ismbcspace },
};

typedef struct ConvertAddition {
    const char *name;
    uint16_t argc;
    void (*impl)(CPU *c);
} ConvertAddition;

static const ConvertAddition g_additions[] = {
    { "strtod", 2, h_strtod },
    { "strtoll", 3, h_strtoll },
    { "strtoull", 3, h_strtoull },
    { "_strtoi64", 3, h_strtoll },
    { "wcstod", 2, h_wcstod },
    { "wcstol", 3, h_wcstol },
    { "wcstoul", 3, h_wcstoul },
    { "wcstoll", 3, h_wcstoll },
    { "wcstoull", 3, h_wcstoull },
    { "wcstombs", 3, h_wcstombs },
};

int msvcr80_convert_install(void)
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
