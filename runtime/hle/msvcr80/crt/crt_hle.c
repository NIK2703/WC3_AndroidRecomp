/*
 * crt_hle.c - target-side MSVCR80 CRT runtime helpers.
 *
 * _vacopy is the x86 va_list copy helper.  On Windows the guest va_list is a
 * 32-bit pointer to the next argument, so the operation is a single 32-bit
 * store: MSVCR120's body is
 *
 *     mov eax,[esp+4]      ; destination va_list *
 *     mov ecx,[esp+8]      ; source va_list
 *     mov [eax],ecx
 *     ret
 *
 * and leaves EAX equal to the destination pointer.  The handler performs the
 * same store through the guest range check.  An unmapped destination is
 * ignored instead of faulting the host; the guest pointer is still left in
 * EAX, matching the register state of the measured body.
 *
 * abort and _wassert are the fatal runtime-control rows.  MSVCR120's default
 * abort path terminates with exit code 3; _wassert reports the failed
 * expression, file and line, then terminates the same way.  The report text is
 * diagnostic-only and guarded by WC3_DEBUG_HLE; the release artifact keeps the
 * termination.
 *
 * setlocale is the C-locale-only implementation: the target has no locale
 * data, so "" and "C"/"POSIX" select the C locale and any other name fails.
 */
#include "crt_hle.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "hle_bridge.h"
#include "guest_memory.h"
#include "wc3_crash.h"
#include "wc3_debug.h"

static void h_vacopy(CPU *c)
{
    const uint32_t destination = wc3_legacy_arg32(c, 0u);
    const uint32_t source = wc3_legacy_arg32(c, 1u);

    if (destination && wc3_guest_ok_fast(destination, 4u))
        *(volatile uint32_t *)(uintptr_t)guest_host_ptr(destination) = source;

    c->eax = destination;
}

/* Copy a bounded guest C string.  Returns 0 when the first byte is not mapped;
 * a truncated but mapped string is returned as-is and the caller decides
 * whether it is a supported name. */
static int read_c_string(uint32_t address, char *buffer, size_t capacity)
{
    size_t i = 0;

    if (!buffer || !capacity) return 0;
    buffer[0] = '\0';
    if (!address) return 0;
    while (i + 1u < capacity) {
        if (address > UINT32_MAX - (uint32_t)i) break;
        const uint32_t at = address + (uint32_t)i;
        uint32_t chunk = (uint32_t)(capacity - 1u - i);
        if (chunk > 64u) chunk = 64u;
        const uint64_t room = 0x100000000ull - (uint64_t)at;
        if ((uint64_t)chunk > room) chunk = (uint32_t)room;
        if (chunk == 0u) break;

        if (wc3_guest_ok_fast(at, chunk)) {
            const volatile uint8_t *source =
                (const volatile uint8_t *)(uintptr_t)guest_host_ptr(at);
            for (uint32_t j = 0; j < chunk; j++) {
                const char ch = (char)source[j];
                buffer[i++] = ch;
                if (!ch) return 1;
            }
        } else {
            /* A chunk ending in an unmapped byte keeps the old byte-level
             * result: walk it one byte at a time. */
            for (uint32_t j = 0; j < chunk; j++) {
                const uint32_t byte_address = at + j;
                if (!wc3_guest_ok_fast(byte_address, 1u)) return 0;
                const char ch = (char)guest_ld8(byte_address);
                buffer[i++] = ch;
                if (!ch) return 1;
            }
        }
    }
    buffer[i] = '\0';
    return 1;
}

static void copy_wide_text(uint32_t address, char *buffer, size_t capacity)
{
    size_t i = 0;

    if (!buffer || !capacity) return;
    if (!address) {
        buffer[0] = '\0';
        return;
    }
    while (i + 1u < capacity) {
        const uint32_t unit_address = address + (uint32_t)(i * 2u);
        if (!wc3_guest_ok_fast(unit_address, 2u)) break;
        const uint32_t unit =
            *(const volatile uint16_t *)(uintptr_t)guest_host_ptr(
                unit_address);
        if (!unit) break;
        buffer[i++] = (unit >= 0x20u && unit < 0x7Fu) ? (char)unit : '?';
    }
    buffer[i] = '\0';
}

