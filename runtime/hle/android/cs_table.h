/* Guest CRITICAL_SECTION address -> host recursive mutex.
 *
 * CP-3 replaces the linear 512-entry scan that every
 * Initialize/Enter/LeaveCriticalSection used to run under one global lock.
 * The observable contract is unchanged: the same guest address always yields
 * the same mutex, different addresses yield different mutexes, and the mutex
 * is recursive to match Win32.
 */
#ifndef WC3_HLE_CS_TABLE_H
#define WC3_HLE_CS_TABLE_H

#include <pthread.h>
#include <stdint.h>

/* Look up (create != 0) or look up only (create == 0) the mutex for a guest
 * critical-section address.  Returns NULL for a zero address or when the
 * address is unknown and create is 0.  Never blocks on guest code and never
 * holds a host lock on return. */
pthread_mutex_t *wc3_cs_get(uint32_t addr, int create);

#if defined(WC3_CS_TABLE_TEST)
/* Test-only: drop every mapping and free the mutexes.  The product never
 * removes an entry, because a concurrent lookup must never see freed memory. */
void wc3_cs_reset(void);
#endif

#endif /* WC3_HLE_CS_TABLE_H */
