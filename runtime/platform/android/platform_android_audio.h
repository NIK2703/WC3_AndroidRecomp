/* AAudio stream, mixer-voice and callback helpers for
 * platform_android.c.  Moved verbatim out of the translation unit to keep
 * its source under R4; include it where the block used to sit. */
#ifndef WC3_PLATFORM_ANDROID_PLATFORM_ANDROID_AUDIO_H
#define WC3_PLATFORM_ANDROID_PLATFORM_ANDROID_AUDIO_H

static int32_t audio_frames_for_ms(AAudioStream *stream, int32_t rate,
                                   int32_t ms);

#if WC3_DEBUG
#define AUDIO_LOG(...) \
    __android_log_print(ANDROID_LOG_INFO, "wc3audio", __VA_ARGS__)
#else
#define AUDIO_LOG(...) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_AUDIO
typedef struct AndroidAudioTap AndroidAudioTap;
#endif

typedef struct AndroidAudioStream {
    _Atomic int callback_users;
    /* C-8: control-path users that hold a stream/voice pointer.  close()
     * unregisters first, then waits for this to drain before freeing
     * PCM/mixer storage. */
    _Atomic int api_users;
    _Atomic int closing;
    _Atomic int silent;
    _Atomic int lost;
    _Atomic uint32_t lost_events;
    _Atomic int started;

    /* Measured AAudio buffer depth after applying the fixed target. */
    _Atomic int32_t buffer_frames;

    /* stream is written by the supervisor and read by close under lifecycle. */
    AAudioStream *stream;
    pthread_mutex_t lifecycle;
    sem_t wake;
    pthread_t supervisor;
    int supervisor_started;

    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits;

    /* Voice mixer: one primary looping voice created at open(), plus the
     * voices DirectSound registers.  The AAudio callback renders only this
     * mixer; there is no linear or pull transport. */
    Wc3PcmMixer mixer;
    uint8_t *voice_pcm[WC3_MIXER_VOICES];
    uintptr_t primary_voice;
    uint32_t device_rate;
    uint32_t stream_slot;
    int float_output;

    /* S-4: non-RT starvation diagnostics and measured xrun growth. */
    _Atomic int32_t last_xruns;
    _Atomic uint32_t pump_ticks;

#if WC3_DEBUG && WC3_DEBUG_AUDIO
    /* N-16b: optional non-RT post-mix fixture.  NULL in a normal run. */
    AndroidAudioTap *tap;
#endif
} AndroidAudioStream;

#if WC3_DEBUG && WC3_DEBUG_AUDIO
/* N-16b: post-mix device fixture.  The RT callback only converts and pushes
 * into this preallocated ring.  fopen/fwrite/flush and logging happen on the
 * writer thread or at open/close, never in the callback. */
#define WC3_AUDIO_TAP_RING_BYTES (1u << 20)
#define WC3_AUDIO_TAP_LIMIT      (8u << 20)

struct AndroidAudioTap {
    Wc3AudioTapRing ring;
    uint8_t *ring_pcm;
    FILE *file;
    pthread_t writer;
    _Atomic int stop;
    _Atomic uint32_t file_bytes;
    _Atomic int truncated;
    _Atomic int format_invalid;
    int writer_started;
    uint32_t rate;
    uint32_t channels;
    int is_float;
};

static void *android_audio_tap_writer(void *arg)
{
    AndroidAudioTap *tap = (AndroidAudioTap *)arg;
    uint8_t buf[16384];
    unsigned flushes = 0u;

    /* P2: fixture I/O is background work.  slow() is 0 when the policy or
     * the slow cluster is absent, so this is a no-op on a two-core cpuset. */
    (void)wc3_affinity_apply_current(wc3_affinity_slow());

    for (;;) {
        uint32_t got;
        while ((got = wc3_audio_tap_pop(&tap->ring, buf, sizeof buf)) != 0u) {
            uint32_t written = atomic_load_explicit(&tap->file_bytes,
                                                    memory_order_relaxed);
            uint32_t remaining = written < WC3_AUDIO_TAP_LIMIT
                ? WC3_AUDIO_TAP_LIMIT - written : 0u;
            if (got > remaining) {
                got = remaining;
                atomic_store_explicit(&tap->truncated, 1,
                                      memory_order_release);
            }
            if (got) {
                if (fwrite(buf, 1, got, tap->file) != got) {
                    atomic_store_explicit(&tap->truncated, 1,
                                          memory_order_release);
                    break;
                }
                written += got;
                atomic_store_explicit(&tap->file_bytes, written,
                                      memory_order_relaxed);
                if ((++flushes % 64u) == 0u) fflush(tap->file);
            }
            if (written >= WC3_AUDIO_TAP_LIMIT) {
                atomic_store_explicit(&tap->truncated, 1,
                                      memory_order_release);
                break;
            }
        }
        if (atomic_load_explicit(&tap->stop, memory_order_acquire))
            break;
        struct timespec pause = { 0, 10u * 1000u * 1000u };
        (void)nanosleep(&pause, NULL);
    }
    return NULL;
}

