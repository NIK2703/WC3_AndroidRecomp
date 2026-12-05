/*
 * guest_image.h - runtime guest-image address allocation and policy.
 *
 * The fixed layout owns the corpus images.  A module loaded after startup may
 * not use GUEST_IMAGE_GAME or any other static arena: the allocator finds a
 * gap outside the static layout and the window registry, and the caller keeps
 * ownership until the strict PE loader has fully validated the image.
 */
#ifndef WC3_GUEST_IMAGE_H
#define WC3_GUEST_IMAGE_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Return 1 when the optional image has an execution backend in this build.
 * On success, *preferred_base is 0 for a dynamically placed image or the
 * canonical guest base of a lifted image.  The table is deliberately empty
 * until a plugin is actually lifted (docs/MILES_OPTIONAL_PLUGIN_LOAD_PLAN.md,
 * MP-6); a name alone never authorises mapping or DllMain. */
int wc3_guest_image_rule(const char *leaf, uint32_t *preferred_base,
                         int *relocate);

/* Allocate [base, base+span) in the guest window outside the static layout,
 * low memory and every registered window range.  The range is mapped RW and
 * zero-filled, but it is not yet visible to the guest pointer validators.
 * Returns 0 on success, -1 in identity mode or when no gap exists. */
int wc3_guest_image_alloc(uint32_t requested, uint32_t alignment,
                          uint32_t *base, uint32_t *span);

/* Undo a failed allocation.  Never call this for a published image. */
void wc3_guest_image_free(uint32_t base, uint32_t span);

/* Publish a fully loaded image to both guest pointer validators.  The range
 * stays mapped for the life of the process. */
void wc3_guest_image_commit(uint32_t base, uint32_t span);

#ifdef __cplusplus
}
#endif

#endif /* WC3_GUEST_IMAGE_H */
