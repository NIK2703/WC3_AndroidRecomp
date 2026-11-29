/*
 * Host harness for the curated lifted direct-touch fixture.
 *
 * The fixed guest window is mapped at its real VA so the lifted bodies can use
 * identity guest pointers.  Stubs model only the helper calls that the
 * decision path needs; every other target is recorded as unknown and fails
 * the test.  The dispatcher follows dispatch_common(): increment the depth,
 * clear the pending slot, call, then drain a tail target in a loop.
 */
#include "dt_lifted_stubs.h"
#include "dt_lifted_fixture.h"

#include <stdio.h>
#include <string.h>

#include <sys/mman.h>
#include <unistd.h>

#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

static void *g_guest_arena;
static void *g_order_page;
static uint32_t g_guest_bump;

uint32_t dt_lifted_target_list;
uint32_t dt_lifted_source_list;
uint32_t dt_lifted_ability_list;
uint32_t dt_lifted_iter_ability;
uint32_t dt_lifted_source_ability;
uint32_t dt_lifted_iter_next;
uint32_t dt_lifted_target_kind;
uint32_t dt_lifted_probe_target_kind;
uint32_t dt_lifted_unit_answer;
uint32_t dt_lifted_unit_flag;
uint32_t dt_lifted_desc_answer;
uint32_t dt_lifted_capacity_answer;
uint32_t dt_lifted_loadable_answer;
uint32_t dt_lifted_owner_check_answer;
uint32_t dt_lifted_owner_object;
uint32_t dt_lifted_holder_object;
uint32_t dt_lifted_replenish_arg;

int dt_lifted_target_calls;
int dt_lifted_replenish_meta_calls;
int dt_lifted_replenish_issue_calls;
int dt_lifted_old_calls;
int dt_lifted_source_iter_calls;
int dt_lifted_capacity_calls;
int dt_lifted_owner_check_calls;
int dt_lifted_lock_calls;
int dt_lifted_unlock_calls;
int dt_lifted_unknown_calls;
uint32_t dt_lifted_unknown_target;
uint32_t dt_lifted_last_order;
uint32_t dt_lifted_last_player;
uint32_t dt_lifted_last_source;
uint32_t dt_lifted_last_ability_arg;

typedef struct {
    uint32_t va;
    int nargs;
    const char *name;
} DtStubSpec;

static const DtStubSpec kStubs[] = {
    { 0x6F061320u, 0, "ability-list iterator" },
    { 0x6F3760D0u, 0, "selection unlock" },
    { 0x6F3774E0u, 0, "selection lock" },
    { 0x6F055CC0u, 0, "owner resolver" },
    { 0x6F05B580u, 0, "result predicate" },
    { 0x6F1D73B0u, 1, "source prep" },
    { 0x6F1F1040u, 1, "source holder" },
    { 0x6F1EA970u, 1, "owner/result helper" },
    { 0x6F4968E0u, 3, "capacity check" },
    { 0x6F498460u, 2, "target helper" },
    { 0x6F498520u, 2, "target helper" },
    { 0x6F498790u, 0, "flags helper" },
    { 0x6F66F030u, 2, "loadable check" },
    { 0x6F68BFA0u, 1, "unit-target owner check" },
    { 0x6F6528C0u, 0, "smart target kind" },
    { 0x6F0731A0u, 0, "smart prep" },
    { 0x6F6A2CA0u, 1, "smart descriptor build" },
    { DT_STUB_VT_DTOR, 0, "vtable dtor" },
    { DT_STUB_VT_A0, 0, "vtable +0xa0" },
    { DT_STUB_VT_B8, 1, "vtable +0xb8" },
    { DT_STUB_VT_EC, 1, "vtable +0xec" },
    { DT_STUB_VT_114, 0, "vtable +0x114" },
    { DT_STUB_VT_250, 4, "vtable +0x250 old oracle" },
    { DT_STUB_VT_260, 4, "vtable +0x260 unit oracle" },
    { DT_STUB_VT_268, 1, "vtable +0x268" },
    { DT_STUB_VT_2F8, 2, "vtable +0x2f8 old validator" },
    { DT_STUB_VT_308, 0, "replenish target-sentinel getter" },
    { DT_STUB_VT_30C, 0, "replenish order-mask getter" },
    { DT_STUB_VT_314, 0, "replenish autocast flag" },
    { DT_STUB_VT_318, 0, "replenish unit-mask getter" },
    { DT_STUB_VT_348, 0, "replenish target getter" },
    { DT_STUB_VT_34C, 0, "replenish order-mask getter" },
    { DT_STUB_VT_368, 0, "replenish source getter" },
    { DT_STUB_VT_3DC, 2, "replenish order-id getter" },
    { DT_STUB_VT_3EC, 1, "replenish order issuer" },
};

