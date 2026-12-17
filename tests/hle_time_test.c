/*
 * hle_time_test.c - T0 contract test for the first M5 target module.
 *
 * The test links time_hle.c against a fake Wc3TimeApi and a fake shim.  It
 * checks the Windows-visible values, not just "a handler ran": SYSTEMTIME is
 * verified in Windows field order (the as-built code wrote it in struct tm
 * order), FILETIME is checked at the 100 ns boundary, and the local-time path
 * is checked through the platform callback.
 */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "cpu.h"
#include "platform.h"
#include "time_hle.h"

#define GUEST_BASE 0x10000u
#define GUEST_SIZE 0x10000u

static uint8_t g_mem[GUEST_SIZE];
uintptr_t g_guest_host_base = (uintptr_t)g_mem - GUEST_BASE;
static uint64_t g_mono_ns;
static uint64_t g_real_ns;

static void *guest_ptr(uint32_t addr, uint32_t size)
{
    if (addr < GUEST_BASE) return NULL;
    if ((uint64_t)addr + size > (uint64_t)GUEST_BASE + GUEST_SIZE) return NULL;
    return g_mem + (addr - GUEST_BASE);
}

static void put_str(uint32_t addr, const char *text)
{
    void *p = guest_ptr(addr, (uint32_t)strlen(text) + 1u);
    if (p) memcpy(p, text, strlen(text) + 1u);
}

int wc3_legacy_guest_ok(uint32_t addr, uint32_t size)
{
    return guest_ptr(addr, size) != NULL;
}

/* Production target modules call wc3_guest_ok_fast() inline.  This host
 * fixture does not link guest_memory.c; keep the page map unbuilt so the
 * inline fast path always defers to this out-of-line scan over the same
 * fixture range validator. */
typedef struct { uint32_t lo, hi; } Wc3GuestArenaStub;
uint8_t wc3_guest_page_map[1u << 20];
int wc3_guest_page_map_ready = 0;
const Wc3GuestArenaStub wc3_guest_arenas[1] = { { 0u, 0u } };
const unsigned wc3_guest_arena_count = 0u;

int wc3_guest_ok_scan(uint32_t addr, uint32_t size)
{
    return wc3_legacy_guest_ok(addr, size);
}

uint8_t wc3_legacy_rd8g(uint32_t addr)
{
    uint8_t v = 0;
    void *p = guest_ptr(addr, 1);
    if (p) memcpy(&v, p, 1);
    return v;
}

uint16_t wc3_legacy_rd16g(uint32_t addr)
{
    uint16_t v = 0;
    void *p = guest_ptr(addr, 2);
    if (p) memcpy(&v, p, 2);
    return v;
}

uint32_t wc3_legacy_rd32g(uint32_t addr)
{
    uint32_t v = 0;
    void *p = guest_ptr(addr, 4);
    if (p) memcpy(&v, p, 4);
    return v;
}

void wc3_legacy_wr8g(uint32_t addr, uint8_t value)
{
    void *p = guest_ptr(addr, 1);
    if (p) memcpy(p, &value, 1);
}

void wc3_legacy_wr16g(uint32_t addr, uint16_t value)
{
    void *p = guest_ptr(addr, 2);
    if (p) memcpy(p, &value, 2);
}

void wc3_legacy_wr32g(uint32_t addr, uint32_t value)
{
    void *p = guest_ptr(addr, 4);
    if (p) memcpy(p, &value, 4);
}

uint32_t wc3_legacy_arg32(const CPU *cpu, unsigned index)
{
    if (!cpu) return 0;
    return wc3_legacy_rd32g(cpu->esp + 4u + index * 4u);
}

#define MAX_OVERRIDES 32
static struct {
    char dll[32];
    char name[64];
    void (*impl)(CPU *);
} g_overrides[MAX_OVERRIDES];
static unsigned g_override_count;

int wc3_legacy_hle_override(const char *dll, const char *name,
                            void (*impl)(CPU *c))
{
    if (!dll || !name || !impl) return -1;
    if (g_override_count >= MAX_OVERRIDES) return -1;
    snprintf(g_overrides[g_override_count].dll,
             sizeof g_overrides[g_override_count].dll, "%s", dll);
    snprintf(g_overrides[g_override_count].name,
             sizeof g_overrides[g_override_count].name, "%s", name);
    g_overrides[g_override_count].impl = impl;
    g_override_count++;
    return 0;
}

/* The test bootstrap supplies every time row, so the add fallback is only here
 * to satisfy the target module's link contract. */
