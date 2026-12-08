/* Fixture for the generalized hot_opt passes.  This file is transformed as
 * text; it is not compiled by the test.  Each positive function is an exact
 * generated-C shape, and the negative functions must stay untouched. */

void L_10001000(CPU *restrict c)
{
    double st[8]; int x87_base; uint16_t x87_tag;
    VS_LOAD(c, st, x87_tag, x87_base);
    VS_PUSH(c, st, x87_tag, 0, x87_ld_f32((GVA(0x6FCE4A38))));
    VS_FLUSH(c, st, x87_tag, x87_base, 7);
    c->esp += 4; return;
}

void L_10002000(CPU *restrict c)
{
    _wc3_xmm_local[0].u64[0] = c->eax; _wc3_xmm_local[0].u64[1] = 0;
    { XMM _s = _wc3_xmm_local[0]; _wc3_xmm_local[0].f64[0] = (double)_s.i32[0]; _wc3_xmm_local[0].f64[1] = (double)_s.i32[1]; }
    c->eax = op_shr_nf(c->eax, 0x1Fu, 4);
    _wc3_xmm_local[0].f64[0] = _wc3_xmm_local[0].f64[0] + rdsd((c->eax*8 + GVA(0x6FBE39B0)));
}

void L_10003000(CPU *restrict c)
{
    c->ecx = 0x1u;
    sse_load_sd(&c->xmm[5], rdsd((GVA(0x6FB880E8))));
    WC3_DIRECT_TAIL(L_10004000, c); return;
}

void L_10005000(CPU *restrict c)
{
    push32(c, 0x10005010u); WC3_DIRECT_CALL_CLEAN_ALWAYS(L_10003000, c);
}

void L_10006000(CPU *restrict c)
{
    double st[8]; int x87_base; uint16_t x87_tag;
    VS_LOAD(c, st, x87_tag, x87_base);
    VS_PUSH(c, st, x87_tag, 0, x87_ld_f32((GVA(0x6FCE4A38))));
    VS_FLUSH(c, st, x87_tag, x87_base, 7);
    c->eax = 0;
    c->esp += 4; return;
}