static void android_audio_tap_start(AndroidAudioStream *st)
{
    const char *dir = getenv("WC3_DATA_DIR");
    char path[768];
    int n;
    if (!st || st->tap || !dir || !*dir) return;
    n = snprintf(path, sizeof path, "%s/audio_out_dump_on", dir);
    if (n < 0 || n >= (int)sizeof path) return;
    FILE *probe = fopen(path, "rb");
    if (!probe) return;
    fclose(probe);

    AndroidAudioTap *tap = (AndroidAudioTap *)calloc(1, sizeof *tap);
    if (!tap) return;
    tap->ring_pcm = (uint8_t *)malloc(WC3_AUDIO_TAP_RING_BYTES);
    if (!tap->ring_pcm ||
        wc3_audio_tap_init(&tap->ring, tap->ring_pcm,
                           WC3_AUDIO_TAP_RING_BYTES) != 0) {
        free(tap->ring_pcm);
        free(tap);
        return;
    }
    n = snprintf(path, sizeof path, "%s/audio_out_dump.pcm", dir);
    if (n < 0 || n >= (int)sizeof path) {
        free(tap->ring_pcm);
        free(tap);
        return;
    }
    tap->file = fopen(path, "wb");
    if (!tap->file) {
        free(tap->ring_pcm);
        free(tap);
        return;
    }
    tap->rate = st->device_rate ? st->device_rate : st->sample_rate;
    tap->channels = st->channels;
    tap->is_float = st->float_output;
    atomic_init(&tap->stop, 0);
    atomic_init(&tap->file_bytes, 0u);
    atomic_init(&tap->truncated, 0);
    atomic_init(&tap->format_invalid, 0);
    if (pthread_create(&tap->writer, NULL, android_audio_tap_writer, tap) != 0) {
        fclose(tap->file);
        free(tap->ring_pcm);
        free(tap);
        return;
    }
    /* Publish the tap only after the writer exists: a concurrent close must
     * never observe st->tap and skip join because writer_started was not set
     * yet. */
    tap->writer_started = 1;
    st->tap = tap;
    AUDIO_LOG("[audioout] start rate=%u ch=%u fmt=%s ring=%u limit=%u",
              tap->rate, tap->channels, tap->is_float ? "f32" : "s16",
              WC3_AUDIO_TAP_RING_BYTES, WC3_AUDIO_TAP_LIMIT);
}

static void android_audio_tap_stop(AndroidAudioStream *st)
{
    AndroidAudioTap *tap = st ? st->tap : NULL;
    if (!tap) return;
    atomic_store_explicit(&tap->stop, 1, memory_order_release);
    if (tap->writer_started)
        (void)pthread_join(tap->writer, NULL);
    fflush(tap->file);
    AUDIO_LOG("[audioout] stop bytes=%u rate=%u ch=%u fmt=%s dropped=%u "
              "truncated=%d format_invalid=%d",
              atomic_load_explicit(&tap->file_bytes, memory_order_relaxed),
              tap->rate, tap->channels, tap->is_float ? "f32" : "s16",
              wc3_audio_tap_dropped(&tap->ring),
              atomic_load_explicit(&tap->truncated, memory_order_relaxed),
              atomic_load_explicit(&tap->format_invalid, memory_order_relaxed));
    fclose(tap->file);
    free(tap->ring_pcm);
    free(tap);
    st->tap = NULL;
}

static void android_audio_tap_push(AndroidAudioStream *st, const void *pcm,
                                   uint32_t bytes)
{
    AndroidAudioTap *tap = st ? st->tap : NULL;
    if (!tap || !pcm || bytes == 0u) return;
    if (tap->rate != (st->device_rate ? st->device_rate : st->sample_rate) ||
        tap->channels != st->channels ||
        tap->is_float != st->float_output) {
        atomic_store_explicit(&tap->format_invalid, 1, memory_order_release);
        return;
    }
    if (tap->is_float) {
        if ((bytes % 4u) != 0u) return;
        (void)wc3_audio_tap_push_f32(&tap->ring, (const float *)pcm,
                                     bytes / 4u);
    } else {
        if ((bytes % 2u) != 0u) return;
        (void)wc3_audio_tap_push_s16(&tap->ring, (const int16_t *)pcm,
                                     bytes / 2u);
    }
}
#else
#define android_audio_tap_start(st) ((void)0)
#define android_audio_tap_stop(st) ((void)0)
#define android_audio_tap_push(st, pcm, bytes) ((void)0)
#endif

/* voice_remove() frees the shadow PCM as soon as the guest releases a
 * DirectSound buffer.  A render callback may already be inside that voice, so
 * the producer side waits for render_users to drain before freeing.  This is
 * a quiescence wait, not a lock: render() never waits for it. */
static void android_audio_wait_render_idle(Wc3PcmMixer *mixer)
{
    const Wc3Platform *p = wc3_platform();
    while (wc3_mixer_render_users(mixer) != 0u) {
        if (p && p->thread.yield)
            p->thread.yield(p->thread.ctx);
        else
            sched_yield();
    }
}

/* Start the device exactly once.  N-19 calls this from android_audio_open so
 * the callback plays silence before the first DirectSound publish; the same function
 * stays the idempotent retry for a reopened stream and for producers that run
 * before open() has returned.  Never called from the AAudio callback. */
static int android_audio_ensure_started(AndroidAudioStream *st)
{
    if (!st) return -1;
    if (atomic_load_explicit(&st->closing, memory_order_acquire)) return -1;
    if (atomic_load_explicit(&st->started, memory_order_acquire)) return 0;
    int started = 0;
    pthread_mutex_lock(&st->lifecycle);
    AAudioStream *stream = st->stream;
    if (stream && !atomic_load_explicit(&st->started, memory_order_acquire)) {
        aaudio_result_t rc = AAudioStream_requestStart(stream);
        if (rc == AAUDIO_OK) {
            atomic_store_explicit(&st->started, 1, memory_order_release);
            started = 1;
        } else {
            AUDIO_LOG("AAudio requestStart failed %d", (int)rc);
        }
    } else if (stream) {
        started = atomic_load_explicit(&st->started, memory_order_acquire);
    }
    pthread_mutex_unlock(&st->lifecycle);
    return started ? 0 : -1;
}

/* S-4: runs on the NON-RT supervisor pump, never in the AAudio callback.
 * Growth is a measured reaction to a real xrun, one burst at a time, bounded
 * by WC3_AUDIO_MAX_MS.  The report is diagnostics only: it introduces no new
 * gate threshold and never changes PCM content. */
