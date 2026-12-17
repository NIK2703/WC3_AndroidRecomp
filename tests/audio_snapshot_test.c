/*
 * audio_snapshot_test.c - T0 guard for the N-17/N-18 primary-voice contract.
 *
 * Plan: docs/AUDIO_IMPLEMENTATION_PLAN.md (N-17, N-18).
 *
 * The test has four jobs:
 *   1. Reproduce C-1 on the legacy per-slot path: a slot left in the writing
 *      state turns a valid frame into silence.
 *   2. Prove the triple full-ring snapshot publishes a multi-slot region
 *      atomically: while the writer is between "active copied" and "active
 *      swapped", the reader still sees the previous complete version.
 *   3. Prove the reader never reads a snapshot the writer is reusing: hold a
 *      snapshot across three publishes, then exercise the load(active) ->
 *      ref -> recheck path with the writer publishing in between.
 *   4. Run a writer/reader race for 10^6 rendered frames and require every
 *      256-frame chunk to be one complete, non-zero version.
 *   5. Check the debug-only N-16b counters: C-1/`inflight_zero`, a
 *      deterministic `seq_retry`, stale snapshot silence and reset clearing.
 *
 * WC3_MIXER_TEST_HOOKS is test-only.  Production translation units compile the
 * same header without it, so both hooks disappear from the product.
 */
#define WC3_MIXER_TEST_HOOKS 1
#include "audio_mixer.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TEST_RATE       44100u
#define TEST_FRAMES     1024u                       /* 4 slots */
#define TEST_BYTES      (TEST_FRAMES * 4u)          /* stereo s16 */
#define TEST_CHUNK      256u
#define STRESS_FRAMES   1000000u
#define STRESS_CHUNKS   (STRESS_FRAMES / TEST_CHUNK)
#define STRESS_MAX_VERSION 30000

static _Atomic int g_failures;

static void check(int condition, const char *what)
{
    if (!condition) {
        printf("FAIL %s\n", what);
        atomic_fetch_add_explicit(&g_failures, 1, memory_order_relaxed);
    }
}

static void fill_version(uint8_t *dst, uint32_t bytes, int16_t version)
{
    for (uint32_t i = 0; i + 4u <= bytes; i += 4u) {
        memcpy(dst + i, &version, sizeof version);
        memcpy(dst + i + 2u, &version, sizeof version);
    }
}

static void fill_pattern(uint8_t *dst, uint32_t bytes)
{
    for (uint32_t i = 0; i + 4u <= bytes; i += 4u) {
        int16_t left = (int16_t)(((i * 37u) & 0x3FFFu) + 1u);
        int16_t right = (int16_t)(((i * 53u + 977u) & 0x3FFFu) + 1u);
        memcpy(dst + i, &left, sizeof left);
        memcpy(dst + i + 2u, &right, sizeof right);
    }
}

/* The mixer renders float PCM at unity gain; with step == 1 the linear path
 * reproduces the source s16 exactly, so truncation is lossless here. */
static int16_t float_sample(const float *pcm, uint32_t frame, unsigned channel)
{
    return (int16_t)(pcm[frame * 2u + channel] * 32768.0f);
}

static int chunk_is_version(const float *pcm, uint32_t frames, int16_t version)
{
    int16_t first = float_sample(pcm, 0u, 0u);
    if (first != version) return 0;
    for (uint32_t f = 0u; f < frames; f++) {
        if (float_sample(pcm, f, 0u) != version) return 0;
        if (float_sample(pcm, f, 1u) != version) return 0;
    }
    return 1;
}

static int chunk_is_uniform(const float *pcm, uint32_t frames, int16_t *out)
{
    int16_t first = float_sample(pcm, 0u, 0u);
    if (first <= 0) {
        printf("stress chunk first=%d frame0 L=%d R=%d\n", first,
               (int)float_sample(pcm, 0u, 0u),
               (int)float_sample(pcm, 0u, 1u));
        return 0;
    }
    for (uint32_t f = 0u; f < frames; f++) {
        int16_t l = float_sample(pcm, f, 0u);
        int16_t r = float_sample(pcm, f, 1u);
        if (l != first || r != first) {
            printf("stress chunk mixed at frame %u: first=%d L=%d R=%d\n",
                   f, (int)first, (int)l, (int)r);
            return 0;
        }
    }
    if (out) *out = first;
    return 1;
}

static Wc3PcmMixer *new_mixer_rate(uint32_t rate)
{
    Wc3PcmMixer *mixer = (Wc3PcmMixer *)calloc(1, sizeof *mixer);
    if (!mixer) return NULL;
    if (wc3_mixer_init(mixer, rate, 2u, 1) != 0) {
        free(mixer);
        return NULL;
    }
    return mixer;
}

static Wc3PcmMixer *new_mixer(void)
{
    return new_mixer_rate(TEST_RATE);
}

static Wc3Voice *new_voice(Wc3PcmMixer *mixer, uint8_t **pcm, int snapshot)
{
    if (!mixer || !pcm) return NULL;
    uint32_t rate = mixer->rate;
    size_t total = (size_t)TEST_BYTES * (snapshot ? WC3_VOICE_SNAPSHOTS : 1u);
    uint8_t *buffer = (uint8_t *)calloc(1, total);
    uintptr_t handle = 0;
    if (!buffer) return NULL;
    int rc = snapshot
        ? wc3_mixer_voice_add_snapshot(mixer, buffer, TEST_BYTES, rate,
                                       2u, 16u, &handle)
        : wc3_mixer_voice_add(mixer, buffer, TEST_BYTES, rate, 2u, 16u,
                              &handle);
    if (rc != 0) {
        free(buffer);
        return NULL;
    }
    *pcm = buffer;
    Wc3Voice *voice = wc3_mixer_voice(mixer, handle);
    if (!voice) {
        free(buffer);
        return NULL;
    }
    wc3_voice_control(voice, 1, 1, rate, 0, 0);
    return voice;
}

/* ---- deterministic test hooks ---------------------------------------- */

static Wc3PcmMixer *g_writer_mixer;
static Wc3Voice *g_writer_voice;
static int g_writer_hold;
static int g_writer_hold_done;
static int g_writer_hold_failed;
static int16_t g_writer_expect;

static Wc3Voice *g_reader_voice;
static int g_reader_hold;
static int g_reader_hold_done;
static int g_reader_hold_failed;
static int g_reader_publish_count;
static int16_t g_reader_version;

