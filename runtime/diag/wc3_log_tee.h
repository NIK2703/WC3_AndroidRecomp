/* wc3_log_tee.h - mirror selected logcat lines into the boot log.
 *
 * The Android boot log only sees stdout/stderr.  Diagnostics that call
 * __android_log_print() directly are invisible to wc3_crash_emit(), so a
 * crash report from another device cannot show the GPU, CPU, present or
 * direct-touch path that led to the crash.  wrappers installed with
 * -Wl,--wrap=__android_log_print route those lines here; this module writes
 * them to stderr (the redirected boot log) as well as to logcat.
 *
 * wc3_log_tee_enable() must run before the first logcat call of interest.
 * Lines are buffered until wc3_log_tee_flush(), which runs right after the
 * boot log is opened.  Release builds compile no-op stubs and add no wrap.
 */
#ifndef WC3_DIAG_WC3_LOG_TEE_H
#define WC3_DIAG_WC3_LOG_TEE_H

#ifdef __cplusplus
extern "C" {
#endif

void wc3_log_tee_enable(void);
void wc3_log_tee_flush(void);

#ifdef __cplusplus
}
#endif

#endif /* WC3_DIAG_WC3_LOG_TEE_H */