static void android_audio_service(AndroidAudioStream *st)
{
    pthread_mutex_lock(&st->lifecycle);
    AAudioStream *stream = st->stream;
    if (!stream) {
        pthread_mutex_unlock(&st->lifecycle);
        return;
    }

    int32_t xruns = AAudioStream_getXRunCount(stream);
    int32_t last = atomic_load_explicit(&st->last_xruns,
                                        memory_order_relaxed);
    int32_t burst = AAudioStream_getFramesPerBurst(stream);
    int32_t size = AAudioStream_getBufferSizeInFrames(stream);
    /* The growth ceiling is measured in the ACTUAL device rate. */
    int32_t device_rate = (int32_t)st->device_rate;
    if (device_rate <= 0) device_rate = (int32_t)st->sample_rate;
    int32_t max = audio_frames_for_ms(stream, device_rate,
                                      WC3_AUDIO_MAX_MS);
    if (xruns > last && burst > 0 && size > 0 && size < max) {
        int32_t grown = size + burst;
        if (grown > max) grown = max;
        (void)AAudioStream_setBufferSizeInFrames(stream, grown);
        size = AAudioStream_getBufferSizeInFrames(stream);
    }
    if (xruns >= 0)
        atomic_store_explicit(&st->last_xruns, xruns, memory_order_relaxed);
    atomic_store_explicit(&st->buffer_frames, size, memory_order_release);
    pthread_mutex_unlock(&st->lifecycle);

#if WC3_DEBUG && WC3_DEBUG_AUDIO
    uint32_t tick = atomic_fetch_add_explicit(&st->pump_ticks, 1u,
                                              memory_order_relaxed);
    if ((tick & 127u) == 0u) {
        uint32_t active = 0u, callback_peak = 0u;
        uint64_t clipped = 0u;
        float peak = 0.0f;
        wc3_mixer_stats(&st->mixer, &active, &clipped, &peak,
                        &callback_peak);
        AUDIO_LOG("[wc3audio] mix xruns=%d buffer=%d burst=%d "
                  "active=%u peak=%.4f clipped=%llu callbackPeak=%u us",
                  xruns, size, burst, active, (double)peak,
                  (unsigned long long)clipped, callback_peak);
    }
#endif
}static aaudio_data_callback_result_t audio_data_callback(
    AAudioStream *stream, void *user, void *audio_data, int32_t num_frames)
{
    AndroidAudioStream *st = (AndroidAudioStream *)user;
    (void)stream;
    if (!st || num_frames <= 0) return AAUDIO_CALLBACK_RESULT_CONTINUE;
    if (atomic_load_explicit(&st->closing, memory_order_acquire))
        return AAUDIO_CALLBACK_RESULT_STOP;

    atomic_fetch_add_explicit(&st->callback_users, 1, memory_order_acq_rel);
    if (atomic_load_explicit(&st->closing, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&st->callback_users, 1, memory_order_acq_rel);
        return AAUDIO_CALLBACK_RESULT_STOP;
    }

    uint32_t out_bpf = st->float_output ? st->channels * 4u
                                        : st->channels * 2u;
    uint32_t need = (uint32_t)num_frames * out_bpf;
    int silent = atomic_load_explicit(&st->silent, memory_order_acquire);
    if (silent) {
        memset(audio_data, 0, (size_t)need);
        atomic_fetch_sub_explicit(&st->callback_users, 1,
                                  memory_order_acq_rel);
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    /* The voice mixer is the only producer.  It pulls looping voices,
     * resamples to the DEVICE rate and fills the complete callback block. */
#if WC3_DEBUG && WC3_DEBUG_AUDIO
    /* Measured only for the WC3_DEBUG_AUDIO log below: two clock reads, a
     * division and an atomic RMW per callback are debug work, and this is the
     * realtime callback, where the least work wins. */
    const uint64_t started = android_monotonic_ns(NULL);
#endif
    uint32_t got = wc3_mixer_render(&st->mixer, audio_data,
                                   (uint32_t)num_frames);
    if (got < need)
        memset((uint8_t *)audio_data + got, 0, need - got);
#if WC3_DEBUG && WC3_DEBUG_AUDIO
    const uint64_t elapsed_ns = android_monotonic_ns(NULL) - started;
    const uint32_t elapsed_us = (uint32_t)(elapsed_ns / 1000u);
    uint32_t peak = atomic_load_explicit(&st->mixer.callback_peak_us,
                                         memory_order_relaxed);
    while (elapsed_us > peak &&
           !atomic_compare_exchange_weak_explicit(
               &st->mixer.callback_peak_us, &peak, elapsed_us,
               memory_order_relaxed, memory_order_relaxed)) {}
#endif

    /* N-16b: post-mix fixture.  The tap is a preallocated lock-free push;
     * no file I/O happens in the RT callback. */
    android_audio_tap_push(st, audio_data, need);

    atomic_fetch_sub_explicit(&st->callback_users, 1, memory_order_acq_rel);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

static void audio_error_callback(AAudioStream *stream, void *user,
                                 aaudio_result_t error)
{
    AndroidAudioStream *st = (AndroidAudioStream *)user;
    (void)stream;
    (void)error;
    if (!st) return;
    atomic_fetch_add_explicit(&st->callback_users, 1, memory_order_acq_rel);
    atomic_store_explicit(&st->lost, 1, memory_order_release);
    atomic_fetch_add_explicit(&st->lost_events, 1, memory_order_acq_rel);
    (void)sem_post(&st->wake);
    AUDIO_LOG("AAudio error %d", (int)error);
    atomic_fetch_sub_explicit(&st->callback_users, 1, memory_order_acq_rel);
}

static int32_t audio_frames_for_ms(AAudioStream *stream, int32_t rate,
                                   int32_t ms)
{
    int32_t burst = AAudioStream_getFramesPerBurst(stream);
    int32_t want = (int32_t)((int64_t)rate * ms / 1000);
    int32_t cap = AAudioStream_getBufferCapacityInFrames(stream);
    if (burst > 0 && want > 0)
        want = ((want + burst - 1) / burst) * burst;
    if (want < burst) want = burst;
    if (cap > 0 && want > cap) want = cap;
    return want;
}

static AAudioStream *audio_create_stream(AndroidAudioStream *st,
                                         int allow_float)
{
    static const aaudio_performance_mode_t modes[] = {
        AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
        AAUDIO_PERFORMANCE_MODE_NONE,
    };
    /* The stream opens PCM_FLOAT at the DEVICE rate and resamples in the mixer.
     * PCM_I16 is the compatibility fallback when a driver refuses float. */
    static const aaudio_format_t formats[] = {
        AAUDIO_FORMAT_PCM_FLOAT,
        AAUDIO_FORMAT_PCM_I16,
    };
    const int32_t rate = (int32_t)st->sample_rate;
    int32_t capacity_rate = rate;
    if (capacity_rate < WC3_AUDIO_REFERENCE_RATE)
        capacity_rate = WC3_AUDIO_REFERENCE_RATE;
    if (capacity_rate > WC3_AUDIO_MAX_RATE)
        capacity_rate = WC3_AUDIO_MAX_RATE;

    for (size_t f = allow_float ? 0u : 1u;
         f < sizeof formats / sizeof formats[0]; f++) {
      for (size_t m = 0; m < sizeof modes / sizeof modes[0]; m++) {
        AAudioStreamBuilder *builder = NULL;
        aaudio_result_t result = AAudio_createStreamBuilder(&builder);
        if (result != AAUDIO_OK || !builder) {
            AUDIO_LOG("AAudio builder failed %d", (int)result);
            return NULL;
        }

        AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
        AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
        AAudioStreamBuilder_setPerformanceMode(builder, modes[m]);
        AAudioStreamBuilder_setFormat(builder, formats[f]);
        AAudioStreamBuilder_setChannelCount(builder, (int32_t)st->channels);
        /* Deliberately NO setSampleRate(): the device chooses its own rate and
         * the host mixer converts the guest rate.  Forcing the guest rate was
         * the reason AAudio could silently disagree with the producer. */
        AAudioStreamBuilder_setDataCallback(builder, audio_data_callback, st);
        AAudioStreamBuilder_setErrorCallback(builder, audio_error_callback, st);
        /* Reserve headroom for growth up to WC3_AUDIO_MAX_MS.  Use at least
         * the 48 kHz reference rate: the device may run at 48 kHz while the
         * guest opened at 22.05 kHz, and a capacity sized from the guest rate
         * would cap growth at ~46 ms instead of 100 ms. */
        AAudioStreamBuilder_setBufferCapacityInFrames(
            builder, (int32_t)((int64_t)capacity_rate *
                               WC3_AUDIO_MAX_MS / 1000));

        AAudioStream *stream = NULL;
        result = AAudioStreamBuilder_openStream(builder, &stream);
        AAudioStreamBuilder_delete(builder);
        if (result != AAUDIO_OK || !stream) {
            AUDIO_LOG("AAudio open fmt=%d mode=%d failed %d",
                      (int)f, (int)m, (int)result);
            if (stream) AAudioStream_close(stream);
            continue;
        }

        int32_t actual = AAudioStream_getSampleRate(stream);
        if (actual <= 0) actual = rate;
        int32_t actual_ch = AAudioStream_getChannelCount(stream);
        if (actual_ch > 0 && actual_ch != (int32_t)st->channels) {
            AUDIO_LOG("AAudio changed channels %d -> %d",
                      (int)st->channels, (int)actual_ch);
            AAudioStream_close(stream);
            continue;
        }
        /* LOW_LATENCY streams on MediaTek/Unisoc cap capacity at two bursts,
         * which is too small for the measured 50 ms guest buffers.  Fall back
         * to a normal-latency stream instead of shipping a starving sink. */
        int32_t target = audio_frames_for_ms(stream, actual,
                                             WC3_AUDIO_TARGET_MS);
        if (m == 0 &&
            AAudioStream_getBufferCapacityInFrames(stream) < target) {
            AUDIO_LOG("AAudio low-latency capacity too small, using NONE");
            AAudioStream_close(stream);
            continue;
        }
        if (target > 0)
            (void)AAudioStream_setBufferSizeInFrames(stream, target);

        int32_t granted = AAudioStream_getBufferSizeInFrames(stream);
        atomic_store_explicit(&st->buffer_frames, granted,
                              memory_order_release);

        st->device_rate = (uint32_t)actual;
        st->float_output = formats[f] == AAUDIO_FORMAT_PCM_FLOAT;
        /* A device switch must not wipe the voices; only the output shape. */
        st->mixer.rate = (uint32_t)actual;
        st->mixer.float_output = st->float_output;
        st->mixer.channels = st->channels;

        /* A freshly opened stream is stopped.  android_audio_open() starts it
         * during open (N-19); a device switch explicitly calls
         * android_audio_ensure_started() after swapping the stream.  No silent
         * callback run happens before the first publish simply because the
         * producer has not written yet. */
        atomic_store_explicit(&st->started, 0, memory_order_release);
        /* The stream open path resets soundLastXruns after every open.
         * The reopened AAudio stream counts xruns from zero, so keeping the
         * old device's count here would suppress S-4 growth until the new
         * stream exceeded it. */
        atomic_store_explicit(&st->last_xruns, 0, memory_order_relaxed);

        AUDIO_LOG("AAudio opened fmt=%d mode=%d rate=%d guest=%d ch=%d "
                  "buffer=%d", (int)f, (int)m, (int)actual,
                  (int)st->sample_rate, (int)st->channels, (int)granted);
        return stream;
      }
    }
    return NULL;
}

static int audio_sleep_interruptible(AndroidAudioStream *st, uint32_t ms)
{
    while (ms) {
        if (atomic_load_explicit(&st->closing, memory_order_acquire)) return -1;
        uint32_t chunk = ms > 50u ? 50u : ms;
        struct timespec ts;
        ts.tv_sec = 0;
        ts.tv_nsec = (long)chunk * 1000000L;
        (void)nanosleep(&ts, NULL);
        ms -= chunk;
    }
    return 0;
}

static void *audio_supervisor(void *arg)
{
    AndroidAudioStream *st = (AndroidAudioStream *)arg;
    unsigned failures = 0;

    /* P2: the 100 ms service tick is background work; keep it off both the
     * main core and the big cluster when a slow one exists. */
    (void)wc3_affinity_apply_current(wc3_affinity_slow());

    for (;;) {
        /* Periodic service tick: xrun growth and the health report must run
         * even when the device never posts an error.  The old completion pump
         * is gone; this timeout is the only non-RT wake source. */
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 100000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        int wait_result;
        do {
            wait_result = sem_timedwait(&st->wake, &ts);
        } while (wait_result != 0 && errno == EINTR);
        if (wait_result != 0 && errno != ETIMEDOUT) break;
        if (atomic_load_explicit(&st->closing, memory_order_acquire)) break;

        android_audio_service(st);
        if (atomic_load_explicit(&st->silent, memory_order_acquire)) continue;
        if (!atomic_load_explicit(&st->lost, memory_order_acquire)) continue;

        uint32_t seen = atomic_load_explicit(&st->lost_events,
                                             memory_order_acquire);

        pthread_mutex_lock(&st->lifecycle);
        AAudioStream *old = st->stream;
        st->stream = NULL;
        pthread_mutex_unlock(&st->lifecycle);
        if (old) {
            (void)AAudioStream_requestStop(old);
            (void)AAudioStream_close(old);
        }
        /* AAudioStream_close() tears down the callback, but be explicit: the
         * mixer's rate/float_output/channels are consumed by the RT thread and
         * are only safe to change after the last callback has left. */
        while (atomic_load_explicit(&st->callback_users,
                                    memory_order_acquire) != 0)
            android_poll_pause();

        unsigned shift = failures < 4u ? failures : 4u;
        if (audio_sleep_interruptible(st, 50u << shift) != 0) break;

        AAudioStream *fresh = audio_create_stream(st, st->primary_voice != 0u);
        if (fresh) {
            pthread_mutex_lock(&st->lifecycle);
            if (atomic_load_explicit(&st->closing, memory_order_acquire)) {
                pthread_mutex_unlock(&st->lifecycle);
                (void)AAudioStream_requestStop(fresh);
                (void)AAudioStream_close(fresh);
                break;
            }
            st->stream = fresh;
            if (AAudioStream_requestStart(fresh) == AAUDIO_OK)
                atomic_store_explicit(&st->started, 1,
                                      memory_order_release);
            pthread_mutex_unlock(&st->lifecycle);

            atomic_store_explicit(&st->lost, 0, memory_order_release);
            failures = 0;
            if (atomic_load_explicit(&st->lost_events,
                                     memory_order_acquire) != seen) {
                atomic_store_explicit(&st->lost, 1, memory_order_release);
                (void)sem_post(&st->wake);
            }
            AUDIO_LOG("AAudio reopened");
        } else {
            failures++;
            if (failures >= WC3_AUDIO_REOPEN_MAX) {
                atomic_store_explicit(&st->silent, 1, memory_order_release);
                AUDIO_LOG("AAudio silent sink after %u failures", failures);
            } else {
                atomic_store_explicit(&st->lost, 1, memory_order_release);
                (void)sem_post(&st->wake);
            }
        }
    }

    pthread_mutex_lock(&st->lifecycle);
    AAudioStream *stream = st->stream;
    st->stream = NULL;
    pthread_mutex_unlock(&st->lifecycle);
    if (stream) {
        (void)AAudioStream_requestStop(stream);
        (void)AAudioStream_close(stream);
    }
    return NULL;
}

static int android_audio_voice_add(void *ctx, uintptr_t handle,
                                   uint32_t rate, uint32_t channels,
                                   uint32_t bits, uint32_t bytes,
                                   uintptr_t *out_voice);
static void android_audio_register_stream(AndroidAudioStream *st);
static void android_audio_unregister_stream(AndroidAudioStream *st);

/* N-19: the primary ring must hold seven 50 ms headers (five Miles headers
 * plus reset headroom) at up to 192 kHz.  Round to 1 KiB so the voice's slot
 * layout and the 1 KiB staging pool share one alignment. */
static uint32_t android_audio_primary_ring_bytes(uint32_t rate,
                                                 uint32_t out_align)
{
    if (!rate || !out_align) return 0u;
    uint64_t bytes = ((uint64_t)rate / 20u) * out_align + out_align;
    uint64_t header = ((bytes + WC3_VOICE_SLOT_BYTES - 1u) /
                       WC3_VOICE_SLOT_BYTES) * WC3_VOICE_SLOT_BYTES;
    uint64_t ring = 7u * header;
    if (ring < WC3_VOICE_MIN_RING_BYTES) ring = WC3_VOICE_MIN_RING_BYTES;
    ring = ((ring + WC3_VOICE_SLOT_BYTES - 1u) /
            WC3_VOICE_SLOT_BYTES) * WC3_VOICE_SLOT_BYTES;
    if (ring > (uint64_t)WC3_VOICE_MAX_SLOTS * WC3_VOICE_SLOT_BYTES)
        return 0u;
    return (uint32_t)ring;
}

/* N-18: the primary voice publishes whole-ring snapshot versions.  Its PCM
 * allocation is three full rings (3 * slots * 1 KiB); the generic voice_add()
 * stays one-ring/per-slot for DirectSound buffers. */
static int android_audio_primary_add(AndroidAudioStream *st, uint32_t rate,
                                     uint32_t channels, uint32_t bits,
                                     uint32_t bytes, uintptr_t *out_voice)
{
    if (!st || !out_voice || !st->stream_slot) return -1;
    *out_voice = 0;
    uint32_t bpf = channels * (bits / 8u);
    if (bpf == 0u || (WC3_VOICE_SLOT_BYTES % bpf) != 0u ||
        bytes < bpf || (bytes % bpf) != 0u) return -1;
    uint32_t slots = (bytes + WC3_VOICE_SLOT_BYTES - 1u) /
                     WC3_VOICE_SLOT_BYTES;
    if (slots == 0u || slots > WC3_VOICE_MAX_SLOTS) return -1;
    size_t total = (size_t)slots * WC3_VOICE_SLOT_BYTES *
                   WC3_VOICE_SNAPSHOTS;
    uint8_t *pcm = (uint8_t *)calloc(1, total);
    if (!pcm) return -1;
    uintptr_t local = 0;
    if (wc3_mixer_voice_add_snapshot(&st->mixer, pcm, bytes, rate, channels,
                                     bits, &local) != 0) {
        free(pcm);
        return -1;
    }
    st->voice_pcm[(size_t)local - 1u] = pcm;
    *out_voice = ((uintptr_t)st->stream_slot << 16) | local;
    return 0;
}

static int android_audio_open(void *ctx, uint32_t sample_rate,
                              uint32_t channels, uint32_t bits,
                              uintptr_t *out)
{
    (void)ctx;
    if (!out) return -1;
    *out = 0;
    /* The launch settings can turn sound off.  Refusing here is what keeps
     * the audio subsystem unloaded: no AAudio stream means no real-time
     * callback thread, no mixer and no supervisor thread exist. */
    if (!wc3_sound_enabled()) {
        AUDIO_LOG("sound disabled by the launch settings; no AAudio stream");
        return -1;
    }
    if (bits != 8u && bits != 16u) return -1;
    if (sample_rate < 8000u || sample_rate > 192000u) return -1;
    if (channels < 1u || channels > 8u) return -1;

    AndroidAudioStream *st = (AndroidAudioStream *)calloc(1, sizeof *st);
    if (!st) return -1;
    st->sample_rate = sample_rate;
    st->channels = channels;
    st->bits = bits;

    if (pthread_mutex_init(&st->lifecycle, NULL) != 0) {
        free(st);
        return -1;
    }
    if (sem_init(&st->wake, 0, 0) != 0) {
        pthread_mutex_destroy(&st->lifecycle);
        free(st);
        return -1;
    }

    atomic_init(&st->callback_users, 0);
    atomic_init(&st->api_users, 0);
    atomic_init(&st->closing, 0);
    atomic_init(&st->silent, 0);
    atomic_init(&st->lost, 0);
    atomic_init(&st->lost_events, 0);
    atomic_init(&st->started, 0);
    atomic_init(&st->buffer_frames, 0);
    atomic_init(&st->last_xruns, 0);
    atomic_init(&st->pump_ticks, 0);

    AAudioStream *stream = audio_create_stream(st, 1);
    if (!stream) {
        sem_destroy(&st->wake);
        pthread_mutex_destroy(&st->lifecycle);
        free(st);
        return -1;
    }
    st->stream = stream;

    /* One mixer at the ACTUAL device rate owns one primary looping voice.
     * The guest rate/format is a voice property only; rate conversion belongs
     * to wc3_mixer_render(), never to the HLE. */
    android_audio_register_stream(st);
    uint32_t guest_bpf = channels * (bits / 8u);
    uint32_t primary_bytes = android_audio_primary_ring_bytes(
        st->sample_rate, guest_bpf);
    if (primary_bytes == 0u ||
        wc3_mixer_init(&st->mixer,
                       st->device_rate ? st->device_rate : st->sample_rate,
                       st->channels, st->float_output) != 0 ||
        android_audio_primary_add(st, st->sample_rate, st->channels, st->bits,
                                  primary_bytes,
                                  &st->primary_voice) != 0) {
        AUDIO_LOG("primary voice unavailable; audio open fails");
        st->primary_voice = 0;
        (void)AAudioStream_requestStop(stream);
        (void)AAudioStream_close(stream);
        st->stream = NULL;
        sem_destroy(&st->wake);
        pthread_mutex_destroy(&st->lifecycle);
        android_audio_unregister_stream(st);
        for (unsigned i = 0; i < WC3_MIXER_VOICES; i++)
            free(st->voice_pcm[i]);
        wc3_mixer_deinit(&st->mixer);
        free(st);
        return -1;
    }

    if (pthread_create(&st->supervisor, NULL, audio_supervisor, st) != 0) {
        (void)AAudioStream_requestStop(stream);
        (void)AAudioStream_close(stream);
        while (atomic_load_explicit(&st->callback_users,
                                    memory_order_acquire) != 0)
            android_poll_pause();
        sem_destroy(&st->wake);
        pthread_mutex_destroy(&st->lifecycle);
        android_audio_unregister_stream(st);
        for (unsigned i = 0; i < WC3_MIXER_VOICES; i++) free(st->voice_pcm[i]);
        wc3_mixer_deinit(&st->mixer);
        free(st);
        return -1;
    }
    st->supervisor_started = 1;
    /* N-16b: arm the optional post-mix tap before requestStart(), so the
     * first callback is captured.  Failure is diagnostic-only. */
    android_audio_tap_start(st);

    if (android_audio_ensure_started(st) != 0) {
        AUDIO_LOG("AAudio failed to start during open");
        atomic_store_explicit(&st->closing, 1, memory_order_release);
        (void)sem_post(&st->wake);
        (void)pthread_join(st->supervisor, NULL);
        st->supervisor_started = 0;
        pthread_mutex_lock(&st->lifecycle);
        AAudioStream *failed = st->stream;
        st->stream = NULL;
        pthread_mutex_unlock(&st->lifecycle);
        if (failed) {
            (void)AAudioStream_requestStop(failed);
            (void)AAudioStream_close(failed);
        }
        while (atomic_load_explicit(&st->callback_users,
                                    memory_order_acquire) != 0)
            android_poll_pause();
        android_audio_tap_stop(st);
        sem_destroy(&st->wake);
        pthread_mutex_destroy(&st->lifecycle);
        android_audio_unregister_stream(st);
        for (unsigned i = 0; i < WC3_MIXER_VOICES; i++)
            free(st->voice_pcm[i]);
        wc3_mixer_deinit(&st->mixer);
        free(st);
        return -1;
    }

    *out = (uintptr_t)st;
    return 0;
}

/* ---- host-owned looping voices --------------------------------------- */
/* Voice handles encode the owning stream so the platform table can stay
 * ctx-free: high 16 bits = stream slot + 1, low 16 bits = mixer voice + 1. */
#define WC3_AUDIO_STREAM_SLOTS 8u
static AndroidAudioStream *g_audio_streams[WC3_AUDIO_STREAM_SLOTS];
static _Atomic uint32_t g_audio_stream_next;
/* Serializes stream table publication against lookup+ref.  Control path only;
 * the RT callback never touches this table or this lock. */
static pthread_mutex_t g_audio_stream_lock = PTHREAD_MUTEX_INITIALIZER;

static void android_audio_register_stream(AndroidAudioStream *st)
{
    uint32_t slot = atomic_fetch_add_explicit(&g_audio_stream_next, 1u,
                                              memory_order_relaxed) %
                    WC3_AUDIO_STREAM_SLOTS;
    st->stream_slot = slot + 1u;
    pthread_mutex_lock(&g_audio_stream_lock);
    g_audio_streams[slot] = st;
    pthread_mutex_unlock(&g_audio_stream_lock);
}

static void android_audio_unregister_stream(AndroidAudioStream *st)
{
    if (!st || !st->stream_slot || st->stream_slot > WC3_AUDIO_STREAM_SLOTS)
        return;
    pthread_mutex_lock(&g_audio_stream_lock);
    if (g_audio_streams[st->stream_slot - 1u] == st)
        g_audio_streams[st->stream_slot - 1u] = NULL;
    pthread_mutex_unlock(&g_audio_stream_lock);
}

static void android_audio_stream_release(AndroidAudioStream *st)
{
    if (st) atomic_fetch_sub_explicit(&st->api_users, 1, memory_order_acq_rel);
}

/* Find a stream and take an api_users ref while the table lock is held, so
 * close() cannot unregister and free it between lookup and ref. */
static AndroidAudioStream *android_audio_stream_acquire(AndroidAudioStream *hint)
{
    AndroidAudioStream *st = NULL;
    pthread_mutex_lock(&g_audio_stream_lock);
    if (hint) {
        for (unsigned i = 0; i < WC3_AUDIO_STREAM_SLOTS; i++) {
            if (g_audio_streams[i] == hint) { st = hint; break; }
        }
    } else {
        st = g_audio_streams[0];
    }
    if (st && !atomic_load_explicit(&st->closing, memory_order_acquire)) {
        atomic_fetch_add_explicit(&st->api_users, 1, memory_order_acq_rel);
    } else {
        st = NULL;
    }
    pthread_mutex_unlock(&g_audio_stream_lock);
    return st;
}

static AndroidAudioStream *android_audio_stream_acquire_slot(uint32_t slot)
{
    AndroidAudioStream *st = NULL;
    pthread_mutex_lock(&g_audio_stream_lock);
    if (slot && slot <= WC3_AUDIO_STREAM_SLOTS)
        st = g_audio_streams[slot - 1u];
    if (st && !atomic_load_explicit(&st->closing, memory_order_acquire)) {
        atomic_fetch_add_explicit(&st->api_users, 1, memory_order_acq_rel);
    } else {
        st = NULL;
    }
    pthread_mutex_unlock(&g_audio_stream_lock);
    return st;
}

static Wc3Voice *android_audio_voice(uintptr_t voice,
                                     AndroidAudioStream **out_stream,
                                     uintptr_t *out_local)
{
    uint32_t slot = (uint32_t)(voice >> 16);
    uintptr_t local = voice & 0xFFFFu;
    if (!slot || slot > WC3_AUDIO_STREAM_SLOTS || !local) return NULL;
    AndroidAudioStream *st = android_audio_stream_acquire_slot(slot);
    if (!st) return NULL;
    Wc3Voice *v = wc3_mixer_voice(&st->mixer, local);
    if (!v) {
        android_audio_stream_release(st);
        return NULL;
    }
    if (out_stream) *out_stream = st;
    if (out_local) *out_local = local;
    return v;
}

static int android_audio_voice_add(void *ctx, uintptr_t handle,
                                   uint32_t rate, uint32_t channels,
                                   uint32_t bits, uint32_t bytes,
                                   uintptr_t *out_voice)
{
    (void)ctx;
    /* DirectSoundCreate has no WINMM stream handle: fall back to the first
     * registered device, which already owns the primary voice. */
    AndroidAudioStream *st = android_audio_stream_acquire(
        (AndroidAudioStream *)handle);
    if (!st || !out_voice || !st->stream_slot) {
        android_audio_stream_release(st);
        return -1;
    }
    *out_voice = 0;
    uint32_t slots = (bytes + WC3_VOICE_SLOT_BYTES - 1u) /
                     WC3_VOICE_SLOT_BYTES;
    if (slots == 0u || slots > WC3_VOICE_MAX_SLOTS ||
        bytes > WC3_VOICE_MAX_SLOTS * WC3_VOICE_SLOT_BYTES) {
        android_audio_stream_release(st);
        return -1;
    }
    uint8_t *pcm = (uint8_t *)malloc((size_t)slots * WC3_VOICE_SLOT_BYTES);
    if (!pcm) {
        android_audio_stream_release(st);
        return -1;
    }
    uintptr_t local = 0;
    if (wc3_mixer_voice_add(&st->mixer, pcm, bytes, rate, channels, bits,
                            &local) != 0) {
        free(pcm);
        android_audio_stream_release(st);
        return -1;
    }
    st->voice_pcm[(size_t)local - 1u] = pcm;
    *out_voice = ((uintptr_t)st->stream_slot << 16) | local;
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_remove(void *ctx, uintptr_t voice)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    uintptr_t local = 0;
    Wc3Voice *v = android_audio_voice(voice, &st, &local);
    if (!v) return -1;
    if (wc3_mixer_voice_remove(&st->mixer, local) != 0) {
        android_audio_stream_release(st);
        return -1;
    }
    android_audio_wait_render_idle(&st->mixer);
    while (atomic_load_explicit(&v->publishing, memory_order_acquire) != 0)
        android_poll_pause();
    while (atomic_load_explicit(&v->resetting, memory_order_acquire) != 0)
        android_poll_pause();
    wc3_mixer_voice_release(v);
    free(st->voice_pcm[(size_t)local - 1u]);
    st->voice_pcm[(size_t)local - 1u] = NULL;
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_publish(void *ctx, uintptr_t voice,
                                       uint64_t frame_base,
                                       const void *frames, uint32_t bytes,
                                       uint32_t *written)
{
    (void)ctx;
    if (written) *written = 0;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v || !frames || bytes == 0u) {
        android_audio_stream_release(st);
        return -1;
    }
    uint32_t got = wc3_voice_publish(v, frame_base, frames, bytes);
    if (!got) {
        android_audio_stream_release(st);
        return -1;
    }
    if (written) *written = got;
    android_audio_ensure_started(st);
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_publish2(void *ctx, uintptr_t voice,
                                        uint64_t frame_base1,
                                        const void *frames1, uint32_t bytes1,
                                        uint64_t frame_base2,
                                        const void *frames2, uint32_t bytes2,
                                        uint32_t *written)
{
    (void)ctx;
    if (written) *written = 0;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v || (bytes1 != 0u && !frames1) ||
        (bytes2 != 0u && !frames2) || (bytes1 == 0u && bytes2 == 0u)) {
        android_audio_stream_release(st);
        return -1;
    }
    uint32_t got = wc3_voice_publish2(v, frame_base1, frames1, bytes1,
                                      frame_base2, frames2, bytes2);
    if (!got) {
        android_audio_stream_release(st);
        return -1;
    }
    if (written) *written = got;
    android_audio_ensure_started(st);
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_published(void *ctx, uintptr_t voice)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v) return -1;
    int rc = wc3_voice_published(v);
    if (rc != 0) {
        android_audio_stream_release(st);
        return rc;
    }
    /* A zero-byte Unlock carries no PCM, so it must not start the device on
     * its own; the first real publish does that. */
    android_audio_stream_release(st);
    return 0;
}
static int android_audio_voice_position(void *ctx, uintptr_t voice,
                                        uint32_t *play_bytes,
                                        uint32_t *write_bytes,
                                        uint64_t *play_frame)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v) return -1;
    wc3_voice_position(v, st->mixer.rate, play_bytes, write_bytes, play_frame);
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_control(void *ctx, uintptr_t voice,
                                       int playing, int loop,
                                       uint32_t frequency, int volume,
                                       int pan)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v) return -1;
    wc3_voice_control(v, playing, loop, frequency, volume, pan);
    android_audio_stream_release(st);
    return 0;
}