void wc3_mixer_test_phase(const Wc3Voice *voice, int phase)
{
    if (phase == WC3_MIXER_PHASE_APPLIED && g_writer_hold &&
        !g_writer_hold_done && voice == g_writer_voice) {
        g_writer_hold_done = 1;
        float out[TEST_CHUNK * 2u];
        uint32_t got = wc3_mixer_render(g_writer_mixer, out, TEST_CHUNK);
        if (got != TEST_CHUNK * 2u * sizeof(float) ||
            !chunk_is_version(out, TEST_CHUNK, g_writer_expect))
            g_writer_hold_failed = 1;
    }
    if (phase == WC3_MIXER_PHASE_LOADED && g_reader_hold &&
        !g_reader_hold_done && voice == g_reader_voice) {
        g_reader_hold_done = 1;
        uint8_t src[TEST_BYTES];
        for (int i = 0; i < g_reader_publish_count; i++) {
            fill_version(src, sizeof src, g_reader_version++);
            if (wc3_voice_publish(g_reader_voice, 0u, src, sizeof src) !=
                sizeof src)
                g_reader_hold_failed = 1;
        }
    }
}

/* ---- tests ----------------------------------------------------------- */

static void test_legacy_negative_control(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 0) : NULL;
    check(mixer != NULL && voice != NULL, "legacy voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_pattern(src, sizeof src);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "legacy publish full ring");
    check(wc3_voice_sample(voice, 0u, 0u, 0) ==
              (int16_t)(src[0] | ((uint16_t)src[1] << 8)),
          "legacy stable slot returns valid PCM");

    /* Exactly the C-1 state: the writer is inside a 1 KiB slot. */
    atomic_store_explicit(&voice->seq[0], 1u, memory_order_release);
    check(wc3_voice_sample(voice, 0u, 0u, 0) == 0,
          "legacy in-flight slot becomes silence (C-1 reproduced)");
#if WC3_DEBUG
    check(atomic_load_explicit(&voice->inflight_zero,
                               memory_order_relaxed) == 1u,
          "legacy in-flight sample increments inflight_zero");
#endif
    atomic_store_explicit(&voice->seq[0], 2u, memory_order_release);
    check(wc3_voice_sample(voice, 0u, 0u, 0) != 0,
          "legacy slot recovers after the write");

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

#if WC3_DEBUG
static void test_debug_stale_counters(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "stale-counter voice created");
    if (!voice) return;

    wc3_voice_control(voice, 1, 1, TEST_RATE, 0, 0);
    check(wc3_voice_sample_snap(voice, voice->snap_pcm[0], 0u, 0u, 0u, 1) == 0,
          "snapshot without a publication is silent");
    check(atomic_load_explicit(&voice->stale_read,
                               memory_order_relaxed) == 1u,
          "stale snapshot sample increments stale_read");
    check(atomic_load_explicit(&voice->seq_retry,
                               memory_order_relaxed) == 0u,
          "stale sample is not a sequence retry");

    check(wc3_voice_reset(voice) == 0, "counter reset succeeds");
    check(atomic_load_explicit(&voice->stale_read,
                               memory_order_relaxed) == 0u,
          "voice reset clears stale_read");
    check(atomic_load_explicit(&voice->inflight_zero,
                               memory_order_relaxed) == 0u,
          "voice reset clears inflight_zero");
    check(atomic_load_explicit(&voice->seq_retry,
                               memory_order_relaxed) == 0u,
          "voice reset clears seq_retry");

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}
#endif

static void test_publish_atomicity(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "snapshot voice created");
    if (!voice) return;
    check(voice->snap_count == WC3_VOICE_SNAPSHOTS,
          "snapshot voice has three rings");
    check(voice->pcm == voice->snap_pcm[0], "legacy pcm aliases snapshot 0");

    uint8_t v1[TEST_BYTES];
    fill_version(v1, sizeof v1, 1);
    check(wc3_voice_publish(voice, 0u, v1, sizeof v1) == sizeof v1,
          "snapshot publish v1");

    float out[TEST_CHUNK * 2u];
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "snapshot render v1 size");
    check(chunk_is_version(out, TEST_CHUNK, 1), "snapshot render v1 content");

    /* Writer stops after copying active and before the region overlay.  The
     * reader must still see the complete previous version, not silence and
     * not a half-applied region. */
    wc3_voice_seek(voice, 0u);
    g_writer_mixer = mixer;
    g_writer_voice = voice;
    g_writer_expect = 1;
    g_writer_hold = 1;
    g_writer_hold_done = 0;
    g_writer_hold_failed = 0;
    uint8_t v2[TEST_BYTES / 2u];
    fill_version(v2, sizeof v2, 2);
    check(wc3_voice_publish(voice, 0u, v2, sizeof v2) == sizeof v2,
          "snapshot publish half-region v2");
    g_writer_hold = 0;
    check(g_writer_hold_done, "writer phase hook fired");
    check(!g_writer_hold_failed,
          "reader during publish sees the previous complete version");

    wc3_voice_seek(voice, 0u);
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "snapshot render v2 size");
    check(chunk_is_version(out, TEST_CHUNK, 2),
          "published half-region is visible after the swap");
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "snapshot render v2 second chunk");
    check(chunk_is_version(out, TEST_CHUNK, 2),
          "both slots of the multi-slot region are version 2");
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "snapshot render untouched half size");
    check(chunk_is_version(out, TEST_CHUNK, 1),
          "untouched half keeps the old complete version");

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

static void test_held_snapshot_survives_three_publishes(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "held-snapshot voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 2);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "held-snapshot publish v2");

    const uint8_t *held_pcm = NULL;
    uint64_t held_pub = 0u;
    int held = wc3_voice_snapshot_acquire(voice, &held_pcm, &held_pub);
    check(held >= 0 && held_pcm != NULL, "acquire held snapshot");
    check(held_pub == TEST_FRAMES, "held snapshot publishes high-water frames");
    check(atomic_load_explicit(&voice->snap_refs[held],
                               memory_order_acquire) == 1u,
          "held snapshot refcount is one");

    for (int16_t v = 3; v <= 5; v++) {
        fill_version(src, sizeof src, v);
        check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
              "publish while a snapshot is held");
    }
    check(memcmp(held_pcm, src, 4u) != 0,
          "held snapshot is not the newest bytes");
    int16_t held_version = (int16_t)(held_pcm[0] | ((uint16_t)held_pcm[1] << 8));
    check(held_version == 2, "held snapshot still contains version 2");
    check(held_pub == TEST_FRAMES, "held snapshot pub did not move");
    check(atomic_load_explicit(&voice->snap_refs[held],
                               memory_order_acquire) == 1u,
          "held snapshot refcount survived three publishes");

    wc3_voice_snapshot_release(voice, held);
    check(atomic_load_explicit(&voice->snap_refs[held],
                               memory_order_acquire) == 0u,
          "held snapshot released");

    const uint8_t *fresh_pcm = NULL;
    uint64_t fresh_pub = 0u;
    int fresh = wc3_voice_snapshot_acquire(voice, &fresh_pcm, &fresh_pub);
    check(fresh >= 0, "fresh acquire after release");
    int16_t fresh_version =
        (int16_t)(fresh_pcm[0] | ((uint16_t)fresh_pcm[1] << 8));
    check(fresh_version == 5, "fresh acquire sees the newest version");
    check(fresh_pub == TEST_FRAMES, "fresh snapshot keeps high-water");
    wc3_voice_snapshot_release(voice, fresh);

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

