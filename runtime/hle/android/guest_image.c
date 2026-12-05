/*
 * guest_image.c - dynamic guest VA placement for optional PE images.
 *
 * The first fit starts at the main guest stack base, which is the end of the
 * DXVK low-memory placement window.  Every static layout range is excluded
 * even when it has not been mapped yet, because a later VirtualAlloc or image
 * load would otherwise collide with a range that only looked free.
 *
 * No host lock is held here except the window registry's own lock.  DllMain
 * and dispatch happen after the allocation and outside every loader lock.
 */
#define _GNU_SOURCE 1

#include "guest_image.h"

#include "guest_layout.h"
#include "guest_memory.h"
#include "guest_window.h"
#include "hle_android.h"
#include "host.h"
#include "wc3_debug.h"
#include "wc3_lowmem.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>

#if WC3_DEBUG && WC3_DEBUG_MEMORY
#define GI_LOG(...) fprintf(stderr, __VA_ARGS__)
#else
#define GI_LOG(...) ((void)0)
#endif

#define GI_ALIGN_MIN 0x10000u
#define GI_MAX_IMAGE 0x04000000u

/* Optional images with a real execution backend.  This is the single policy
 * gate: an unknown Miles plug-in is never mapped, never entered, and never
 * published as a provider.  MP-6 adds a rule only together with the lifted
 * corpus and its canonical base; MP-7 is required before a dynamic base may
 * host lifted code. */
typedef struct {
    const char *leaf;
    uint32_t preferred_base; /* 0: allocator chooses */
    int relocate;
} GuestImageRule;

static const GuestImageRule g_optional_rules[] = {
    /* Empty by design.  See docs/MILES_OPTIONAL_PLUGIN_LOAD_PLAN.md. */
    { NULL, 0, 0 },
};

int wc3_guest_image_rule(const char *leaf, uint32_t *preferred_base,
                         int *relocate)
{
    if (!leaf || !preferred_base || !relocate) return 0;
    for (size_t i = 0; i < sizeof g_optional_rules / sizeof g_optional_rules[0];
         i++) {
        if (g_optional_rules[i].leaf &&
            !strcasecmp(leaf, g_optional_rules[i].leaf)) {
            *preferred_base = g_optional_rules[i].preferred_base;
            *relocate = g_optional_rules[i].relocate;
            return 1;
        }
    }
    return 0;
}

int wc3_guest_image_alloc(uint32_t requested, uint32_t alignment,
                          uint32_t *base, uint32_t *span)
{
    if (!base || !span || !requested || requested > GI_MAX_IMAGE) return -1;
    *base = 0;
    *span = 0;

    if (!wc3_guest_window_active() || !wc3_guest_window_aligned()) {
        GI_LOG("[img] dynamic image allocation requires the aligned guest window\n");
        return -1;
    }

    size_t page = wc3_guest_window_host_page_size();
    if (page < 4096u) page = 4096u;
    uint32_t align = alignment ? alignment : GI_ALIGN_MIN;
    if (align < GI_ALIGN_MIN) align = GI_ALIGN_MIN;
    if (align < page) align = (uint32_t)page;
    if ((align & (align - 1u)) != 0u || align > GI_MAX_IMAGE) return -1;

    uint64_t span64 = ((uint64_t)requested + align - 1u) & ~(uint64_t)(align - 1u);
    if (span64 < requested || span64 > 0xFFFFFFFFull) return -1;
    uint32_t want = (uint32_t)span64;
    /* The window registry stores hi as uint32_t; a range ending exactly at
     * 4 GiB would wrap.  Keep the last 64 KiB unusable. */
    if ((uint64_t)GUEST_STACK_BASE + want >= 0x100000000ull) return -1;

    uint32_t addr = (uint32_t)(((uint64_t)GUEST_STACK_BASE + align - 1u) &
                               ~(uint64_t)(align - 1u));
    if (addr < GUEST_STACK_BASE) {
        if ((uint64_t)addr + align > 0xFFFFFFFFull) return -1;
        addr += align;
    }
    while ((uint64_t)addr + want < 0x100000000ull) {
        int lowmem = addr < WC3_LOWMEM_END &&
                     (uint64_t)addr + want > WC3_LOWMEM_BEGIN;
        if (!lowmem && !hle_android_static_guest_range(addr, want) &&
            wc3_guest_window_map(addr, want) == 0) {
            void *host = wc3_guest_window_host_ptr(addr);
            if (!host) {
                wc3_guest_window_release(addr, want);
                return -1;
            }
            memset(host, 0, want);
            *base = addr;
            *span = want;
            GI_LOG("[img] dynamic image reserved at %08X (%X bytes)\n",
                   addr, want);
            return 0;
        }
        if (addr > 0xFFFFFFFFu - align) break;
        addr += align;
    }
    GI_LOG("[img] no free guest gap for %X bytes\n", requested);
    return -1;
}

void wc3_guest_image_free(uint32_t base, uint32_t span)
{
    if (!base || !span) return;
    wc3_guest_window_release(base, span);
}

void wc3_guest_image_commit(uint32_t base, uint32_t span)
{
    if (!base || !span) return;
    guest_range_add(base, span);
    wc3_guest_range_add(base, span);
}