static int android_audio_voice_seek(void *ctx, uintptr_t voice,
                                    uint64_t abs_frame)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v) return -1;
    int rc = wc3_voice_seek(v, abs_frame);
    android_audio_stream_release(st);
    return rc;
}
static int android_audio_voice_state(void *ctx, uintptr_t voice,
                                     uint32_t *playing, uint32_t *loop,
                                     uint64_t *position)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v) return -1;
    int rc = wc3_voice_state(v, playing, loop, position);
    android_audio_stream_release(st);
    return rc;
}

static uint32_t android_audio_voice_device_rate(void *ctx, uintptr_t voice)
{
    (void)ctx;
    AndroidAudioStream *st = NULL;
    Wc3Voice *v = android_audio_voice(voice, &st, NULL);
    if (!v || !st) return 0u;
    uint32_t rate = st->mixer.rate;
    android_audio_stream_release(st);
    return rate;
}

static uint32_t android_audio_device_rate(void *ctx, uintptr_t handle)
{
    (void)ctx;
    AndroidAudioStream *st = (AndroidAudioStream *)handle;
    return st ? st->device_rate : 0u;
}

static uintptr_t android_audio_primary_voice(void *ctx, uintptr_t handle)
{
    (void)ctx;
    AndroidAudioStream *st = (AndroidAudioStream *)handle;
    /* DirectSoundCreate has no stream handle; use the same first registered
     * stream fallback as voice_add(). */
    if (!st) st = g_audio_streams[0];
    return st ? st->primary_voice : 0u;
}

