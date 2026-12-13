/* Point-order relocation, buffer parsing and profile processing.
 * Moved verbatim out of selection.c to keep the pass source under R4;
 * include it where the block used to sit. */
#ifndef WC3_LIFT_SELECTION_PROCESS_H
#define WC3_LIFT_SELECTION_PROCESS_H

/* Point-order container relocation (rev 31)                           */
/* ------------------------------------------------------------------ */

typedef struct {
    int active;
    uint32_t lo;    /* lowest old displacement (container + 0)          */
    uint32_t hi;    /* highest old displacement (container + 0x1CC)     */
    uint32_t delta;
} ShiftSpan;

static int parse_hex8(const char *s, uint32_t *out)
{
    uint32_t v = 0;
    int i;

    for (i = 0; i < 8; ++i) {
        int d = hex_digit((unsigned char)s[i]);

        if (d < 0)
            return 0;
        v = (v << 4) | (uint32_t)d;
    }
    *out = v;
    return 1;
}

/* Recognize "void L_XXXXXXXX(CPU *restrict c)" block definitions. */
static int parse_block_va(const char *p, const char *e, uint32_t *out)
{
    static const char def[] = "void L_";
    static const char tail[] = "CPU *restrict c)";
    const char *q;
    uint32_t v;

    if ((size_t)(e - p) <
        (sizeof(def) - 1) + 8 + 1 + (sizeof(tail) - 1))
        return 0;
    if (memcmp(p, def, sizeof(def) - 1) != 0)
        return 0;
    q = p + sizeof(def) - 1;
    if (!parse_hex8(q, &v) || q[8] != '(')
        return 0;
    if (memcmp(q + 9, tail, sizeof(tail) - 1) != 0)
        return 0;
    *out = v;
    return 1;
}

/*
 * Rewrite every reference to the relocated container inside one line: the
 * 32-bit ebp displacement in the lifted code and the matching "[ebp - 0x..]"
 * address comment.  Values already inside the shifted range are counted as
 * "already" so a second pass reports the same site count.
 */
