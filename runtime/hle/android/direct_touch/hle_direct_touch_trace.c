/*
 * hle_direct_touch_trace.c - debug-only trace and bounded input probe.
 *
 * This unit owns dt_trace.txt and the first-contact probe.  It is compiled
 * unconditionally but every definition is behind WC3_DEBUG_INPUT, so release
 * carries no file, no strings and no probe state.  The map-start contact
 * audit stays in the executor core because it samples dt_context() and the
 * live selection.
 */
#include "hle_direct_touch_internal.h"

#if WC3_DEBUG && WC3_DEBUG_INPUT

#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Debug spelling for the pure policy enums.  These live with the trace unit
 * so release carries no names and the core keeps only the policy values.
 */
const char *dt_cargo_capacity_name(Wc3DtCargoCapacityState state)
{
    switch (state) {
    case WC3_DT_CARGO_CAPACITY_ROOMY: return "roomy";
    case WC3_DT_CARGO_CAPACITY_FULL: return "full";
    default: return "unknown";
    }
}

const char *dt_priority_name(Wc3DtPriority priority)
{
    switch (priority) {
    case WC3_DT_PRIORITY_NONE: return "none";
    case WC3_DT_PRIORITY_LOW: return "low";
    case WC3_DT_PRIORITY_HIGH: return "high";
    case WC3_DT_PRIORITY_FALLBACK: return "fallback";
    default: return "unknown";
    }
}

const char *dt_reason_name(Wc3DtDecisionReason reason)
{
    switch (reason) {
    case WC3_DT_REASON_NONE: return "none";
    case WC3_DT_REASON_LOW_ORDER: return "low-order";
    case WC3_DT_REASON_SELECTION_HIGH: return "selection-high";
    case WC3_DT_REASON_TARGET_ACTION: return "target-action";
    case WC3_DT_REASON_TARGET_CANDIDATE: return "target-candidate";
    case WC3_DT_REASON_RALLY_TO_GOLD_MINE: return "rally-to-gold-mine";
    case WC3_DT_REASON_NEUTRAL_EMPTY_PANEL:
        return "neutral-empty-panel";
    case WC3_DT_REASON_FALLBACK: return "fallback";
    default: return "unknown";
    }
}

const char *dt_intent_name(Wc3DtGestureIntent intent)
{
    switch (intent) {
    case WC3_DT_INTENT_NONE: return "none";
    case WC3_DT_INTENT_RALLY_TO_GOLD_MINE: return "rally-to-gold-mine";
    case WC3_DT_INTENT_NEUTRAL_EMPTY_PANEL:
        return "neutral-empty-panel";
    default: return "unknown";
    }
}

/*
 * logcat is a ring buffer: a long guest run overwrites the trace before it
 * can be pulled, and the game log is a different stream.  Write every line
 * only to dt_trace.txt in WC3_DATA_DIR, the same way selection.c writes
 * sel_trace.txt.  The file is truncated per process, line buffered and
 * opened once; there is no logcat sink.
 */
static FILE *g_dt_log;
static pthread_once_t g_dt_log_once = PTHREAD_ONCE_INIT;
/* The probe is posted from the input thread and dumped from the guest
 * thread.  Serialize complete lines; the lock covers file I/O only and is
 * never held across a guest call or a wait. */
static pthread_mutex_t g_dt_log_lock = PTHREAD_MUTEX_INITIALIZER;

static void dt_open_log(void)
{
    const char *dir = getenv("WC3_DATA_DIR");
    char path[1024];

    if (dir && *dir)
        snprintf(path, sizeof(path), "%s/dt_trace.txt", dir);
    else
        snprintf(path, sizeof(path), "dt_trace.txt");
    g_dt_log = fopen(path, "w");
    if (!g_dt_log)
        return;
    setvbuf(g_dt_log, NULL, _IOLBF, 0);
    fprintf(g_dt_log, "[dt] trace start\n");
}

static void dt_log_vwrite(const char *fmt, va_list ap)
{
    pthread_once(&g_dt_log_once, dt_open_log);
    if (!g_dt_log) return;

    pthread_mutex_lock(&g_dt_log_lock);
    fprintf(g_dt_log, "[dt] t=%llu ", (unsigned long long)dt_now_ms());
    vfprintf(g_dt_log, fmt, ap);
    fputc('\n', g_dt_log);
    pthread_mutex_unlock(&g_dt_log_lock);
}