static void test_acquire_recheck_with_writer_inside(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "recheck voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 1);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "recheck publish v1");

    /* The reader loads active, then the hook publishes v2/v3 before the ref.
     * Only two publishes are used first so the old active is definitely not
     * current: the reader must back off and retry, not read it. */
    g_reader_voice = voice;
    g_reader_hold = 1;
    g_reader_hold_done = 0;
    g_reader_hold_failed = 0;
    g_reader_publish_count = 2;
    g_reader_version = 2;
    const uint8_t *got_pcm = NULL;
    uint64_t got_pub = 0u;
    int got = wc3_voice_snapshot_acquire(voice, &got_pcm, &got_pub);
    g_reader_hold = 0;
    check(g_reader_hold_done, "reader phase hook fired");
    check(!g_reader_hold_failed, "writer inside acquire published cleanly");
    check(got >= 0, "acquire retried after active changed");
    int16_t got_version = (int16_t)(got_pcm[0] | ((uint16_t)got_pcm[1] << 8));
    check(got_version == 3, "acquire retry returned the newest complete version");
    check(got_pub == TEST_FRAMES, "retry snapshot pub is high-water");
    wc3_voice_snapshot_release(voice, got);

    /* ABA variant: three publishes can cycle back to the same buffer index.
     * The reader may observe the older triples only as complete versions;
     * here the final v6 is complete and uniform, so accepting only 4 or 6
     * still proves no torn buffer. */
    g_reader_hold = 1;
    g_reader_hold_done = 0;
    g_reader_hold_failed = 0;
    g_reader_publish_count = 3;
    g_reader_version = 4;
    got = wc3_voice_snapshot_acquire(voice, &got_pcm, &got_pub);
    g_reader_hold = 0;
    check(g_reader_hold_done, "ABA reader hook fired");
    check(!g_reader_hold_failed, "ABA writer published cleanly");
    check(got >= 0, "ABA acquire completed");
    got_version = (int16_t)(got_pcm[0] | ((uint16_t)got_pcm[1] << 8));
    check(got_version == 4 || got_version == 6,
          "ABA acquire returned a complete old or new version");
    int all_same = 1;
    for (uint32_t i = 0u; i + 4u <= TEST_BYTES; i += 4u) {
        int16_t l = (int16_t)(got_pcm[i] | ((uint16_t)got_pcm[i + 1u] << 8));
        int16_t r = (int16_t)(got_pcm[i + 2u] |
                              ((uint16_t)got_pcm[i + 3u] << 8));
        if (l != got_version || r != got_version) all_same = 0;
    }
    check(all_same, "ABA snapshot is a whole version, never torn");
    wc3_voice_snapshot_release(voice, got);

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

#if WC3_DEBUG
static void test_seq_retry_counter(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "seq-retry voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 1);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "seq-retry publish v1");

    /* A single publish moves snap_active to the other free slot, so the
     * reader's recheck must fail exactly once and retry. */
    g_reader_voice = voice;
    g_reader_hold = 1;
    g_reader_hold_done = 0;
    g_reader_hold_failed = 0;
    g_reader_publish_count = 1;
    g_reader_version = 2;
    const uint8_t *p = NULL;
    uint64_t pub = 0u;
    int got = wc3_voice_snapshot_acquire(voice, &p, &pub);
    g_reader_hold = 0;
    check(g_reader_hold_done, "seq-retry hook fired");
    check(!g_reader_hold_failed, "seq-retry writer published cleanly");
    check(got >= 0 && p != NULL, "seq-retry acquire succeeded");
    check(p && (int16_t)(p[0] | ((uint16_t)p[1] << 8)) == 2,
          "seq-retry read the new version");
    check(pub == TEST_FRAMES, "seq-retry high-water is intact");
    check(atomic_load_explicit(&voice->seq_retry,
                               memory_order_relaxed) >= 1u,
          "acquire recheck increments seq_retry");
    wc3_voice_snapshot_release(voice, got);

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}
#endif

static void test_no_free_snapshot_returns_nomem(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "NOMEM voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 1);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "NOMEM publish v1");

    const uint8_t *p1 = NULL, *p2 = NULL;
    uint64_t pub1 = 0u, pub2 = 0u;
    int s1 = wc3_voice_snapshot_acquire(voice, &p1, &pub1);
    fill_version(src, sizeof src, 2);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "NOMEM publish v2");
    int s2 = wc3_voice_snapshot_acquire(voice, &p2, &pub2);
    fill_version(src, sizeof src, 3);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "NOMEM publish v3");
    check(s1 >= 0 && s2 >= 0, "two snapshots held");
    uint32_t active_before = atomic_load_explicit(&voice->snap_active,
                                                  memory_order_acquire);
    uint64_t pub_before = atomic_load_explicit(&voice->published_frame,
                                               memory_order_acquire);
    fill_version(src, sizeof src, 4);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == 0u,
          "publish with no free snapshot returns 0, never overwrites");
    check(atomic_load_explicit(&voice->snap_active, memory_order_acquire) ==
              active_before,
          "NOMEM publish did not change the active snapshot");
    check(atomic_load_explicit(&voice->published_frame, memory_order_acquire) ==
              pub_before,
          "NOMEM publish did not move published_frame");
    check(atomic_load_explicit(&voice->snap_refs[s1],
                               memory_order_acquire) == 1u &&
              atomic_load_explicit(&voice->snap_refs[s2],
                                   memory_order_acquire) == 1u,
          "NOMEM publish kept both reader refs");
    wc3_voice_snapshot_release(voice, s1);
    wc3_voice_snapshot_release(voice, s2);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "publish succeeds after the readers release");
    wc3_voice_seek(voice, 0u);
    float out[TEST_CHUNK * 2u];
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "NOMEM recovery render size");
    check(chunk_is_version(out, TEST_CHUNK, 4),
          "NOMEM recovery render sees version 4");

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

