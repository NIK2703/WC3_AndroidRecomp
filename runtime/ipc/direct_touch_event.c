/*
 * direct_touch_event.c - single-producer/single-consumer direct-touch queue.
 *
 * The recognizer on the Android input thread is the only producer and the
 * main guest thread is the only consumer.  Head and tail are monotonically
 * increasing sequence numbers; the low bits select the slot.  A release
 * store of the sequence publishes the event, and an acquire load of the
 * opposite sequence makes the slot contents visible.  No host lock is taken
 * here: the input thread must never block behind the guest.
 */
#include "direct_touch_event.h"

#define WC3_DIRECT_TOUCH_QUEUE_MASK (WC3_DIRECT_TOUCH_QUEUE_CAP - 1u)

_Static_assert((WC3_DIRECT_TOUCH_QUEUE_CAP & WC3_DIRECT_TOUCH_QUEUE_MASK) == 0,
               "direct-touch queue capacity must be a power of two");

static Wc3DirectTouchEvent g_events[WC3_DIRECT_TOUCH_QUEUE_CAP];
static uint32_t g_head; /* producer sequence */
static uint32_t g_tail; /* consumer sequence */

static Wc3DirectTouchWake g_wake;
static void *g_wake_user;

void wc3_direct_touch_set_wake(Wc3DirectTouchWake wake, void *user)
{
    __atomic_store_n(&g_wake_user, user, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wake, wake, __ATOMIC_RELEASE);
}

int wc3_direct_touch_push(const Wc3DirectTouchEvent *event)
{
    if (!event) return 0;

    const uint32_t head = __atomic_load_n(&g_head, __ATOMIC_RELAXED);
    const uint32_t tail = __atomic_load_n(&g_tail, __ATOMIC_ACQUIRE);
    if ((uint32_t)(head - tail) >= WC3_DIRECT_TOUCH_QUEUE_CAP) return 0;

    g_events[head & WC3_DIRECT_TOUCH_QUEUE_MASK] = *event;
    __atomic_store_n(&g_head, head + 1u, __ATOMIC_RELEASE);

    Wc3DirectTouchWake wake = __atomic_load_n(&g_wake, __ATOMIC_ACQUIRE);
    if (wake) wake(__atomic_load_n(&g_wake_user, __ATOMIC_RELAXED));
    return 1;
}

int wc3_direct_touch_pop(Wc3DirectTouchEvent *event)
{
    if (!event) return 0;

    const uint32_t tail = __atomic_load_n(&g_tail, __ATOMIC_RELAXED);
    const uint32_t head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
    if (tail == head) return 0;

    *event = g_events[tail & WC3_DIRECT_TOUCH_QUEUE_MASK];
    __atomic_store_n(&g_tail, tail + 1u, __ATOMIC_RELEASE);
    return 1;
}

uint32_t wc3_direct_touch_pending(void)
{
    const uint32_t head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
    const uint32_t tail = __atomic_load_n(&g_tail, __ATOMIC_ACQUIRE);
    return head - tail;
}

/* One published setting, not queue state: the controls layer writes it from
 * its configure step and the command-card gesture reads it on the main guest
 * thread.  A release store is enough; the value never changes during a
 * gesture in any way the deadline check must observe partially. */
static int g_long_press_ms;

void wc3_direct_touch_set_long_press_ms(int ms)
{
    __atomic_store_n(&g_long_press_ms, ms, __ATOMIC_RELEASE);
}

int wc3_direct_touch_long_press_ms(void)
{
    const int ms = __atomic_load_n(&g_long_press_ms, __ATOMIC_ACQUIRE);
    return ms > 0 ? ms : WC3_DT_LONG_PRESS_DEFAULT_MS;
}

/* Display density in thousandths, published by the Android platform layer.
 * The command card converts its dp trigger with it; a MOVE must observe the
 * same value the platform wrote, so the plain release/acquire pair is enough
 * and the value is never partially read (it is one int). */
static int g_density_milli;

void wc3_direct_touch_set_density_milli(int milli)
{
    if (milli < 500) milli = 500;        /* 0.5x: no real screen is smaller */
    else if (milli > 8000) milli = 8000; /* 8x: xxxhdpi is 4.0x */
    __atomic_store_n(&g_density_milli, milli, __ATOMIC_RELEASE);
}

int wc3_direct_touch_density_milli(void)
{
    const int milli = __atomic_load_n(&g_density_milli, __ATOMIC_ACQUIRE);
    return milli > 0 ? milli : WC3_DT_DENSITY_DEFAULT_MILLI;
}

void wc3_direct_touch_clear(void)
{
    const uint32_t head = __atomic_load_n(&g_head, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_tail, head, __ATOMIC_RELEASE);
}
