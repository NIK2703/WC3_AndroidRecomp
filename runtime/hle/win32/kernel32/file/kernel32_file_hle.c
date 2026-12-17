/*
 * kernel32_file_hle.c - target-side path-case cache and archive read-ahead.
 *
 * The as-built h_create_file()/h_get_file_attributes() call ci_resolve() on
 * every request.  ci_resolve() first asks access(F_OK); only a case mismatch
 * falls back to opendir() + readdir() + strcasecmp().  The data directory is
 * effectively immutable during a session, so this module remembers the exact
 * leaf spelling and chains the original handler with a resolved path.  The
 * as-built GH handle table and all read/write/overlapped behaviour stay in
 * the as-built HLE.
 *
 * Exactness rules:
 *   - only the leaf is case-folded, matching ci_resolve();
 *   - an exact-spelling hit is passed through to the as-built live access;
 *   - a cached case-variant spelling is revalidated with access(host) and
 *     access(exact) before it is used;
 *   - a missing file is not positively cached;
 *   - a directory change flushes the cache;
 *   - CreateFileA with a create/truncate/write disposition invalidates the
 *     entry, because the requested spelling may now be the real one.
 *
 * O-27: the first read-only open of an archive also asks the kernel for
 * sequential read-ahead.  This is advisory only; it does not change file
 * offsets, handles or guest-visible data.
 */
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "kernel32_file_hle.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "cpu.h"
#include "file_hle.h"
#include "hle_bridge.h"
#include "guest_memory.h"
#include "wc3_debug.h"

#define FILE_PATH_MAX 512u
#define FILE_CACHE_ENTRIES 128u
#define FILE_PREFETCH_ENTRIES 32u
#define INVALID_HANDLE 0xFFFFFFFFu

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif

typedef struct FileCacheEntry {
    uint8_t kind; /* 0 = empty, 1 = exact path seen, 2 = resolved spelling */
    char key[FILE_PATH_MAX];
    char exact[FILE_PATH_MAX];
} FileCacheEntry;

typedef struct PrefetchEntry {
    uint8_t used;
    char path[FILE_PATH_MAX];
} PrefetchEntry;

static FileCacheEntry g_cache[FILE_CACHE_ENTRIES];
static unsigned g_cache_next;
static PrefetchEntry g_prefetch[FILE_PREFETCH_ENTRIES];
static unsigned g_prefetch_next;
static pthread_mutex_t g_cache_lock = PTHREAD_MUTEX_INITIALIZER;

static void (*g_previous_create_file)(CPU *c);
static void (*g_previous_get_attributes)(CPU *c);
static void (*g_previous_set_cwd)(CPU *c);

#if defined(WC3_W3L_GATEWAY_RUBATTLE)
/* 1.27.1.7085 war3.exe last-write time: 2016-12-09T06:05:09.9369520Z.
 * Android copies created through MTP/SAF do not preserve the Windows file
 * time, so CheckRevision would build a version string with the copy time and
 * the rubattle server would treat the client as an unknown build.  This is a
 * W3L-profile compatibility value, not a baseline change. */
#define W3L_WAR3_FILETIME 0x01D251E232879030ull
static void (*g_previous_find_first_file)(CPU *c);
static void (*g_previous_find_next_file)(CPU *c);

static int w3l_war3_exe_name(const char *name)
{
    const char *base = name;
    if (!name) return 0;
    for (const char *p = name; *p; p++) {
        if (*p == '\\' || *p == '/') base = p + 1;
    }
    return strcasecmp(base, "war3.exe") == 0;
}

static void w3l_patch_find_data(uint32_t dst)
{
    char name[260];
    if (!dst || !wc3_guest_ok_fast(dst, 318u)) return;
    const volatile uint8_t *name_bytes =
        (const volatile uint8_t *)(uintptr_t)guest_host_ptr(dst + 44u);
    size_t i = 0;
    for (; i + 1u < sizeof name; i++) {
        char ch = (char)name_bytes[i];
        name[i] = ch;
        if (!ch) break;
    }
    name[sizeof name - 1u] = '\0';
    if (!w3l_war3_exe_name(name)) return;

    const uint64_t ft = W3L_WAR3_FILETIME;
    const uintptr_t base = (uintptr_t)guest_host_ptr(dst);
    static const uint32_t offsets[] = { 4u, 12u, 20u };
    for (unsigned k = 0; k < sizeof offsets / sizeof offsets[0]; k++) {
        const uint32_t at = offsets[k];
        *(volatile uint32_t *)(base + at) = (uint32_t)ft;
        *(volatile uint32_t *)(base + at + 4u) = (uint32_t)(ft >> 32);
    }
}