/* MSVCR120 abort() terminates through _exit(3) in the default configuration.
 * The guest cannot unwind further, so neither can the host. */
static void h_abort(CPU *c)
{
    (void)c;
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[hle] abort()\n");
    fflush(stderr);
#endif
    wc3_crash_emit("abort", 3, NULL, 0);
    _Exit(3);
}

/* _wassert reports the failed expression, source file and line before the CRT
 * terminates.  Release keeps the text in the fatal crash report; the HLE tag
 * only controls the immediate stderr copy. */
static void h_wassert(CPU *c)
{
    char expression[128];
    char file[128];
    const unsigned line = wc3_legacy_arg32(c, 2u);

    copy_wide_text(wc3_legacy_arg32(c, 0u), expression, sizeof expression);
    copy_wide_text(wc3_legacy_arg32(c, 1u), file, sizeof file);
    wc3_crash_note_assert(expression, file, line);
#if WC3_DEBUG && WC3_DEBUG_HLE
    fprintf(stderr, "[hle] assertion failed: %s, file %s, line %u\n",
            expression, file, line);
    fflush(stderr);
#endif
    wc3_crash_emit("assertion", 3, NULL, 0);
    _Exit(3);
}

enum {
    CRT_LC_ALL = 0,
    CRT_LC_COLLATE = 1,
    CRT_LC_CTYPE = 2,
    CRT_LC_MONETARY = 3,
    CRT_LC_NUMERIC = 4,
    CRT_LC_TIME = 5
};

/* The only locale the target carries is the C locale.  The returned pointer
 * must be a guest address, so allocate the two-byte name once. */
static uint32_t c_locale_name(void)
{
    static uint32_t name;

    if (!name) {
        name = wc3_legacy_guest_alloc0(2u);
        if (name) {
            volatile uint8_t *out =
                (volatile uint8_t *)(uintptr_t)guest_host_ptr(name);
            out[0] = (uint8_t)'C';
            out[1] = 0u;
        }
    }
    return name;
}

/* setlocale(category, locale): NULL queries the current locale, "" selects the
 * environment default (C on the target), and "C"/"POSIX" select the C locale.
 * Any other name has no data in this build and fails with NULL. */
static void h_setlocale(CPU *c)
{
    const uint32_t category = wc3_legacy_arg32(c, 0u);
    const uint32_t locale = wc3_legacy_arg32(c, 1u);

    if (category > CRT_LC_TIME) {
        c->eax = 0;
        return;
    }
    if (!locale) {
        c->eax = c_locale_name();
        return;
    }

    char name[32];
    if (!read_c_string(locale, name, sizeof name)) {
        c->eax = 0;
        return;
    }
    if (name[0] == '\0' || strcmp(name, "C") == 0 ||
        strcmp(name, "POSIX") == 0) {
        c->eax = c_locale_name();
        return;
    }
    c->eax = 0;
}

static const struct {
    const char *name;
    uint16_t argc;
    void (*impl)(CPU *c);
} g_additions[] = {
    { "_vacopy", 2u, h_vacopy },
    { "abort", 0u, h_abort },
    { "_wassert", 3u, h_wassert },
    { "setlocale", 2u, h_setlocale },
};

int wc3_hle_msvcr80_crt_install(void)
{
    for (unsigned i = 0; i < sizeof g_additions / sizeof g_additions[0]; i++) {
        if (wc3_legacy_hle_add("MSVCR80.dll", g_additions[i].name,
                               (int)g_additions[i].argc, 1,
                               g_additions[i].impl) != 0)
            return -1;
    }
    return (int)(sizeof g_additions / sizeof g_additions[0]);
}