int wc3_legacy_hle_add(const char *dll, const char *name, int argc,
                       int cdecl_abi, void (*impl)(CPU *c))
{
    (void)argc;
    (void)cdecl_abi;
    return wc3_legacy_hle_override(dll, name, impl);
}

static void (*find_override(const char *name))(CPU *)
{
    for (unsigned i = 0; i < g_override_count; i++)
        if (strcmp(g_overrides[i].name, name) == 0)
            return g_overrides[i].impl;
    return NULL;
}

/* Fixed local time: 2024-02-29 15:34:56.789, i.e. UTC+3. */
static int fake_local_time(void *ctx, uint64_t unix_ns, int32_t *year,
                           int32_t *month, int32_t *day, int32_t *hour,
                           int32_t *minute, int32_t *second,
                           int32_t *millisecond)
{
    (void)ctx;
    (void)unix_ns;
    *year = 2024;
    *month = 2;
    *day = 29;
    *hour = 15;
    *minute = 34;
    *second = 56;
    *millisecond = 789;
    return 0;
}

static uint64_t fake_monotonic_ns(void *ctx)
{
    (void)ctx;
    return g_mono_ns;
}

static uint64_t fake_realtime_ns(void *ctx)
{
    (void)ctx;
    return g_real_ns;
}

static Wc3Platform g_platform;

const Wc3Platform *wc3_platform(void)
{
    return &g_platform;
}

static int fail(const char *what)
{
    fprintf(stderr, "FAIL: %s\n", what);
    return 1;
}

static void put_args(CPU *c, const uint32_t *args, unsigned count)
{
    const uint32_t stack = GUEST_BASE + 0x100u;
    memset(c, 0, sizeof *c);
    c->esp = stack;
    wc3_legacy_wr32g(stack, 0);
    for (unsigned i = 0; i < count; i++)
        wc3_legacy_wr32g(stack + 4u + i * 4u, args[i]);
}

static int call(const char *name, CPU *c)
{
    void (*fn)(CPU *) = find_override(name);
    if (!fn) return fail(name);
    fn(c);
    return 0;
}

static uint64_t read_u64(uint32_t addr)
{
    return (uint64_t)wc3_legacy_rd32g(addr) |
           ((uint64_t)wc3_legacy_rd32g(addr + 4) << 32);
}

#define CHECK(cond, what) do { if (!(cond)) return fail(what); } while (0)

