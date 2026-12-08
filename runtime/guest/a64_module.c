/*
 * a64_module.c - immutable full-corpus A64 module table.
 *
 * The generated table is the only product source of A64 entries.  A module is
 * accepted only when the linked entry count equals the corpus count and every
 * entry is inside its image range.  There is no C fallback: an unknown VA is
 * an error for the caller (and fatal in the product dispatcher).
 */
#include "a64_module.h"

static Wc3A64ModuleDesc g_modules[WC3_A64_MODULE_MAX];
static size_t g_module_count;

void wc3_a64_module_reset(void)
{
    for (size_t i = 0; i < g_module_count; ++i) {
        g_modules[i] = (Wc3A64ModuleDesc){0};
    }
    g_module_count = 0u;
}

size_t wc3_a64_module_count(void)
{
    return g_module_count;
}

const Wc3A64ModuleDesc *wc3_a64_module_at(size_t index)
{
    return index < g_module_count ? &g_modules[index] : NULL;
}

static int module_ranges_overlap(const Wc3A64ModuleDesc *a,
                                 const Wc3A64ModuleDesc *b)
{
    return a->image_base < b->image_limit &&
           b->image_base < a->image_limit;
}

int wc3_a64_module_install(const Wc3A64ModuleDesc *desc)
{
    if (desc == NULL || desc->entries == NULL) {
        return -1;
    }
    if (desc->count == 0u || desc->expected_count != desc->count) {
        return -1;
    }
    if (desc->image_base >= desc->image_limit || desc->id == 0u ||
        desc->reserved != 0u) {
        return -1;
    }
    if (g_module_count >= WC3_A64_MODULE_MAX) {
        return -1;
    }

    const Wc3A64Entry *entries = desc->entries;
    for (uint32_t i = 0; i < desc->count; ++i) {
        if (entries[i].fn == NULL) {
            return -1;
        }
        if (entries[i].va < desc->image_base ||
            entries[i].va >= desc->image_limit) {
            return -1;
        }
        if (i != 0u && entries[i].va <= entries[i - 1u].va) {
            return -1;
        }
    }

    for (size_t i = 0; i < g_module_count; ++i) {
        const Wc3A64ModuleDesc *other = &g_modules[i];
        if (other->id == desc->id ||
            module_ranges_overlap(other, desc)) {
            return -1;
        }
    }

    g_modules[g_module_count++] = *desc;
    return 0;
}

const Wc3A64Entry *wc3_a64_module_lookup(uint32_t va)
{
    for (size_t i = 0; i < g_module_count; ++i) {
        const Wc3A64ModuleDesc *mod = &g_modules[i];
        if (va < mod->image_base || va >= mod->image_limit) {
            continue;
        }

        uint32_t lo = 0u;
        uint32_t hi = mod->count;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2u;
            if (mod->entries[mid].va < va) {
                lo = mid + 1u;
            } else {
                hi = mid;
            }
        }
        if (lo < mod->count && mod->entries[lo].va == va) {
            return &mod->entries[lo];
        }
        return NULL;
    }
    return NULL;
}

int wc3_a64_module_contains(uint32_t va)
{
    return wc3_a64_module_lookup(va) != NULL;
}