static const DtStubSpec *stub_spec(uint32_t target)
{
    for (size_t i = 0; i < sizeof(kStubs) / sizeof(kStubs[0]); i++) {
        if (kStubs[i].va == target)
            return &kStubs[i];
    }
    return NULL;
}

static void record_ability_args(CPU *c)
{
    dt_lifted_last_order = rd32(c->esp + 4u);
    dt_lifted_last_player = rd32(c->esp + 8u);
    dt_lifted_last_source = rd32(c->esp + 12u);
    dt_lifted_last_ability_arg = rd32(c->esp + 16u);
}

static void stub_call(CPU *c, uint32_t target)
{
    switch (target) {
    case 0x6F061320u:
        if (dt_lifted_target_list && c->ecx == dt_lifted_target_list) {
            c->eax = dt_lifted_iter_ability;
        } else if (dt_lifted_source_list &&
                   c->ecx == dt_lifted_source_list) {
            dt_lifted_source_iter_calls++;
            c->eax = dt_lifted_source_ability;
        } else if (dt_lifted_ability_list &&
                   c->ecx == dt_lifted_ability_list) {
            c->eax = dt_lifted_iter_next;
        } else {
            dt_lifted_unknown_calls++;
            dt_lifted_unknown_target = target;
            c->eax = 0;
        }
        break;
    case 0x6F3760D0u:
        dt_lifted_unlock_calls++;
        break;
    case 0x6F3774E0u:
        dt_lifted_lock_calls++;
        break;
    case 0x6F055CC0u:
        c->eax = dt_lifted_owner_object;
        break;
    case 0x6F05B580u:
        c->eax = 0;
        break;
    case 0x6F1D73B0u:
        break;
    case 0x6F1F1040u:
        if (dt_lifted_holder_object && c->ecx)
            wr32(c->ecx, dt_lifted_holder_object);
        break;
    case 0x6F1EA970u:
        c->eax = 1;
        break;
    case 0x6F4968E0u:
        dt_lifted_capacity_calls++;
        c->eax = dt_lifted_capacity_answer;
        break;
    case 0x6F498460u:
        c->eax = dt_lifted_owner_object;
        break;
    case 0x6F498520u:
        c->eax = 0;
        break;
    case 0x6F498790u:
        c->eax = 0;
        break;
    case 0x6F66F030u:
        c->eax = dt_lifted_loadable_answer;
        break;
    case 0x6F68BFA0u:
        dt_lifted_owner_check_calls++;
        c->eax = dt_lifted_owner_check_answer;
        break;
    case 0x6F6528C0u:
        c->eax = dt_lifted_probe_target_kind;
        break;
    case 0x6F0731A0u:
        c->eax = 1;
        break;
    case 0x6F6A2CA0u:
        if (c->ecx)
            wr32(c->ecx, dt_lifted_owner_object);
        break;
    case DT_STUB_VT_DTOR:
        break;
    case DT_STUB_VT_A0:
        c->eax = dt_lifted_target_kind;
        break;
    case DT_STUB_VT_B8:
        c->eax = 1;
        break;
    case DT_STUB_VT_EC:
        c->eax = 1;
        break;
    case DT_STUB_VT_114:
        c->eax = 0x780u;
        break;
    case DT_STUB_VT_250:
        dt_lifted_old_calls++;
        record_ability_args(c);
        c->eax = dt_lifted_desc_answer;
        break;
    case DT_STUB_VT_260:
        dt_lifted_target_calls++;
        record_ability_args(c);
        c->eax = dt_lifted_unit_answer;
        /* Some native abilities set the smart-order flag themselves.  The
         * fixture models that without inventing an order code. */
        if (dt_lifted_unit_flag)
            wr32(DT_SMART_FLAG_GLOBAL, dt_lifted_unit_flag);
        break;
    case DT_STUB_VT_268:
        c->eax = 1;
        break;
    case DT_STUB_VT_2F8:
        c->eax = 0xDDu;
        break;
    case DT_STUB_VT_308:
        dt_lifted_replenish_meta_calls++;
        c->eax = dt_lifted_replenish_arg;
        break;
    case DT_STUB_VT_30C:
    case DT_STUB_VT_34C:
        c->eax = 0x100004u;
        break;
    case DT_STUB_VT_314:
        c->eax = 0u;
        break;
    case DT_STUB_VT_318:
    case DT_STUB_VT_348:
        c->eax = 0xD00C0u;
        break;
    case DT_STUB_VT_368:
        c->eax = dt_lifted_replenish_arg;
        break;
    case DT_STUB_VT_3DC:
        c->eax = 0u; /* order-id getter: zero means no error */
        break;
    case DT_STUB_VT_3EC:
        /* The native validator calls this issuer only after its own
         * accept branch; 0 is the issuer's success return, not the
         * validator's accept/refuse decision. */
        dt_lifted_replenish_issue_calls++;
        c->eax = 0u;
        break;
    default:
        dt_lifted_unknown_calls++;
        dt_lifted_unknown_target = target;
        c->eax = 0;
        break;
    }
}