int main(void)
{
    memset(&g_platform, 0, sizeof g_platform);
    g_platform.time.monotonic_ns = fake_monotonic_ns;
    g_platform.time.realtime_ns = fake_realtime_ns;
    g_platform.time.local_time = fake_local_time;

    const int installed = wc3_hle_kernel32_time_install();
    if (installed <= 0) return fail("install");

    CPU c;
    const uint32_t out = GUEST_BASE + 0x400u;
    uint32_t args[2];

    /* GetTickCount / timeGetTime: one monotonic source, milliseconds. */
    g_mono_ns = 1234567890123ull;
    put_args(&c, NULL, 0);
    if (call("GetTickCount", &c)) return 1;
    CHECK(c.eax == 1234567u, "GetTickCount value");
    put_args(&c, NULL, 0);
    if (call("timeGetTime", &c)) return 1;
    CHECK(c.eax == 1234567u, "timeGetTime value");

    /* QPC/QPF: nanoseconds and a 1 GHz frequency, as Miles expects. */
    args[0] = out;
    put_args(&c, args, 1);
    if (call("QueryPerformanceCounter", &c)) return 1;
    CHECK(c.eax == 1u, "QPC return");
    CHECK(read_u64(out) == g_mono_ns, "QPC value");
    put_args(&c, args, 1);
    if (call("QueryPerformanceFrequency", &c)) return 1;
    CHECK(c.eax == 1u, "QPF return");
    CHECK(read_u64(out) == 1000000000ull, "QPF value");

    /* 2024-02-29 12:34:56.789 UTC. */
    const uint64_t epoch_sec = 1709210096ull;
    g_real_ns = epoch_sec * 1000000000ull + 789000000ull;

    put_args(&c, args, 1);
    if (call("GetSystemTimeAsFileTime", &c)) return 1;
    CHECK(read_u64(out) == 116444736000000000ull + g_real_ns / 100ull,
          "GetSystemTimeAsFileTime value");

    put_args(&c, args, 1);
    if (call("GetSystemTime", &c)) return 1;
    CHECK(wc3_legacy_rd16g(out + 0) == 2024u, "SYSTEMTIME year");
    CHECK(wc3_legacy_rd16g(out + 2) == 2u, "SYSTEMTIME month");
    CHECK(wc3_legacy_rd16g(out + 4) == 4u, "SYSTEMTIME dayOfWeek");
    CHECK(wc3_legacy_rd16g(out + 6) == 29u, "SYSTEMTIME day");
    CHECK(wc3_legacy_rd16g(out + 8) == 12u, "SYSTEMTIME hour");
    CHECK(wc3_legacy_rd16g(out + 10) == 34u, "SYSTEMTIME minute");
    CHECK(wc3_legacy_rd16g(out + 12) == 56u, "SYSTEMTIME second");
    CHECK(wc3_legacy_rd16g(out + 14) == 789u, "SYSTEMTIME milliseconds");

    put_args(&c, args, 1);
    if (call("GetLocalTime", &c)) return 1;
    CHECK(wc3_legacy_rd16g(out + 8) == 15u, "local hour");
    CHECK(wc3_legacy_rd16g(out + 14) == 789u, "local milliseconds");

    /* SYSTEMTIME -> FILETIME -> SYSTEMTIME round trip. */
    const uint32_t st = GUEST_BASE + 0x800u;
    const uint32_t ft = GUEST_BASE + 0x900u;
    memset(guest_ptr(st, 16), 0, 16);
    wc3_legacy_wr16g(st + 0, 2024);
    wc3_legacy_wr16g(st + 2, 2);
    wc3_legacy_wr16g(st + 4, 4);
    wc3_legacy_wr16g(st + 6, 29);
    wc3_legacy_wr16g(st + 8, 12);
    wc3_legacy_wr16g(st + 10, 34);
    wc3_legacy_wr16g(st + 12, 56);
    wc3_legacy_wr16g(st + 14, 789);
    args[0] = st;
    args[1] = ft;
    put_args(&c, args, 2);
    if (call("SystemTimeToFileTime", &c)) return 1;
    CHECK(c.eax == 1u, "SystemTimeToFileTime return");
    const uint64_t expected_ft = 116444736000000000ull +
                                 epoch_sec * 10000000ull + 7890000ull;
    CHECK(read_u64(ft) == expected_ft, "SystemTimeToFileTime value");

    memset(guest_ptr(st, 16), 0, 16);
    args[0] = ft;
    args[1] = st;
    put_args(&c, args, 2);
    if (call("FileTimeToSystemTime", &c)) return 1;
    CHECK(c.eax == 1u, "FileTimeToSystemTime return");
    CHECK(wc3_legacy_rd16g(st + 6) == 29u, "FileTimeToSystemTime day");
    CHECK(wc3_legacy_rd16g(st + 8) == 12u, "FileTimeToSystemTime hour");
    CHECK(wc3_legacy_rd16g(st + 14) == 789u, "FileTimeToSystemTime ms");

    /* UTC+3 local conversion shifts by exactly three hours. */
    args[0] = ft;
    args[1] = out;
    put_args(&c, args, 2);
    if (call("FileTimeToLocalFileTime", &c)) return 1;
    CHECK(c.eax == 1u, "FileTimeToLocalFileTime return");
    CHECK(read_u64(out) == expected_ft + 3ull * 3600ull * 10000000ull,
          "FileTimeToLocalFileTime value");

    /* Current bias for UTC+3 is -180 minutes at offset 0. */
    args[0] = out;
    put_args(&c, args, 1);
    if (call("GetTimeZoneInformation", &c)) return 1;
    CHECK((int32_t)wc3_legacy_rd32g(out) == -180, "time zone bias");

    /* CompareFileTime keeps the Win32 sign convention. */
    const uint32_t ft2 = GUEST_BASE + 0xA00u;
    wc3_legacy_wr32g(ft, 10);
    wc3_legacy_wr32g(ft + 4, 0);
    wc3_legacy_wr32g(ft2, 20);
    wc3_legacy_wr32g(ft2 + 4, 0);
    args[0] = ft;
    args[1] = ft2;
    put_args(&c, args, 2);
    if (call("CompareFileTime", &c)) return 1;
    CHECK((int32_t)c.eax == -1, "CompareFileTime less");
    args[0] = ft2;
    args[1] = ft;
    put_args(&c, args, 2);
    if (call("CompareFileTime", &c)) return 1;
    CHECK((int32_t)c.eax == 1, "CompareFileTime greater");
    args[0] = ft;
    args[1] = ft;
    put_args(&c, args, 2);
    if (call("CompareFileTime", &c)) return 1;
    CHECK(c.eax == 0u, "CompareFileTime equal");

    /* Date/time formatting must use the fields, not return the pattern.
     * The oracle is ru-RU (0x0419), so names are CP1251 and the locale
     * short date is dd.MM.yyyy. */
    const uint32_t fmt = GUEST_BASE + 0xB00u;
    put_str(fmt, "dd.MM.yyyy");
    uint32_t fargs[6] = { 0, 0, st, 0, out, 64 };
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 11u, "GetDateFormatA size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "29.02.2024") == 0,
          "GetDateFormatA default");

    fargs[4] = 0;
    fargs[5] = 0;
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 11u, "GetDateFormatA size probe");

    fargs[3] = fmt;
    fargs[4] = out;
    fargs[5] = 64;
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 11u, "GetDateFormatA custom size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "29.02.2024") == 0,
          "GetDateFormatA custom");

    put_str(fmt, "ddd, dd MMM yyyy");
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 16u, "GetDateFormatA names size");
    CHECK(strcmp((const char *)guest_ptr(out, 32),
                 "\xD7\xF2, 29 \xF4\xE5\xE2 2024") == 0,
          "GetDateFormatA names");

    fargs[3] = 0;
    fargs[1] = 0x00000002u; /* DATE_LONGDATE */
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 19u, "GetDateFormatA long size");
    CHECK(strcmp((const char *)guest_ptr(out, 32),
                 "29 \xF4\xE5\xE2\xF0\xE0\xEB\xFF 2024 \xE3.") == 0,
          "GetDateFormatA long");

    fargs[1] = 0x00000008u; /* DATE_YEARMONTH */
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 13u, "GetDateFormatA year-month size");
    CHECK(strcmp((const char *)guest_ptr(out, 32),
                 "\xD4\xE5\xE2\xF0\xE0\xEB\xFC 2024") == 0,
          "GetDateFormatA year-month");

    fargs[1] = 0x00000080u; /* DATE_MONTHDAY, rejected by the oracle */
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 0u, "GetDateFormatA month-day");

    fargs[1] = 0;
    fargs[4] = out;
    fargs[5] = 4;
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 0u, "GetDateFormatA short buffer");

    const uint32_t bad = GUEST_BASE + 0xC00u;
    memcpy(guest_ptr(bad, 16), guest_ptr(st, 16), 16);
    wc3_legacy_wr16g(bad, 0);
    fargs[2] = bad;
    fargs[5] = 64;
    put_args(&c, fargs, 6);
    if (call("GetDateFormatA", &c)) return 1;
    CHECK(c.eax == 0u, "GetDateFormatA invalid date");

    uint32_t targs[6] = { 0, 0, st, 0, out, 64 };
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 9u, "GetTimeFormatA size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "12:34:56") == 0,
          "GetTimeFormatA default");

    put_str(fmt, "hh:mm:ss tt");
    targs[3] = fmt;
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 9u, "GetTimeFormatA custom size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "12:34:56") == 0,
          "GetTimeFormatA custom");

    targs[3] = 0;
    targs[1] = 0x00000002u; /* TIME_NOSECONDS */
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 6u, "GetTimeFormatA no seconds");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "12:34") == 0,
          "GetTimeFormatA no seconds value");

    targs[1] = 0x00000001u; /* TIME_NOMINUTESORSECONDS */
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 3u, "GetTimeFormatA hours only");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "12") == 0,
          "GetTimeFormatA hours only value");

    targs[1] = 0;
    targs[2] = 0;
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 9u, "GetTimeFormatA local");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "15:34:56") == 0,
          "GetTimeFormatA local value");

    const uint32_t time15 = GUEST_BASE + 0xD00u;
    memcpy(guest_ptr(time15, 16), guest_ptr(st, 16), 16);
    wc3_legacy_wr16g(time15 + 8, 15);
    put_str(fmt, "hh:mm");
    targs[1] = 0;
    targs[2] = time15;
    targs[3] = fmt;
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 6u, "GetTimeFormatA 12-hour size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "03:34") == 0,
          "GetTimeFormatA 12-hour value");

    targs[1] = 0x00000008u; /* TIME_FORCE24HOURFORMAT */
    put_args(&c, targs, 6);
    if (call("GetTimeFormatA", &c)) return 1;
    CHECK(c.eax == 6u, "GetTimeFormatA force24 size");
    CHECK(strcmp((const char *)guest_ptr(out, 16), "15:34") == 0,
          "GetTimeFormatA force24 value");

    printf("hle time OK (%d handlers)\n", installed);
    return 0;
}
