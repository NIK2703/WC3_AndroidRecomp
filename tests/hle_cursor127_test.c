/*
 * hle_cursor127_test.c - T0 contract for the optional cursor suppression.
 *
 * The product wrapper does not touch the guest's data: it recognises a cursor
 * draw by the sequence "resolve an image by name, then submit that image" and
 * drops exactly that one submission by zeroing the draw target (EDX) at the
 * real submission function.  Everything else must keep running - the registry
 * lookup, the sprite reset and the sprite's registration in the frame cell -
 * or the next UI frame dereferences an empty sprite.
 *
 * The state machine is tiny and every wrong branch was already seen on the
 * device, so the test pins exactly those:
 *   - a submission not preceded by a lookup is never touched;
 *   - the submission after the "Cursor" lookup is dropped, the next one is
 *     not (the mark is consumed by the exchange, not left armed);
 *   - ANY other resolved name clears the mark: "MinimapIndicator" and friends
 *     are minimap sprites, and arming on them (or failing to clear on them)
 *     turned the loading screen black;
 *   - the lookup value in EAX is irrelevant (it arrives through a deferred
 *     tail after the wrapper returns), so the wrapper must not use it;
 *   - with WC3_HIDE_CURSOR unset (or "0", or "10") nothing is suppressed and
 *     no register is clobbered.
 *
 * The launch setting is latched once per process, so the same binary is run
 * in several modes: hide, visible, zero, malformed.  The mode is argv[1].
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>

#include "host.h"
#include "wc3_debug.h"

#define GUEST_BASE  0x20000000u
#define GUEST_SIZE  0x00010000u
#define STACK_LOW   0x20000100u

/* Guest VAs of the image names the game resolves.  GVA() is identity on both
 * shipped targets, so the wrapper compares the raw VA. */
#define NAME_CURSOR  0x6FAA9C1Cu  /* "Cursor" - the only cursor image */
#define NAME_MINIMAP 0x6FAC03D0u  /* "MinimapIndicator" - must not match */
#define NAME_TARGET  0x6FABB838u  /* "TargetPointConfirm" - must not match */

extern void __wrap_L_6F342220(CPU *c);
extern void __wrap_L_6F1A47B0(CPU *c);

/* The wrapper reads the guest through cpu.h; identity mode needs the base. */
uintptr_t g_guest_host_base;

/* What the real lifted bodies receive. */
static uint32_t g_real_lookup_calls;
static uint32_t g_real_submit_calls;
static uint32_t g_submit_target;
static uint32_t g_submit_marker_ok;

/* The real bodies are stubbed: the test only observes what the wrapper hands
 * them.  The lookup stub returns a value that matches nothing, so a wrapper
 * that (wrongly) inspects EAX instead of the name VA fails the next assert. */
void __real_L_6F342220(CPU *c)
{
    g_real_lookup_calls++;
    c->eax = 0xDEAD0000u | (g_real_lookup_calls & 0xFFFFu);
}

void __real_L_6F1A47B0(CPU *c)
{
    g_real_submit_calls++;
    g_submit_target = c->edx;
    /* The sprite must still be reset and the frame cell updated: probe the
     * fact that the real body ran by leaving the target readable. */
    g_submit_marker_ok = 1u;
}

static int fail(const char *message)
{
    fprintf(stderr, "hle_cursor127: %s\n", message);
    return 1;
}

/* ---------------------------------------------------------------- */
/* Call helpers                                                      */
/* ---------------------------------------------------------------- */

static CPU g_cpu;

static void resolve(uint32_t name)
{
    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.esp = STACK_LOW;
    g_cpu.ecx = name;
    g_cpu.eax = 0xAAAAAAAAu;
    __wrap_L_6F342220(&g_cpu);
    /* The name arrives in ECX and the wrapper must not overwrite it: the
     * lifted caller still owns that register afterwards. */
    if (g_cpu.ecx != name) {
        fprintf(stderr, "hle_cursor127: resolve clobbered ecx (%08x)\n",
                g_cpu.ecx);
        exit(1);
    }
}

static uint32_t submit(uint32_t target)
{
    memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.esp = STACK_LOW;
    g_cpu.edx = target;
    g_cpu.eax = 0x12345678u;
    g_cpu.ecx = 0x9ABCDEF0u;
    g_submit_target = 0xFFFFFFFFu;
    g_submit_marker_ok = 0u;
    __wrap_L_6F1A47B0(&g_cpu);

    /* The other registers belong to the lifted caller. */
    if (g_cpu.eax != 0x12345678u || g_cpu.ecx != 0x9ABCDEF0u) {
        fprintf(stderr, "hle_cursor127: submit clobbered eax/ecx\n");
        exit(1);
    }
    return g_submit_target;
}

static int expect_target(uint32_t got, uint32_t want, const char *what)
{
    if (got != want) {
        fprintf(stderr, "hle_cursor127: %s: real submit saw %08x, want %08x\n",
                what, got, want);
        return 0;
    }
    if (!g_submit_marker_ok) {
        fprintf(stderr, "hle_cursor127: %s: real submit did not run\n", what);
        return 0;
    }
    return 1;
}