static void test_reset_zeroes_all_snapshots(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "reset voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 1);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "reset publish v1");
    float out[TEST_CHUNK * 2u];
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float) &&
              chunk_is_version(out, TEST_CHUNK, 1),
          "reset precondition render v1");

    check(wc3_voice_reset(voice) == 0, "voice reset succeeds");
    size_t ring = (size_t)voice->slots * WC3_VOICE_SLOT_BYTES;
    int zeroed = 1;
    for (uint32_t s = 0; s < voice->snap_count; s++) {
        for (size_t i = 0; i < ring; i++) {
            if (voice->snap_pcm[s][i] != 0u) zeroed = 0;
        }
        check(atomic_load_explicit(&voice->snap_pub[s],
                                   memory_order_acquire) == 0u,
              "reset clears every snap_pub");
    }
    check(zeroed, "reset zeroes all three full rings");
    check(atomic_load_explicit(&voice->snap_active, memory_order_acquire) == 0u,
          "reset makes snapshot 0 active");
    for (uint32_t s = 0; s < WC3_VOICE_SNAPSHOTS; s++)
        check(atomic_load_explicit(&voice->snap_refs[s],
                                   memory_order_acquire) == 0u,
              "reset leaves no snapshot refs");

    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "reset render size");
    int silent = 1;
    for (uint32_t f = 0u; f < TEST_CHUNK; f++) {
        if (float_sample(out, f, 0u) != 0 || float_sample(out, f, 1u) != 0)
            silent = 0;
    }
    check(silent, "reset render is silent");

    fill_version(src, sizeof src, 2);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "publish after reset");
    wc3_voice_control(voice, 1, 1, TEST_RATE, 0, 0);
    wc3_voice_seek(voice, 0u);
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "render after reset size");
    check(chunk_is_version(out, TEST_CHUNK, 2),
          "publish after reset plays the new version from frame 0");

    wc3_mixer_voice_remove(mixer, 1u);
    wc3_mixer_voice_release(voice);
    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

static void test_remove_release_lifetime(void)
{
    Wc3PcmMixer *mixer = new_mixer();
    uint8_t *pcm = NULL;
    Wc3Voice *voice = mixer ? new_voice(mixer, &pcm, 1) : NULL;
    check(mixer != NULL && voice != NULL, "lifetime voice created");
    if (!voice) return;

    uint8_t src[TEST_BYTES];
    fill_version(src, sizeof src, 1);
    check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
          "lifetime publish v1");
    float out[TEST_CHUNK * 2u];
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "lifetime precondition render");

    check(wc3_mixer_voice_remove(mixer, 1u) == 0, "voice remove succeeds");
    check(wc3_mixer_voice(mixer, 1u) == NULL,
          "removed voice is not visible to new lookups");
    check(wc3_mixer_render_users(mixer) == 0u,
          "no render users after the synchronous render returns");
    check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
              TEST_CHUNK * 2u * sizeof(float),
          "render after remove size");
    int silent = 1;
    for (uint32_t f = 0u; f < TEST_CHUNK; f++) {
        if (float_sample(out, f, 0u) != 0 || float_sample(out, f, 1u) != 0)
            silent = 0;
    }
    check(silent, "removed voice is excluded from the next render");

    wc3_mixer_voice_release(voice);
    uintptr_t handle = 0;
    check(wc3_mixer_voice_add_snapshot(mixer, pcm, TEST_BYTES, TEST_RATE,
                                       2u, 16u, &handle) == 0,
          "released slot is reusable");
    voice = wc3_mixer_voice(mixer, handle);
    check(voice != NULL, "re-added voice is live");
    if (voice) {
        wc3_voice_control(voice, 1, 1, TEST_RATE, 0, 0);
        fill_version(src, sizeof src, 3);
        check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
              "re-added voice publishes");
        check(wc3_mixer_render(mixer, out, TEST_CHUNK) ==
                  TEST_CHUNK * 2u * sizeof(float),
              "re-added voice render size");
        check(chunk_is_version(out, TEST_CHUNK, 3),
              "re-added voice plays the new PCM");
        wc3_mixer_voice_remove(mixer, handle);
        wc3_mixer_voice_release(voice);
    }

    free(pcm);
    wc3_mixer_deinit(mixer);
    free(mixer);
}

static void test_byte_identical_rate(uint32_t rate)
{
    Wc3PcmMixer *legacy = new_mixer_rate(rate);
    Wc3PcmMixer *snapshot = new_mixer_rate(rate);
    uint8_t *legacy_pcm = NULL, *snapshot_pcm = NULL;
    Wc3Voice *lv = legacy ? new_voice(legacy, &legacy_pcm, 0) : NULL;
    Wc3Voice *sv = snapshot ? new_voice(snapshot, &snapshot_pcm, 1) : NULL;
    check(legacy && snapshot && lv && sv, "comparison voices created");
    if (!(legacy && snapshot && lv && sv)) {
        if (lv) wc3_mixer_voice_release(lv);
        if (sv) wc3_mixer_voice_release(sv);
        free(legacy_pcm);
        free(snapshot_pcm);
        if (legacy) { wc3_mixer_deinit(legacy); free(legacy); }
        if (snapshot) { wc3_mixer_deinit(snapshot); free(snapshot); }
        return;
    }

    uint8_t src[TEST_BYTES];
    fill_pattern(src, sizeof src);
    check(wc3_voice_publish(lv, 0u, src, sizeof src) == sizeof src &&
              wc3_voice_publish(sv, 0u, src, sizeof src) == sizeof src,
          "comparison publish");

    float a[TEST_CHUNK * 2u];
    float b[TEST_CHUNK * 2u];
    int equal = 1;
    for (int chunk = 0; chunk < 4; chunk++) {
        uint32_t ga = wc3_mixer_render(legacy, a, TEST_CHUNK);
        uint32_t gb = wc3_mixer_render(snapshot, b, TEST_CHUNK);
        if (ga != gb || memcmp(a, b, ga) != 0) equal = 0;
    }
    check(equal, "snapshot render is byte-identical to the legacy path");

    wc3_mixer_voice_remove(legacy, 1u);
    wc3_mixer_voice_remove(snapshot, 1u);
    wc3_mixer_voice_release(lv);
    wc3_mixer_voice_release(sv);
    free(legacy_pcm);
    free(snapshot_pcm);
    wc3_mixer_deinit(legacy);
    wc3_mixer_deinit(snapshot);
    free(legacy);
    free(snapshot);
}

static void test_byte_identical_nonconcurrent_render(void)
{
    static const uint32_t rates[] = { 22050u, 44100u, 48000u };
    for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++)
        test_byte_identical_rate(rates[i]);
}

/* W8: a chunk in which every allocated voice is stopped contributes nothing
 * (the per-voice loop skips it on the same `playing` flag), so the block must
 * be filled with exact zeros and no voice state may advance.  "Zero" is
 * byte-zero in both output formats, so the shortcut must not change a byte.
 * A playing voice must still be mixed afterwards: the shortcut decisions are
 * per chunk, not per render. */
