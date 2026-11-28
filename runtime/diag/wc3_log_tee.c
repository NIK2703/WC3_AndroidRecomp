#include "wc3_log_tee.h"

#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#ifndef WC3_DEBUG
#define WC3_DEBUG 0
#endif

#if WC3_DEBUG

#include <android/log.h>

#define WC3_LOG_TEE_LINE_MAX 2048u
#define WC3_LOG_TEE_BUF_MAX  (256u * 1024u)
#define WC3_LOG_TEE_TOTAL_MAX (8u * 1024u * 1024u)

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_enabled;
static int g_ready;
static int g_limit_hit;
static size_t g_total;
static char g_buf[WC3_LOG_TEE_BUF_MAX];
static size_t g_buf_len;

static void write_all(const char *data, size_t length)
{
    while (length) {
        ssize_t n = write(STDERR_FILENO, data, length);
        if (n <= 0)
            return;
        data += n;
        length -= (size_t)n;
    }
}

static const char *prio_letter(int prio)
{
    switch (prio) {
    case ANDROID_LOG_VERBOSE: return "V";
    case ANDROID_LOG_DEBUG:   return "D";
    case ANDROID_LOG_INFO:    return "I";
    case ANDROID_LOG_WARN:    return "W";
    case ANDROID_LOG_ERROR:   return "E";
    case ANDROID_LOG_FATAL:   return "F";
    case ANDROID_LOG_SILENT:  return "S";
    default:                  return "?";
    }
}

void wc3_log_tee_enable(void)
{
    pthread_mutex_lock(&g_lock);
    g_enabled = 1;
    pthread_mutex_unlock(&g_lock);
}

void wc3_log_tee_flush(void)
{
    pthread_mutex_lock(&g_lock);
    g_ready = 1;
    if (g_buf_len) {
        write_all(g_buf, g_buf_len);
        g_buf_len = 0;
    }
    pthread_mutex_unlock(&g_lock);
}

/* Formatting is done by the wrapper before it takes the lock, so a slow
 * vsnprintf never blocks another logging thread. */
void wc3_log_tee_emit(int prio, const char *tag, const char *message)
{
    char line[WC3_LOG_TEE_LINE_MAX];
    size_t length;
    int written;

    if (!tag || !message)
        return;

    written = snprintf(line, sizeof line, "[logcat %s/%s] %s\n",
                       prio_letter(prio), tag, message);
    if (written < 0)
        return;
    if ((size_t)written < sizeof line) {
        length = (size_t)written;
    } else {
        /* snprintf truncated: its NUL is the last byte; make the last
         * visible byte a newline so the boot log stays line-oriented. */
        length = sizeof line - 1u;
        line[length - 1u] = '\n';
    }

    pthread_mutex_lock(&g_lock);
    if (!g_enabled || g_limit_hit) {
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (g_total + length > WC3_LOG_TEE_TOTAL_MAX) {
        static const char limit[] =
            "[logcat] tee byte limit reached; later lines omitted\n";
        write_all(limit, sizeof limit - 1u);
        g_limit_hit = 1;
        pthread_mutex_unlock(&g_lock);
        return;
    }
    g_total += length;

    if (g_ready) {
        write_all(line, length);
    } else {
        if (length > sizeof g_buf) {
            pthread_mutex_unlock(&g_lock);
            return;
        }
        if (g_buf_len + length > sizeof g_buf) {
            /* Keep the newest lines when the early buffer fills. */
            size_t keep = sizeof g_buf - length;
            if (keep < g_buf_len) {
                memmove(g_buf, g_buf + (g_buf_len - keep), keep);
                g_buf_len = keep;
            }
        }
        memcpy(g_buf + g_buf_len, line, length);
        g_buf_len += length;
    }
    pthread_mutex_unlock(&g_lock);
}

/* --wrap=__android_log_print redirects every reference in the final .so
 * (including the statically linked DXVK shim) to these two functions. */
int __real___android_log_vprint(int prio, const char *tag, const char *fmt,
                                va_list ap);

int __wrap___android_log_vprint(int prio, const char *tag, const char *fmt,
                                va_list ap)
{
    char message[WC3_LOG_TEE_LINE_MAX];
    va_list copy;
    int n;

    va_copy(copy, ap);
    n = vsnprintf(message, sizeof message, fmt, copy);
    va_end(copy);
    if (n > 0 && (size_t)n < sizeof message)
        wc3_log_tee_emit(prio, tag, message);

    return __real___android_log_vprint(prio, tag, fmt, ap);
}

int __wrap___android_log_print(int prio, const char *tag, const char *fmt, ...)
{
    va_list ap;
    int result;

    va_start(ap, fmt);
    result = __wrap___android_log_vprint(prio, tag, fmt, ap);
    va_end(ap);
    return result;
}

#else /* !WC3_DEBUG */

void wc3_log_tee_enable(void) {}
void wc3_log_tee_flush(void) {}

#endif /* WC3_DEBUG */