/* ---------------------------------------------------------------- */
/* The option is on: the documented suppression sequence             */
/* ---------------------------------------------------------------- */

static int run_hidden(void)
{
    /* 1. No lookup before the submission: nothing is dropped. */
    if (!expect_target(submit(0x000000ABu), 0x000000ABu,
                       "submit without lookup"))
        return 1;

    /* 2. Exactly one submission follows the cursor lookup. */
    resolve(NAME_CURSOR);
    if (!expect_target(submit(0x00001000u), 0x00000000u,
                       "cursor submission is dropped"))
        return 1;
    if (!expect_target(submit(0x00001001u), 0x00001001u,
                       "the mark is not sticky"))
        return 1;

    /* 3. A non-cursor name clears the mark.  Failing this dropped unrelated
     *    sprites, which is what turned the loading screen black. */
    resolve(NAME_MINIMAP);
    if (!expect_target(submit(0x00002000u), 0x00002000u,
                       "a minimap name must clear the mark"))
        return 1;

    /* 4. Cursor lookup followed by another lookup: the clear happens first,
     *    so the following submission is untouched. */
    resolve(NAME_CURSOR);
    resolve(NAME_TARGET);
    if (!expect_target(submit(0x00003000u), 0x00003000u,
                       "a later lookup must clear the earlier cursor mark"))
        return 1;

    /* 5. Two cursor lookups in a row still suppress one submission: the mark
     *    is a flag, not a counter. */
    resolve(NAME_CURSOR);
    resolve(NAME_CURSOR);
    if (!expect_target(submit(0x00004000u), 0x00000000u,
                       "double lookup suppresses one submission"))
        return 1;
    if (!expect_target(submit(0x00004001u), 0x00004001u,
                       "double lookup leaves no second mark"))
        return 1;

    /* 6. A garbage or null name must not be dereferenced and must not match. */
    resolve(0u);
    resolve(0xFFFFFFFFu);
    if (!expect_target(submit(0x00005000u), 0x00005000u,
                       "an unreadable name must not arm the mark"))
        return 1;

    /* 7. The real bodies ran for every call: only the draw target changes. */
    if (g_real_lookup_calls != 8u || g_real_submit_calls != 8u) {
        fprintf(stderr,
                "hle_cursor127: real calls lookup=%u submit=%u (want 8/8)\n",
                g_real_lookup_calls, g_real_submit_calls);
        return 1;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* The option is off                                                 */
/* ---------------------------------------------------------------- */

static int run_visible(void)
{
    /* A cursor lookup does not arm anything while the option is off. */
    resolve(NAME_CURSOR);
    if (!expect_target(submit(0x00001000u), 0x00001000u,
                       "visible: cursor submission passes through"))
        return 1;

    if (!expect_target(submit(0x00001001u), 0x00001001u,
                       "visible: second submission passes through"))
        return 1;

    /* Non-cursor names and garbage go through the same path. */
    resolve(NAME_MINIMAP);
    resolve(0xFFFFFFFFu);
    if (!expect_target(submit(0x00002000u), 0x00002000u,
                       "visible: other names pass through"))
        return 1;

    if (g_real_lookup_calls != 3u || g_real_submit_calls != 3u) {
        fprintf(stderr,
                "hle_cursor127: real calls lookup=%u submit=%u (want 3/3)\n",
                g_real_lookup_calls, g_real_submit_calls);
        return 1;
    }
    return 0;
}

/* The product link checks this marker to prove the wrapper is present. */
static int marker_ok(void)
{
    extern const char wc3_cursor127_build_marker[];
    if (strcmp(wc3_cursor127_build_marker, "WC3_HIDE_CURSOR") != 0) {
        fprintf(stderr, "hle_cursor127: build marker is '%s'\n",
                wc3_cursor127_build_marker);
        return 0;
    }
    return 1;
}

int main(int argc, char **argv)
{
    void *mem = mmap((void *)(uintptr_t)GUEST_BASE, GUEST_SIZE,
                     PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mem == MAP_FAILED) {
        fprintf(stderr, "hle_cursor127: cannot map the guest window\n");
        return 2;
    }
    g_guest_host_base = 0;   /* identity mode: guest VA == host VA */

    const char *mode = argc > 1 ? argv[1] : "hide";
    if (!strcmp(mode, "hide")) {
        if (setenv("WC3_HIDE_CURSOR", "1", 1) != 0) return fail("setenv hide");
    } else if (!strcmp(mode, "visible")) {
        unsetenv("WC3_HIDE_CURSOR");
    } else if (!strcmp(mode, "zero")) {
        if (setenv("WC3_HIDE_CURSOR", "0", 1) != 0) return fail("setenv zero");
    } else if (!strcmp(mode, "malformed")) {
        if (setenv("WC3_HIDE_CURSOR", "10", 1) != 0)
            return fail("setenv malformed");
    } else {
        return fail("unknown mode (want hide|visible|zero|malformed)");
    }

    if (!marker_ok()) return 1;

    int rc = strcmp(mode, "hide") == 0 ? run_hidden() : run_visible();
    if (rc != 0) return rc;

    printf("hle_cursor127: ok (%s)\n", mode);
    return 0;
}