static void test_idle_chunk_is_silence(void)
{
    static const int formats[] = { 1, 0 };
    /* The block length comes from the device channel count, not from the
     * stereo mix, so a mono device is the case where a hardcoded stride
     * would over-write.  Both widths and both device layouts are covered. */
    static const unsigned devices[] = { 2u, 1u };
    for (size_t di = 0; di < sizeof devices / sizeof devices[0]; di++)
    for (size_t fi = 0; fi < sizeof formats / sizeof formats[0]; fi++) {
        const int float_output = formats[fi];
        const unsigned out_ch = devices[di];
        const uint32_t bpf = float_output ? out_ch * 4u : out_ch * 2u;
        Wc3PcmMixer *mixer = (Wc3PcmMixer *)calloc(1, sizeof *mixer);
        uint8_t *pcm = NULL;
        check(mixer != NULL, "idle mixer allocated");
        if (!mixer) continue;
        if (wc3_mixer_init(mixer, TEST_RATE, out_ch, float_output) != 0) {
            check(0, "idle mixer init");
            free(mixer);
            continue;
        }
        Wc3Voice *voice = new_voice(mixer, &pcm, 0);
        check(voice != NULL, "idle voice created");
        if (!voice) {
            wc3_mixer_deinit(mixer);
            free(mixer);
            continue;
        }

        /* Allocated but stopped: the ring still holds published audio, which
         * a stopped voice must never leak into the output. */
        uint8_t src[TEST_BYTES];
        fill_pattern(src, sizeof src);
        check(wc3_voice_publish(voice, 0u, src, sizeof src) == sizeof src,
              "idle voice publish");
        wc3_voice_control(voice, 0, -1, mixer->rate, 0, 0);
        check(atomic_load_explicit(&voice->playing, memory_order_acquire) == 0,
              "idle voice is stopped");

        uint8_t out[TEST_CHUNK * 2u * 4u];
        for (unsigned chunk = 0; chunk < 3u; chunk++) {
            memset(out, 0xA5, sizeof out);
            const uint32_t got = wc3_mixer_render(mixer, out, TEST_CHUNK);
            int ok = got == TEST_CHUNK * bpf;
            for (uint32_t i = 0; i < TEST_CHUNK * bpf; i++)
                if (out[i] != 0) ok = 0;
            check(ok, "idle chunk is bit-exact silence");
            for (uint32_t i = TEST_CHUNK * bpf; i < sizeof out; i++)
                if (out[i] != 0xA5) ok = 0;
            check(ok, "idle chunk writes only its own block");
        }
        check(wc3_mixer_render_users(mixer) == 0u,
              "idle render leaves no render user");
        check(atomic_load_explicit(&voice->play_frame,
                                   memory_order_relaxed) == 0u,
              "idle render does not advance the cursor");

        /* The shortcut skips the conversion stage, which is where `peak` and
         * `clipped` are accumulated.  Zero samples could not have moved them,
         * so the futures must still be at their initial values -- this is the
         * W8 comment's claim, asserted instead of assumed.  The accumulation
         * is now debug-only (WC3_DEBUG_AUDIO), so the claim is asserted in the
         * build that has it; the byte-exact silence checks above hold in both. */
#if WC3_DEBUG && WC3_DEBUG_AUDIO
        uint32_t active_now = 1u;
        uint64_t clipped_now = 1u;
        float peak_now = 1.0f;
        wc3_mixer_stats(mixer, &active_now, &clipped_now, &peak_now, NULL);
        check(active_now == 0u && clipped_now == 0u && peak_now == 0.0f,
              "idle chunks leave peak and clipped untouched");
#endif

        /* Starting the voice after the shortcut must mix real samples. */
        wc3_voice_control(voice, 1, 0, mixer->rate, 0, 0);
        uint8_t loud[TEST_CHUNK * 2u * 4u];
        memset(loud, 0, sizeof loud);
        const uint32_t got = wc3_mixer_render(mixer, loud, TEST_CHUNK);
        int nonzero = 0;
        for (uint32_t i = 0; i < TEST_CHUNK * bpf; i++)
            if (loud[i] != 0) nonzero = 1;
        check(got == TEST_CHUNK * bpf && nonzero,
              "a playing voice is still mixed after an idle chunk");

#if WC3_DEBUG && WC3_DEBUG_AUDIO
        /* Positive control: the accumulation really runs when samples exist.
         * Without it a compiled-out accumulator and a broken one both read
         * back as the zeroes the idle check above expects. */
        uint32_t active_loud = 0u;
        float peak_loud = 0.0f;
        wc3_mixer_stats(mixer, &active_loud, NULL, &peak_loud, NULL);
        check(peak_loud > 0.0f,
              "a mixed chunk publishes a non-zero peak");
#else
        /* Product build: the per-sample accumulators are compiled out, so the
         * state must stay at zero even though real samples were just mixed.
         * Asserting the field (not the read-back API) keeps this from passing
         * vacuously if the accumulation ever came back without a guard. */
        const uint32_t clipped_bits =
            atomic_load_explicit(&mixer->clipped, memory_order_relaxed);
        const uint32_t peak_field = atomic_load_explicit(&mixer->peak_bits,
                                                         memory_order_relaxed);
        check(clipped_bits == 0u && peak_field == wc3_float_bits(0.0f),
              "product build does not accumulate peak or clipped");
#endif

        wc3_mixer_voice_remove(mixer, 1u);
        wc3_mixer_voice_release(voice);
        free(pcm);
        wc3_mixer_deinit(mixer);
        free(mixer);
    }
}

/* The mixer output conversion has dedicated mono/stereo loops and a generic
 * path for other channel counts.  Exercise each with two playing snapshot
 * voices, both saturating and non-saturating signs, in both output formats.
 * The expected bytes follow the exact saturate-then-store order of the
 * renderer, including the mono average of the pre-clamp stereo mix. */
