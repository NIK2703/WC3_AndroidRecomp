/* Guest CRITICAL_SECTION table (CP-3).
 *
 * The mapping lives in a side table rather than in the guest's 24 bytes: the
 * guest owns that memory, and writing a host pointer into it would break as
 * soon as the CRT initialises the structure itself.
 *
 * Shape:
 *   - 1024 direct-mapped buckets, entries published once and never freed.
 *     The fast path is one acquire load, one pointer compare, and at most a
 *     couple of chain steps; it takes no host lock, so Enter/Leave on
 *     different objects never serialise on each other.
 *   - Creation takes a short global lock (nine instructions of bookkeeping,
 *     no guest code, no wait), re-checks the chain because two threads may
 *     race on the same address, and publishes the entry with a release store.
 *     A reader that misses a concurrently published entry falls into the same
 *     slow path and finds it there.
 *   - Entries are never removed.  DeleteCriticalSection is a no-op on the host
 *     side (as on Windows it only releases the object's resources), so an
 *     entry can only ever be reused for the same guest address.  That also
 *     means a lookup can never dereference freed memory, which the old
 *     malloc/free-per-address table could not guarantee against a racing
 *     LeaveCriticalSection.
 *   - If allocation fails, every caller shares one recursive fallback mutex.
 *     Mutual exclusion is preserved at the cost of serialisation; the guest
 *     never sees a no-op lock.
 */
#include "cs_table.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>

#define CS_BUCKETS 1024u
#define CS_MAX_ENTRIES 4096u

_Static_assert((CS_BUCKETS & (CS_BUCKETS - 1u)) == 0u,
               "CS_BUCKETS must be a power of two");
_Static_assert(CS_BUCKETS == 1024u, "cs_bucket() shifts by 32 - 10");

typedef struct CsEntry {
    struct CsEntry *next;   /* published once, before the entry is linked */
    uint32_t addr;
    pthread_mutex_t m;      /* recursive, owned by the entry */
} CsEntry;

static CsEntry *g_cs_buckets[CS_BUCKETS];
static uint32_t g_cs_entries;
static pthread_mutex_t g_cs_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_once_t g_cs_fallback_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t g_cs_fallback;

static uint32_t cs_bucket(uint32_t addr)
{
    /* Multiplicative hash on the top bits: guest critical sections are at
     * least 4-byte aligned, so the address's low bits carry little entropy and
     * the high bits of the product spread the real addresses over the table. */
    return (uint32_t)(((addr >> 2) * 2654435761u) >> 22);
}

static void cs_fallback_init(void)
{
    pthread_mutexattr_t a;
    if (pthread_mutexattr_init(&a) == 0) {
        (void)pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
        (void)pthread_mutex_init(&g_cs_fallback, &a);
        pthread_mutexattr_destroy(&a);
    } else {
        (void)pthread_mutex_init(&g_cs_fallback, NULL);
    }
}

static pthread_mutex_t *cs_fallback(void)
{
    (void)pthread_once(&g_cs_fallback_once, cs_fallback_init);
    return &g_cs_fallback;
}

static pthread_mutex_t *cs_find(uint32_t addr)
{
    uint32_t b = cs_bucket(addr);
    CsEntry *e = __atomic_load_n(&g_cs_buckets[b], __ATOMIC_ACQUIRE);
    while (e) {
        if (e->addr == addr) return &e->m;
        e = __atomic_load_n(&e->next, __ATOMIC_ACQUIRE);
    }
    return NULL;
}

pthread_mutex_t *wc3_cs_get(uint32_t addr, int create)
{
    if (!addr) return NULL;

    pthread_mutex_t *m = cs_find(addr);
    if (m || !create) return m;

    (void)pthread_mutex_lock(&g_cs_lock);
    m = cs_find(addr);              /* another thread may have published it */
    if (!m && g_cs_entries < CS_MAX_ENTRIES) {
        CsEntry *e = (CsEntry *)calloc(1, sizeof *e);
        if (e) {
            pthread_mutexattr_t a;
            int ok = 0;
            e->addr = addr;
            if (pthread_mutexattr_init(&a) == 0) {
                (void)pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
                ok = pthread_mutex_init(&e->m, &a) == 0;
                pthread_mutexattr_destroy(&a);
            }
            if (ok) {
                uint32_t b = cs_bucket(addr);
                e->next = __atomic_load_n(&g_cs_buckets[b], __ATOMIC_RELAXED);
                __atomic_store_n(&g_cs_buckets[b], e, __ATOMIC_RELEASE);
                g_cs_entries++;
                m = &e->m;
            } else {
                free(e);
            }
        }
    }
    pthread_mutex_unlock(&g_cs_lock);
    return m ? m : cs_fallback();
}

#if defined(WC3_CS_TABLE_TEST)
void wc3_cs_reset(void)
{
    (void)pthread_mutex_lock(&g_cs_lock);
    for (uint32_t b = 0; b < CS_BUCKETS; b++) {
        CsEntry *e = g_cs_buckets[b];
        g_cs_buckets[b] = NULL;
        while (e) {
            CsEntry *next = e->next;
            pthread_mutex_destroy(&e->m);
            free(e);
            e = next;
        }
    }
    g_cs_entries = 0;
    pthread_mutex_unlock(&g_cs_lock);
}
#endif
