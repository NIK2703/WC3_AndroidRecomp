/*
 * guest_heap.h - the HLE guest heap used by every HLE allocation.
 *
 * The heap is a fixed guest arena mapped by the caller.  Its layout and
 * locking are private to guest_heap.c; the only outside knowledge is that a
 * returned pointer is the payload address of a block whose header sits
 * immediately before it, which wc3_guest_heap_size() encapsulates.
 *
 * The module takes an `ok` callback instead of calling the HLE range checker
 * directly so the allocator can be linked into a host T0 test.
 */
#ifndef WC3_HLE_ANDROID_GUEST_HEAP_H
#define WC3_HLE_ANDROID_GUEST_HEAP_H

#include <stdint.h>

#include "wc3_debug.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Wc3GuestHeapPort {
    /* True when [addr, addr + size) is mapped guest memory. */
    int (*ok)(uint32_t addr, uint32_t size);
} Wc3GuestHeapPort;

/* Maps nothing: the caller maps the arena and hands it over.  Returns 0 on
 * success and -1 for a bad argument or a second init. */
int      wc3_guest_heap_init(uint32_t base, uint32_t size,
                             const Wc3GuestHeapPort *port);

uint32_t wc3_guest_heap_alloc(uint32_t size);   /* 0 when exhausted */
void     wc3_guest_heap_free(uint32_t addr);    /* ignores junk and double free */
uint32_t wc3_guest_heap_size(uint32_t addr);    /* 0 for junk or a free block */

uint32_t wc3_guest_heap_live(void);             /* allocated payload bytes */
uint32_t wc3_guest_heap_peak(void);
unsigned wc3_guest_heap_depth(void);            /* free blocks in the bins */
uint32_t wc3_guest_heap_free_bytes(void);
uint32_t wc3_guest_heap_largest_free(void);

#if WC3_DEBUG && WC3_DEBUG_MEMORY
/* Walks the whole arena and every bin; returns 0 on the first inconsistency.
 * Unit and device tests only (no output, no call site in release). */
int wc3_guest_heap_check(void);
unsigned long long wc3_guest_heap_alloc_calls(void);
unsigned long long wc3_guest_heap_free_calls(void);
unsigned long long wc3_guest_heap_alloc_steps(void);
unsigned long long wc3_guest_heap_free_steps(void);
#endif

#ifdef __cplusplus
}
#endif

#endif /* WC3_HLE_ANDROID_GUEST_HEAP_H */