static void w3l_find_first_file(CPU *c)
{
    void (*previous)(CPU *) = g_previous_find_first_file;
    uint32_t dst = wc3_legacy_arg32(c, 1);
    if (!previous) { c->eax = INVALID_HANDLE; return; }
    previous(c);
    if (c->eax != INVALID_HANDLE) w3l_patch_find_data(dst);
}

static void w3l_find_next_file(CPU *c)
{
    void (*previous)(CPU *) = g_previous_find_next_file;
    uint32_t dst = wc3_legacy_arg32(c, 1);
    if (!previous) { c->eax = 0; return; }
    previous(c);
    if (c->eax) w3l_patch_find_data(dst);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
static unsigned g_cache_debug_logs;
#define CACHE_LOG(...) do { \
        if (g_cache_debug_logs < 32u) { \
            g_cache_debug_logs++; \
            fprintf(stderr, "[file] " __VA_ARGS__); \
        } \
    } while (0)
#else
#define CACHE_LOG(...) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_HLE
static unsigned g_verify_logs;
#define VERIFY_LOG(...) do { \
        if (g_verify_logs < 512u) { \
            g_verify_logs++; \
            fprintf(stderr, "[verify] " __VA_ARGS__); \
        } \
    } while (0)
#else
#define VERIFY_LOG(...) ((void)0)
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
static unsigned g_battle_net_file_logs;
#define BNET_FILE_LOG(...) do { \
        if (g_battle_net_file_logs < 512u) { \
            g_battle_net_file_logs++; \
            fprintf(stderr, "[bnet] " __VA_ARGS__); \
        } \
    } while (0)
#else
#define BNET_FILE_LOG(...) ((void)0)
#endif

#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
/* The version-check file is the one place where "the open succeeded" is not
 * enough: the client then asks for its size/time, reads it, or hands it to
 * Storm.  Track handles whose path names the IX86 archive (HLE) or a
 * Battle.net input/cache file (BATTLE_NET), and log the complete file-I/O
 * sequence for those handles.  The as-built [file] read trace has a fixed
 * budget that is exhausted long before Battle.net starts. */
#define FILE_TRACE_HANDLES 64u
typedef struct FileTraceHandle {
    uint8_t used;
    uint32_t handle;
    char path[FILE_PATH_MAX];
} FileTraceHandle;

static FileTraceHandle g_file_trace_handles[FILE_TRACE_HANDLES];
static unsigned g_file_trace_next;
static pthread_mutex_t g_file_trace_lock = PTHREAD_MUTEX_INITIALIZER;

#if WC3_DEBUG && WC3_DEBUG_HLE
static int verify_path(const char *path)
{
    return path && (strstr(path, "IX86") != NULL ||
                    strstr(path, "ix86") != NULL);
}
#endif

#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
static int battle_net_path(const char *path)
{
    if (!path) return 0;
    return strstr(path, "IX86") != NULL ||
           strstr(path, "ix86") != NULL ||
           strstr(path, "realms.ini") != NULL ||
           strstr(path, "REALMS.INI") != NULL ||
           strstr(path, "bnserver-WAR3.ini") != NULL ||
           strstr(path, "BNSERVER-WAR3.INI") != NULL ||
           strstr(path, "bncache.dat") != NULL ||
           strstr(path, "BNCACHE.DAT") != NULL;
}
#endif

static int file_trace_path(const char *path)
{
#if WC3_DEBUG && WC3_DEBUG_HLE
    if (verify_path(path)) return 1;
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if (battle_net_path(path)) return 1;
#endif
    (void)path;
    return 0;
}

