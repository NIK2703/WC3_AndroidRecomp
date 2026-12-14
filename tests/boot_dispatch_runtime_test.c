#include "cpu.h"
#include "direct_call.h"
#include "dyn_x86.h"
#include "guest_layout.h"
#include "hle_bridge.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* These two VAs collide in the generated open-addressing map:
 * (va * 2654435761u) >> 13 is the same first slot.  The test therefore covers
 * both the first-probe hit and the collision walk in dispatch_boot.c. */
void L_00400010(CPU *c)
{
    c->eax = 0x44444444u;
    dispatch_jmp(c, 0x00459105u);
}

void L_00459105(CPU *c)
{
    c->eax = 0x55555555u;
}

void wc3_legacy_hle_call(uint32_t thunk, CPU *c)
{
    (void)thunk;
    c->eax = 0x77777777u;
    c->esp += 4u;
}

int wc3_dyn_x86_contains(uint32_t va)
{
    return va == 0x00480000u;
}

void wc3_dyn_x86_run(CPU *c, uint32_t start)
{
    (void)start;
    c->eax = 0x66666666u;
}

static int fail(const char *what)
{
    fprintf(stderr, "FAIL %s\n", what);
    return 1;
}

static int state_clean(const CPU *c)
{
    return c->disp_depth == 0u && c->disp_pending_valid == 0u;
}

int main(void)
{
    CPU cpu;
    memset(&cpu, 0, sizeof cpu);

    dispatch(&cpu, 0x00459105u);
    if (cpu.eax != 0x55555555u) return fail("collision slot");
    if (!state_clean(&cpu)) return fail("collision left state");

    cpu.eax = 0;
    dispatch(&cpu, 0x00400010u);
    if (cpu.eax != 0x55555555u) return fail("first slot + tail chain");
    if (!state_clean(&cpu)) return fail("chain left state");

    cpu.eax = 0;
    dispatch_jmp(&cpu, 0x00400010u);
    if (cpu.eax != 0x55555555u) return fail("top-level jump");
    if (!state_clean(&cpu)) return fail("top-level jump left state");

    wc3_lifted_fn fn = wc3_dispatch_resolve(0x00400010u);
    if (!fn) return fail("resolved target not found");
    cpu.eax = 0;
    wc3_dispatch_resolved(&cpu, fn);
    if (cpu.eax != 0x55555555u) return fail("resolved tail chain");
    if (!state_clean(&cpu)) return fail("resolved path left state");

    cpu.eax = 0;
    cpu.esp = 0;
    dispatch(&cpu, GUEST_HLE_BASE);
    if (cpu.eax != 0x77777777u) return fail("HLE branch");
    if (cpu.esp != 4u) return fail("HLE stack cleanup");
    if (!state_clean(&cpu)) return fail("HLE branch left state");

    cpu.eax = 0;
    dispatch(&cpu, 0x00480000u);
    if (cpu.eax != 0x66666666u) return fail("dynamic branch");
    if (!state_clean(&cpu)) return fail("dynamic branch left state");

    if (wc3_dispatch_resolve(0x00459105u) == NULL)
        return fail("resolve collision");
    if (wc3_dispatch_resolve(0x00400008u) != NULL)
        return fail("resolve unknown");

    puts("boot dispatch runtime OK");
    return 0;
}