static void test_output_layouts(void)
{
    static const unsigned devices[] = { 1u, 2u, 3u };
    static const int formats[] = { 1, 0 };
    for (size_t di = 0; di < sizeof devices / sizeof devices[0]; di++) {
        const unsigned out_ch = devices[di];
        for (size_t fi = 0; fi < sizeof formats / sizeof formats[0]; fi++) {
            const int float_output = formats[fi];
            Wc3PcmMixer *mixer = (Wc3PcmMixer *)calloc(1, sizeof *mixer);
            check(mixer != NULL, "layout mixer allocated");
            if (!mixer) continue;
            check(wc3_mixer_init(mixer, TEST_RATE, out_ch, float_output) == 0,
                  "layout mixer init");
            uint8_t *pcm[2] = { NULL, NULL };
            Wc3Voice *voice[2] = { NULL, NULL };
            uintptr_t handle[2] = { 0u, 0u };
            for (int v = 0; v < 2; v++) {
                pcm[v] = (uint8_t *)calloc(1, TEST_BYTES * WC3_VOICE_SNAPSHOTS);
                if (!pcm[v]) continue;
                if (wc3_mixer_voice_add_snapshot(mixer, pcm[v], TEST_BYTES,
                                                 TEST_RATE, 2u, 16u,
                                                 &handle[v]) != 0)
                    continue;
                voice[v] = wc3_mixer_voice(mixer, handle[v]);
                if (!voice[v]) continue;
                wc3_voice_control(voice[v], 1, 1, TEST_RATE, 0, 0);
                uint8_t src[TEST_BYTES];
                for (uint32_t f = 0; f < TEST_FRAMES; f++) {
                    int16_t l = (int16_t)((f % TEST_CHUNK) < TEST_CHUNK / 2u
                                              ? 30000 : -30000);
                    int16_t r = (int16_t)((f % TEST_CHUNK) < TEST_CHUNK / 2u
                                              ? 10000 : -10000);
                    memcpy(src + (size_t)f * 4u, &l, sizeof l);
                    memcpy(src + (size_t)f * 4u + 2u, &r, sizeof r);
                }
                check(wc3_voice_publish(voice[v], 0u, src, sizeof src) ==
                          sizeof src,
                      "layout voice publish");
            }
            check(voice[0] != NULL && voice[1] != NULL,
                  "layout voices created");
            if (voice[0] && voice[1]) {
                uint8_t out[TEST_CHUNK * 3u * sizeof(float)];
                const uint32_t bpf = float_output ? out_ch * 4u : out_ch * 2u;
                const uint32_t got = wc3_mixer_render(mixer, out, TEST_CHUNK);
                check(got == TEST_CHUNK * bpf, "layout render byte count");
                int matched = got == TEST_CHUNK * bpf;
                for (uint32_t f = 0; f < TEST_CHUNK && matched; f++) {
                    const int16_t l =
                        (int16_t)(f < TEST_CHUNK / 2u ? 30000 : -30000);
                    const int16_t r =
                        (int16_t)(f < TEST_CHUNK / 2u ? 10000 : -10000);
                    const float mix_l = (float)l / 32768.0f +
                                        (float)l / 32768.0f;
                    const float mix_r = (float)r / 32768.0f +
                                        (float)r / 32768.0f;
                    for (unsigned ch = 0; ch < out_ch; ch++) {
                        float x;
                        if (out_ch == 1u)
                            x = (mix_l + mix_r) * 0.5f;
                        else
                            x = ch < 2u ? (ch ? mix_r : mix_l) : 0.0f;
                        if (x > 1.0f) x = 1.0f;
                        else if (x < -1.0f) x = -1.0f;
                        const size_t off = (size_t)f * out_ch + ch;
                        if (float_output) {
                            float got_x;
                            memcpy(&got_x, out + off * sizeof got_x,
                                   sizeof got_x);
                            if (wc3_float_bits(x) != wc3_float_bits(got_x))
                                matched = 0;
                        } else {
                            int16_t s = (int16_t)(x * 32767.0f);
                            int16_t want;
                            memcpy(&want, out + off * sizeof s, sizeof want);
                            if (s != want) matched = 0;
                        }
                    }
                }
                check(matched, "layout output bytes match the reference mix");
            }
            for (int v = 0; v < 2; v++) {
                if (voice[v] && mixer) {
                    wc3_mixer_voice_remove(mixer, handle[v]);
                    wc3_mixer_voice_release(voice[v]);
                }
                free(pcm[v]);
            }
            wc3_mixer_deinit(mixer);
            free(mixer);
        }
    }
}

/* Direct parity check for the stereo output conversion helpers used by
 * wc3_mixer_render().  Boundary values, NaN payloads, infinities, signed zero
 * and subnormals are interleaved with pseudo-random bit patterns, and the
 * lengths cover the NEON four-frame blocks plus every scalar tail size. */
static uint32_t g_out_conv_rng = 0x9e3779b9u;

static uint32_t out_conv_next_bits(void)
{
    uint32_t x = g_out_conv_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_out_conv_rng = x;
    return x;
}

static float out_conv_ref_saturate(float x)
{
    if (x > 1.0f) return 1.0f;
    if (x < -1.0f) return -1.0f;
    return x;
}

static void test_output_conversion_parity(void)
{
    static const uint32_t specials[28] = {
        0x7f800000u, 0xff800000u, 0x7fc00000u, 0xffc00000u,
        0x7f800001u, 0xffa5a5a5u, 0x3f800000u, 0xbf800000u,
        0x3f800001u, 0xbf800001u, 0x3f7fffffu, 0xbf7fffffu,
        0x00000000u, 0x80000000u, 0x00000001u, 0x80000001u,
        0x007fffffu, 0x807fffffu, 0x00800000u, 0x80800000u,
        0x3f000000u, 0xbf000000u, 0x3effffffu, 0xbeffffffu,
        0x40000000u, 0xc0000000u, 0x7f7fffffu, 0xff7fffffu,
    };
    static const uint32_t lengths[] = {
        0u, 1u, 2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 15u, 16u, 17u,
        31u, 32u, 33u, 63u, 64u, 65u, 127u, 255u, 256u, 257u, 260u,
    };
    float mix[(TEST_CHUNK + 4u) * 2u];
    uint8_t got_f[(TEST_CHUNK + 4u) * 2u * sizeof(float)];
    uint8_t want_f[sizeof got_f];
    uint8_t got_s[(TEST_CHUNK + 4u) * 2u * sizeof(int16_t)];
    uint8_t want_s[sizeof got_s];
    int float_ok = 1;
    int s16_ok = 1;

    for (size_t li = 0; li < sizeof lengths / sizeof lengths[0]; li++) {
        const uint32_t frames = lengths[li];
        for (uint32_t i = 0; i < frames * 2u; i++) {
            const uint32_t sel = i & 31u;
            const uint32_t bits = sel < 28u ? specials[sel]
                                            : out_conv_next_bits();
            memcpy(&mix[i], &bits, sizeof bits);
        }
        memset(want_f, 0, sizeof want_f);
        memset(want_s, 0, sizeof want_s);
        memset(got_f, 0xA5, sizeof got_f);
        memset(got_s, 0x5A, sizeof got_s);
        for (uint32_t f = 0; f < frames; f++) {
            float l = out_conv_ref_saturate(mix[f * 2u]);
            float r = out_conv_ref_saturate(mix[f * 2u + 1u]);
            const size_t foff = (size_t)f * 8u;
            memcpy(want_f + foff, &l, sizeof l);
            memcpy(want_f + foff + sizeof l, &r, sizeof r);
            const int16_t sl = (int16_t)(l * 32767.0f);
            const int16_t sr = (int16_t)(r * 32767.0f);
            const size_t soff = (size_t)f * 4u;
            memcpy(want_s + soff, &sl, sizeof sl);
            memcpy(want_s + soff + sizeof sl, &sr, sizeof sr);
        }
        wc3_mixer_out_stereo_float(mix, got_f, frames);
        wc3_mixer_out_stereo_s16(mix, got_s, frames);
        if (memcmp(got_f, want_f, (size_t)frames * 8u) != 0) {
            if (float_ok)
                printf("stereo float conversion mismatch at frames=%u\n",
                       frames);
            float_ok = 0;
        }
        if (memcmp(got_s, want_s, (size_t)frames * 4u) != 0) {
            if (s16_ok)
                printf("stereo s16 conversion mismatch at frames=%u\n",
                       frames);
            s16_ok = 0;
        }
    }
    check(float_ok, "stereo float output matches scalar reference bits");
    check(s16_ok, "stereo s16 output matches scalar reference bits");
}