static int shift_container_line(const char *p, const char *e,
                                const ShiftSpan *sp, Buf *out,
                                int *replaced, int *already)
{
    static const char code_pat[] = "c->ebp + 0x";
    static const char cmt_pat[] = "[ebp - 0x";
    const size_t code_len = sizeof(code_pat) - 1;
    const size_t cmt_len = sizeof(cmt_pat) - 1;
    const char *q = p;
    char num[16];

    *replaced = 0;
    *already = 0;

    while (q < e) {
        const char *code = find_sub(q, (size_t)(e - q), code_pat);
        const char *cmt = find_sub(q, (size_t)(e - q), cmt_pat);
        const char *hit;
        int is_code;

        if (!code && !cmt)
            break;
        is_code = (code && (!cmt || code < cmt));
        hit = is_code ? code : cmt;

        if (is_code) {
            const char *d = hit + code_len;
            const char *tok = d;
            uint32_t v = 0;
            int in_old = 0;
            int in_new = 0;

            if (d + 9 <= e && d[8] == 'u' && parse_hex8(d, &v)) {
                tok = d + 8;
                in_old = (v >= sp->lo && v <= sp->hi);
                in_new = (v >= sp->lo - sp->delta &&
                          v <= sp->hi - sp->delta);
            }
            if (in_old) {
                if (buf_append(out, q, (size_t)(d - q)) != 0)
                    return -1;
                snprintf(num, sizeof(num), "%08X",
                         (unsigned)(v - sp->delta));
                if (buf_puts(out, num) != 0)
                    return -1;
                ++*replaced;
            } else {
                if (in_new)
                    ++*already;
                if (buf_append(out, q, (size_t)(tok - q)) != 0)
                    return -1;
            }
            q = tok;
            continue;
        }

        {
            const char *d = hit + cmt_len;
            const char *digits = d;
            uint32_t v = 0;
            size_t used = 0;
            int in_old = 0;
            int in_new = 0;

            while (digits < e && hex_digit((unsigned char)*digits) >= 0) {
                v = (v << 4) | (uint32_t)hex_digit((unsigned char)*digits);
                ++digits;
            }
            if (digits > d && digits - d <= 8 && digits < e &&
                *digits == ']') {
                uint32_t disp = 0u - v;

                used = (size_t)(digits - d) + 1;
                in_old = (disp >= sp->lo && disp <= sp->hi);
                in_new = (disp >= sp->lo - sp->delta &&
                          disp <= sp->hi - sp->delta);
            }
            if (in_old) {
                if (buf_append(out, q, (size_t)(d - q)) != 0)
                    return -1;
                snprintf(num, sizeof(num), "%x",
                         (unsigned)(v + sp->delta));
                if (buf_puts(out, num) != 0)
                    return -1;
                if (buf_append(out, digits, 1) != 0)
                    return -1;
                q = digits + 1;
                ++*replaced;
                continue;
            }
            if (in_new)
                ++*already;
            if (used) {
                if (buf_append(out, q, (size_t)(d - q) + used) != 0)
                    return -1;
                q = d + used;
            } else {
                if (buf_append(out, q, (size_t)(d - q)) != 0)
                    return -1;
                q = d;
            }
        }
    }
    if (buf_append(out, q, (size_t)(e - q)) != 0)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* PrClGen 12 -> 24 layout shift                                       */
/*                                                                     */
/* The order pipeline's formation/cluster generator keeps its unit     */
/* candidates in a fixed container with 12 slots at +0x1C (stride      */
/* 0xC), 12 unit pointers at +0xAC (stride 4) and the target/point     */
/* block at +0xDC.  The 13th candidate runs past the pointer array and */
/* overwrites the object's own handle at +0x14.  The whole layout is   */
/* shifted to 24 slots: the slots keep +0x1C and stride 0xC, the       */
/* pointers move to +0x13C, the tail moves by +0xC0 and the element    */
/* size grows from 0x108 to 0x1C8.  The pool element is a 4-byte       */
/* free-list link followed by the object, so the object itself grows   */
/* from 0x104 to 0x1C4 and the flags land at +0x1C0, inside the new    */
/* element.  Only literal displacements change;                        */
/* the lifted control flow is identical.  wc3_sel_cap() keeps the    */
/* old 12 when WC3_SELECTION_CAP is absent or invalid, so the      */
/* default build keeps the original 12-unit limit.                 */
/*                                                                     */
/* Rev 42 adds the second root: the CPrCluster member-vector capacity  */
/* (0x6F14FCAF) and the 12-entry solver workspace L_6F16B2F0.  The      */
/* solver frame and index/pair arrays are widened unconditionally to   */
/* 24 entries; with the feature off the behaviour for <=12 units is    */
/* unchanged, but the frame/offset layout differs from the pre-pass     */
/* corpus.  The original 12-entry sort L_6F16DFD0 stays in place for   */
/* reference; both live callers now use the 24-entry helpers.           */
/*                                                                     */
/* Rev 45 widens the remaining 12-entry selection-group path: the      */
/* 16-element array in L_6F16A5F8/L_6F16A6E0, its frame/local          */
/* displacements, the group fill (L_6F16CB80), the tail writer         */
/* (L_6F16D270) and the duplicated stride block (L_6F16D2D3/D2DA/      */
/* D37D).  The group entry becomes count +0, index[24] +4, pair[24]    */
/* +0x64, tail +0x124; the element size grows 0xA4 -> 0x134 and the    */
/* frame 0xA54 -> 0x1354.  L_6F16A6E0 now calls                       */
/* wc3_sel_group_sort() instead of the 12-entry L_6F16DFD0, so a    */
/* 14-unit selection can no longer write pair 12/13 over the tail at    */
/* +0x94/+0x9C.  The debug-only group snapshot wrappers log the entry   */
/* around init/sort under WC3_DEBUG_SELECTION.                          */
/*                                                                     */
/* Rev 46 makes every structural site above relative to the 40-unit    */
/* layout through STRUCT40_VALUES: pair +0x64 ->                      */
/* +0xA4, entry 0x134 -> 0x1F4, frame 0x1354 -> 0x1F54, order frames    */
/* 0x9A0/0x9A8 -> 0xBE0/0xBE8 and the point-order container shifted by */
/* another 0x200.  The runtime cap stays separate: the Android setting  */
/* writes WC3_SELECTION_CAP=12|24|40, while the corpus always carries  */
/* the 40-entry structure.                                             */
/*                                                                     */
/* Rev 59 replaces the formation-table reads in L_6F16D270/D286/D2D3   */
/* with wc3_sel_formation_columns().  The 12-entry table at           */
/* 0x6FA91D20/0x6FA91D88 is followed by a vtable, so count 13 read      */
/* B[0]/C[0] = 0 and the order loop never advanced its step.  The       */
/* helper returns the original word for count <= 12 and a defined       */
/* 13..40 row length otherwise (compact 4 for 13..24 and 5 for 25..40,  */
/* grid ceil(count/3) up to 24 then ceil(count/4)).                     */
/*                                                                     */
/* Every row is one anchor VA from                                    */
/* docs/research/SELECTION_24_SITES.tsv plus the exact operand text    */
/* the lift emits.  All copies of a duplicated block are patched, so   */
/* the coverage totals count lines, not addresses.                     */
typedef struct {
    uint32_t va;
    const char *old_code;
    const char *new_code;
} SelectionSite;

static const SelectionSite SELECTION_SITES[] = {
    /* CPrCluster member-vector capacity: 12 -> runtime cap. */
    { 0x6F14FCAFu, "0xCu", "wc3_sel_cap()" },
    { 0x6F157A27u, "0x108u", "0x1C8u" },
    { 0x6F169231u, "0xBu", "wc3_sel_cap() - 1" },
    { 0x6F169282u, "0x000000E4u", "0x000001A4u" },
    { 0x6F16928Cu, "0x000000E0u", "0x000001A0u" },
    { 0x6F169296u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F1692A0u, "0x000000E4u", "0x000001A4u" },
    { 0x6F1692AFu, "0x000000E8u", "0x000001A8u" },
    { 0x6F1692BAu, "0x000000ECu", "0x000001ACu" },
    { 0x6F1692C0u, "0x000000F0u", "0x000001B0u" },
    { 0x6F1692CAu, "0x000000F4u", "0x000001B4u" },
    { 0x6F1692D4u, "0x000000F8u", "0x000001B8u" },
    { 0x6F1692E3u, "0x000000FCu", "0x000001BCu" },
    { 0x6F1692EBu, "0x00000100u", "0x000001C0u" },
    { 0x6F1695F5u, "0x00000100u", "0x000001C0u" },
    { 0x6F169670u, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16991Eu, "0x000000E0u", "0x000001A0u" },
    { 0x6F16992Au, "0x000000DCu", "0x0000019Cu" },
    { 0x6F169939u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16993Fu, "0x000000ECu", "0x000001ACu" },
    { 0x6F169945u, "0x000000F0u", "0x000001B0u" },
    { 0x6F16994Fu, "0x000000F4u", "0x000001B4u" },
    { 0x6F169959u, "0x000000F8u", "0x000001B8u" },
    { 0x6F169968u, "0x000000FCu", "0x000001BCu" },
    { 0x6F16996Eu, "0x00000100u", "0x000001C0u" },
    { 0x6F169C68u, "0xCu", "wc3_sel_cap()" },
    { 0x6F169C70u, "0x000000ACu", "0x0000013Cu" },
    { 0x6F169D71u, "0xCu", "wc3_sel_cap()" },
    { 0x6F16A07Cu, "0xCu", "wc3_sel_cap()" },
    { 0x6F16A08Fu, "0x000000E0u", "0x000001A0u" },
    { 0x6F16A095u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16A0A9u, "0x000000ECu", "0x000001ACu" },
    { 0x6F16A0BEu, "0x000000E8u", "0x000001A8u" },
    { 0x6F16A0DDu, "0x000000FCu", "0x000001BCu" },
    { 0x6F16A0FBu, "0x00000100u", "0x000001C0u" },
    { 0x6F16A13Au, "0xCu", "wc3_sel_cap()" },
    { 0x6F16A1FAu, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16A251u, "0x000000E0u", "0x000001A0u" },
    { 0x6F16A2A8u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16A2FFu, "0x000000ECu", "0x000001ACu" },
    { 0x6F16A356u, "0x000000FCu", "0x000001BCu" },
    { 0x6F16A3ADu, "0x00000100u", "0x000001C0u" },
    /* Selection-group workspace L_6F16A5F8/L_6F16A6E0: 0xA4 -> 0x134. */
    { 0x6F16A5B3u, "0xA54u", "0x1354u" },
    { 0x6F16A5CDu, "0xFFFFF5B4u", "0xFFFFECB4u" },
    { 0x6F16A5F8u, "0xFFFFF5B8u", "0xFFFFECB8u" },
    { 0x6F16A5FEu, "0xFFFFF5BCu", "0xFFFFECBCu" },
    { 0x6F16A604u, "0xFFFFF5B0u", "0xFFFFECB0u" },
    { 0x6F16A612u,
      "c->esp -= 4; WC3_DIRECT_CALL(L_6F169300, c);",
      "wc3_sel_group_init((uint32_t)(c->esi + 0x64u));" },
    { 0x6F16A617u, "0xA4u", "0x134u" },
    { 0x6F16A620u, "0xFFFFF5BCu", "0xFFFFECBCu" },
    { 0x6F16A62Fu, "0xFFFFF5B8u", "0xFFFFECB8u" },
    { 0x6F16A638u, "0xFFFFF5BCu", "0xFFFFECBCu" },
    { 0x6F16A644u, "0xFFFFF5B8u", "0xFFFFECB8u" },
    { 0x6F16A64Au, "0xFFFFF5BCu", "0xFFFFECBCu" },
    { 0x6F16A65Au, "0xFFFFF5B0u", "0xFFFFECB0u" },
    { 0x6F16A662u, "0xFFFFF5B4u", "0xFFFFECB4u" },
    /* 6F16A672 reloads the same selection object after L_6F16A6E0.  It was
     * missed in Rev 57: the old slot -0xA4C now aliases index[10] of group 7
     * inside the widened 16 x 0x134 array and reads zero. */
    { 0x6F16A672u, "0xFFFFF5B4u", "0xFFFFECB4u" },
    { 0x6F16A678u, "0xFFFFF5B0u", "0xFFFFECB0u" },
    { 0x6F16A692u, "0xFFFFF5ACu", "0xFFFFECACu" },
    { 0x6F16A69Au, "0xFFFFF5B8u", "0xFFFFECB8u" },
    { 0x6F16A6A0u, "0xFFFFF5B8u", "0xFFFFECB8u" },
    { 0x6F16A6AEu, "0xFFFFF5B0u", "0xFFFFECB0u" },
    { 0x6F16A6B4u, "0xA4u", "0x134u" },
    { 0x6F16A6BDu, "0xFFFFF5B4u", "0xFFFFECB4u" },
    { 0x6F16A6EFu,
      "push32(c, 0x6F16A6F4u); WC3_DIRECT_CALL(L_6F16DFD0, c);",
      "wc3_sel_group_sort(c->edi); c->esp += 4;" },
    { 0x6F16A6FBu, "0x00000094u", "0x00000124u" },
    { 0x6F16A72Eu, "0x0000009Cu", "0x0000012Cu" },
    { 0x6F16A75Fu, "0x0000009Cu", "0x0000012Cu" },
    { 0x6F16A765u, "0x00000094u", "0x00000124u" },
    { 0x6F16AB30u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16AB52u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16AB5Fu, "0x000000ECu", "0x000001ACu" },
    { 0x6F16AB6Cu, "0x000000FCu", "0x000001BCu" },
    { 0x6F16AB79u, "0x00000100u", "0x000001C0u" },
    { 0x6F16AB90u, "0x000000F4u", "0x000001B4u" },
    { 0x6F16AB9Bu, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16ABA1u, "0x000000F8u", "0x000001B8u" },
    { 0x6F16ABA7u, "0x000000F0u", "0x000001B0u" },
    { 0x6F16ABB7u, "0xCu", "wc3_sel_stream_default_cap()" },
    { 0x6F16ABD9u,
      "c->esp -= 4; WC3_DIRECT_CALL(L_6F06A690, c);",
      "c->esp -= 4; WC3_DIRECT_CALL(L_6F06A690, c); wc3_sel_stream_slot_read(c->edi, rd32((c->ebp + 0xFFFFFFFCu)), (uint32_t)(c->ebp + 0xFFFFFFF8u));" },
    { 0x6F16ADDEu, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16ADECu, "0x000000E0u", "0x000001A0u" },
    { 0x6F16ADF9u, "0x000000E4u", "0x000001A4u" },
    { 0x6F16AE06u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16AE13u, "0x000000ECu", "0x000001ACu" },
    { 0x6F16AE20u, "0x000000FCu", "0x000001BCu" },
    { 0x6F16AE2Du, "0x00000100u", "0x000001C0u" },
    { 0x6F16AE3Au, "0x000000F4u", "0x000001B4u" },
    { 0x6F16AE53u, "0x000000F8u", "0x000001B8u" },
    { 0x6F16AE63u, "0xACu", "0x13Cu" },
    { 0x6F16AE6Cu, "0xCu", "wc3_sel_cap()" },
    { 0x6F16AE87u,
      "push32(c, rd32((c->esi)));",
      "push32(c, wc3_sel_stream_slot_write(rd32((c->ebp + 0xFFFFFFFCu)), c->esi, rd32((c->esi))));" },
    { 0x6F16AFF0u, "0x000000F4u", "0x000001B4u" },
    { 0x6F16B000u, "0x000000F4u", "0x000001B4u" },
    /* Ground-order solver workspace L_6F16B2F0: 12 -> 24 entries. */
    { 0x6F16B2F3u, "0x108u", "0x240u" },
    { 0x6F16B308u, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B314u,
      "c->esp -= 4; WC3_DIRECT_CALL_CLEAN(L_6F169300, c);",
      "wc3_sel_workspace_init((uint32_t)(c->ebp + 0xFFFFFE24u));" },
    { 0x6F16B330u, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B47Cu, "0xFFFFFF5Cu", "0xFFFFFDC4u" },
    { 0x6F16B496u, "0xFFFFFF8Cu", "0xFFFFFE24u" },
    { 0x6F16B4B7u, "0xFFFFFF90u", "0xFFFFFE28u" },
    { 0x6F16B4BCu, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B4D4u, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B4DDu,
      "push32(c, 0x6F16B4E2u); WC3_DIRECT_CALL_LEAF(L_6F16DFD0, c);",
      "wc3_sel_workspace_sort(c->eax); c->esp += 4;" },
    { 0x6F16B4E2u, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B4F7u, "0xFFFFFF90u", "0xFFFFFE28u" },
    { 0x6F16B500u, "0xFFFFFF58u", "0xFFFFFDC0u" },
    { 0x6F16B551u, "0xFFFFFF8Cu", "0xFFFFFE24u" },
    { 0x6F16B558u, "0xFFFFFF5Cu", "0xFFFFFDC4u" },
    { 0x6F16B78Du, "0xCu", "wc3_sel_cap()" },
    { 0x6F16B7CCu, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16B7FEu, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16B809u, "0x00000100u", "0x000001C0u" },
    { 0x6F16B8F9u, "0x00000100u", "0x000001C0u" },
    { 0x6F16B924u, "0xACu", "0x13Cu" },
    { 0x6F16BA90u, "0xCu", "wc3_sel_cap()" },
    { 0x6F16BB2Cu, "0xCu", "wc3_sel_cap()" },
    { 0x6F16BD3Du, "0x000000E8u", "0x000001A8u" },
    { 0x6F16BD89u, "0xCu", "wc3_sel_cap()" },
    { 0x6F16BDBCu, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16BDE0u, "0x000000E0u", "0x000001A0u" },
    { 0x6F16BDE6u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16BDF7u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16BE03u, "0x000000F0u", "0x000001B0u" },
    { 0x6F16BE10u, "0x000000F4u", "0x000001B4u" },
    { 0x6F16BE1Du, "0x000000F8u", "0x000001B8u" },
    { 0x6F16BE2Au, "0x000000FCu", "0x000001BCu" },
    { 0x6F16BE35u, "0x00000100u", "0x000001C0u" },
    { 0x6F16BE70u, "0x000000E0u", "0x000001A0u" },
    { 0x6F16BE76u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16BF83u, "0x00000100u", "0x000001C0u" },
    { 0x6F16BFF0u, "0x00000100u", "0x000001C0u" },
    { 0x6F16C8EEu, "0xCu", "wc3_sel_cap()" },
    { 0x6F16C8F3u, "0x000000ACu", "0x0000013Cu" },
    /* Selection-group fill L_6F16CB80 and tail writer L_6F16D270. */
    { 0x6F16CBC2u, "0x000000A4u", "0x00000134u" },
    { 0x6F16CBFBu, "0xA4u", "0x134u" },
    { 0x6F16CC8Cu, "0x29u", "0x4Du" },
    { 0x6F16CCCAu, "0x00000034u", "0x00000064u" },
    { 0x6F16CD02u, "0x00000038u", "0x00000068u" },
    /* Formation table 0x6FA91D20/0x6FA91D88 is 13 entries per block and is
     * followed immediately by the list-object vtable at 0x6FA91DF4, so it
     * cannot be widened in place.  The read moves to a host helper that
     * returns the original table word for count <= 12 and the defined
     * row length for 13..40.  eax = 13 * flag + count, ecx = count. */
    { 0x6F16D2CAu,
      "c->edi = rd32((c->eax*4 + GVA(0x6FA91D20)));",
      "c->edi = wc3_sel_formation_columns(c->eax, c->ecx, 0u);" },
    { 0x6F16D2D3u,
      "c->edi = rd32((c->eax*4 + GVA(0x6FA91D88)));",
      "c->edi = wc3_sel_formation_columns(c->eax, c->ecx, 1u);" },
    { 0x6F16D35Fu, "0x00000098u", "0x00000128u" },
    { 0x6F16D368u, "0x000000A0u", "0x00000130u" },
    { 0x6F16D371u, "0x00000094u", "0x00000124u" },
    { 0x6F16D377u, "0x0000009Cu", "0x0000012Cu" },
    { 0x6F16D37Du, "0xA4u", "0x134u" },
    { 0x6F16D5D0u, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16D5D9u, "0xCu", "wc3_sel_cap()" },
    { 0x6F16D634u, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16D818u, "0x000000FCu", "0x000001BCu" },
    { 0x6F16D877u, "0x000000ACu", "0x0000013Cu" },
    { 0x6F16D8B3u, "0x000000F8u", "0x000001B8u" },
    { 0x6F16D8CAu, "0x000000F8u", "0x000001B8u" },
    { 0x6F16DA1Du, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16DA26u, "0x000000E0u", "0x000001A0u" },
    { 0x6F16DA2Cu, "0x00000100u", "0x000001C0u" },
    { 0x6F16DA3Au, "0x000000E0u", "0x000001A0u" },
    { 0x6F16DA44u, "0x000000DCu", "0x0000019Cu" },
    { 0x6F16DA4Eu, "0x00000100u", "0x000001C0u" },
    { 0x6F16DAF6u, "0x000000F4u", "0x000001B4u" },
    { 0x6F16DB78u, "0x000000E8u", "0x000001A8u" },
    { 0x6F16DB81u, "0x000000ECu", "0x000001ACu" },
    { 0x6F16DC09u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC17u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC39u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC44u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC59u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC64u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC79u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC84u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DC99u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DCA4u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DCB9u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DCC4u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DD09u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DD17u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DDB9u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DDC7u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DDE9u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DDF7u, "0x00000100u", "0x000001C0u" },
    { 0x6F16DE26u, "0x000000F0u", "0x000001B0u" },
    /* Rev 60: the per-batch insertion sort L_6F16E090/L_6F16E0C0 is a
     * second 12-entry sort of the same group pair array.  Rev 45 moved the
     * pair array from +0x34/+0x38 to +0x64/+0x68 but missed this function,
     * so each order batch sorted index[12..] instead of the pairs.  With 13+
     * units the index array was overwritten by float key/value words and the
     * unit pointer `index * 0x2C + cluster_base` went out of bounds. */
    { 0x6F16E0AFu, "0x00000038u", "0x00000068u" },
    { 0x6F16E11Au, "0x00000034u", "0x00000064u" },
    { 0x6F16E127u, "0x00000038u", "0x00000068u" },
    { 0x6F16E137u, "0x00000034u", "0x00000064u" },
    { 0x6F16E13Eu, "0x00000038u", "0x00000068u" },
    /* 6F16E3D5: the 1.27 formation solver rejects a slot whose distance from
     * the order point is above 0x14; L_6F16E3FB then writes the order point
     * into the slot and sets record+0x28 |= 0x40000.  The 40-unit profile
     * keeps the original spacing, whose outer slots reach ~28, so the limit
     * is widened to 0x80 (128 world units) for this profile.  The -1 invalid
     * slot and the fallback for distances above the new limit are unchanged. */
    { 0x6F16E3D5u, "0x14u", "0x80u" },
};

/* The call-macro spelling of the two helper call sites depends on the
 * earlier passes: a fresh w3l_compat chunk emits WC3_DIRECT_CALL, while an
 * older selection output carried WC3_DIRECT_CALL_CLEAN/_LEAF.  Both forms
 * are accepted so the pass stays idempotent across pass-order changes. */
static const SelectionSite SELECTION_ALT_SITES[] = {
    { 0x6F16B314u,
      "c->esp -= 4; WC3_DIRECT_CALL(L_6F169300, c);",
      "wc3_sel_workspace_init((uint32_t)(c->ebp + 0xFFFFFE24u));" },
    { 0x6F16B4DDu,
      "push32(c, 0x6F16B4E2u); WC3_DIRECT_CALL(L_6F16DFD0, c);",
      "wc3_sel_workspace_sort(c->eax); c->esp += 4;" },
    { 0x6F16A612u,
      "c->esp -= 4; WC3_DIRECT_CALL_CLEAN(L_6F169300, c);",
      "wc3_sel_group_init((uint32_t)(c->esi + 0x64u));" },
    { 0x6F16A6EFu,
      "push32(c, 0x6F16A6F4u); WC3_DIRECT_CALL_LEAF(L_6F16DFD0, c);",
      "wc3_sel_group_sort(c->edi); c->esp += 4;" }
};

static const SelectionSite *selection_alt_lookup(uint32_t va)
{
    size_t i;

    for (i = 0; i < sizeof(SELECTION_ALT_SITES) / sizeof(SELECTION_ALT_SITES[0]);
         ++i) {
        if (SELECTION_ALT_SITES[i].va == va)
            return &SELECTION_ALT_SITES[i];
    }
    return NULL;
}

static const SelectionSite *selection_site_lookup(uint32_t va)
{
    int lo = 0;
    int hi = (int)(sizeof(SELECTION_SITES) / sizeof(SELECTION_SITES[0])) - 1;

    while (lo <= hi) {
        int mid = (lo + hi) / 2;

        if (SELECTION_SITES[mid].va == va)
            return &SELECTION_SITES[mid];
        if (SELECTION_SITES[mid].va < va)
            lo = mid + 1;
        else
            hi = mid - 1;
    }
    return NULL;
}

/* Replace every occurrence of old_s.  A single lifted instruction can
 * touch the same field twice (an or-memory pseudo-instruction becomes a
 * read plus a write), so a strictly single-shot substitution would give
 * up on those lines. */
static int replace_all(const char *hay, size_t n, const char *old_s,
                       const char *new_s, char **outp, size_t *outn)
{
    size_t olen = strlen(old_s);
    size_t nlen = strlen(new_s);
    size_t i = 0;
    size_t start = 0;
    Buf b = {0};

    while (i + olen <= n) {
        if (memcmp(hay + i, old_s, olen) == 0) {
            if (buf_append(&b, hay + start, i - start) != 0 ||
                buf_append(&b, new_s, nlen) != 0) {
                buf_free(&b);
                return -1;
            }
            i += olen;
            start = i;
        } else {
            ++i;
        }
    }
    if (buf_append(&b, hay + start, n - start) != 0) {
        buf_free(&b);
        return -1;
    }
    *outp = b.p;
    *outn = b.n;
    return 0;
}

static int handle_selection_sites(Buf *out, const char *p, const char *e,
                          const SelectionSite *g, int line, Counts *counts,
                          Sites *sites, int *handled, char *err, size_t errsz)
{
    size_t n = (size_t)(e - p);
    char target_buf[1024];
    const char *target;
    int has_old;
    int has_target;
    char before[65];
    char after[65];
    char *res = NULL;
    size_t resn = 0;
    const char *action;

    if (map_struct40_text(g->new_code, target_buf, sizeof(target_buf)) != 0) {
        snprintf(err, errsz, "site 0x%08X line %d: target too large",
                 g->va, line);
        return -1;
    }
    target = target_buf;

    has_old = contains_sub(p, n, g->old_code);
    has_target = contains_sub(p, n, target);

    if (has_old && has_target) {
        /* A replacement may legitimately contain the old text (a trace
         * prefix in front of the original statement).  Only an old
         * occurrence outside the new text is a real conflict. */
        const char *hit = find_sub(p, n, target);
        size_t tlen = strlen(target);
        int leftover = 1;

        if (hit) {
            leftover = find_sub(p, (size_t)(hit - p), g->old_code) != NULL ||
                       find_sub(hit + tlen,
                                n - (size_t)(hit + tlen - p),
                                g->old_code) != NULL;
        }
        if (leftover) {
            snprintf(err, errsz,
                     "site 0x%08X line %d contains both '%s' and '%s'",
                     g->va, line, g->old_code, target);
            return -1;
        }
        has_old = 0; /* already applied; the old text is inside the new */
    }
    if (!has_old && !has_target) {
        snprintf(err, errsz, "site 0x%08X line %d does not match '%s'",
                 g->va, line, g->old_code);
        return -1;
    }

    hash_hex(p, n, before);
    if (has_old) {
        const char *from = g->old_code;

        if (replace_all(p, n, from, target, &res, &resn) != 0) {
            snprintf(err, errsz, "site 0x%08X line %d: out of memory",
                     g->va, line);
            return -1;
        }
        action = "replace";
    } else {
        res = (char *)malloc(n + 1);
        if (!res) {
            snprintf(err, errsz, "site 0x%08X line %d: out of memory",
                     g->va, line);
            return -1;
        }
        memcpy(res, p, n);
        res[n] = '\0';
        resn = n;
        action = "already";
    }

    hash_hex(res, resn, after);
    if (buf_append(out, res, resn) != 0) {
        free(res);
        return -1;
    }
    free(res);
    counts->n[K_LAYOUT]++;
    sites_add(sites, K_LAYOUT, g->va, action, line, before, after);
    *handled = 1;
    return 0;
}

static int process_buffer(const char *data, size_t n, const char *profile,
                          Buf *out, Counts *counts, Sites *sites,
                          char *err, size_t errsz)
{
    const char *p = data;
    const char *end = data + n;
    int line = 1;
    ShiftSpan span;
    ShiftSpan span40;
    ShiftSpan span10;
    uint32_t cur_block = 0;
    int block_site = 0;

    span.active = 0;
    span.lo = 0;
    span.hi = 0;
    span.delta = ORDER_CONTAINER_DELTA;
    span40.active = 0;
    span40.lo = 0;
    span40.hi = 0;
    span40.delta = ORDER_CONTAINER_40_DELTA;
    span10.active = 0;
    span10.lo = 0;
    span10.hi = 0;
    span10.delta = ORDER_MSG10_DELTA;

    if (err && errsz)
        err[0] = '\0';
    memset(counts, 0, sizeof(*counts));

    while (p < end) {
        const char *le = line_end(p, end);
        const char *next = le;
        uint32_t va = 0;
        uint32_t block_va = 0;
        int has_va = parse_va(p, le, &va);
        int handled = 0;

        if (parse_block_va(p, le, &block_va)) {
            cur_block = block_va;
            block_site = 0;
            span.active = 0;
            span40.active = 0;
            span10.active = 0;
            if (block_va >= ORDER_HANDLER_A_LO && block_va < ORDER_HANDLER_A_HI) {
                span.active = 1;
                span.lo = ORDER_CONTAINER_A_LO;
                span.hi = ORDER_CONTAINER_A_HI;
                span40.active = 1;
                span40.lo = ORDER_CONTAINER_A24_LO;
                span40.hi = ORDER_CONTAINER_A24_HI;
            } else if ((block_va >= ORDER_HANDLER_B_LO &&
                        block_va < ORDER_HANDLER_B_HI) ||
                       order_b_cont(block_va) ||
                       order_h11_cont(block_va)) {
                span.active = 1;
                span.lo = ORDER_CONTAINER_B_LO;
                span.hi = ORDER_CONTAINER_B_HI;
                span40.active = 1;
                span40.lo = ORDER_CONTAINER_B24_LO;
                span40.hi = ORDER_CONTAINER_B24_HI;
            } else if (block_va >= ORDER_MSG10_LO &&
                       block_va < ORDER_MSG10_HI) {
                span10.active = 1;
                span10.lo = ORDER_MSG10_OLD_LO;
                span10.hi = ORDER_MSG10_OLD_HI;
            }
        } else if (le - p >= 7 && memcmp(p, "void L_", 7) == 0) {
            /* A definition the lift emitted with another signature: do not
             * carry the previous block's relocation state into it. */
            cur_block = 0;
            block_site = 0;
            span.active = 0;
            span40.active = 0;
            span10.active = 0;
        }

        if (has_va) {
            switch (va) {
            case VA_GROUP_ALLOC:
                if (handle_subst(out, p, le,
                                 "0x134u", "0x144u",
                                 "push 0x134 */", "push 0x144 */",
                                 K_GROUP_ALLOC, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_INIT_GROUP:
                next = p;
                if (handle_insert(out, &next, end,
                                  INIT_GROUP_DISPATCH, INIT_GROUP_DIRECT,
                                  "wc3_sel_grid_init", INSERT_INIT_LINES, 1,
                                  K_INIT_GROUP, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_SELECT:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->ebp + 0xFFFFFFF0u), c->edi);",
                                  NULL,
                                  "wc3_sel_panel_select", INSERT_SELECT_LINES, 1,
                                  K_SELECT, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_OUTER:
                if (handle_subst(out, p, le,
                                 "(uint32_t)(0xCu)",
                                 "(uint32_t)(wc3_sel_cap())",
                                 NULL, NULL,
                                 K_CAP_OUTER, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_INNER:
                if (handle_subst(out, p, le,
                                 "0xCu", "wc3_sel_cap()",
                                 NULL, NULL,
                                 K_CAP_INNER, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_FILL_BLOCK:
                next = p;
                if (handle_fill_block(out, &next, end, line, counts, sites,
                                      &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_FILL_GRID:
                if (handle_subst(out, p, le,
                                 "0x00000130u", "0x00000138u",
                                 "[ecx + 0x130] */", "[ecx + 0x138] */",
                                 K_FILL_GRID, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_NOTE_SELECTION:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->esi = rd32((c->eax + 0x00000034u));",
                                  NULL,
                                  "wc3_sel_panel_note", INSERT_NOTE_LINES, 1,
                                  K_NOTE_SELECTION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_HIDE_ALL:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ebx = c->ecx;",
                                  NULL,
                                  "wc3_sel_panel_hide",
                                  INSERT_HIDE, 5,
                                  K_HIDE_ALL, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ADDUNIT_CAP: {
                /* The trace is inserted after the patched comparison and is
                 * compiled out unless WC3_DEBUG_SELECTION is enabled.  It is
                 * part of the same site: the cap substitution remains the one
                 * counted change, and the insertion is idempotent because the
                 * marker line is already present on a second pass. */
                static const char *const TRACE_LINES[] = {
                    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
                    "    wc3_sel_trace_addunit(c, c->ebx, c->edi, c->eax); "
                    "/* selection addunit trace */",
                    "#endif"
                };
                const char *term;
                size_t tlen;
                size_t ti;
                const char *scan;
                int trace_present = 0;
                int scan_i;

                if (handle_subst(out, p, le,
                                 "0xCu", "wc3_sel_cap()",
                                 NULL, NULL,
                                 K_ADDUNIT_CAP, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                /* The trace block starts with #if and carries its marker on
                 * the helper line, so inspect the whole short block rather
                 * than only the immediately following line. */
                scan = le;
                for (scan_i = 0; scan_i < 4 && scan < end; ++scan_i) {
                    const char *se = line_end(scan, end);

                    if (contains_sub(scan, (size_t)(se - scan),
                                     "wc3_sel_trace_addunit")) {
                        trace_present = 1;
                        break;
                    }
                    scan = se;
                }
                if (!trace_present) {
                    tlen = term_len(p, le);
                    term = (tlen == 2) ? "\r\n" : "\n";
                    if (tlen == 0)
                        term = "\n";
                    for (ti = 0;
                         ti < sizeof(TRACE_LINES) / sizeof(TRACE_LINES[0]);
                         ++ti) {
                        if (buf_append(out, TRACE_LINES[ti],
                                       strlen(TRACE_LINES[ti])) != 0 ||
                            buf_append(out, term, strlen(term)) != 0)
                            return -1;
                    }
                }
                break;
            }
            case VA_CAP_LOCAL_LIST:
                if (handle_subst(out, p, le,
                                 "push32(c, 0xCu);",
                                 "push32(c, wc3_sel_cap());",
                                 NULL, NULL,
                                 K_CAP_LOCAL_LIST, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_COPY_LIST:
                if (handle_subst(out, p, le,
                                 "c->edx = 0xCu;",
                                 "c->edx = wc3_sel_cap();",
                                 NULL, NULL,
                                 K_CAP_COPY_LIST, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_SYNC_ADD:
                /* Substitute the operand only: the emitter picks the helper
                 * (`flags_sub` vs `flags_sub_mask`, which carries a visible
                 * flag mask), so naming the helper here would tie the site to
                 * one liveness result.  "0xCu, 4" is the value/width pair and
                 * is unique on the line. */
                if (handle_subst(out, p, le,
                                 "0xCu, 4",
                                 "wc3_sel_cap(), 4",
                                 NULL, NULL,
                                 K_CAP_SYNC_ADD, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_NET_RECV:
                if (handle_subst(out, p, le,
                                 "c->eax, 0xCu, 4",
                                 "c->eax, wc3_sel_cap(), 4",
                                 NULL, NULL,
                                 K_CAP_NET_RECV, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_NET_APPLY:
                if (handle_subst(out, p, le,
                                 "c->edx = 0xCu;",
                                 "c->edx = wc3_sel_cap();",
                                 NULL, NULL,
                                 K_CAP_NET_APPLY, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_NET_SEND:
            case VA_CAP_NET_SEND_B:
                if (handle_subst(out, p, le,
                                 "c->ebx = 0xCu;",
                                 "c->ebx = wc3_sel_cap();",
                                 NULL, NULL,
                                 K_CAP_NET_SEND, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_SELECT_ALL:
                if (handle_subst(out, p, le,
                                 "push32(c, 0xCu);",
                                 "push32(c, wc3_sel_cap());",
                                 NULL, NULL,
                                 K_CAP_SELECT_ALL, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_GROUP_STORE_A:
            case VA_CAP_GROUP_STORE_B:
                if (handle_subst(out, p, le,
                                 "c->esi, 0xCu, 4",
                                 "c->esi, wc3_sel_cap(), 4",
                                 NULL, NULL,
                                 K_CAP_GROUP_STORE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_GROUP_STORE_C:
                if (handle_subst(out, p, le,
                                 "c->eax, 0xCu, 4",
                                 "c->eax, wc3_sel_cap(), 4",
                                 NULL, NULL,
                                 K_CAP_GROUP_STORE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_ADD_MERGE_A:
                if (handle_subst(out, p, le,
                                 "c->edx = 0xCu;",
                                 "c->edx = wc3_sel_cap();",
                                 NULL, NULL,
                                 K_CAP_ADD_MERGE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_ADD_MERGE_B:
                if (handle_subst(out, p, le,
                                 "wr32((c->ebp + 0xFFFFFFD8u), 0xCu);",
                                 "wr32((c->ebp + 0xFFFFFFD8u), "
                                 "wc3_sel_cap());",
                                 NULL, NULL,
                                 K_CAP_ADD_MERGE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CAP_ADD_MERGE_C:
                if (handle_subst(out, p, le,
                                 "c->ecx = 0xCu;",
                                 "c->ecx = wc3_sel_cap();",
                                 NULL, NULL,
                                 K_CAP_ADD_MERGE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_A_FRAME:
                if (handle_subst(out, p, le,
                                 "0x24Cu", "0x5B8u",
                                 "sub esp, 0x24c */", "sub esp, 0x5b8 */",
                                 K_ORDER_OBJ_CONTAINER, va, line, counts,
                                 sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_B_FRAME:
                if (handle_subst(out, p, le,
                                 "0x248u", "0x5B4u",
                                 "sub esp, 0x248 */", "sub esp, 0x5b4 */",
                                 K_ORDER_OBJ_CONTAINER, va, line, counts,
                                 sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CTOR_CAP:
                if (handle_subst(out, p, le,
                                 "0xCu", "0x18u",
                                 "mov dword ptr [esi + 0x4c], 0xc */",
                                 "mov dword ptr [esi + 0x4c], 0x18 */",
                                 K_ORDER_OBJ_CONTAINER, va, line, counts,
                                 sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_H11_FRAME:
                if (handle_subst(out, p, le,
                                 "0x200u", "0x7C4u",
                                 "sub esp, 0x200 */", "sub esp, 0x7c4 */",
                                 K_ORDER_OBJ_CONTAINER, va, line, counts,
                                 sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_FRAME_B:
                if (handle_subst(out, p, le,
                                 "0x250u", "0x9A0u",
                                 "sub esp, 0x250 */", "sub esp, 0x9a0 */",
                                 K_ORDER_FRAME, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_FRAME_C:
                if (handle_subst(out, p, le,
                                 "0x248u", "0x9A8u",
                                 "sub esp, 0x248 */", "sub esp, 0x9a8 */",
                                 K_ORDER_FRAME, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_SORT1:
            case VA_ORDER_SORT2:
                if (handle_subst(out, p, le,
                                 "0xFFFFFE40u", "0xFFFFF6A0u",
                                 "[ebp - 0x1c0] */", "[ebp - 0x960] */",
                                 K_ORDER_SORT, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_LOOP1:
                if (handle_subst(out, p, le,
                                 "0xFFFFFE58u", "0xFFFFF6B8u",
                                 "[ebp - 0x1a8] */", "[ebp - 0x948] */",
                                 K_ORDER_LOOP, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_LOOP2:
                if (handle_subst(out, p, le,
                                 "0xFFFFFE5Cu", "0xFFFFF6BCu",
                                 "[ebp - 0x1a4] */", "[ebp - 0x944] */",
                                 K_ORDER_LOOP, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_PTR:
                if (handle_subst(out, p, le,
                                 "c->ecx = (uint32_t)((c->edi + c->eax*4));",
                                 "c->ecx = (uint32_t)((c->edi + c->eax*4 + "
                                 "0xFFFFF860u));",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_BASE:
                if (handle_subst(out, p, le,
                                 "wr32((c->edi + c->eax*4 + 0x00000044u), "
                                 "c->ebx);",
                                 "wr32((c->edi + c->eax*4 + 0xFFFFF8A4u), "
                                 "c->ebx);",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_FIELD1C:
                if (handle_subst(out, p, le,
                                 "wr32((c->edi + c->eax*4 + 0x00000060u), "
                                 "c->edx);",
                                 "wr32((c->edi + c->eax*4 + 0xFFFFF8C0u), "
                                 "c->edx);",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_FIELD04:
                if (handle_subst(out, p, le,
                                 "wr32((c->edi + c->ecx*4 + 0x00000048u), "
                                 "c->eax);",
                                 "wr32((c->edi + c->ecx*4 + 0xFFFFF8A8u), "
                                 "c->eax);",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_B_PTR:
                if (handle_subst(out, p, le,
                                 "c->esi = (uint32_t)((c->edi + c->eax*4));",
                                 "c->esi = (uint32_t)((c->edi + c->eax*4 + "
                                 "0xFFFFF860u));",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK_B, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_CB_B_FLD0C:
                if (handle_subst(out, p, le,
                                 "wr32((c->edi + c->ecx*4 + 0x00000048u), "
                                 "c->eax);",
                                 "wr32((c->edi + c->ecx*4 + 0xFFFFF8A8u), "
                                 "c->eax);",
                                 NULL, NULL,
                                 K_ORDER_CALLBACK_B, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_MSG10_FRAME:
                /* Operand-only substitution: the emitter may emit the frame
                 * adjustment as pure `sub32` (AF was the only visible flag) or
                 * keep the masked helper. */
                if (handle_subst(out, p, le,
                                 "0x17Cu, 4",
                                 "0x48Cu, 4",
                                 "sub esp, 0x17c */",
                                 "sub esp, 0x48c */",
                                 K_LAYOUT, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_MSG10_MEMSET:
                if (handle_subst(out, p, le,
                                 "push32(c, 0x150u);",
                                 "push32(c, 0x460u);",
                                 "push 0x150 */",
                                 "push 0x460 */",
                                 K_LAYOUT, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_EVT2:
                next = p;
                /* AF is not observable in this function, so the emitter
                 * materialises no flags at all and the frame adjustment is
                 * plain arithmetic.  The masked form is accepted for a corpus
                 * relifted before that rule moved into the emitter. */
                if (handle_insert(out, &next, end,
                                  "c->esp = sub32(c->esp, 0xCu, 4);",
                                  "c->esp = flags_sub_mask(c, c->esp, 0xCu, 4, 0x10u);",
                                  "selection evt2 trace",
                                  INSERT_TRACE_EVT2, 4,
                                  K_TRACE_EVT2, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_LOOKUP_ARG:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ecx = rd32((c->eax));",
                                  NULL,
                                  "selection lookup trace",
                                  INSERT_TRACE_LOOKUP_ARG, 4,
                                  K_TRACE_LOOKUP, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_LOOKUP_RES:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = c->eax;",
                                  NULL,
                                  "selection lookup result",
                                  INSERT_TRACE_LOOKUP_RES, 4,
                                  K_TRACE_LOOKUP, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_APPLY:
                next = p;
                if (handle_insert(out, &next, end,
                                  "push32(c, 0x6F6B93F3u); "
                                  "WC3_DIRECT_CALL(L_6F04CDD0, c);",
                                  TRACE_ORDER_APPLY_ELIDED,
                                  "selection order apply trace",
                                  INSERT_TRACE_ORDER_APPLY, 5,
                                  K_TRACE_ORDER_APPLY, va, line, counts,
                                  sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_APPLY_2:
                next = p;
                if (handle_insert(out, &next, end,
                                  "push32(c, 0x6F6B942Bu); "
                                  "WC3_DIRECT_CALL(L_6F04CDD0, c);",
                                  TRACE_ORDER_APPLY_ELIDED,
                                  "selection order apply trace 2",
                                  INSERT_TRACE_ORDER_APPLY_2, 5,
                                  K_TRACE_ORDER_APPLY, va, line, counts,
                                  sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_REMOVE_ENTRY:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ebx = c->ecx;",
                                  NULL,
                                  "selection remove entry trace",
                                  INSERT_TRACE_REMOVE_ENTRY, 4,
                                  K_TRACE_REMOVE, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_REMOVE_UNIT:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->eax + 0x000001F8u), "
                                  "dec32(rd32((c->eax + 0x000001F8u)), 4));",
                                  NULL,
                                  "selection remove unit trace",
                                  INSERT_TRACE_REMOVE_UNIT, 4,
                                  K_TRACE_REMOVE, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_EVBIRTH:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = c->eax;",
                                  NULL,
                                  "selection event birth trace",
                                  INSERT_TRACE_EVBIRTH, 4,
                                  K_TRACE_EVBIRTH, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_EVINIT:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->eax = c->edi;",
                                  NULL,
                                  "selection event init trace",
                                  INSERT_TRACE_EVINIT, 4,
                                  K_TRACE_EVINIT, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDEREV_RES:
                next = p;
                /* P-21/P-22: a `test eax, eax` that feeds a conditional jump
                 * is emitted as the fused _fa_/_fb_/_fr header instead of
                 * flags_logicz().  Both forms are accepted so the trace still
                 * lands between the compare and the branch. */
                if (handle_insert(out, &next, end,
                                  "flags_logicz(c, c->eax & c->eax, 4);",
                                  "{ uint32_t _fa_6F69BE1B = (uint32_t)(c->eax); "
                                  "uint32_t _fb_6F69BE1B = (uint32_t)(c->eax); "
                                  "uint32_t _fr_6F69BE1B = "
                                  "(_fa_6F69BE1B & _fb_6F69BE1B);",
                                  "selection orderev result trace",
                                  INSERT_TRACE_ORDEREV_RES, 4,
                                  K_TRACE_APPLY, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDEREV_RET:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->eax = c->esi;",
                                  NULL,
                                  "selection orderev event trace",
                                  INSERT_TRACE_ORDEREV_RET, 4,
                                  K_TRACE_APPLY, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_TASKNULL:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = rd32((c->eax + 0x00000054u));",
                                  NULL,
                                  "selection task null trace",
                                  INSERT_TRACE_TASKNULL, 4,
                                  K_TRACE_TASKNULL, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDERDROP:
                next = p;
                /* P-21/P-22: fused compare/jcc header, see ORDEREV_RES. */
                if (handle_insert(out, &next, end,
                                  "flags_logicz(c, c->eax & c->eax, 4);",
                                  "{ uint32_t _fa_6F69273F = (uint32_t)(c->eax); "
                                  "uint32_t _fb_6F69273F = (uint32_t)(c->eax); "
                                  "uint32_t _fr_6F69273F = "
                                  "(_fa_6F69273F & _fb_6F69273F);",
                                  "selection order drop trace",
                                  INSERT_TRACE_ORDERDROP, 5,
                                  K_TRACE_ORDERDROP, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_EXEC_1:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->esi = c->eax;",
                                  NULL,
                                  "selection order exec trace",
                                  INSERT_TRACE_ORDER_EXEC_1, 6,
                                  K_TRACE_ORDER_EXEC, va, line, counts,
                                  sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_EXEC_2:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edx = c->esi;",
                                  NULL,
                                  "selection order exec result trace",
                                  INSERT_TRACE_ORDER_EXEC_2, 5,
                                  K_TRACE_ORDER_EXEC, va, line, counts,
                                  sites, &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_BEGIN_B:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ebx = c->ecx;",
                                  NULL,
                                  "selection point-order begin trace B",
                                  INSERT_TRACE_ORDER_BEGIN_B, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_BEGIN_C:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ebx = c->ecx;",
                                  NULL,
                                  "selection point-order begin trace C",
                                  INSERT_TRACE_ORDER_BEGIN_C, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_FORMATION_SINGLE:
                if (handle_subst(out, p, le,
                                 "c->edi, 0x1u, 4",
                                 "rd32((c->ecx)), 0x1u, 4",
                                 "cmp edi, 1 */", "cmp group count, 1 */",
                                 K_FORMATION_SINGLE, va, line, counts, sites,
                                 &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_LISTADD:
                next = p;
                if (handle_insert(out, &next, end,
                                  "if (!c->zf) { c->eax = c->esi; }",
                                  NULL,
                                  "selection PrClGen list-add trace",
                                  INSERT_TRACE_LISTADD, 6,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_FORMATION:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = c->ecx;",
                                  NULL,
                                  "selection formation entry trace",
                                  INSERT_TRACE_FORMATION, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_CLUSTER_PREPARE:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ecx = rd32((c->esi + 0x0000001Cu));",
                                  NULL,
                                  "selection cluster growth prepare",
                                  INSERT_CLUSTER_PREPARE, 6,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_CLUSTER_INS:
                next = p;
                if (handle_insert(out, &next, end,
                                  "push32(c, rd32((c->ebp + 0x00000008u)));",
                                  NULL,
                                  "selection cluster insertion trace",
                                  INSERT_TRACE_CLUSTER_INS, 5,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_A5B9:
                /* Anchor one instruction past the frame allocation.  The
                 * 0xA54 -> 0x1354 frame substitution on 6F16A5B3 is a
                 * SELECTION_LAYOUT site and must go through the default branch;
                 * keeping the trace on 6F16A5B3 would mark the line handled
                 * and silently skip the frame growth. */
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->eax = rd32((GVA(0x6FCE689C)));",
                                  NULL,
                                  "selection group builder entry trace",
                                  INSERT_TRACE_A5B9, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_CF94_BASE:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ecx = rd32((c->ebp + 0xFFFFFFFCu));",
                                  NULL,
                                  "selection ground-order base trace",
                                  INSERT_TRACE_ORDER_BASE, 6,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_FORMUNIT_TGT:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->ebx + 0x00000028u), and32(rd32((c->ebx + 0x00000028u)), 0xFFF8FFFFu, 4));",
                                  NULL,
                                  "selection formation target trace",
                                  INSERT_TRACE_FORMUNIT_TGT, 5,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_FORMUNIT_MOVE:
                next = p;
                /* Selection runs after w3l_compat, so the call is still a
                 * WC3_DIRECT_CALL there; leaf_call, which runs later, is what
                 * rewrites it to WC3_DIRECT_CALL_CLEAN.  Accept both forms so
                 * a profile without w3l_compat also matches. */
                if (handle_insert(out, &next, end,
                                  "push32(c, 0x6F16A91Fu); WC3_DIRECT_CALL(L_6F16FBD0, c);",
                                  "push32(c, 0x6F16A91Fu); WC3_DIRECT_CALL_CLEAN(L_6F16FBD0, c);",
                                  "selection formation move result trace",
                                  INSERT_TRACE_FORMUNIT_MOVE, 5,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_UNIT_B:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->esi = rd32((c->edi));",
                                  NULL,
                                  "selection order unit trace B",
                                  INSERT_TRACE_ORDER_UNIT_B, 4,
                                  K_TRACE_ORDER_UNIT_B, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_UNIT_C:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->esi = rd32((c->edi));",
                                  NULL,
                                  "selection order unit trace C",
                                  INSERT_TRACE_ORDER_UNIT_C, 4,
                                  K_TRACE_ORDER_UNIT_C, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_LOOP_B:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edx = c->eax;",
                                  NULL,
                                  "selection order loop trace B",
                                  INSERT_TRACE_ORDER_LOOP_B, 4,
                                  K_TRACE_ORDER_LOOP_B, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_ORDER_LOOP_C:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edx = c->eax;",
                                  NULL,
                                  "selection order loop trace C",
                                  INSERT_TRACE_ORDER_LOOP_C, 4,
                                  K_TRACE_ORDER_LOOP_C, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_SLOTS_A1:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->edi + 0x00000050u), c->eax);",
                                  NULL,
                                  "selection order slots trace A1",
                                  INSERT_TRACE_SLOTS_A1, 4,
                                  K_TRACE_ORDER_SLOTS, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_SLOTS_A2:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->edi + 0x00000050u), c->eax);",
                                  NULL,
                                  "selection order slots trace A2",
                                  INSERT_TRACE_SLOTS_A2, 4,
                                  K_TRACE_ORDER_SLOTS, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_SLOTS_C:
                next = p;
                if (handle_insert(out, &next, end,
                                  "wr32((c->esi + 0x0000002Cu), c->eax);",
                                  NULL,
                                  "selection order slots trace C",
                                  INSERT_TRACE_SLOTS_C, 5,
                                  K_TRACE_ORDER_SLOTS, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_H11_ENTER:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->ebx = c->ecx;",
                                  NULL,
                                  "selection type 0x11 handler entry trace",
                                  INSERT_TRACE_H11_ENTER, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_H11_CTOR: {
                /* This line carries both the constructor memset count and
                 * the trace anchor.  Patch the count first, then append the
                 * trace after the rewritten line. */
                Buf linebuf = {0};
                const char *le = line_end(p, end);

                if (handle_subst(&linebuf, p, le,
                                 "0xCu", "0x18u",
                                 "[esi + 0x28], 0xc */",
                                 "[esi + 0x28], 0x28 */",
                                 K_ORDER_OBJ_CONTAINER, va, line, counts,
                                 sites, &handled, err, errsz) != 0) {
                    buf_free(&linebuf);
                    return -1;
                }
                if (buf_append(out, linebuf.p, linebuf.n) != 0) {
                    buf_free(&linebuf);
                    return -1;
                }
                buf_free(&linebuf);
                next = le;
                if (insert_follow(out, &next, end, p, le,
                                  "selection type 0x11 constructor trace",
                                  INSERT_TRACE_H11_CTOR, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  err, errsz) != 0)
                    return -1;
                handled = 1;
                break;
            }
            case VA_TRACE_H11_CTOR_B:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->eax = rd32((c->esi + 0x0000004Cu));",
                                  NULL,
                                  "selection order constructor trace B",
                                  INSERT_TRACE_H11_CTOR_B, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_H11_WALK:
                next = p;
                if (handle_insert(out, &next, end,
                                  "push32(c, GVA(0x6F6BCC40));",
                                  NULL,
                                  "selection type 0x11 array walk trace",
                                  INSERT_TRACE_H11_WALK, 4,
                                  K_TRACE_FORMATION, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_H11_CB_CAP:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = rd32((c->ebx + 0x00000028u));",
                                  NULL,
                                  "selection order callback capacity guard",
                                  INSERT_ORDER_H11_CB_CAP, 10,
                                  K_ORDER_CALLBACK, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_ORDER_GROUP_FULL:
                next = p;
                /* The emitter masks AF out of this comparison, so the exact
                 * mask argument depends on the liveness result.  Both forms
                 * are accepted; the insertion itself is unchanged. */
                if (handle_insert(out, &next, end,
                                  "flags_sub_mask(c, c->eax, 0xCu, 4, 0x0Cu);",
                                  "flags_sub_mask(c, c->eax, 0xCu, 4, 0x1Cu);",
                                  "selection group-full threshold",
                                  INSERT_ORDER_GROUP_FULL, 1,
                                  K_ORDER_GROUP_FULL, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_TRACE_EVRELEASE:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edx = rd32((c->ebp + 0x00000008u));",
                                  NULL,
                                  "selection event release trace",
                                  INSERT_TRACE_EVRELEASE, 4,
                                  K_TRACE_EVRELEASE, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            case VA_SLOT_UNLINK:
                next = p;
                if (handle_insert(out, &next, end,
                                  "c->edi = (uint32_t)(pop32(c));",
                                  NULL,
                                  "selection free-list unlink",
                                  INSERT_SLOT_UNLINK, 19,
                                  K_SLOT_UNLINK, va, line, counts, sites,
                                  &handled, err, errsz) != 0)
                    return -1;
                break;
            default:
                break;
            }
        }

        if (!handled && has_va) {
            const SelectionSite *g = selection_site_lookup(va);

            if (g && handle_selection_sites(out, p, le, g, line, counts, sites,
                                    &handled, err, errsz) != 0) {
                const SelectionSite *alt = selection_alt_lookup(va);

                if (!alt ||
                    handle_selection_sites(out, p, le, alt, line, counts, sites,
                                   &handled, err, errsz) != 0)
                    return -1;
            }
        }

        if (!handled && (span.active || span40.active || span10.active)) {
            Buf stage1 = {0};
            Buf stage2 = {0};
            Buf stage3 = {0};
            const char *src = p;
            size_t srcn = (size_t)(le - p);
            int replaced = 0;
            int hit = 0;
            int r = 0;
            int a = 0;
            Kind kind = span10.active ? K_ORDER_MSG10 : K_ORDER_OBJ_CONTAINER;

            if (span.active) {
                if (shift_container_line(src, src + srcn, &span, &stage1,
                                         &r, &a) != 0) {
                    buf_free(&stage1);
                    buf_free(&stage2);
                    buf_free(&stage3);
                    return -1;
                }
                src = stage1.p;
                srcn = stage1.n;
                hit |= (r || a);
                replaced |= r;
            }
            if (span40.active) {
                if (shift_container_line(src, src + srcn, &span40, &stage2,
                                         &r, &a) != 0) {
                    buf_free(&stage1);
                    buf_free(&stage2);
                    buf_free(&stage3);
                    return -1;
                }
                src = stage2.p;
                srcn = stage2.n;
                hit |= (r || a);
                replaced |= r;
            }
            if (span10.active) {
                if (shift_container_line(src, src + srcn, &span10, &stage3,
                                         &r, &a) != 0) {
                    buf_free(&stage1);
                    buf_free(&stage2);
                    buf_free(&stage3);
                    return -1;
                }
                src = stage3.p;
                srcn = stage3.n;
                hit |= (r || a);
                replaced |= r;
            }
            if (hit) {
                if (!block_site) {
                    char before[65];
                    char after[65];

                    hash_hex(p, (size_t)(le - p), before);
                    hash_hex(src, srcn, after);
                    counts->n[kind]++;
                    sites_add(sites, kind, cur_block,
                              replaced ? "replace" : "already", line,
                              before, after);
                    block_site = 1;
                }
                if (buf_append(out, src, srcn) != 0) {
                    buf_free(&stage1);
                    buf_free(&stage2);
                    buf_free(&stage3);
                    return -1;
                }
                handled = 1;
            }
            buf_free(&stage1);
            buf_free(&stage2);
            buf_free(&stage3);
        }

        if (!handled && buf_append(out, p, (size_t)(le - p)) != 0)
            return -1;
        {
            const char *q;
            for (q = p; q < next; ++q)
                if (*q == '\n')
                    ++line;
        }
        p = next;
    }

    if (profile) {
        const unsigned *exp = NULL;

        if (strcmp(profile, "seed") == 0)
            exp = expected_seed;
        else if (strcmp(profile, "closed") == 0)
            exp = expected_closed;
        else {
            snprintf(err, errsz, "unknown profile '%s'", profile);
            return -1;
        }
        if (!counts_match(counts, exp)) {
            int i;

            for (i = 0; i < K_COUNT; ++i)
                if (counts->n[i] != exp[i])
                    snprintf(err + strlen(err),
                             errsz - strlen(err),
                             "%s%s=%u/%u", strlen(err) ? ", " : "",
                             kind_name[i], counts->n[i], exp[i]);
            snprintf(err + strlen(err), errsz - strlen(err),
                     ": profile %s counts do not match", profile);
            return -1;
        }
    }

    return 0;
}


#endif /* WC3_LIFT_SELECTION_PROCESS_H */