static int android_audio_close(void *ctx, uintptr_t handle)
{
    (void)ctx;
    AndroidAudioStream *st = (AndroidAudioStream *)handle;
    if (!st) return -1;
    if (atomic_exchange_explicit(&st->closing, 1, memory_order_acq_rel))
        return -1;

    /* Stop new voice lookups first.  A publisher that already took api_users
     * is waited out below; one that starts now sees closing and fails. */
    android_audio_unregister_stream(st);

    (void)sem_post(&st->wake);
    if (st->supervisor_started) {
        (void)pthread_join(st->supervisor, NULL);
    } else {
        pthread_mutex_lock(&st->lifecycle);
        AAudioStream *stream = st->stream;
        st->stream = NULL;
        pthread_mutex_unlock(&st->lifecycle);
        if (stream) {
            (void)AAudioStream_requestStop(stream);
            (void)AAudioStream_close(stream);
        }
    }

    while (atomic_load_explicit(&st->callback_users, memory_order_acquire) != 0)
        android_poll_pause();
    /* N-16b: no callback can push after callback_users reaches zero.  Stop the
     * writer and drain the fixture before any mixer/PCM storage is freed. */
    android_audio_tap_stop(st);
    /* C-8: no publish/remove/reset may still hold this stream.  Registered
     * voice calls cannot enter after the unregister above. */
    while (atomic_load_explicit(&st->api_users, memory_order_acquire) != 0)
        android_poll_pause();

    sem_destroy(&st->wake);
    pthread_mutex_destroy(&st->lifecycle);
    for (unsigned i = 0; i < WC3_MIXER_VOICES; i++) free(st->voice_pcm[i]);
    wc3_mixer_deinit(&st->mixer);
    free(st);
    return 0;
}

/* -------------------------------------------------------------------- log */


#endif /* WC3_PLATFORM_ANDROID_PLATFORM_ANDROID_AUDIO_H */