/*
 * Bounded first-contact probe.
 *
 * The guest keeps its own input ring in CGame.dll's data: sixteen entries of
 * five dwords, with the next-write/read indices in the same block.  The
 * window procedure fills it from Win32 mouse messages before the per-frame
 * pump converts the entries into CGameUI events.  Code 9 is a button down,
 * 10 an absolute move, 11 a wheel, 12 a relative move and 13 a button up; a
 * full ring drops its oldest entry, so the probe also has to show whether the
 * hover was evicted before the click.
 *
 * The probe starts at the panel gesture and ends after the first field
 * release, on timeout, or when a later panel gesture supersedes it.  It reads
 * only guest memory already owned by the pump and never calls guest code, so
 * it can run inside the native message wrappers.
 */
static volatile int g_dt_probe_active;
static volatile uint64_t g_dt_probe_until;
static uint32_t g_dt_probe_seq;
static int g_dt_probe_field_seen;

static uint32_t dt_probe_read32(uint32_t va, int *ok)
{
    if (!dt_guest_readable(va, 4u)) {
        if (ok) *ok = 0;
        return 0;
    }
    if (ok) *ok = 1;
    return wc3_rd32g(va);
}

static void dt_probe_dump_queue(const char *why)
{
    if (!dt_guest_readable(DT_GAME_QUEUE_BASE, 0x148u)) {
        dt_log("probe q %s unavailable", why);
        return;
    }

    const uint32_t head = wc3_rd32g(DT_GAME_QUEUE_HEAD);
    const uint32_t tail = wc3_rd32g(DT_GAME_QUEUE_TAIL);
    if (head >= DT_GAME_QUEUE_SLOTS || tail >= DT_GAME_QUEUE_SLOTS) {
        dt_log("probe q %s bad head=%u tail=%u", why, head, tail);
        return;
    }

    const uint32_t count =
        (head - tail) & (DT_GAME_QUEUE_SLOTS - 1u);
    dt_log("probe q %s head=%u tail=%u n=%u", why, head, tail, count);

    /* A full ring drops its oldest entry.  The indices alone cannot show
     * which entry was overwritten; log every live entry in read order. */
    for (uint32_t i = 0; i < count; i++) {
        const uint32_t index = (tail + i) & (DT_GAME_QUEUE_SLOTS - 1u);
        const uint32_t entry =
            DT_GAME_QUEUE_BASE + index * DT_GAME_QUEUE_STRIDE;
        dt_log("probe q[%u] code=%u d1=%08X d2=%08X d3=%08X d4=%08X",
               index, wc3_rd32g(entry), wc3_rd32g(entry + 4u),
               wc3_rd32g(entry + 8u), wc3_rd32g(entry + 0x0Cu),
               wc3_rd32g(entry + 0x10u));
    }
}

