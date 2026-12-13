/* Fixed low-address guest mappings. See host.h.
 *
 * Range ownership lives in runtime/guest/guest_memory.c.  This file only maps
 * and unmaps the fixed arenas and publishes a committed range to the one
 * target registry; it must not keep a second range table or page index. */
#include "host.h"
#include "guest_window.h"
#include "guest_memory.h"
#include "wc3_debug.h"
#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

void *guest_map(uint32_t base, uint32_t size) {
    void *p = VirtualAlloc((void *)(uintptr_t)base, size,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) fprintf(stderr, "[mem] VirtualAlloc(%08X, %X) failed: %lu\n",
                    base, size, (unsigned long)GetLastError());
    return p;
}
void guest_unmap(uint32_t base, uint32_t size) {
    (void)size;
    if (base) VirtualFree((void *)(uintptr_t)base, 0, MEM_RELEASE);
}
int guest_commit(uint32_t base, uint32_t size) {
    if (!VirtualAlloc((void *)(uintptr_t)base, size, MEM_COMMIT, PAGE_READWRITE))
        return 0;
    wc3_guest_range_add(base, size);
    return 1;
}
#else
#include <sys/mman.h>
#include <unistd.h>
#include <errno.h>

#ifndef MADV_DONTNEED
#define MADV_DONTNEED 4
#endif

/* Which existing mapping is in the way.  A bare EEXIST from
 * MAP_FIXED_NOREPLACE says nothing, and the answer differs between a shell
 * process (where the whole low address space is empty) and an app process
 * (where the runtime has already placed something there), which is exactly the
 * difference that made the guest fail to start inside the APK. */
void guest_describe_conflict(uint32_t base, uint32_t size) {
#if WC3_DEBUG && WC3_DEBUG_MEMORY
    FILE *f = fopen("/proc/self/maps", "r");
    if (!f) return;
    char line[512];
    uint64_t lo = base, hi = (uint64_t)base + size;
    while (fgets(line, sizeof line, f)) {
        unsigned long a = 0, b = 0;
        if (sscanf(line, "%lx-%lx", &a, &b) != 2) continue;
        if (b <= lo || a >= hi) continue;
        fprintf(stderr, "[mem]   occupied: %s", line);
    }
    fclose(f);
#else
    (void)base;
    (void)size;
#endif
}

/* VirtualAlloc makes every fresh MEM_COMMIT visible as zero-filled memory.
 * The guest window is one long-lived anonymous mapping, so mapping a range
 * only changes its protection: pages that were used and released earlier still
 * hold their old bytes.  The Warden unpacker relies on the zero fill - its
 * terminal 2-byte span at RVA 0x3078 would otherwise inherit the next two
 * stale bytes and turn the export RVA 0x2532 into 0x00082532.
 *
 * MADV_DONTNEED keeps the zero fill lazy for the large Storm buffers.  It is
 * only used for page-aligned requests so it cannot clear a neighbouring range;
 * the memset fallback covers everything else. */
static void guest_zero_fresh(uint32_t base, uint32_t size)
{
    if (!size) return;
    long ps = sysconf(_SC_PAGESIZE);
    size_t page = ps > 0 ? (size_t)ps : 4096u;
    uint64_t mask = (uint64_t)page - 1u;
    if (((uint64_t)base & mask) == 0 && ((uint64_t)size & mask) == 0) {
        if (madvise(guest_host_ptr(base), size, MADV_DONTNEED) == 0)
            return;
    }
    memset(guest_host_ptr(base), 0, size);
}

void *guest_map(uint32_t base, uint32_t size) {
    if (wc3_guest_window_init() != 0) {
        fprintf(stderr, "[mem] guest window init failed; map %08X+%X refused\n",
                base, size);
        return NULL;
    }
    if (wc3_guest_window_active()) {
        if (wc3_guest_window_map(base, size) != 0) {
            fprintf(stderr, "[mem] guest window map %08X+%X failed\n",
                    base, size);
            return NULL;
        }
        guest_zero_fresh(base, size);
        return guest_host_ptr(base);
    }

    void *want = (void *)(uintptr_t)base;
    void *p = mmap(want, size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (p == MAP_FAILED) {
        fprintf(stderr, "[mem] mmap(%08X, %X) failed: %s\n", base, size, strerror(errno));
        guest_describe_conflict(base, size);
        return NULL;
    }
    if (p != want) {
        fprintf(stderr, "[mem] mmap(%08X) landed at %p\n", base, p);
        munmap(p, size);
        return NULL;
    }
    return p;
}
void guest_unmap(uint32_t base, uint32_t size) {
    if (!base) return;
    if (wc3_guest_window_active()) {
        (void)wc3_guest_window_release(base, size);
        return;
    }
    munmap((void *)(uintptr_t)base, size);
}
/* Commit a reserved range: Windows spells this MEM_COMMIT, POSIX spells it
 * mprotect.  It is not a no-op even though guest_map() maps RW, because the
 * D3D9 bridge reserves its 32-bit staging arena with PROT_NONE and commits it
 * a page at a time as locks come in - a no-op here left every lock pointing at
 * an inaccessible page and the guest died on the first LockRect. */
int guest_commit(uint32_t base, uint32_t size) {
    if (!base || !size) return 0;
    if (wc3_guest_window_active()) {
        if (wc3_guest_window_commit(base, size) != 0) return 0;
        wc3_guest_range_add(base, size);
        return 1;
    }
    if (mprotect((void *)(uintptr_t)base, size, PROT_READ | PROT_WRITE) != 0)
        return 0;
    wc3_guest_range_add(base, size);
    return 1;
}
#endif