/* The parity test above runs a voice at the mixer's own rate, so step == 1 and
 * only the linear interpolation path executes.  The product primary voice
 * resamples (44.1 kHz source into a 48 kHz device), which is the 16-tap sinc
 * loop, and it may be 8-bit, mono or stereo.  This case keeps both
 * implementations of that loop byte-identical across many ring revolutions,
 * for every source format and both output formats. */
static void resampled_parity_case(uint32_t bits, uint32_t channels,
                                  int float_output)
{
    static const uint32_t dev_rate = 48000u;
    static const uint32_t src_rate = 44100u;
    uint32_t bpf = channels * (bits / 8u);
    uint32_t bytes = TEST_BYTES - (TEST_BYTES % bpf);
    uint32_t slots = (bytes + WC3_VOICE_SLOT_BYTES - 1u) / WC3_VOICE_SLOT_BYTES;
    size_t ring = (size_t)slots * WC3_VOICE_SLOT_BYTES;

    /* The mixer output is always stereo: a mono voice is duplicated, and a
     * mono device is a later downmix.  Only the voice format varies here. */
    Wc3PcmMixer *legacy = (Wc3PcmMixer *)calloc(1, sizeof *legacy);
    Wc3PcmMixer *snapshot = (Wc3PcmMixer *)calloc(1, sizeof *snapshot);
    uint8_t *lp = (uint8_t *)calloc(1, ring);
    uint8_t *sp = (uint8_t *)calloc(1, 3u * ring);
    int ready = legacy && snapshot && lp && sp &&
        wc3_mixer_init(legacy, dev_rate, 2u, float_output) == 0 &&
        wc3_mixer_init(snapshot, dev_rate, 2u, float_output) == 0;
    check(ready, "resampled comparison allocation");
    if (!ready) {
        free(lp);
        free(sp);
        if (legacy) { wc3_mixer_deinit(legacy); free(legacy); }
        if (snapshot) { wc3_mixer_deinit(snapshot); free(snapshot); }
        return;
    }

    uintptr_t hl = 0, hs = 0;
    int rl = wc3_mixer_voice_add(legacy, lp, bytes, src_rate, channels, bits,
                                 &hl);
    int rs = wc3_mixer_voice_add_snapshot(snapshot, sp, bytes, src_rate,
                                          channels, bits, &hs);
    check(rl == 0 && rs == 0, "resampled comparison voices created");
    Wc3Voice *lv = rl == 0 ? wc3_mixer_voice(legacy, hl) : NULL;
    Wc3Voice *sv = rs == 0 ? wc3_mixer_voice(snapshot, hs) : NULL;
    check(lv && sv, "resampled comparison voices live");
    if (!lv || !sv) {
        free(lp);
        free(sp);
        wc3_mixer_deinit(legacy);
        wc3_mixer_deinit(snapshot);
        free(legacy);
        free(snapshot);
        return;
    }

    /* A source frequency below the device rate selects the sinc tap loop.
     * 300 chunks are 76 800 output frames: ~81 revolutions of the 1 024-frame
     * ring, so the wrap in the tap window is exercised on both channels. */
    wc3_voice_control(lv, 1, 1, src_rate, 0, 0);
    wc3_voice_control(sv, 1, 1, src_rate, 0, 0);

    uint8_t src[TEST_BYTES];
    fill_pattern(src, sizeof src);
    check(wc3_voice_publish(lv, 0u, src, bytes) == bytes &&
              wc3_voice_publish(sv, 0u, src, bytes) == bytes,
          "resampled comparison publish");

    uint8_t out_a[TEST_CHUNK * 2u * sizeof(float)];
    uint8_t out_b[TEST_CHUNK * 2u * sizeof(float)];
    int equal = 1;
    for (int chunk = 0; chunk < 300 && equal; chunk++) {
        uint32_t ga = wc3_mixer_render(legacy, out_a, TEST_CHUNK);
        uint32_t gb = wc3_mixer_render(snapshot, out_b, TEST_CHUNK);
        equal = ga == gb && memcmp(out_a, out_b, ga) == 0;
    }
    check(equal, "resampled snapshot render is byte-identical to the legacy path");

    wc3_mixer_voice_remove(legacy, hl);
    wc3_mixer_voice_remove(snapshot, hs);
    wc3_mixer_voice_release(lv);
    wc3_mixer_voice_release(sv);
    free(lp);
    free(sp);
    wc3_mixer_deinit(legacy);
    wc3_mixer_deinit(snapshot);
    free(legacy);
    free(snapshot);
}

static void test_byte_identical_resampled(void)
{
    static const uint32_t formats[][2] = {
        { 16u, 2u }, { 16u, 1u }, { 8u, 2u }, { 8u, 1u },
    };
    for (size_t i = 0; i < sizeof formats / sizeof formats[0]; i++)
        for (int float_output = 1; float_output >= 0; float_output--)
            resampled_parity_case(formats[i][0], formats[i][1], float_output);
}

/* ---- threaded 10^6-frame race ---------------------------------------- */

static Wc3PcmMixer *g_stress_mixer;
static Wc3Voice *g_stress_voice;
static uint8_t *g_stress_pcm;
static _Atomic int g_stress_latest;
static _Atomic int g_stress_published;
static _Atomic int g_stress_done;
static _Atomic int g_stress_failed;