void dispatch(CPU *c, uint32_t target)
{
    DtLiftedFn fn = dt_lifted_find(target);
    int have_fn = fn != NULL;

    c->disp_depth++;
    for (;;) {
        c->disp_pending_valid = 0u;
        if (have_fn) {
            DtLiftedFn call = fn;
            have_fn = 0;
            fn = NULL;
            call(c);
        } else {
            const DtStubSpec *spec = stub_spec(target);
            if (spec) {
                stub_call(c, target);
                c->esp += 4u + 4u * (uint32_t)spec->nargs;
            } else {
                dt_lifted_unknown_calls++;
                dt_lifted_unknown_target = target;
                /* Consume the return address so a failed call does not
                 * corrupt the guest stack before the test reports it. */
                c->esp += 4u;
            }
        }

        if (!c->disp_pending_valid)
            break;
        if (c->disp_pending_kind == WC3_DISP_PENDING_FN) {
            fn = (DtLiftedFn)c->disp_pending_target;
            have_fn = 1;
        } else {
            target = (uint32_t)c->disp_pending_target;
            fn = dt_lifted_find(target);
            have_fn = fn != NULL;
        }
    }
    c->disp_depth--;
}

void dispatch_jmp(CPU *c, uint32_t target)
{
    if (c->disp_depth > 0u) {
        c->disp_pending_valid = 1u;
        c->disp_pending_kind = WC3_DISP_PENDING_VA;
        c->disp_pending_target = target;
        return;
    }
    dispatch(c, target);
}

static int map_order_page(void)
{
    if (g_order_page)
        return 1;

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap((void *)(uintptr_t)DT_ORDER_PAGE_BASE,
                   DT_ORDER_PAGE_SIZE, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED)
        return 0;
    if ((uintptr_t)p != (uintptr_t)DT_ORDER_PAGE_BASE) {
        (void)munmap(p, DT_ORDER_PAGE_SIZE);
        return 0;
    }
    g_order_page = p;
    return 1;
}