static void file_trace_track(uint32_t handle, const char *path)
{
    FileTraceHandle *slot = NULL;

    if (handle == INVALID_HANDLE || !file_trace_path(path)) return;
    pthread_mutex_lock(&g_file_trace_lock);
    for (unsigned i = 0; i < FILE_TRACE_HANDLES; i++) {
        if (g_file_trace_handles[i].used &&
            g_file_trace_handles[i].handle == handle) {
            slot = &g_file_trace_handles[i];
            break;
        }
    }
    if (!slot) {
        slot = &g_file_trace_handles[g_file_trace_next];
        g_file_trace_next = (g_file_trace_next + 1u) % FILE_TRACE_HANDLES;
        slot->used = 1;
        slot->handle = handle;
    }
    snprintf(slot->path, sizeof slot->path, "%s", path);
    pthread_mutex_unlock(&g_file_trace_lock);
}

static int file_trace_lookup(uint32_t handle, char *path, size_t capacity)
{
    int found = 0;

    if (!path || capacity < 2u) return 0;
    pthread_mutex_lock(&g_file_trace_lock);
    for (unsigned i = 0; i < FILE_TRACE_HANDLES; i++) {
        if (g_file_trace_handles[i].used &&
            g_file_trace_handles[i].handle == handle) {
            snprintf(path, capacity, "%s", g_file_trace_handles[i].path);
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_file_trace_lock);
    return found;
}

static void file_trace_forget(uint32_t handle)
{
    pthread_mutex_lock(&g_file_trace_lock);
    for (unsigned i = 0; i < FILE_TRACE_HANDLES; i++) {
        if (g_file_trace_handles[i].used &&
            g_file_trace_handles[i].handle == handle) {
            g_file_trace_handles[i].used = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_file_trace_lock);
}

#if WC3_DEBUG && WC3_DEBUG_HLE
static uint64_t verify_read_filetime(uint32_t ptr)
{
    if (!ptr || !wc3_guest_ok_fast(ptr, 8u)) return 0;
    return ((uint64_t)guest_ld32(ptr + 4u) << 32) |
           (uint64_t)guest_ld32(ptr);
}
#endif
#endif

static int path_is_foreign_drive(const char *guest)
{
    /* The target mapper keeps C: paths relative while the as-built win_path()
     * keeps a leading slash for a rooted C: path.  Do not cache those: the
     * fallback must continue to use the as-built spelling. */
    return guest && isalpha((unsigned char)guest[0]) && guest[1] == ':' &&
           guest[0] != 'Z' && guest[0] != 'z';
}

/* Lower-case only the leaf.  ci_resolve() does not recurse into directory
 * components, so neither may the cache. */
static void normalize_leaf(char *path)
{
    char *leaf = strrchr(path, '/');
    leaf = leaf ? leaf + 1 : path;
    for (; *leaf; leaf++) {
        if (*leaf >= 'A' && *leaf <= 'Z') *leaf = (char)(*leaf + ('a' - 'A'));
    }
}

static int make_key(const char *host, char *key, size_t capacity)
{
    size_t n;

    if (!host || !key || capacity < 2u) return 0;
    n = strlen(host);
    if (n >= capacity) return 0;
    memcpy(key, host, n + 1u);
    normalize_leaf(key);
    return 1;
}

static int cache_lookup(const char *key, char *exact, size_t capacity)
{
    int kind = 0;

    pthread_mutex_lock(&g_cache_lock);
    for (unsigned i = 0; i < FILE_CACHE_ENTRIES; i++) {
        if (!g_cache[i].kind || strcmp(g_cache[i].key, key) != 0) continue;
        kind = g_cache[i].kind;
        if (kind == 2)
            snprintf(exact, capacity, "%s", g_cache[i].exact);
        break;
    }
    pthread_mutex_unlock(&g_cache_lock);
    return kind;
}

static void cache_store(const char *key, const char *exact)
{
    FileCacheEntry *entry = NULL;

    if (!key || strlen(key) >= FILE_PATH_MAX) return;
    pthread_mutex_lock(&g_cache_lock);
    for (unsigned i = 0; i < FILE_CACHE_ENTRIES; i++) {
        if (g_cache[i].kind && strcmp(g_cache[i].key, key) == 0) {
            entry = &g_cache[i];
            break;
        }
    }
    if (!entry) {
        entry = &g_cache[g_cache_next];
        g_cache_next = (g_cache_next + 1u) % FILE_CACHE_ENTRIES;
        memset(entry, 0, sizeof *entry);
        snprintf(entry->key, sizeof entry->key, "%s", key);
    }
    if (exact && strlen(exact) < FILE_PATH_MAX) {
        entry->kind = 2;
        snprintf(entry->exact, sizeof entry->exact, "%s", exact);
    } else {
        entry->kind = 1;
        entry->exact[0] = '\0';
    }
    pthread_mutex_unlock(&g_cache_lock);
}

static void cache_remove(const char *key)
{
    if (!key) return;
    pthread_mutex_lock(&g_cache_lock);
    for (unsigned i = 0; i < FILE_CACHE_ENTRIES; i++) {
        if (g_cache[i].kind && strcmp(g_cache[i].key, key) == 0) {
            memset(&g_cache[i], 0, sizeof g_cache[i]);
            break;
        }
    }
    pthread_mutex_unlock(&g_cache_lock);
}

static void cache_clear_all(void)
{
    pthread_mutex_lock(&g_cache_lock);
    memset(g_cache, 0, sizeof g_cache);
    memset(g_prefetch, 0, sizeof g_prefetch);
    g_cache_next = 0;
    g_prefetch_next = 0;
    pthread_mutex_unlock(&g_cache_lock);
}

/* Find the real spelling of only the last path component.  The directory
 * prefix is copied verbatim, as in the as-built ci_resolve(). */
static int scan_leaf(const char *host, char *exact, size_t capacity)
{
    const char *slash = strrchr(host, '/');
    const char *leaf = slash ? slash + 1 : host;
    char dir[FILE_PATH_MAX];
    DIR *d;
    struct dirent *entry;
    int found = 0;

    if (!leaf[0] || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return 0;
    if (slash) {
        size_t n = (size_t)(slash - host);
        if (n >= sizeof dir) return 0;
        memcpy(dir, host, n);
        dir[n] = '\0';
    } else {
        snprintf(dir, sizeof dir, ".");
    }

    d = opendir(dir);
    if (!d) return 0;
    while ((entry = readdir(d)) != NULL) {
        if (!strcasecmp(entry->d_name, leaf)) {
            int written;
            if (slash) {
                written = snprintf(exact, capacity, "%.*s%s",
                                   (int)(slash - host) + 1, host,
                                   entry->d_name);
            } else {
                written = snprintf(exact, capacity, "%s", entry->d_name);
            }
            found = written >= 0 && (size_t)written < capacity;
            break;
        }
    }
    closedir(d);
    return found;
}

/* Returns 1 when `exact` differs from the requested spelling and should be
 * installed as the guest path; 0 means "call the as-built handler unchanged". */
static int resolve_path(const char *host, const char *key,
                        char *exact, size_t capacity)
{
    int kind = cache_lookup(key, exact, capacity);

    if (kind == 1) return 0;
    if (kind == 2) {
        /* The as-built ci_resolve() prefers the exact requested spelling
         * before it scans the directory.  Keep that precedence even when a
         * case-only variant was cached earlier: a file created with the
         * requested spelling must not be shadowed by the cached one. */
        if (access(host, F_OK) == 0) {
            cache_remove(key);
            return 0;
        }
        if (access(exact, F_OK) == 0) return 1;
        cache_remove(key);
    }

    if (access(host, F_OK) == 0) {
        cache_store(key, NULL);
        return 0;
    }
    if (scan_leaf(host, exact, capacity)) {
        if (strcmp(exact, host) == 0) {
            /* access() said no but readdir() found the same spelling.  Do not
             * turn this into a cache-hit loop; let the as-built handler decide. */
            return 0;
        }
        cache_store(key, exact);
        CACHE_LOG("resolve \"%s\" -> \"%s\"\n", host, exact);
        return 1;
    }
    return 0;
}

static int archive_path(const char *path)
{
    const char *leaf;
    const char *dot;

    if (!path || !path[0]) return 0;
    leaf = strrchr(path, '/');
    leaf = leaf ? leaf + 1 : path;
    dot = strrchr(leaf, '.');
    if (!dot) return 0;
    return !strcasecmp(dot, ".mpq") || !strcasecmp(dot, ".w3m") ||
           !strcasecmp(dot, ".w3x") || !strcasecmp(dot, ".w3n");
}

static int prefetch_seen(const char *path)
{
    int seen = 0;

    pthread_mutex_lock(&g_cache_lock);
    for (unsigned i = 0; i < FILE_PREFETCH_ENTRIES; i++) {
        if (g_prefetch[i].used && strcmp(g_prefetch[i].path, path) == 0) {
            seen = 1;
            break;
        }
    }
    pthread_mutex_unlock(&g_cache_lock);
    return seen;
}

static void prefetch_mark(const char *path)
{
    PrefetchEntry *entry;

    if (strlen(path) >= FILE_PATH_MAX) return;
    pthread_mutex_lock(&g_cache_lock);
    for (unsigned i = 0; i < FILE_PREFETCH_ENTRIES; i++) {
        if (g_prefetch[i].used && strcmp(g_prefetch[i].path, path) == 0) {
            pthread_mutex_unlock(&g_cache_lock);
            return;
        }
    }
    entry = &g_prefetch[g_prefetch_next];
    g_prefetch_next = (g_prefetch_next + 1u) % FILE_PREFETCH_ENTRIES;
    snprintf(entry->path, sizeof entry->path, "%s", path);
    entry->used = 1;
    pthread_mutex_unlock(&g_cache_lock);
}

static void prefetch_archive(const char *path)
{
    if (!archive_path(path) || prefetch_seen(path)) return;

#if defined(__ANDROID__) || defined(__linux__)
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    (void)posix_fadvise(fd, 0, 0, POSIX_FADV_SEQUENTIAL);
    close(fd);
    CACHE_LOG("fadvise sequential \"%s\"\n", path);
#else
    (void)path;
#endif
    prefetch_mark(path);
}

static void guest_path_from_host(const char *host, char *out, size_t capacity)
{
    size_t n = 0;

    if (!out || capacity < 2u) return;
    if (host && host[0] == '/') {
        if (n + 2u < capacity) {
            out[n++] = 'Z';
            out[n++] = ':';
        }
    }
    if (host) {
        for (; *host && n + 1u < capacity; host++)
            out[n++] = (*host == '/') ? '\\' : *host;
    }
    out[n] = '\0';
}

/* Install an exact spelling in the guest stack slot for arg0.  The as-built
 * handler only reads the string during this call, so the temporary block is
 * released immediately afterwards.  The original guest string is untouched. */
static uint32_t install_temp_path(CPU *c, const char *host)
{
    char guest_path[FILE_PATH_MAX + 16u];
    uint32_t address;
    size_t length;

    guest_path_from_host(host, guest_path, sizeof guest_path);
    length = strlen(guest_path);
    if (!length || length >= FILE_PATH_MAX) return 0;

    address = wc3_legacy_guest_alloc((uint32_t)length + 1u);
    if (!address) return 0;
    if (!wc3_guest_ok_fast(address, (uint32_t)length + 1u)) {
        wc3_legacy_guest_free(address);
        return 0;
    }
    volatile uint8_t *out =
        (volatile uint8_t *)(uintptr_t)guest_host_ptr(address);
    for (size_t i = 0; i < length; i++)
        out[i] = (uint8_t)guest_path[i];
    out[length] = 0;

    const uint32_t slot = c->esp + 4u;
    if (slot < c->esp || !wc3_guest_ok_fast(slot, 4u)) {
        wc3_legacy_guest_free(address);
        return 0;
    }
    guest_st32(slot, address);
    return address;
}

static void chained_create_file(CPU *c)
{
    void (*previous)(CPU *) = g_previous_create_file;
    uint32_t name;
    uint32_t access;
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    uint32_t share;
    uint32_t flags;
#endif
    uint32_t disposition;
    char guest[FILE_PATH_MAX];
    char host[FILE_PATH_MAX];
    char key[FILE_PATH_MAX];
    char exact[FILE_PATH_MAX];
    int cacheable = 0;
    int mutating = 0;
    int rewrite = 0;
    uint32_t temporary = 0;
    const char *opened;
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    int trace = 0;
#endif

    if (!previous) {
        c->eax = INVALID_HANDLE;
        return;
    }

    name = wc3_legacy_arg32(c, 0);
    access = wc3_legacy_arg32(c, 1);
    disposition = wc3_legacy_arg32(c, 4);
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    share = wc3_legacy_arg32(c, 3);
    flags = wc3_legacy_arg32(c, 5);
#endif
    mutating = disposition != 3u || (access & 0x40000000u) != 0;

    if (wc3_hle_msvcr80_read_guest_path(name, guest, sizeof guest) &&
        !path_is_foreign_drive(guest)) {
        wc3_hle_msvcr80_map_path(guest, host, sizeof host);
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
        trace = file_trace_path(host);
#endif
        if (make_key(host, key, sizeof key)) {
            cacheable = 1;
            if (mutating) cache_remove(key);
            rewrite = resolve_path(host, key, exact, sizeof exact);
        }
    }

    opened = rewrite ? exact : host;
    if (rewrite) temporary = install_temp_path(c, exact);
    previous(c);
    if (temporary) wc3_legacy_guest_free(temporary);

#if WC3_DEBUG && WC3_DEBUG_HLE
    if (trace && verify_path(opened)) {
        VERIFY_LOG("CreateFileA \"%s\" access=%08X share=%u disp=%u flags=%08X "
                   "-> h=%08X last=%u ra=%08X\n",
                   opened, access, share, disposition, flags, c->eax,
                   wc3_legacy_get_last_error(c), guest_ld32(c->esp));
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if (trace && battle_net_path(opened)) {
        BNET_FILE_LOG("CreateFileA \"%s\" access=%08X share=%u disp=%u "
                      "flags=%08X -> h=%08X last=%u ra=%08X\n",
                      opened, access, share, disposition, flags, c->eax,
                      wc3_legacy_get_last_error(c),
                      guest_ld32(c->esp));
    }
#endif
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    if (trace && c->eax != INVALID_HANDLE)
        file_trace_track(c->eax, opened);
#endif

    if (cacheable) {
        if (mutating) {
            cache_remove(key);
        } else if (c->eax != INVALID_HANDLE) {
            prefetch_archive(opened);
        }
    }
}

static void chained_get_attributes(CPU *c)
{
    void (*previous)(CPU *) = g_previous_get_attributes;
    uint32_t name;
    char guest[FILE_PATH_MAX];
    char host[FILE_PATH_MAX];
    char key[FILE_PATH_MAX];
    char exact[FILE_PATH_MAX];
    int rewrite = 0;
    uint32_t temporary = 0;
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    int trace = 0;
#endif

    if (!previous) {
        c->eax = INVALID_HANDLE;
        return;
    }

    host[0] = '\0';
    name = wc3_legacy_arg32(c, 0);
    if (wc3_hle_msvcr80_read_guest_path(name, guest, sizeof guest) &&
        !path_is_foreign_drive(guest)) {
        wc3_hle_msvcr80_map_path(guest, host, sizeof host);
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
        trace = file_trace_path(host);
#endif
        if (make_key(host, key, sizeof key))
            rewrite = resolve_path(host, key, exact, sizeof exact);
    }

    if (rewrite) temporary = install_temp_path(c, exact);
    previous(c);
    if (temporary) wc3_legacy_guest_free(temporary);

#if WC3_DEBUG && WC3_DEBUG_HLE
    if (trace && verify_path(host)) {
        VERIFY_LOG("GetFileAttributesA \"%s\" -> attr=%08X last=%u ra=%08X\n",
                   host, c->eax, wc3_legacy_get_last_error(c),
                   guest_ld32(c->esp));
    }
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
    if (trace && battle_net_path(host)) {
        BNET_FILE_LOG("GetFileAttributesA \"%s\" -> attr=%08X last=%u ra=%08X\n",
                      host, c->eax, wc3_legacy_get_last_error(c),
                      guest_ld32(c->esp));
    }
#endif
}

static void chained_set_current_directory(CPU *c)
{
    void (*previous)(CPU *) = g_previous_set_cwd;

    if (!previous) {
        c->eax = 0;
        return;
    }
    previous(c);
    if (c->eax) cache_clear_all();
}

#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
static void (*g_previous_read_file)(CPU *c);
static void (*g_previous_get_file_time)(CPU *c);
static void (*g_previous_get_file_size)(CPU *c);
static void (*g_previous_set_file_pointer)(CPU *c);
static void (*g_previous_close_handle)(CPU *c);

static void chained_read_file(CPU *c)
{
    void (*previous)(CPU *) = g_previous_read_file;
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t buffer = wc3_legacy_arg32(c, 1);
    uint32_t length = wc3_legacy_arg32(c, 2);
    uint32_t got = wc3_legacy_arg32(c, 3);
    uint32_t overlapped = wc3_legacy_arg32(c, 4);
    char path[FILE_PATH_MAX];
    int tracked = file_trace_lookup(handle, path, sizeof path);

    if (!previous) {
        c->eax = 0;
        return;
    }
    if (tracked) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("ReadFile h=%08X n=%u buf=%08X ov=%08X path=\"%s\"\n",
                       handle, length, buffer, overlapped, path);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("ReadFile h=%08X n=%u buf=%08X ov=%08X path=\"%s\"\n",
                          handle, length, buffer, overlapped, path);
#endif
    }
    previous(c);
    if (tracked) {
        uint32_t bytes = 0;
        if (got && wc3_guest_ok_fast(got, 4u))
            bytes = guest_ld32(got);
        else if (overlapped && wc3_guest_ok_fast(overlapped, 20u))
            bytes = guest_ld32(overlapped + 4u);
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("ReadFile h=%08X -> ret=%u bytes=%u last=%u\n",
                       handle, c->eax, bytes, wc3_legacy_get_last_error(c));
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("ReadFile h=%08X -> ret=%u bytes=%u last=%u\n",
                          handle, c->eax, bytes, wc3_legacy_get_last_error(c));
#endif
    }
}

static void chained_get_file_time(CPU *c)
{
    void (*previous)(CPU *) = g_previous_get_file_time;
    uint32_t handle = wc3_legacy_arg32(c, 0);
#if WC3_DEBUG && WC3_DEBUG_HLE
    uint32_t creation = wc3_legacy_arg32(c, 1);
    uint32_t access = wc3_legacy_arg32(c, 2);
    uint32_t write = wc3_legacy_arg32(c, 3);
#endif
    char path[FILE_PATH_MAX];
    int tracked = file_trace_lookup(handle, path, sizeof path);

    if (!previous) {
        c->eax = 0;
        return;
    }
    previous(c);
    if (tracked) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("GetFileTime h=%08X -> ret=%u cr=%016llX ac=%016llX "
                       "wr=%016llX last=%u path=\"%s\"\n",
                       handle, c->eax,
                       (unsigned long long)verify_read_filetime(creation),
                       (unsigned long long)verify_read_filetime(access),
                       (unsigned long long)verify_read_filetime(write),
                       wc3_legacy_get_last_error(c), path);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("GetFileTime h=%08X -> ret=%u last=%u path=\"%s\"\n",
                          handle, c->eax, wc3_legacy_get_last_error(c), path);
#endif
    }
}

static void chained_get_file_size(CPU *c)
{
    void (*previous)(CPU *) = g_previous_get_file_size;
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t high_ptr = wc3_legacy_arg32(c, 1);
    char path[FILE_PATH_MAX];
    int tracked = file_trace_lookup(handle, path, sizeof path);

    if (!previous) {
        c->eax = INVALID_HANDLE;
        return;
    }
    previous(c);
    if (tracked) {
        uint32_t high = 0;
        if (high_ptr && wc3_guest_ok_fast(high_ptr, 4u))
            high = guest_ld32(high_ptr);
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("GetFileSize h=%08X -> lo=%u hi=%u last=%u path=\"%s\"\n",
                       handle, c->eax, high, wc3_legacy_get_last_error(c), path);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("GetFileSize h=%08X -> lo=%u hi=%u last=%u path=\"%s\"\n",
                          handle, c->eax, high, wc3_legacy_get_last_error(c), path);
#endif
    }
}

static void chained_set_file_pointer(CPU *c)
{
    void (*previous)(CPU *) = g_previous_set_file_pointer;
    uint32_t handle = wc3_legacy_arg32(c, 0);
    uint32_t low = wc3_legacy_arg32(c, 1);
    uint32_t high_ptr = wc3_legacy_arg32(c, 2);
    uint32_t method = wc3_legacy_arg32(c, 3);
    char path[FILE_PATH_MAX];
    int tracked = file_trace_lookup(handle, path, sizeof path);

    if (!previous) {
        c->eax = INVALID_HANDLE;
        return;
    }
    previous(c);
    if (tracked) {
        uint32_t high = 0;
        if (high_ptr && wc3_guest_ok_fast(high_ptr, 4u))
            high = guest_ld32(high_ptr);
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("SetFilePointer h=%08X lo=%u hi=%08X method=%u -> "
                       "low=%u high=%u last=%u path=\"%s\"\n",
                       handle, low, high_ptr, method, c->eax, high,
                       wc3_legacy_get_last_error(c), path);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("SetFilePointer h=%08X lo=%u hi=%08X method=%u -> "
                          "low=%u high=%u last=%u path=\"%s\"\n",
                          handle, low, high_ptr, method, c->eax, high,
                          wc3_legacy_get_last_error(c), path);
#endif
    }
}

static void chained_close_handle(CPU *c)
{
    void (*previous)(CPU *) = g_previous_close_handle;
    uint32_t handle = wc3_legacy_arg32(c, 0);
    char path[FILE_PATH_MAX];
    int tracked = file_trace_lookup(handle, path, sizeof path);

    if (!previous) {
        c->eax = 0;
        return;
    }
    previous(c);
    if (tracked) {
#if WC3_DEBUG && WC3_DEBUG_HLE
        if (verify_path(path))
            VERIFY_LOG("CloseHandle h=%08X -> %u last=%u path=\"%s\"\n",
                       handle, c->eax, wc3_legacy_get_last_error(c), path);
#endif
#if WC3_DEBUG && WC3_DEBUG_BATTLE_NET
        if (battle_net_path(path))
            BNET_FILE_LOG("CloseHandle h=%08X -> %u last=%u path=\"%s\"\n",
                          handle, c->eax, wc3_legacy_get_last_error(c), path);
#endif
        file_trace_forget(handle);
    }
}
#endif

int wc3_hle_kernel32_file_install(void)
{
    if (wc3_legacy_hle_chain("KERNEL32.dll", "CreateFileA",
                             chained_create_file,
                             &g_previous_create_file) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "GetFileAttributesA",
                             chained_get_attributes,
                             &g_previous_get_attributes) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "SetCurrentDirectoryA",
                             chained_set_current_directory,
                             &g_previous_set_cwd) != 0)
        return -1;
#if WC3_DEBUG && (WC3_DEBUG_HLE || WC3_DEBUG_BATTLE_NET)
    if (wc3_legacy_hle_chain("KERNEL32.dll", "ReadFile",
                             chained_read_file,
                             &g_previous_read_file) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "GetFileTime",
                             chained_get_file_time,
                             &g_previous_get_file_time) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "GetFileSize",
                             chained_get_file_size,
                             &g_previous_get_file_size) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "SetFilePointer",
                             chained_set_file_pointer,
                             &g_previous_set_file_pointer) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "CloseHandle",
                             chained_close_handle,
                             &g_previous_close_handle) != 0)
        return -1;
#endif
#if defined(WC3_W3L_GATEWAY_RUBATTLE)
    if (wc3_legacy_hle_chain("KERNEL32.dll", "FindFirstFileA",
                             w3l_find_first_file,
                             &g_previous_find_first_file) != 0)
        return -1;
    if (wc3_legacy_hle_chain("KERNEL32.dll", "FindNextFileA",
                             w3l_find_next_file,
                             &g_previous_find_next_file) != 0)
        return -1;
#endif
    return 3;
}