static void *stress_writer(void *arg)
{
    (void)arg;
    uint8_t src[TEST_BYTES];
    int version = 1;
    while (!atomic_load_explicit(&g_stress_done, memory_order_acquire)) {
        fill_version(src, sizeof src, (int16_t)version);
        for (;;) {
            uint32_t got = wc3_voice_publish(g_stress_voice, 0u, src,
                                             sizeof src);
            if (got == sizeof src) break;
            if (atomic_load_explicit(&g_stress_failed,
                                     memory_order_relaxed))
                return NULL;
            if (atomic_load_explicit(&g_stress_done, memory_order_acquire))
                return NULL;
            sched_yield();
        }
        atomic_store_explicit(&g_stress_latest, version,
                              memory_order_release);
        atomic_fetch_add_explicit(&g_stress_published, 1,
                                  memory_order_relaxed);
        if (++version >= STRESS_MAX_VERSION) version = 1;
    }
    return NULL;
}

static void test_threaded_stress(void)
{
    g_stress_mixer = new_mixer();
    g_stress_pcm = NULL;
    g_stress_voice = g_stress_mixer
        ? new_voice(g_stress_mixer, &g_stress_pcm, 1) : NULL;
    check(g_stress_mixer != NULL && g_stress_voice != NULL,
          "stress voice created");
    if (!g_stress_voice) return;
    atomic_store_explicit(&g_stress_latest, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stress_published, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stress_done, 0, memory_order_relaxed);
    atomic_store_explicit(&g_stress_failed, 0, memory_order_relaxed);

    pthread_t writer;
    check(pthread_create(&writer, NULL, stress_writer, NULL) == 0,
          "stress writer started");

    while (atomic_load_explicit(&g_stress_latest,
                                memory_order_acquire) == 0)
        sched_yield();

    float out[TEST_CHUNK * 2u];
    int uniform = 1;
    int no_zero = 1;
    int16_t last_version = 0;
    int published_seen = atomic_load_explicit(&g_stress_published,
                                              memory_order_acquire);
    for (uint32_t chunk = 0u; chunk < STRESS_CHUNKS; chunk++) {
        /* Keep at least one publish between chunks: the stale window is one
         * ring revolution, and a descheduled writer must not turn a valid
         * chunk into the stale mute that this test is not measuring. */
        while (atomic_load_explicit(&g_stress_published,
                                    memory_order_acquire) == published_seen)
            sched_yield();
        published_seen = atomic_load_explicit(&g_stress_published,
                                              memory_order_acquire);
        uint32_t got = wc3_mixer_render(g_stress_mixer, out, TEST_CHUNK);
        if (got != TEST_CHUNK * 2u * sizeof(float)) {
            uniform = 0;
            break;
        }
        int16_t version = 0;
        if (!chunk_is_uniform(out, TEST_CHUNK, &version)) {
            printf("stress state chunk=%u active=%u refs=%u/%u/%u "
                   "pubs=%llu/%llu/%llu "
                   "published=%llu playing=%d loop=%d position=%.2f "
                   "stale=%u latest=%d done=%d count=%d\n",
                   chunk,
                   atomic_load_explicit(&g_stress_voice->snap_active,
                                        memory_order_acquire),
                   atomic_load_explicit(&g_stress_voice->snap_refs[0],
                                        memory_order_acquire),
                   atomic_load_explicit(&g_stress_voice->snap_refs[1],
                                        memory_order_acquire),
                   atomic_load_explicit(&g_stress_voice->snap_refs[2],
                                        memory_order_acquire),
                   (unsigned long long)atomic_load_explicit(
                       &g_stress_voice->snap_pub[0], memory_order_acquire),
                   (unsigned long long)atomic_load_explicit(
                       &g_stress_voice->snap_pub[1], memory_order_acquire),
                   (unsigned long long)atomic_load_explicit(
                       &g_stress_voice->snap_pub[2], memory_order_acquire),
                   (unsigned long long)atomic_load_explicit(
                       &g_stress_voice->published_frame, memory_order_acquire),
                   (int)atomic_load_explicit(&g_stress_voice->playing,
                                             memory_order_acquire),
                   (int)atomic_load_explicit(&g_stress_voice->loop,
                                             memory_order_acquire),
                   g_stress_voice->position,
                   atomic_load_explicit(&g_stress_voice->stale_frames,
                                        memory_order_relaxed),
                   atomic_load_explicit(&g_stress_latest,
                                        memory_order_acquire),
                   atomic_load_explicit(&g_stress_done,
                                        memory_order_acquire),
                   atomic_load_explicit(&g_stress_published,
                                        memory_order_relaxed));
            uniform = 0;
            break;
        }
        if (version <= 0) no_zero = 0;
        last_version = version;
    }
    atomic_store_explicit(&g_stress_done, 1, memory_order_release);
    check(uniform, "1M-frame stress: every chunk is one complete version");
    check(no_zero, "1M-frame stress: no silent valid chunk");
    check(last_version > 0, "1M-frame stress rendered published PCM");

    (void)pthread_join(writer, NULL);
    check(!atomic_load_explicit(&g_stress_failed, memory_order_relaxed),
          "stress writer completed without failure");
    check(atomic_load_explicit(&g_stress_published, memory_order_relaxed) > 0,
          "stress writer published throughout the render");
    check(atomic_load_explicit(&g_stress_latest, memory_order_relaxed) > 0,
          "stress writer reached a published version");
    for (uint32_t i = 0u; i < WC3_VOICE_SNAPSHOTS; i++)
        check(atomic_load_explicit(&g_stress_voice->snap_refs[i],
                                   memory_order_acquire) == 0u,
              "stress left no snapshot refs");

    wc3_mixer_voice_remove(g_stress_mixer, 1u);
    wc3_mixer_voice_release(g_stress_voice);
    free(g_stress_pcm);
    wc3_mixer_deinit(g_stress_mixer);
    free(g_stress_mixer);
    g_stress_voice = NULL;
    g_stress_pcm = NULL;
    g_stress_mixer = NULL;
}

int main(void)
{
    test_legacy_negative_control();
#if WC3_DEBUG
    test_debug_stale_counters();
    test_seq_retry_counter();
#endif
    test_publish_atomicity();
    test_held_snapshot_survives_three_publishes();
    test_acquire_recheck_with_writer_inside();
    test_no_free_snapshot_returns_nomem();
    test_reset_zeroes_all_snapshots();
    test_remove_release_lifetime();
    test_byte_identical_nonconcurrent_render();
    test_byte_identical_resampled();
    test_idle_chunk_is_silence();
    test_output_layouts();
    test_output_conversion_parity();
    test_threaded_stress();

    int failures = atomic_load_explicit(&g_failures, memory_order_relaxed);
    if (failures) {
        printf("audio_snapshot: %d failure(s)\n", failures);
        return 1;
    }
    printf("audio_snapshot: C-1 reproduced on legacy path; triple snapshot "
           "atomicity, refs, NOMEM, byte parity and 1M-frame race passed\n");
    return 0;
}