int dt_lifted_order_page_ready(void)
{
    return g_order_page != NULL;
}

int dt_lifted_guest_init(void)
{
    if (g_guest_arena)
        return 0;

    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#ifdef MAP_FIXED_NOREPLACE
    flags |= MAP_FIXED_NOREPLACE;
#endif
    void *p = mmap((void *)(uintptr_t)DT_GUEST_BASE, DT_GUEST_SIZE,
                   PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED)
        return 2;
    if ((uintptr_t)p != (uintptr_t)DT_GUEST_BASE) {
        (void)munmap(p, DT_GUEST_SIZE);
        return 2;
    }
    g_guest_arena = p;
    (void)map_order_page();
    dt_lifted_guest_reset();
    return 0;
}

void dt_lifted_guest_reset(void)
{
    if (!g_guest_arena)
        return;
    memset(g_guest_arena, 0, DT_GUEST_SIZE);
    g_guest_bump = 0x6F100000u;

    dt_lifted_target_list = 0;
    dt_lifted_source_list = 0;
    dt_lifted_ability_list = 0;
    dt_lifted_iter_ability = 0;
    dt_lifted_source_ability = 0;
    dt_lifted_iter_next = 0;
    dt_lifted_target_kind = 0;
    dt_lifted_probe_target_kind = 0;
    dt_lifted_unit_answer = 0;
    dt_lifted_unit_flag = 0;
    dt_lifted_desc_answer = 0xDCu;
    dt_lifted_capacity_answer = 1;
    dt_lifted_loadable_answer = 0;
    dt_lifted_owner_check_answer = 0;
    dt_lifted_owner_object = 0;
    dt_lifted_holder_object = 0;
    dt_lifted_replenish_arg = 0;

    if (g_order_page) {
        static const uint32_t orders[] = {
            0xD0002u, 0xD0003u, 0xD000Fu, 0xD0011u
        };
        for (size_t i = 0; i < sizeof(orders) / sizeof(orders[0]); i++) {
            wr32(orders[i], 0u);
            /* The Cargo Hold validator decrements this refcount.  Keep it
             * high enough for both the entry and the direct validator call. */
            wr32(orders[i] + 4u, 100u);
        }
    }

    dt_lifted_target_calls = 0;
    dt_lifted_replenish_meta_calls = 0;
    dt_lifted_replenish_issue_calls = 0;
    dt_lifted_old_calls = 0;
    dt_lifted_source_iter_calls = 0;
    dt_lifted_capacity_calls = 0;
    dt_lifted_owner_check_calls = 0;
    dt_lifted_lock_calls = 0;
    dt_lifted_unlock_calls = 0;
    dt_lifted_unknown_calls = 0;
    dt_lifted_unknown_target = 0;
    dt_lifted_last_order = 0;
    dt_lifted_last_player = 0;
    dt_lifted_last_source = 0;
    dt_lifted_last_ability_arg = 0;

    wr32(DT_SEH_COOKIE_GLOBAL, 0u);
    wr32(DT_SMART_FLAG_GLOBAL, 0u);
    wr32(DT_SMART_ORDER_GLOBAL, 0u);
    wr32(DT_LOCAL_PLAYER_MANAGER, 0u);
    wr32(DT_GUEST_FS_BASE, 0u);
}

uint32_t dt_lifted_alloc(uint32_t size, uint32_t align)
{
    if (!g_guest_arena || size == 0u)
        return 0;
    if (align == 0u)
        align = 4u;
    uint32_t p = (g_guest_bump + align - 1u) & ~(align - 1u);
    if (p < g_guest_bump || p + size < p ||
        p + size > DT_GUEST_BASE + DT_GUEST_SIZE)
        return 0;
    g_guest_bump = p + size;
    return p;
}

void dt_lifted_cpu_init(CPU *c)
{
    memset(c, 0, sizeof *c);
    c->esp = DT_GUEST_STACK_TOP;
    c->fs_base = DT_GUEST_FS_BASE;
}