static void dt_probe_dump(const char *what, uint32_t a, uint32_t b)
{
    int ok = 0;
    const uint32_t ui = dt_probe_read32(DT_UI_GLOBAL, &ok);
    uint32_t world = 0;
    uint32_t gate = 0;
    uint32_t active = 0;
    uint32_t select = 0;
    uint32_t target = 0;
    uint32_t stack_count = 0;
    uint32_t stack_ptr = 0;
    if (ok && ui && dt_guest_readable(ui, DT_UI_SELECT_MODE + 4u)) {
        world = wc3_rd32g(ui + DT_UI_WORLD_FRAME);
        gate = wc3_rd32g(ui + DT_UI_CLICK_GATE);
        active = wc3_rd32g(ui + DT_UI_ACTIVE_MODE);
        select = wc3_rd32g(ui + DT_UI_SELECT_MODE);
        target = wc3_rd32g(ui + DT_UI_TARGET_MODE);
        stack_ptr = wc3_rd32g(ui + DT_UI_MODE_STACK);
        stack_count = wc3_rd32g(ui + DT_UI_MODE_COUNT);
    }

    dt_log("probe %s a=%08X b=%08X ui=%08X world=%08X gate=%08X "
           "active=%08X select=%08X target=%08X stack=%08X/%u",
           what ? what : "?", a, b, ui, world, gate, active, select,
           target, stack_ptr, stack_count);
    dt_log("probe %s cap=%08X pressed=%08X guard=%08X ui_btns=%08X "
           "ui_press=%08X ctx=%08X last=%08X,%08X",
           what ? what : "?",
           dt_probe_read32(DT_GAME_CAPTURE, NULL),
           dt_probe_read32(DT_GAME_PRESSED, NULL),
           dt_probe_read32(DT_GAME_REL_GUARD, NULL),
           dt_probe_read32(DT_GAME_UI_BUTTONS, NULL),
           dt_probe_read32(DT_GAME_UI_PRESSED, NULL),
           dt_probe_read32(DT_GAME_UI_CONTEXT, NULL),
           dt_probe_read32(DT_GAME_LAST_X, NULL),
           dt_probe_read32(DT_GAME_LAST_Y, NULL));

    if (stack_ptr && stack_count && stack_count <= 16u &&
        dt_guest_readable(stack_ptr, stack_count * 4u)) {
        char line[160];
        int used = snprintf(line, sizeof line, "probe %s stack",
                            what ? what : "?");
        for (uint32_t i = 0; i < stack_count && used > 0 &&
                            (size_t)used + 10u < sizeof line; i++) {
            const int n = snprintf(line + used,
                                   sizeof line - (size_t)used,
                                   " %08X", wc3_rd32g(stack_ptr + i * 4u));
            if (n <= 0) break;
            used += n;
        }
        if (used > 0) dt_log("%s", line);
    }

    dt_probe_dump_queue(what ? what : "?");
}

void wc3_hle_direct_touch_tracef(const char *fmt, ...)
{
    va_list ap;

    /* Same prefix, same lock, same file as every other dt_log call: this
     * public entry point must not be a second writer with its own state. */
    va_start(ap, fmt);
    dt_log_vwrite(fmt, ap);
    va_end(ap);
}

void wc3_hle_direct_touch_probe_begin(const char *reason,
                                      uint32_t a, uint32_t b)
{
    const uint64_t now = dt_now_ms();
    const int was_active =
        g_dt_probe_active &&
        !(now && g_dt_probe_until && now >= g_dt_probe_until);

    /* A field release closes the sequence.  Keep the probe running so the
     * native posts and the guest dispatch after it are still captured, but a
     * later panel click starts a new sequence instead of extending the old. */
    const int new_sequence = !was_active || g_dt_probe_field_seen;
    if (new_sequence) {
        g_dt_probe_seq++;
        g_dt_probe_field_seen = 0;
    }
    g_dt_probe_active = 1;
    g_dt_probe_until = now ? now + DT_PROBE_LIFETIME_MS : 0;
    dt_log("probe begin#%u %s reason=%s a=%08X b=%08X",
           g_dt_probe_seq, new_sequence ? "start" : "extend",
           reason ? reason : "?", a, b);
    dt_probe_dump(new_sequence ? "begin" : "extend", a, b);
}

int wc3_hle_direct_touch_probe_active(void)
{
    if (!g_dt_probe_active) return 0;
    const uint64_t now = dt_now_ms();
    if (now && g_dt_probe_until && now >= g_dt_probe_until) {
        dt_log("probe end#%u reason=timeout", g_dt_probe_seq);
        g_dt_probe_active = 0;
        return 0;
    }
    return 1;
}

void wc3_hle_direct_touch_probe_mark(const char *what, uint32_t a,
                                     uint32_t b)
{
    if (!wc3_hle_direct_touch_probe_active()) return;
    if (what && !g_dt_probe_field_seen &&
        strncmp(what, "field-release", 13u) == 0) {
        g_dt_probe_field_seen = 1;
        /* The release marks below and the native posts they trigger are the
         * evidence.  Keep a short grace period for the next guest pump, then
         * stop instead of logging the rest of the match. */
        const uint64_t now = dt_now_ms();
        if (now) g_dt_probe_until = now + 2000u;
    }
    dt_probe_dump(what ? what : "?", a, b);
}

void wc3_hle_direct_touch_probe_end(const char *reason)
{
    if (!g_dt_probe_active) return;
    dt_log("probe end#%u reason=%s", g_dt_probe_seq,
           reason ? reason : "?");
    dt_probe_dump("end", 0, 0);
    g_dt_probe_active = 0;
}

#endif /* WC3_DEBUG && WC3_DEBUG_INPUT */
