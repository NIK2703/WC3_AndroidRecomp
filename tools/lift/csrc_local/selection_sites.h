/* Selection kinds, site table, insert templates and site handlers.
 * Moved verbatim out of selection.c to keep the pass source under R4;
 * include it where the block used to sit. */
#ifndef WC3_LIFT_SELECTION_SITES_H
#define WC3_LIFT_SELECTION_SITES_H

typedef enum {
    K_GROUP_ALLOC = 0,
    K_INIT_GROUP,
    K_SELECT,
    K_CAP_OUTER,
    K_CAP_INNER,
    K_FILL_BLOCK,
    K_FILL_GRID,
    K_NOTE_SELECTION,
    K_HIDE_ALL,
    K_ADDUNIT_CAP,
    K_CAP_LOCAL_LIST,
    K_CAP_COPY_LIST,
    K_CAP_SYNC_ADD,
    K_CAP_NET_RECV,
    K_CAP_NET_APPLY,
    K_CAP_NET_SEND,
    K_CAP_SELECT_ALL,
    K_ORDER_FRAME,
    K_ORDER_SORT,
    K_ORDER_LOOP,
    K_ORDER_CALLBACK,
    K_ORDER_CALLBACK_B,
    K_TRACE_EVT2,
    K_TRACE_LOOKUP,
    K_CAP_GROUP_STORE,
    K_CAP_ADD_MERGE,
    K_TRACE_ORDER_UNIT_B,
    K_TRACE_ORDER_UNIT_C,
    K_TRACE_ORDER_LOOP_B,
    K_TRACE_ORDER_LOOP_C,
    K_TRACE_ORDER_APPLY,
    K_TRACE_ORDER_EXEC,
    K_TRACE_REMOVE,
    K_TRACE_EVBIRTH,
    K_TRACE_APPLY,
    K_TRACE_TASKNULL,
    K_TRACE_EVINIT,
    K_TRACE_ORDERDROP,
    K_ORDER_OBJ_CONTAINER,
    K_ORDER_MSG10,
    K_TRACE_ORDER_SLOTS,
    K_ORDER_GROUP_FULL,
    K_TRACE_EVRELEASE,
    K_SLOT_UNLINK,
    K_LAYOUT,
    K_TRACE_FORMATION,
    K_ORDER_CURSOR,
    K_FORMATION_SINGLE,
    K_COUNT
} Kind;

static const char *const kind_name[K_COUNT] = {
    "group_alloc",
    "init_group",
    "select",
    "cap_outer",
    "cap_inner",
    "fill_block",
    "fill_grid",
    "note_selection",
    "hide_all",
    "addunit_cap",
    "cap_local_list",
    "cap_copy_list",
    "cap_sync_add",
    "cap_net_recv",
    "cap_net_apply",
    "cap_net_send",
    "cap_select_all",
    "order_frame",
    "order_sort",
    "order_loop",
    "order_callback",
    "order_callback_b",
    "trace_evt2",
    "trace_lookup",
    "cap_group_store",
    "cap_add_merge",
    "trace_order_unit_b",
    "trace_order_unit_c",
    "trace_order_loop_b",
    "trace_order_loop_c",
    "trace_order_apply",
    "trace_order_exec",
    "trace_remove",
    "trace_evbirth",
    "trace_apply",
    "trace_tasknull",
    "trace_evinit",
    "trace_orderdrop",
    "order_obj_container",
    "order_msg10",
    "trace_order_slots",
    "order_group_full",
    "trace_evrelease",
    "slot_unlink",
    "layout",
    "trace_formation",
    "order_cursor",
    "formation_single"
};

/* Fixed union totals for the whole relifted game corpus. */
static const unsigned expected_total[K_COUNT] = {
    1, /* group_alloc */
    2, /* init_group */
    2, /* select */
    2, /* cap_outer */
    2, /* cap_inner */
    2, /* fill_block */
    1, /* fill_grid */
    1, /* note_selection */
    1, /* hide_all */
    1, /* addunit_cap */
    5, /* cap_local_list */
    3, /* cap_copy_list */
    1, /* cap_sync_add */
    1, /* cap_net_recv */
    5, /* cap_net_apply */
    2, /* cap_net_send */
    1, /* cap_select_all */
    2, /* order_frame */
    4, /* order_sort */
    4, /* order_loop */
    9, /* order_callback: +1 type 0x11 cap guard (PASS_REV 58) */
    4, /* order_callback_b */
    1, /* trace_evt2 */
    2, /* trace_lookup */
    3, /* cap_group_store */
    3, /* cap_add_merge */
    1, /* trace_order_unit_b */
    1, /* trace_order_unit_c */
    2, /* trace_order_loop_b */
    2, /* trace_order_loop_c */
    2, /* trace_order_apply */
    2, /* trace_order_exec */
    4, /* trace_remove */
    1, /* trace_evbirth */
    2, /* trace_apply */
    1, /* trace_tasknull */
    1, /* trace_evinit */
    1, /* trace_orderdrop */
    56, /* order_obj_container: +9 third-writer fragments (PASS_REV 54), +12 type 0x11 (PASS_REV 58) */
    5, /* order_msg10 */
    3, /* trace_order_slots */
    2, /* order_group_full */
    1, /* trace_evrelease */
    1, /* slot_unlink */
    211, /* layout: +2 solver-limit sites (PASS_REV 57) */
    17, /* trace_formation: +5 type 0x11 traces (PASS_REV 55), +3 formunit */
    0, /* order_cursor: removed - global formation carry corrupted orders */
    1, /* formation_single */
};
/* Whole-file expectations.  seed.c carries both order prologues. */
static const unsigned expected_seed[K_COUNT] = {
    0, /* group_alloc */
    0, /* init_group */
    1, /* select */
    1, /* cap_outer */
    1, /* cap_inner */
    0, /* fill_block */
    0, /* fill_grid */
    1, /* note_selection */
    1, /* hide_all */
    0, /* addunit_cap */
    0, /* cap_local_list */
    0, /* cap_copy_list */
    0, /* cap_sync_add */
    1, /* cap_net_recv */
    0, /* cap_net_apply */
    0, /* cap_net_send */
    0, /* cap_select_all */
    2, /* order_frame */
    0, /* order_sort */
    0, /* order_loop */
    1, /* order_callback: type 0x11 cap guard (PASS_REV 58) */
    0, /* order_callback_b */
    0, /* trace_evt2 */
    2, /* trace_lookup */
    1, /* cap_group_store */
    2, /* cap_add_merge */
    1, /* trace_order_unit_b */
    1, /* trace_order_unit_c */
    0, /* trace_order_loop_b */
    0, /* trace_order_loop_c */
    0, /* trace_order_apply */
    0, /* trace_order_exec */
    0, /* trace_remove */
    0, /* trace_evbirth */
    0, /* trace_apply */
    0, /* trace_tasknull */
    0, /* trace_evinit */
    0, /* trace_orderdrop */
    6, /* order_obj_container: entry + frame (PASS_REV 58) */
    1, /* order_msg10 */
    3, /* trace_order_slots */
    0, /* order_group_full */
    0, /* trace_evrelease */
    0, /* slot_unlink */
    48, /* layout */
    3, /* trace_formation: +1 type 0x11 entry (PASS_REV 55) */
    0, /* order_cursor */
    0, /* formation_single */
};
/* seed: builders B/C.  closed: listadd x2, cluster try/insert, formation. */

/* closed.c carries the split fragments and the UI allocation/fill code. */
static const unsigned expected_closed[K_COUNT] = {
    1, /* group_alloc */
    2, /* init_group */
    1, /* select */
    1, /* cap_outer */
    1, /* cap_inner */
    2, /* fill_block */
    1, /* fill_grid */
    0, /* note_selection */
    0, /* hide_all */
    1, /* addunit_cap */
    5, /* cap_local_list */
    3, /* cap_copy_list */
    1, /* cap_sync_add */
    0, /* cap_net_recv */
    5, /* cap_net_apply */
    2, /* cap_net_send */
    1, /* cap_select_all */
    0, /* order_frame */
    4, /* order_sort */
    4, /* order_loop */
    8, /* order_callback */
    4, /* order_callback_b */
    1, /* trace_evt2 */
    0, /* trace_lookup */
    2, /* cap_group_store */
    1, /* cap_add_merge */
    0, /* trace_order_unit_b */
    0, /* trace_order_unit_c */
    2, /* trace_order_loop_b */
    2, /* trace_order_loop_c */
    2, /* trace_order_apply */
    2, /* trace_order_exec */
    4, /* trace_remove */
    1, /* trace_evbirth */
    2, /* trace_apply */
    1, /* trace_tasknull */
    1, /* trace_evinit */
    1, /* trace_orderdrop */
    50, /* order_obj_container: +9 third-writer fragments (PASS_REV 54), +10 type 0x11 (PASS_REV 58) */
    4, /* order_msg10 */
    0, /* trace_order_slots */
    2, /* order_group_full */
    1, /* trace_evrelease */
    1, /* slot_unlink */
    163, /* layout: +2 solver-limit sites (PASS_REV 57) */
    14, /* trace_formation: +2 constructors, +2 walk copies (PASS_REV 55),
           +3 formunit target/move (PASS_REV 56) */
    0, /* order_cursor */
    1, /* formation_single */
};

typedef struct {
    unsigned n[K_COUNT];
} Counts;

typedef struct {
    Kind kind;
    uint32_t va;
    const char *action;
    int line;
    char before[65];
    char after[65];
} Site;

typedef struct {
    Site *v;
    size_t n;
    size_t cap;
} Sites;

typedef struct {
    char *p;
    size_t n;
    size_t cap;
} Buf;

static int counts_match(const Counts *c, const unsigned *exp)
{
    int i;

    for (i = 0; i < K_COUNT; ++i)
        if (c->n[i] != exp[i])
            return 0;
    return 1;
}

static unsigned counts_sum(const Counts *c)
{
    unsigned total = 0;
    int i;

    for (i = 0; i < K_COUNT; ++i)
        total += c->n[i];
    return total;
}

/* ------------------------------------------------------------------ */
/* Small buffers and line helpers                                      */
/* ------------------------------------------------------------------ */

static int buf_append(Buf *b, const char *p, size_t n)
{
    if (b->n + n + 1 > b->cap) {
        size_t cap = b->cap ? b->cap : 4096;
        char *np;
        while (cap < b->n + n + 1)
            cap *= 2;
        np = (char *)realloc(b->p, cap);
        if (!np)
            return -1;
        b->p = np;
        b->cap = cap;
    }
    memcpy(b->p + b->n, p, n);
    b->n += n;
    b->p[b->n] = '\0';
    return 0;
}

static int buf_puts(Buf *b, const char *s)
{
    return buf_append(b, s, strlen(s));
}

static void buf_free(Buf *b)
{
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

static const char *line_end(const char *p, const char *end)
{
    const char *q = (const char *)memchr(p, '\n', (size_t)(end - p));

    return q ? q + 1 : end;
}

static size_t term_len(const char *p, const char *le)
{
    if (le > p && le[-1] == '\n') {
        if (le - p >= 2 && le[-2] == '\r')
            return 2;
        return 1;
    }
    return 0;
}

static const char *find_sub(const char *p, size_t n, const char *needle)
{
    size_t m = strlen(needle);
    size_t i;

    if (m == 0)
        return p;
    if (n < m)
        return NULL;
    for (i = 0; i + m <= n; ++i)
        if (memcmp(p + i, needle, m) == 0)
            return p + i;
    return NULL;
}

static int contains_sub(const char *p, size_t n, const char *needle)
{
    return find_sub(p, n, needle) != NULL;
}

static int is_space_ch(int c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

/*
 * Compare the executable part of one generated line with a template.  The
 * trailing address comment and indentation are not part of the template, so
 * later passes that reflow the comment do not invalidate the anchor.
 */
static int code_equals(const char *p, const char *e, const char *want)
{
    const char *code = p;
    const char *ce = e;
    const char *comment;
    size_t wlen = strlen(want);
    size_t clen;

    while (code < ce && (*code == ' ' || *code == '\t'))
        ++code;
    comment = (const char *)find_sub(code, (size_t)(ce - code), "/*");
    if (comment)
        ce = comment;
    while (ce > code && is_space_ch((unsigned char)ce[-1]))
        --ce;
    clen = (size_t)(ce - code);
    return clen == wlen && memcmp(code, want, wlen) == 0;
}

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

/* Parse the last 8-hex-digit VA in the trailing comment. */
static int parse_va(const char *p, const char *e, uint32_t *out)
{
    const char *comment = NULL;
    const char *q;
    const char *digits;
    uint32_t v = 0;
    int i;

    for (q = p; q + 2 <= e; ++q)
        if (q[0] == '/' && q[1] == '*')
            comment = q;
    if (!comment)
        return 0;
    digits = comment + 2;
    while (digits < e && (*digits == ' ' || *digits == '\t'))
        ++digits;
    if ((size_t)(e - digits) < 9 || digits[8] != ':')
        return 0;
    for (i = 0; i < 8; ++i) {
        int h = hex_digit((unsigned char)digits[i]);
        if (h < 0)
            return 0;
        v = (v << 4) | (uint32_t)h;
    }
    *out = v;
    return 1;
}

static void hash_hex(const char *p, size_t n, char out[65])
{
    unsigned char digest[32];
    sha256_ctx s;

    sha256_init(&s);
    sha256_update(&s, p, n);
    sha256_final(&s, digest);
    sha256_hex(digest, out);
}

/*
 * Replace exactly one occurrence of old_s with new_s.  Returns 1 on success,
 * 0 when the substring is absent and -1 when it occurs more than once.
 */
static int replace_once(char *hay, size_t n, const char *old_s,
                        const char *new_s, char **outp, size_t *outn)
{
    const char *hit = find_sub(hay, n, old_s);
    size_t olen = strlen(old_s);
    size_t nlen = strlen(new_s);
    char *res;

    if (!hit)
        return 0;
    if (find_sub(hit + olen, n - (size_t)(hit + olen - hay), old_s))
        return -1;
    res = (char *)malloc(n + nlen + 1);
    if (!res)
        return -1;
    memcpy(res, hay, (size_t)(hit - hay));
    memcpy(res + (size_t)(hit - hay), new_s, nlen);
    memcpy(res + (size_t)(hit - hay) + nlen, hit + olen,
           n - (size_t)(hit + olen - hay));
    *outp = res;
    *outn = n - olen + nlen;
    return 1;
}

static void sites_add(Sites *s, Kind k, uint32_t va, const char *action,
                      int line, const char *before, const char *after)
{
    if (s->n == s->cap) {
        size_t cap = s->cap ? s->cap * 2 : 16;
        Site *nv = (Site *)realloc(s->v, cap * sizeof(*nv));
        if (!nv)
            return;
        s->v = nv;
        s->cap = cap;
    }
    s->v[s->n].kind = k;
    s->v[s->n].va = va;
    s->v[s->n].action = action;
    s->v[s->n].line = line;
    snprintf(s->v[s->n].before, sizeof(s->v[s->n].before), "%s", before);
    snprintf(s->v[s->n].after, sizeof(s->v[s->n].after), "%s", after);
    ++s->n;
}

/* ------------------------------------------------------------------ */
/* Site templates                                                      */
/* ------------------------------------------------------------------ */

#define VA_GROUP_ALLOC      0x6F39E7DEu
#define VA_INIT_GROUP       0x6F39EDA4u
#define VA_SELECT           0x6F3C7DBBu
#define VA_CAP_OUTER        0x6F3C7D71u
#define VA_CAP_INNER        0x6F3C7DD0u
#define VA_FILL_BLOCK       0x6F3C7E78u
#define VA_FILL_GRID        0x6F3DA47Fu
#define VA_NOTE_SELECTION   0x6F3C7D35u
#define VA_HIDE_ALL         0x6F3ACCA3u
#define VA_ADDUNIT_CAP      0x6F28DC30u
#define VA_CAP_LOCAL_LIST   0x6F28EB97u
#define VA_CAP_COPY_LIST    0x6F391AD2u
#define VA_CAP_SYNC_ADD     0x6F28D667u
#define VA_CAP_NET_RECV     0x6F6BC82Au
#define VA_CAP_NET_APPLY    0x6F6BCAC9u
#define VA_CAP_NET_SEND     0x6F6BCF1Du
/* Client-side builder of message 0x17 (Ctrl+digit store): L_6F6BCD30.
 * It clamps the copied unit list the same way L_6F6BCEF0 does for recall
 * (0x16), with an identical `mov ebx, 0xc` / `cmp` / `cmovb` clamp, so the
 * store message never carried more than twelve units even after the receive
 * path was widened. */
#define VA_CAP_NET_SEND_B   0x6F6BCD5Du
#define VA_CAP_SELECT_ALL   0x6F390293u

/* Remaining 12-unit constants of the selection / group cluster.  Sweeping the
 * 45 functions reachable from every existing selection and group site turns up
 * exactly five 0xCu lines: the four limits below and one stack frame
 * (`sub esp, 0xc` at 0x6F146D33), which must stay untouched.  A second hop over
 * the direct callees of those functions adds the same free-slot computation in
 * L_6F3968B0 (0x6F396916): it reads CSelectionWar3+0x1F8 through L_6F290270
 * and passes `12 - count` as the limit to the list builder L_6F391390.
 *
 *   cap_group_store: caller-side loop bound used when the live selection is
 *     copied into a group slot (L_6F292FF0 / L_6F293050).  The loop itself
 *     stops at min(count, bound).
 *   cap_add_merge:   how many more units fit when a stored group is added to
 *     the live selection (L_6F6BC0F0) or when a unit list is merged into it
 *     (L_6F3968B0).  The value is compared with the object's own occupancy, so
 *     12 must become 24 together with the store bound; otherwise
 *     `12 - occupancy` underflows once occupancy exceeds 12.
 *
 * Every limit below is emitted as wc3_sel_cap(), never as a literal.  The
 * helper returns 24 for the product default and 12 when the launch-settings
 * switch is off.  The corpus is therefore built once and the choice is made at
 * run time.  Structural changes (group allocation 0x134 -> 0x144, order
 * frames/arrays) stay unconditional: they are safe for both values because
 * the loop bounds come from the live selection count.
 */
#define VA_CAP_GROUP_STORE_A 0x6F293020u
#define VA_CAP_GROUP_STORE_B 0x6F293080u
/* Ctrl+digit (message type 0x17) entry L_6F6B90D0.  Before the slot is
 * written it compares the request's unit count with 12 and jumps straight to
 * the cleanup block when the selection is larger.  The store loop below was
 * already widened, but this caller-side check skipped the whole store, so a
 * 24-unit selection was never bound at all and the previous contents of the
 * slot stayed in place. */
#define VA_CAP_GROUP_STORE_C 0x6F6B915Au
#define VA_CAP_ADD_MERGE_A  0x6F6BC1AFu
#define VA_CAP_ADD_MERGE_B  0x6F6BC1BCu
#define VA_CAP_ADD_MERGE_C  0x6F396916u

/* Command batch (CSelectionWar3::IssueOrder path).  The original frame has a
 * 12-entry 0x24-byte local array ending exactly at the security cookie.  The
 * 24-unit path sorts that array with the live selection count, so the array is
 * moved below the frame and the frame is extended to hold 24 records.
 *
 * There are two independent order builders, both with a 12-entry inline
 * array of 0x24-byte records:
 *
 *   B: entry 0x6F6B98F0, frame 0x250, object [ebp-0x204],
 *      count object+0x40, array object+0x44, writer callback 0x6F6BA590.
 *   C: entry 0x6F6B9F70, frame 0x248, object [ebp-0x1FC],
 *      count object+0x38, array object+0x3C, writer callback 0x6F6BA800.
 *
 * In both builders only the element storage moves.  The object and count stay
 * in place.  Both arrays go to [ebp-0x960]; the frames grow to 0x9A0 (B) and
 * 0x9A8 (C), preserving each original frame size modulo 16 (0x250 % 16 == 0,
 * 0x248 % 16 == 8).  B's direct element displacement is +0x44 -> -0x75C
 * relative to edi; C's is +0x3C -> -0x764.  The field +0x48 is element+0x04
 * in B and element+0x0C in C; both become -0x758.  Each writer's element
 * pointer temp is rebased by -0x7A0, keeping all existing [ptr+0x3C..0x64]
 * field offsets valid. */
#define VA_ORDER_FRAME_B    0x6F6B9901u
#define VA_ORDER_FRAME_C    0x6F6B9F81u
#define VA_ORDER_SORT1      0x6F6B9E05u
#define VA_ORDER_SORT2      0x6F6BA444u
#define VA_ORDER_LOOP1      0x6F6B9E34u
#define VA_ORDER_LOOP2      0x6F6BA473u
#define VA_ORDER_CB_PTR     0x6F6BA76Eu
#define VA_ORDER_CB_BASE    0x6F6BA771u
#define VA_ORDER_CB_FIELD1C 0x6F6BA775u
#define VA_ORDER_CB_FIELD04 0x6F6BA78Cu
#define VA_ORDER_CB_B_PTR   0x6F6BAA00u
#define VA_ORDER_CB_B_FLD0C 0x6F6BAA73u

/*
 * Message 0x10 (stop/hold) order frame (PASS_REV 51).
 *
 * L_6F6B95E0 fills a 12-entry 0x1C-byte stack array with one record per
 * selected unit.  The array base is [ebp-0x160] and the count is [ebp-0x164];
 * the 13th record starts at [ebp-0x10], the stack cookie.  The callback
 * 0x6F6B9810 increments the count without a bound, so a 13-unit selection
 * overwrites the cookie, SEH, saved EBP and return address before the epilogue
 * calls __security_check_cookie.
 *
 * The whole live block below the old array is moved down by 0x310:
 *
 *   old -0x184 .. -0x160  ->  new -0x494 .. -0x470
 *
 * The array becomes 40 * 0x1C = 0x460 bytes and ends exactly at [ebp-0x10],
 * where the cookie lives.  The frame grows from 0x17C to 0x48C.  The callback
 * works through the args pointer, so only the caller-side offsets and the
 * qsort/loop base move.  The request at -0x180, the flag at -0x17C and the
 * temporary args/count at -0x174..-0x164 move with the block.
 *
 * The continuation blocks L_6F6B96D3, L_6F6B96E1, L_6F6B9752 and L_6F6B9757
 * share the same ebp frame, so the same range shift is active for all of
 * them.  The two exact sites are the frame size and the memset size; the
 * range shift rewrites every other ebp displacement and its comment.
 */
#define VA_ORDER_MSG10_FRAME 0x6F6B95F1u
#define VA_ORDER_MSG10_MEMSET 0x6F6B9633u
#define ORDER_MSG10_LO       0x6F6B95E0u
#define ORDER_MSG10_HI       0x6F6B9758u
#define ORDER_MSG10_OLD_LO   0xFFFFFE7Cu /* [ebp - 0x184] */
#define ORDER_MSG10_OLD_HI   0xFFFFFEA0u /* [ebp - 0x160] */
#define ORDER_MSG10_DELTA    0x310u
#define ORDER_MSG10_OLD_FRAME 0x17Cu
#define ORDER_MSG10_NEW_FRAME 0x48Cu
#define ORDER_MSG10_OLD_SIZE 0x150u
#define ORDER_MSG10_NEW_SIZE 0x460u

/*
 * Point-order container expansion (rev 31).
 *
 * The order handlers for types 0x15 (0x6F6BAAA0) and 0x14 (0x6F6BB050) keep
 * the order container as one 0x1D0-byte ebp-relative local:
 *
 *     +0x00  order descriptor (0x24 bytes, copied by 0x6F6A2C20)
 *     +0x40  +0x44  +0x48  pointer fields
 *     +0x4C  record count
 *     +0x50  12 records of 0x20 bytes
 *
 * 0x6F6B8720 initialises the capacity in [+0x4C] and memsets capacity*0x20
 * bytes, so the 12 is a single constant.  The appenders 0x6F6BB5F0 and
 * 0x6F6BB7A0 write record index [+0x4C] with no bounds check, therefore the
 * container itself must grow to 0x50 + 24*0x20 = 0x350 bytes.  The local is
 * relocated 0x3C4 bytes further down the frame (-0x1e4 -> -0x5a8 for type
 * 0x15, -0x1e0 -> -0x5a4 for type 0x14), which puts the whole container below
 * the other locals at [-0x24c, -0x1e4) and keeps its 0x350-byte span clear of
 * the cookie.
 *
 * The frame size is the container base plus the 0x10 bytes of caller-saved
 * registers the prologue pushes below esp (ebx/esi/edi/eax): 0x5a8 + 0x10 =
 * 0x5b8 for type 0x15 and 0x5a4 + 0x10 = 0x5b4 for type 0x14.  Sizing the frame
 * at the container base alone made those pushes overwrite the container's first
 * three dwords, and the container write then destroyed the saved edi.
 *
 * Every ebp reference inside the old container range shifts by the same
 * amount, so the rewrite is a range shift, not a per-offset map.  The two
 * ranges do not overlap the shifted ranges, which makes the pass idempotent.
 *
 * The 40-unit profile is a second relocation on top of the 24-unit one: the
 * container grows from 0x350 to 0x550 bytes and the frame grows by the same
 * 0x200.  Its source range is the 24-unit result, so a fresh 24-reference
 * corpus runs both shifts in sequence.
 */
#define ORDER_CONTAINER_DELTA    0x3C4u
#define ORDER_CONTAINER_A_LO     0xFFFFFE1Cu /* [ebp - 0x1e4] = container + 0 */
#define ORDER_CONTAINER_A_HI     0xFFFFFFE8u /* [ebp - 0x18]  = container+0x1CC */
#define ORDER_CONTAINER_B_LO     0xFFFFFE20u /* [ebp - 0x1e0] = container + 0 */
#define ORDER_CONTAINER_B_HI     0xFFFFFFECu /* [ebp - 0x14] = container+0x1CC */
#define ORDER_CONTAINER_40_DELTA 0x200u
#define ORDER_CONTAINER_A24_LO   0xFFFFFA58u /* A_LO - 0x3C4 */
#define ORDER_CONTAINER_A24_HI   0xFFFFFC24u /* A_HI - 0x3C4 */
#define ORDER_CONTAINER_B24_LO   0xFFFFFA5Cu /* B_LO - 0x3C4 */
#define ORDER_CONTAINER_B24_HI   0xFFFFFC28u /* B_HI - 0x3C4 */
#define ORDER_HANDLER_A_LO    0x6F6BAAA0u
#define ORDER_HANDLER_A_HI    0x6F6BB050u
#define ORDER_HANDLER_B_LO    0x6F6BB050u
/* The B handler's main body ends at the first standalone appender.  The
 * third writer continues above it in fragments that run on the main
 * handler's ebp: 0x6F6BBD13 builds the context at container+0x24,
 * 0x6F6BBD60/65 and 0x6F6BBDA6/DB3/DB6 walk the same count/array, and
 * 0x6F6BBE16 unwinds it.  They keep writing the old twelve-slot array at
 * ebp-0x190, whose end is the security cookie at ebp-0x10, so they must
 * move with the container.  A contiguous range cannot be used: the
 * standalone appenders at 0x6F6BB5F0/0x6F6BB7A0/0x6F6BB980 have their own
 * frames, and shifting their locals (for example [ebp-0x14]) would corrupt
 * them.  The callback 0x6F6BBEB0 stays outside too: it receives the
 * shifted context pointer and has no ebp-relative container offsets. */
#define ORDER_HANDLER_B_HI    0x6F6BB5F0u

/* Third-writer continuation fragments above the main B body.  Each one is
 * a function without a frame prologue: it runs on the main handler's ebp.
 * Keep this list explicit; do not widen it to the standalone appenders. */
static const uint32_t ORDER_B_CONT_VAS[] = {
    0x6F6BBD13u, /* third-writer setup */
    0x6F6BBD18u, /* setup continuation */
    0x6F6BBD1Eu, /* setup continuation */
    0x6F6BBD60u, /* array walk helper */
    0x6F6BBD65u, /* array walk helper */
    0x6F6BBDA6u, /* loop guard */
    0x6F6BBDB3u, /* loop body */
    0x6F6BBDB6u, /* loop body */
    0x6F6BBE16u, /* cleanup */
};

static int order_b_cont(uint32_t va)
{
    size_t i;

    for (i = 0; i < sizeof(ORDER_B_CONT_VAS) / sizeof(ORDER_B_CONT_VAS[0]); ++i)
        if (ORDER_B_CONT_VAS[i] == va)
            return 1;
    return 0;
}

/* Type 0x11 handler entry and its early no-prologue continuations.
 *
 * 0x6F6BB980 owns a second point-order container at ebp-0x1E0 and calls
 * 0x6F6B8960 with this = container+0x24.  The continuations below run on
 * the same ebp: they have no frame prologue and their ebp references in
 * [-0x1E0, -0x14] are container fields.  PASS_REV 54 shifted only the
 * third writer, so the entry and these fragments kept the twelve-slot
 * offsets while the writer used the forty-slot ones.  Shift them with the
 * same two spans.  The standalone appenders 0x6F6BB5F0/0x6F6BB7A0 are
 * below 0x6F6BB980 and stay out; 0x6F6BBEB0 is a callback with its own
 * frame and receives the already-shifted context pointer. */
static const uint32_t ORDER_H11_CONT_VAS[] = {
    0x6F6BB980u, /* handler entry */
    0x6F6BBA2Du, /* early continuation */
    0x6F6BBA3Bu, /* early continuation */
    0x6F6BBB51u, /* early continuation */
    0x6F6BBB59u, /* early continuation */
    0x6F6BBBD7u, /* early continuation */
    0x6F6BBBDFu, /* early continuation */
    0x6F6BBC19u, /* early continuation */
    0x6F6BBC5Cu, /* early continuation */
    0x6F6BBC64u, /* early continuation */
};

static int order_h11_cont(uint32_t va)
{
    size_t i;

    for (i = 0; i < sizeof(ORDER_H11_CONT_VAS) /
                    sizeof(ORDER_H11_CONT_VAS[0]); ++i)
        if (ORDER_H11_CONT_VAS[i] == va)
            return 1;
    return 0;
}
#define VA_ORDER_A_FRAME      0x6F6BAAB1u
#define VA_ORDER_B_FRAME      0x6F6BB061u
#define VA_ORDER_CTOR_CAP     0x6F6B879Au
/* Type 0x11 handler frame.  Its container moves from -0x1E0 to -0x7A4
 * (0x3C4 for 24 slots, another 0x200 for 40), so the frame grows by the
 * same 0x5C4: 0x200 -> 0x7C4. */
#define VA_ORDER_H11_FRAME    0x6F6BB991u
/* Type 0x11 constructor 0x6F6B8960 writes the memset count 12 at
 * [this+0x28]; its trace anchor VA_TRACE_H11_CTOR is the same line and
 * patches the count before appending the trace. */
/* Type 0x11 callback append: count at [ebx+0x28], record base [ebx+0x2C]. */
#define VA_ORDER_H11_CB_CAP   0x6F6BBFB6u
#define ORDER_B_OLD_FRAME   0x250u
#define ORDER_B_NEW_FRAME   0x9A0u
#define ORDER_C_OLD_FRAME   0x248u
#define ORDER_C_NEW_FRAME   0x9A8u
#define ORDER_OLD_BASE      0xFFFFFE40u /* -0x1c0 */
#define ORDER_NEW_BASE      0xFFFFF6A0u /* -0x960 */
#define ORDER_NEW_LOOP1     0xFFFFF6B8u /* -0x948 */
#define ORDER_NEW_LOOP2     0xFFFFF6BCu /* -0x944 */

/* ------------------------------------------------------------------ */
/* Selection-event diagnostics                                         */
/* ------------------------------------------------------------------ */
/*
 * The second order issued to a group of more than twelve units crashed at
 * 0x6F057C41 ([ecx + 0x54] with ecx == 0).  The path is
 *
 *   0x6F154B60 -> [interface + 0x44] -> 0x6F146C10 -> 0x6F146D30
 *   -> 0x6F15B830 -> [0x6FD53A48 + 0x254] -> 0x6F04D9C0
 *
 * and the handle lookup 0x6F054530 returned zero, which 0x6F04D9C0 passes
 * to 0x6F057C30 without a check.  The lookup is given {handle, serial} from
 * the interface object (+0x14/+0x18); zero means the index is out of range,
 * the slot is free, or the live object's serial no longer matches.
 *
 * The traces below record that pair, the event argument and which lookup
 * check failed.  They are debug-only: release compiles them out.
 *
 */
#define VA_TRACE_EVT2        0x6F146D33u
#define VA_TRACE_LOOKUP_ARG  0x6F04D9E7u
#define VA_TRACE_LOOKUP_RES  0x6F04D9F3u

static const char *const INSERT_TRACE_EVT2[] = {
    "    /* selection evt2 trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_evt2(c, c->ecx, rd32((c->ebp + 0x00000008u)));",
    "#endif"
};

static const char *const INSERT_TRACE_LOOKUP_ARG[] = {
    "    /* selection lookup trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_lookup(c, 0u, c->ecx, c->edx);",
    "#endif"
};

static const char *const INSERT_TRACE_LOOKUP_RES[] = {
    "    /* selection lookup result */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_lookup(c, 1u, c->edi, 0u);",
    "#endif"
};

/*
 * Per-unit order trace.  Both batch builders walk an array of nine-dword
 * records and call 0x6F69BD80 / 0x6F69BC80 per record; a zero event object
 * makes the unit fall out of the order without an error.  The unit trace sits
 * at the writer callback entry, the loop trace after the event lookup, where
 * eax is the event object and ecx the target unit.  Both are debug-only: the
 * whole block disappears from a release build.
 *
 * Builder B (entry 0x6F6B98F0) registers writer 0x6F6BA590 and walks its
 * records with the cursor at record+0x18; builder C (entry 0x6F6B9F70)
 * registers writer 0x6F6BA800 and uses the cursor at record+0x1C.  The
 * offsets travel as arguments so the runtime helper never has to guess which
 * frame it is looking at, and the log prints them back as cu=/pair=.
 */
#define VA_TRACE_ORDER_UNIT_B 0x6F6BA59Du
#define VA_TRACE_ORDER_UNIT_C 0x6F6BA80Du
#define VA_TRACE_ORDER_LOOP_B 0x6F6B9E8Du
#define VA_TRACE_ORDER_LOOP_C 0x6F6BA4C2u

static const char *const INSERT_TRACE_ORDER_UNIT_B[] = {
    "    /* selection order unit trace B */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_unit(c, 0x38u, c->edi, c->ebx);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_UNIT_C[] = {
    "    /* selection order unit trace C */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_unit(c, 0x30u, c->edi, c->ebx);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_LOOP_B[] = {
    "    /* selection order loop trace B */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_loop(c, 0x18u, c->esi, c->ecx, c->edx);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_LOOP_C[] = {
    "    /* selection order loop trace C */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_loop(c, 0x1Cu, c->esi, c->ecx, c->edx);",
    "#endif"
};

/*
 * The three per-unit assignment lists of the order path.  Two writers append
 * to the class A container (`+0x4C` count, `+0x50` array, stride 0x20):
 * 0x6F6BB5F0 and 0x6F6BB8F0.  The third writer 0x6F6BBEB0 appends to a
 * different container that kept the original capacity: `+0x28` count,
 * `+0x2C` array, also stride 0x20, twelve slots.  The count write is
 * unbounded in all three, so the trace prints the object, the element
 * address, the index derived from it, the counts of both layouts and the
 * unit dword that was just stored.  A list that stays at twelve while the
 * batch holds fourteen points at the container that still has to grow.
 */
#define VA_TRACE_SLOTS_A1 0x6F6BB731u
#define VA_TRACE_SLOTS_A2 0x6F6BB90Cu
#define VA_TRACE_SLOTS_C  0x6F6BBFCCu

static const char *const INSERT_TRACE_SLOTS_A1[] = {
    "    /* selection order slots trace A1 */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_slots(c, 1u, c->ebx, c->edi);",
    "#endif"
};

static const char *const INSERT_TRACE_SLOTS_A2[] = {
    "    /* selection order slots trace A2 */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_slots(c, 2u, c->ebx, c->edi);",
    "#endif"
};

static const char *const INSERT_TRACE_SLOTS_C[] = {
    "    /* selection order slots trace C */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_slots(c, 3u, c->ebx, c->esi);",
    "    wc3_sel_trace_h11(c, 4u, c->ebx, c->esi, 0u);",
    "#endif"
};

/*
 * The type 0x11 point-order handler 0x6F6BB980 is a separate function from
 * the 0x14/0x15 handlers, not a continuation of 0x6F6BB050.  It owns a
 * container at ebp-0x1E0 and constructs it through 0x6F6B8960 with
 * this = container+0x24; that constructor still writes capacity 12 at
 * [this+0x28] (= container+0x4C).  The pass widens the other constructor
 * 0x6F6B8720 at 0x6F6B879A, so the two constructor traces below show which
 * one the current order actually used.  The entry and walk traces print the
 * request fields, the record count and the room left before the security
 * cookie.  All four are read-only and disappear from a release build.
 */
#define VA_TRACE_H11_ENTER  0x6F6BB9AEu
#define VA_TRACE_H11_CTOR   0x6F6B89CBu
#define VA_TRACE_H11_CTOR_B 0x6F6B87A1u
#define VA_TRACE_H11_WALK   0x6F6BBD71u

static const char *const INSERT_TRACE_H11_ENTER[] = {
    "    /* selection type 0x11 handler entry trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_h11(c, 0u, c->ecx, 0u, 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_H11_CTOR[] = {
    "    /* selection type 0x11 constructor trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_h11(c, 1u, c->esi, rd32((c->ebp + 0x00000004u)), 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_H11_CTOR_B[] = {
    "    /* selection order constructor trace B */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_h11(c, 5u, c->esi, rd32((c->ebp + 0x00000004u)), 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_H11_WALK[] = {
    "    /* selection type 0x11 array walk trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_h11(c, 3u, c->ecx, c->edx, c->ebp);",
    "#endif"
};

/* Safety net for the type 0x11 order container.  The callback appends at
 * [ctx+0x28] without a bound.  The forty-slot container ends at
 * container+0x550; the next append would overwrite the handler locals
 * between the container and the security cookie.  The selection cap is
 * also forty, so this guard should never fire in normal play.  If it
 * does, restore the callback frame and return zero so ForEachSelected
 * stops instead of writing past the container. */
static const char *const INSERT_ORDER_H11_CB_CAP[] = {
    "    /* selection order callback capacity guard */",
    "    if (c->edi >= 0x28u) {",
    "        c->edi = (uint32_t)(pop32(c));",
    "        c->esi = (uint32_t)(pop32(c));",
    "        c->ebx = (uint32_t)(pop32(c));",
    "        c->eax = 0u;",
    "        c->esp = c->ebp;",
    "        c->ebp = (uint32_t)(pop32(c));",
    "        c->esp += 4; return;",
    "    }"
};

/*
 * 0x6F28EEF0 removes one unit from the selection group: it walks the group's
 * unit list and, when the entry is found, decrements the counter at +0x1F8
 * and unlinks the entry.  A unit that dies but is never removed stays in the
 * selection, keeps its slot in the order batch and later receives an order
 * whose target is a freed object.
 *
 * phase 0 marks the entry of the removal (the group is the argument), phase 1
 * the removal itself, with the group, the removed unit and the counter after
 * the decrement.  A removal that enters the function but never reaches
 * phase 1 means the unit was not found in the group's list.
 */
#define VA_TRACE_REMOVE_ENTRY 0x6F28EF18u
#define VA_TRACE_REMOVE_UNIT 0x6F28EFBBu

static const char *const INSERT_TRACE_REMOVE_ENTRY[] = {
    "    /* selection remove entry trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_remove(c, 0u, c->ebx, 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_REMOVE_UNIT[] = {
    "    /* selection remove unit trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_remove(c, 1u, c->eax, c->edi);",
    "#endif"
};

/*
 * 0x6F154B60 creates a task object through the virtual factory at
 * [[0x6FD53A48]+0x10] and receives it in eax at 0x6F154B76.  The object's
 * +0x10 class tag, +0x14 handle and +0x18 serial are what the event chain
 * resolves later (L_6F146D30 -> L_6F04D9C0 -> L_6F054530).  The delivery log
 * shows members whose handle is stale (0, 0x5C000) or released (0xFFFFFFFE)
 * while their serial is freshly assigned, so the trace records the object at
 * birth: a stale handle here means the registration never assigned one, a
 * valid handle here means the chain recycles the object later.
 */
#define VA_TRACE_EVBIRTH 0x6F154B76u

static const char *const INSERT_TRACE_EVBIRTH[] = {
    "    /* selection event birth trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_evbirth(c, c->eax, c->ebx);",
    "#endif"
};

/*
 * 0x6F154B92 is the join after both initialisation slots of the new task
 * object: the +0x0C slot (0x6F145C10) and the +0x44 slot (0x6F146C10).  edi is
 * the object and ebx the descriptor built by 0x6F055D00.  The +0x54 payload
 * that 0x6F6926B0 later reads is filled somewhere inside this call, so the
 * record pairs the birth state with the state after the slots ran.
 */
#define VA_TRACE_EVINIT 0x6F154B92u

static const char *const INSERT_TRACE_EVINIT[] = {
    "    /* selection event init trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_evinit(c, c->edi, c->ebx);",
    "#endif"
};

/*
 * 0x6F04CDD0 applies the order to one unit and returns 0 when the unit did
 * not take the order.  L_6F69BD80 then keeps esi = 0, so the order record
 * for that unit carries no event and the delivery dereferences a null
 * pointer (SIGSEGV at 0x0 in L_6F6857E0).  With more than twelve selected
 * units the apply fails for the units past the limit, which is the observed
 * "units beyond twelve obey at random" plus the crash.
 *
 * The two trace sites show which branch rejects the unit:
 *   0x6F04CE17 - the order object and its class tag (0x2B616761 expected);
 *   0x6F04CE4C - the result object of the apply and its +0x78 field, which
 *                 has to point back at the order object for success.
 */
#define VA_TRACE_ORDEREV_RES 0x6F69BE1Bu
#define VA_TRACE_ORDEREV_RET 0x6F69BE5Cu

static const char *const INSERT_TRACE_ORDEREV_RES[] = {
    "    /* selection orderev result trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_apply(c, 0u, c->eax, c->edi);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDEREV_RET[] = {
    "    /* selection orderev event trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_apply(c, 1u, c->esi, c->edi);",
    "#endif"
};

/*
 * The former "twelve-slots" substitution at 0x6F26B522, 0x6F3DEBEE,
 * 0x6F66BEFA, 0x6F69D217, 0x6F3DB037, 0x6F3DBE14, 0x6F68C0CB, 0x6F3C2E33
 * and 0x6F39737B was wrong: those loops walk player/control-group masks, not
 * the selection array.  Their 0xC is part of a 32/16-bit mask walk and must
 * stay 12.  At a 40-unit cap the rotating bit wrapped at index 32 and the
 * player accessor returned NULL, which was the load-screen SIGSEGV.  The
 * selection-width sites are the explicit SELECTION_LAYOUT/deserialize sites only.
 */
/*
 * 0x6F6B93A0 hands the order event to the unit through a virtual call on the
 * event object: `event->vtbl[0x1C](event)` at 0x6F6B93E7.  The handler is the
 * code that decides what the unit does with the order, so the unit-side
 * decision is visible only here.  Stage 0 prints the unit, the event, its
 * vtable and the handler address; stage 1 prints the handler result, which
 * 0x6F04CDD0 then resolves (the `apply` trace prints that result).
 */
#define VA_TRACE_ORDER_EXEC_1 0x6F6B93E5u
#define VA_TRACE_ORDER_EXEC_2 0x6F6B93EAu

static const char *const INSERT_TRACE_ORDER_EXEC_1[] = {
    "    /* selection order exec trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_exec(c, 0u, rd32((c->ebp + 0xFFFFFFECu)),",
    "                               c->ecx, c->edx, rd32((c->edx + 0x0000001Cu)),",
    "                               0u);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_EXEC_2[] = {
    "    /* selection order exec result trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_exec(c, 1u, rd32((c->ebp + 0xFFFFFFECu)),",
    "                               c->ebx, 0u, 0u, c->eax);",
    "#endif"
};

/*
 * Point-order / formation tracing (PASS_REV 44).
 *
 * The request traces sit after `mov ebx, ecx` in the two point-order handlers:
 * 0x6F6B991E is message 0x12 (builder B) and 0x6F6B9F9E is message 0x13
 * (builder C).  The list trace sits before the PrClGen pointer write at
 * 0x6F169670, on the `cmovne eax, esi` line at 0x6F16966D, because the write
 * line itself is a layout shift site and cannot also be an insertion anchor.
 * The solver trace sits after `mov edi, ecx` at 0x6F16B306, before the
 * index/pair workspace is formed.  The cluster growth prepare and capacity
 * trace share the entry of the member-vector insertion at 0x6F16C077; the
 * prepare activates the existing grow path for the 24-unit profile, then the
 * trace records the capacity the original comparison is about to use.  The
 * result trace sits after the 0x6F16C060 call at 0x6F16B7ED, where eax is the
 * value the original code ignores.
 */
#define VA_TRACE_ORDER_BEGIN_B 0x6F6B991Eu
#define VA_TRACE_ORDER_BEGIN_C 0x6F6B9F9Eu
#define VA_TRACE_LISTADD       0x6F16966Du
#define VA_TRACE_FORMATION     0x6F16B306u
#define VA_CLUSTER_PREPARE   0x6F16C077u
#define VA_TRACE_CLUSTER_INS   0x6F16B7EDu
#define VA_TRACE_A5B9          0x6F16A5B9u
#define VA_TRACE_CF94_BASE     0x6F16D00Fu

/*
 * The former formation-cursor carry (PASS_REV 49) is deliberately absent.
 * It kept one process-global X value for all clusters of "one" order, reset
 * it only in the msg 0x12/0x13 prologues, and committed it again from the
 * per-cluster builder reached by the solver.  Any other point-order handler,
 * spawn, death or cluster update reused that value as the start coordinate of
 * a different order, so units walked to another cluster's point and later
 * lost the order.  The 1.27 base constant is restored; no host state is kept.
 */

/*
 * A territory order splits the selected group into batches.  The lifted
 * single-unit shortcut at 0x6F16CF60 is selected from the *batch* size, so a
 * trailing remainder of one unit (for example 13 units in the 4-wide compact
 * grid: 3*4 + 1) sends that unit straight to the order point instead of
 * placing it in the formation.  With 24 units both column rules divide the
 * group exactly, which is why 24 never showed the defect.  Compare the total
 * group count instead: the shortcut stays exact for a real one-unit
 * selection, while a one-unit remainder of a larger group goes through the
 * normal formation loop.
 */
#define VA_FORMATION_SINGLE 0x6F16CF60u

static const char *const INSERT_TRACE_ORDER_BEGIN_B[] = {
    "    /* selection point-order begin trace B */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_begin(c, c->ebx, 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_BEGIN_C[] = {
    "    /* selection point-order begin trace C */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_begin(c, c->ebx, 1u);",
    "#endif"
};

static const char *const INSERT_TRACE_LISTADD[] = {
    "    /* selection PrClGen list-add trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_listadd(c, c->edi, c->edx, c->eax,",
    "                            rd32((c->ebp + 0x00000008u)),",
    "                            rd32((c->ebp + 0x0000000Cu)));",
    "#endif"
};

static const char *const INSERT_TRACE_FORMATION[] = {
    "    /* selection formation entry trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_formation_begin(c, c->ecx);",
    "#endif"
};

static const char *const INSERT_CLUSTER_PREPARE[] = {
    "    /* selection cluster growth prepare */",
    "    wc3_sel_cluster_prepare(c->esi);",
    "    /* selection cluster capacity trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_cluster_try(c, c->esi, c->edi);",
    "#endif"
};

static const char *const INSERT_TRACE_CLUSTER_INS[] = {
    "    /* selection cluster insertion trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_cluster_insert(c,",
    "        rd32((c->ebp + 0x00000008u)), c->edi, c->ebx, c->esi, c->eax);",
    "#endif"
};

static const char *const INSERT_TRACE_A5B9[] = {
    "    /* selection group builder entry trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_base(c, c->ecx, 0u, 0u, 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_BASE[] = {
    "    /* selection ground-order base trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_base(c, rd32((c->ebp + 0xFFFFFFFCu)),",
    "                                rd32((c->ebp + 0x00000008u)),",
    "                                rd32((c->ebx)), c->esi);",
    "#endif"
};

/*
 * Per-unit formation target and move result.  The target write in 0x6F16E250
 * ends at 0x6F16E297, where ebx is the cluster member record and record+0x14
 * is the unit.  The move call in 0x6F16A883 is 0x6F16FBD0; its result is in
 * eax immediately after the call, before the next instruction reloads eax.
 * Both lines are diagnostic-only and disappear from a release build.
 */
#define VA_TRACE_FORMUNIT_TGT  0x6F16E297u
#define VA_TRACE_FORMUNIT_MOVE 0x6F16A91Au

static const char *const INSERT_TRACE_FORMUNIT_TGT[] = {
    "    /* selection formation target trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_formation_unit(c, 0u, c->ebx,",
    "        rd32((c->ebx + 0x00000014u)), 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_FORMUNIT_MOVE[] = {
    "    /* selection formation move result trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_formation_unit(c, 1u, c->ebx,",
    "        rd32((c->ebx + 0x00000014u)), c->eax);",
    "#endif"
};

/*
 * 0x6F6B93A0(unit, event) delivers the per-unit order event in two phases.
 * Each phase calls 0x6F04CDD0 and skips the unit entirely when the result is
 * zero, which is the only silent per-unit drop in the order path.  The trace
 * is inserted right after those calls, so the log states for every unit
 * whether the order was accepted.  The unit is the first argument and the
 * event object the second; the frame still holds them at [ebp-0x14] and
 * [ebp-0x10].
 */
#define VA_TRACE_ORDER_APPLY   0x6F6B93EEu
#define VA_TRACE_ORDER_APPLY_2 0x6F6B9426u

static const char *const INSERT_TRACE_ORDER_APPLY[] = {
    "    /* selection order apply trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_apply(c, rd32((c->ebp + 0xFFFFFFECu)),",
    "                               rd32((c->ebp + 0xFFFFFFF0u)), c->eax, 0u);",
    "#endif"
};

static const char *const INSERT_TRACE_ORDER_APPLY_2[] = {
    "    /* selection order apply trace 2 */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_order_apply(c, rd32((c->ebp + 0xFFFFFFECu)),",
    "                               rd32((c->ebp + 0xFFFFFFF0u)), c->eax, 1u);",
    "#endif"
};

/*
 * P0-6 return-address elision replaces the return-address push with the same
 * stack adjustment, so the call line keeps its meaning but loses the
 * `push32(c, 0x...u);` prefix.  The trace inserted below reads [ebp-*] and
 * eax only, never the return slot, so both forms anchor the same event.
 */
static const char *const TRACE_ORDER_APPLY_ELIDED =
    "c->esp -= 4; WC3_DIRECT_CALL(L_6F04CDD0, c);";

/*
 * 0x6F67DDF1 asks the selection group for its unit count and turns
 * `count >= 0xC` into a boolean that 0x6F680630 forwards to 0x6F528110,
 * which uses it to pick the group handling branch.  With a 24-unit
 * selection the threshold is the selection capacity itself, not 12, so a
 * 13..23 unit group must keep the ordinary branch instead of being treated
 * as a full group that the 12-slot path knows how to drain.
 */
#define VA_ORDER_GROUP_FULL 0x6F67DDF1u

static const char *const INSERT_ORDER_GROUP_FULL[] = {
    /* The guest only reads the ZF/SF/PF part of this comparison (the boolean
     * is forwarded to 0x6F528110), so the mask must match what the emitter
     * derives from liveness at 0x6F67DDF1: 0x0Cu, without AF.  A hardcoded
     * 0x1Cu made AF visible in two functions that never pack EFlags, which
     * af_prune --verify rejects (CP-1b turned it into a verifier). */
    "    flags_sub_mask(c, c->eax, wc3_sel_cap(), 4, 0x0Cu); /* selection group-full threshold */"
};

/*
 * 0x6F1CBFB0 is the release wrapper of the handle table: a negative handle
 * indexes the negative slot vector at +0x20 and 0x6F1CBFF0 pushes the index
 * onto the free list at +0x44 (`entry[index].value = *head; *head = index`).
 * Releasing one index twice links it to itself, the next pop sets the head to
 * 0xFFFFFFFE, and the allocator then writes one eight-byte record before the
 * slot array and returns 0xFFFFFFFE as a handle -- exactly the value seen in
 * the crash of the 22-unit order.  The record prints the slot value so the
 * second release of a live index is visible.
 */
#define VA_TRACE_EVRELEASE 0x6F1CBFB3u

static const char *const INSERT_TRACE_EVRELEASE[] = {
    "    /* selection event release trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_evrelease(c, c->ecx, c->edx);",
    "#endif"
};

/*
 * 0x6F1CBE60 binds an event to an explicit slot index.  Both callers pass the
 * free-list head of their table as the fourth argument (0x6F1CBEF2 pushes
 * `table+0x40`, 0x6F1CBEC0 pushes `table+0x44`), but the lifted body never
 * reads it: the slot is marked 0xFFFFFFFE (occupied) while it stays linked in
 * the free list.  The next pop of that table then follows the chain into an
 * occupied slot, takes its 0xFFFFFFFE as the next head, and the allocator
 * finally writes one eight-byte record before the slot array and returns
 * 0xFFFFFFFE as a handle.
 *
 * The insertion walks the free list before the slot is marked and unlinks the
 * index, which is the operation the missing argument implies: a slot that is
 * handed out must not stay free.  `ecx` already holds the slot base and `esi`
 * the index at this point; the head pointer is the fourth argument.
 */
#define VA_SLOT_UNLINK 0x6F1CBE99u

static const char *const INSERT_SLOT_UNLINK[] = {
    "    /* selection free-list unlink */",
    "    {",
    "        uint32_t sel_headp = rd32((c->ebp + 0x00000010u));",
    "        uint32_t sel_prev = 0xFFFFFFFFu;",
    "        uint32_t sel_cur = sel_headp != 0u ? rd32(sel_headp) : 0xFFFFFFFFu;",
    "        unsigned sel_hops = 0u;",
    "        while (sel_cur != 0xFFFFFFFFu && sel_hops++ < 4096u) {",
    "            if (sel_cur == c->esi) {",
    "                uint32_t sel_next = rd32((c->ecx + c->esi * 8u));",
    "                if (sel_prev == 0xFFFFFFFFu)",
    "                    wr32(sel_headp, sel_next);",
    "                else",
    "                    wr32((c->ecx + sel_prev * 8u), sel_next);",
    "                break;",
    "            }",
    "            sel_prev = sel_cur;",
    "            sel_cur = rd32((c->ecx + sel_cur * 8u));",
    "        }",
    "    }"
};

/*
 * 0x6F6926B0 builds the order task and reads its payload at [factory+0x54].
 * A zero payload silently drops the order for this unit: the `je` right after
 * the test jumps to the shared epilogue, so the trace has to sit before that
 * branch.  edi is the payload, eax still holds the wrapper, and the descriptor
 * lives at [ebp-0x3C].
 */
#define VA_TRACE_TASKNULL 0x6F692727u

static const char *const INSERT_TRACE_TASKNULL[] = {
    "    /* selection task null trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    wc3_sel_trace_tasknull(c, c->eax);",
    "#endif"
};

/*
 * 0x6F69273F is the second silent drop of 0x6F6926B0: the class-instance check
 * 0x6F04CDD0 returned zero and the function jumps to the shared epilogue
 * without touching the unit.  edi is the task wrapper, [ebp-0x48] the class tag
 * that was resolved for it, and [ebp+8]/[ebp+0xC] the caller's arguments.
 */
#define VA_TRACE_ORDERDROP 0x6F69273Fu

static const char *const INSERT_TRACE_ORDERDROP[] = {
    "    /* selection order drop trace */",
    "#if WC3_DEBUG && WC3_DEBUG_SELECTION",
    "    if (c->eax == 0u) wc3_sel_trace_orderdrop(",
    "        c, c->edi, rd32((c->ebp + 0xFFFFFFB8u)), c->eax);",
    "#endif"
};

static const char *const INIT_GROUP_DISPATCH =
    "push32(c, 0x6F39EDA9u); dispatch(c, 0x6F3B91B0u);";
static const char *const INIT_GROUP_DIRECT =
    "push32(c, 0x6F39EDA9u); WC3_DIRECT_CALL(L_6F3B91B0, c);";

static const char *const INSERT_INIT_LINES[] = {
    "    wc3_sel_grid_init(c, c->edi); "
    "/* 6F39EDA4: selection grid24 init */"
};

static const char *const INSERT_SELECT_LINES[] = {
    "    wc3_sel_panel_select(c, rd32((c->ebp + 0xFFFFFFE0u)), "
    "rd32((c->ebp + 0xFFFFFFDCu))); "
    "/* 6F3C7DBB: selection mode */"
};

static const char *const INSERT_NOTE_LINES[] = {
    "    wc3_sel_panel_note(c, rd32((c->ebp + 0xFFFFFFE0u)), c->esi); "
    "/* 6F3C7D35: selection total */"
};

static const char *const INSERT_HIDE[] = {
    /* The insertion is emitted after `mov ebx, ecx`, so ebx is the group
     * `this` pointer.  Keep that argument explicit: the helper signature is
     * wc3_sel_panel_hide(c, group), not a raw caller register. */
    "    wc3_sel_panel_hide(c, c->ebx); "
    "/* 6F3ACCA3: selection active grid */",
    "    c->edi = (uint32_t)(pop32(c));                               "
    "/* 6F3ACCF2: pop edi */",
    "    c->esi = (uint32_t)(pop32(c));                               "
    "/* 6F3ACCF3: pop esi */",
    "    c->ebx = (uint32_t)(pop32(c));                               "
    "/* 6F3ACCF4: pop ebx */",
    "    c->esp += 4; return;                                         "
    "/* 6F3ACCF5: ret  */"
};

static const char INSERT_FILL[] =
    "    wc3_sel_panel_fill(c, rd32((c->ebp + 0xFFFFFFE0u)), c->ebx, c->esi, "
    "rd32((c->ebp + 0xFFFFFFE4u))); /* 6F3C7E78: selection fill */";

static const char *const FILL_CALL_DIRECT =
    "push32(c, 0x6F3C7E99u); WC3_DIRECT_CALL(L_6F3DA470, c);";

static const char *const FILL_CODE[13] = {
    "push32(c, rd32((c->ebp + 0xFFFFFFE4u)));",
    "c->eax = 0xAAAAAAABu;",
    "{ uint64_t _p=(uint64_t)c->eax*(uint32_t)(c->ebx); "
    "c->eax=(uint32_t)_p; c->edx=(uint32_t)(_p>>32); }",
    "push32(c, c->esi);",
    "c->edx = op_shr_nf(c->edx, 0x2u, 4);",
    "c->eax = c->ebx;",
    "push32(c, c->edx);",
    "c->ecx = (uint32_t)((c->edx + c->edx*2));",
    "c->ecx = add32(c->ecx, c->ecx, 4);",
    "c->eax = flags_sub_mask(c, c->eax, c->ecx, 4, 0x2Fu);",
    "c->ecx = rd32((c->ebp + 0xFFFFFFE0u));",
    "push32(c, c->eax);",
    "push32(c, 0x6F3C7E99u); dispatch(c, 0x6F3DA470u);"
};

/* The block is flag-free except for its comparison line, whose spelling the
 * emitter chooses from the liveness result (CP-1b): a function that never
 * packs EFlags gets `flags_sub_mask(..., 0x2Fu)`, one that does keeps the
 * full-mask `flags_sub(...)`.  The alternate entry lets the same template run
 * on a corpus lifted before that rule moved into the emitter. */
static const char *const FILL_CODE_ALT[13] = {
    NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL,
    "c->eax = flags_sub(c, c->eax, c->ecx, 4);",
    NULL, NULL, NULL
};

static const uint32_t FILL_VA[13] = {
    0x6F3C7E78u, 0x6F3C7E7Bu, 0x6F3C7E80u, 0x6F3C7E82u,
    0x6F3C7E83u, 0x6F3C7E86u, 0x6F3C7E88u, 0x6F3C7E89u,
    0x6F3C7E8Cu, 0x6F3C7E8Eu, 0x6F3C7E90u, 0x6F3C7E93u,
    0x6F3C7E94u
};

static int is_fill_va(uint32_t va)
{
    int i;

    for (i = 0; i < 13; ++i)
        if (FILL_VA[i] == va)
            return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Structural capacity 24 -> 40                                        */
/* ------------------------------------------------------------------ */

/*
 * The 24-unit profile is the reference layout for every site below.  The
 * 40-unit profile only moves structure: member pointers, pair arrays, stack
 * frames and the point-order container.  Limits still come from
 * wc3_sel_cap(), so the same substitutions are used for both layouts and
 * only their numeric targets differ.
 *
 * Values were derived from the 1.27 layout:
 *   CPrCluster   12 -> 24 adds 0x90 pointer bytes and 0x100 tail bytes;
 *                24 -> 40 adds another 0xF0 pointer bytes and 0x100 tail.
 *   group entry  24 -> 40: index[24] 0x64 -> index[40] 0xA4,
 *                pair[24] +0x64 -> pair[40] +0xA4, tail 0x124 -> 0x1E4.
 *   group frame  0x1354 -> 0x1F54 (16 * entry + 0x14).
 *   solver       0x240 -> 0x300, pair -0x1DC -> -0x25C.
 *   order batch  records 0x18 -> 0x28, frame 0x9A0/0x9A8 ->
 *                0xBE0/0xBE8, array -0x960 -> -0xBA0.
 *   point order  container 0x350 -> 0x550, so the second shift is 0x200.
 */
typedef struct {
    uint32_t from;
    uint32_t to;
} Struct40Value;

static const Struct40Value STRUCT40_VALUES[] = {
    /* CPrCluster member vector and tail. */
    { 0x1C8u, 0x2C8u },
    { 0x13Cu, 0x1FCu },
    { 0x19Cu, 0x29Cu },
    { 0x1A0u, 0x2A0u },
    { 0x1A4u, 0x2A4u },
    { 0x1A8u, 0x2A8u },
    { 0x1ACu, 0x2ACu },
    { 0x1B0u, 0x2B0u },
    { 0x1B4u, 0x2B4u },
    { 0x1B8u, 0x2B8u },
    { 0x1BCu, 0x2BCu },
    { 0x1C0u, 0x2C0u },
    /* Selection-group entry and frame. */
    { 0x134u, 0x1F4u },
    { 0x124u, 0x1E4u },
    { 0x128u, 0x1E8u },
    { 0x12Cu, 0x1ECu },
    { 0x130u, 0x1F0u },
    { 0x64u, 0xA4u },
    { 0x68u, 0xA8u },
    { 0x4Du, 0x7Du },
    { 0x1354u, 0x1F54u },
    { 0xFFFFECACu, 0xFFFFE0ACu },
    { 0xFFFFECB0u, 0xFFFFE0B0u },
    { 0xFFFFECB4u, 0xFFFFE0B4u },
    { 0xFFFFECB8u, 0xFFFFE0B8u },
    { 0xFFFFECBCu, 0xFFFFE0BCu },
    /* Ground-order solver. */
    { 0x240u, 0x300u },
    { 0xFFFFFDC0u, 0xFFFFFD00u },
    { 0xFFFFFDC4u, 0xFFFFFD04u },
    { 0xFFFFFE24u, 0xFFFFFDA4u },
    { 0xFFFFFE28u, 0xFFFFFDA8u },
    /* Point-order batch handlers. */
    { 0x9A0u, 0xBE0u },
    { 0x9A8u, 0xBE8u },
    { 0x5B8u, 0x7B8u },
    { 0x5B4u, 0x7B4u },
    { 0x18u, 0x28u },
    { 0xFFFFF6A0u, 0xFFFFF460u },
    { 0xFFFFF6B8u, 0xFFFFF478u },
    { 0xFFFFF6BCu, 0xFFFFF47Cu },
    { 0xFFFFF860u, 0xFFFFF620u },
    { 0xFFFFF8A4u, 0xFFFFF664u },
    { 0xFFFFF8C0u, 0xFFFFF680u },
    { 0xFFFFF8A8u, 0xFFFFF668u },
    /* CInfoBar allocation grows by the third grid pointer and padding. */
    { 0x144u, 0x150u },
    /* Comment displacements for the same sites. */
    { 0x960u, 0xBA0u },
    { 0x948u, 0xB88u },
    { 0x944u, 0xB84u }
};

static int struct40_value(uint32_t from, uint32_t *to)
{
    size_t i;

    for (i = 0; i < sizeof(STRUCT40_VALUES) / sizeof(STRUCT40_VALUES[0]);
         ++i) {
        if (STRUCT40_VALUES[i].from == from) {
            *to = STRUCT40_VALUES[i].to;
            return 1;
        }
    }
    return 0;
}

static int struct40_copy(char *out, size_t outsz, size_t *used,
                         const char *s, size_t n)
{
    if (*used + n + 1 > outsz)
        return -1;
    memcpy(out + *used, s, n);
    *used += n;
    out[*used] = '\0';
    return 0;
}

/*
 * Rewrite every 0x... token that belongs to the 12 -> 24 structural table.
 * Width is preserved when the source token is eight digits; case follows the
 * source token so code stays uppercase and comments stay lowercase.  A token
 * longer than 32 bits is left alone.  Non-hex text and the `u` suffix are
 * copied verbatim.
 */
static int map_struct40_text(const char *s, char *out, size_t outsz)
{
    const char *p = s;
    size_t used = 0;

    if (!outsz)
        return -1;
    out[0] = '\0';
    while (*p) {
        const char *tok = strstr(p, "0x");
        const char *d;
        const char *q;
        unsigned digits = 0;
        uint32_t value = 0;
        uint32_t mapped = 0;
        int lower = 0;

        if (!tok) {
            if (struct40_copy(out, outsz, &used, p, strlen(p)) != 0)
                return -1;
            break;
        }
        if (struct40_copy(out, outsz, &used, p,
                          (size_t)(tok - p)) != 0)
            return -1;
        d = tok + 2;
        q = d;
        while (q < d + 9 && hex_digit((unsigned char)*q) >= 0) {
            if (*q >= 'a' && *q <= 'f')
                lower = 1;
            if (digits < 8)
                value = (value << 4) | (uint32_t)hex_digit((unsigned char)*q);
            ++q;
            ++digits;
        }
        if (digits == 0 || digits > 8 || !struct40_value(value, &mapped)) {
            if (struct40_copy(out, outsz, &used, tok,
                              (size_t)(q - tok)) != 0)
                return -1;
        } else {
            char num[16];
            unsigned width = (digits == 8) ? 8u : 0u;

            if (width)
                snprintf(num, sizeof(num), lower ? "%08x" : "%08X",
                         (unsigned)mapped);
            else
                snprintf(num, sizeof(num), lower ? "%x" : "%X",
                         (unsigned)mapped);
            if (struct40_copy(out, outsz, &used, "0x", 2) != 0 ||
                struct40_copy(out, outsz, &used, num, strlen(num)) != 0)
                return -1;
        }
        p = q;
    }
    return 0;
}

/* Replace one span in a Buf that is owned by the caller. */
static int buf_replace_once(Buf *b, const char *from, const char *to)
{
    char *next = NULL;
    size_t nextlen = 0;
    int r;

    r = replace_once(b->p, b->n, from, to, &next, &nextlen);
    if (r != 1) {
        free(next);
        return -1;
    }
    free(b->p);
    b->p = next;
    b->n = nextlen;
    b->cap = nextlen + 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Site handlers                                                       */
/* ------------------------------------------------------------------ */

static int handle_subst(Buf *out, const char *p, const char *e,
                        const char *old_code, const char *new_code,
                        const char *old_comment, const char *new_comment,
                        Kind k, uint32_t va, int line, Counts *counts,
                        Sites *sites, int *handled, char *err, size_t errsz)
{
    char target_buf[512];
    char target_comment_buf[512];
    const char *target_code;
    const char *target_comment = new_comment;
    int has_old;
    int has_target;
    char before[65];
    char after[65];
    Buf tmp = {0};
    const char *action;

    if (map_struct40_text(new_code, target_buf, sizeof(target_buf)) != 0) {
        snprintf(err, errsz, "site 0x%08X line %d: target too large",
                 va, line);
        return -1;
    }
    target_code = target_buf;
    if (new_comment) {
        if (map_struct40_text(new_comment, target_comment_buf,
                              sizeof(target_comment_buf)) != 0) {
            snprintf(err, errsz,
                     "site 0x%08X line %d: comment too large", va, line);
            return -1;
        }
        target_comment = target_comment_buf;
    }

    has_old = contains_sub(p, (size_t)(e - p), old_code);
    has_target = contains_sub(p, (size_t)(e - p), target_code);

    hash_hex(p, (size_t)(e - p), before);

    if (has_old && has_target) {
        snprintf(err, errsz,
                 "site 0x%08X line %d contains both '%s' and '%s'",
                 va, line, old_code, target_code);
        return -1;
    }
    if (!has_old && !has_target) {
        snprintf(err, errsz,
                 "site 0x%08X line %d does not match '%s'", va, line, old_code);
        return -1;
    }

    if (buf_append(&tmp, p, (size_t)(e - p)) != 0) {
        buf_free(&tmp);
        return -1;
    }

    if (has_old) {
        const char *from = old_code;
        char *replaced = NULL;
        size_t replaced_n = 0;
        int r;

        r = replace_once(tmp.p, tmp.n, from, target_code, &replaced,
                         &replaced_n);
        if (r != 1) {
            free(replaced);
            snprintf(err, errsz,
                     "site 0x%08X line %d: ambiguous substitution", va, line);
            buf_free(&tmp);
            return -1;
        }
        free(tmp.p);
        tmp.p = replaced;
        tmp.n = replaced_n;
        tmp.cap = replaced_n + 1;
        action = "replace";
    } else {
        /* Already patched.  A stale comment is repaired below, otherwise the
         * line is copied byte-for-byte. */
        action = "already";
    }

    if (target_comment) {
        if (old_comment && contains_sub(tmp.p, tmp.n, old_comment)) {
            if (buf_replace_once(&tmp, old_comment, target_comment) != 0) {
                snprintf(err, errsz,
                         "site 0x%08X line %d: ambiguous comment edit",
                         va, line);
                buf_free(&tmp);
                return -1;
            }
        } else if (new_comment && target_comment != new_comment &&
                   strcmp(new_comment, target_comment) != 0 &&
                   contains_sub(tmp.p, tmp.n, new_comment)) {
            if (buf_replace_once(&tmp, new_comment, target_comment) != 0) {
                snprintf(err, errsz,
                         "site 0x%08X line %d: ambiguous comment edit",
                         va, line);
                buf_free(&tmp);
                return -1;
            }
        }
    }

    hash_hex(tmp.p, tmp.n, after);
    if (buf_append(out, tmp.p, tmp.n) != 0) {
        buf_free(&tmp);
        return -1;
    }
    buf_free(&tmp);
    counts->n[k]++;
    sites_add(sites, k, va, action, line, before, after);
    *handled = 1;
    return 0;
}

/* Append the lines after an anchor that has already been written to out.
 * `pp` points at the start of the next input line, `anchor_start` and
 * `anchor_end` describe the emitted anchor line.  The marker lives on the
 * first inserted line so a second pass copies that line and leaves the
 * remaining inserted lines to the normal input loop. */
static int insert_follow(Buf *out, const char **pp, const char *end,
                         const char *anchor_start, const char *anchor_end,
                         const char *marker,
                         const char *const *ins, int ins_count,
                         Kind k, uint32_t va, int line, Counts *counts,
                         Sites *sites, char *err, size_t errsz)
{
    const char *ns = *pp;
    const char *ne = line_end(ns, end);
    size_t tlen;
    char before[65];
    char after[65];
    char insbuf[1024];
    size_t inslen = 0;
    int i;
    int already;
    const char *term;

    hash_hex(anchor_start, (size_t)(anchor_end - anchor_start), before);
    already = contains_sub(ns, (size_t)(ne - ns), marker);

    tlen = term_len(anchor_start, anchor_end);
    term = (tlen == 2) ? "\r\n" : "\n";
    if (tlen == 0)
        term = "\n";

    if (already) {
        if (buf_append(out, ns, (size_t)(ne - ns)) != 0)
            return -1;
        *pp = ne;
        hash_hex(ns, (size_t)(ne - ns), after);
        sites_add(sites, k, va, "already", line, before, after);
    } else {
        for (i = 0; i < ins_count; ++i) {
            size_t l = strlen(ins[i]);

            if (inslen + l + 3 > sizeof(insbuf)) {
                snprintf(err, errsz, "selection insertion text too large");
                return -1;
            }
            memcpy(insbuf + inslen, ins[i], l);
            inslen += l;
            memcpy(insbuf + inslen, term, strlen(term));
            inslen += strlen(term);
        }
        hash_hex(insbuf, inslen, after);
        if (buf_append(out, insbuf, inslen) != 0)
            return -1;
        *pp = ns;
        sites_add(sites, k, va, "insert", line, before, after);
    }

    counts->n[k]++;
    return 0;
}

static int handle_insert(Buf *out, const char **pp, const char *end,
                         const char *anchor, const char *anchor_alt,
                         const char *marker,
                         const char *const *ins, int ins_count,
                         Kind k, uint32_t va, int line, Counts *counts,
                         Sites *sites, int *handled, char *err, size_t errsz)
{
    const char *p = *pp;
    const char *le = line_end(p, end);

    if (!code_equals(p, le, anchor) &&
        (!anchor_alt || !code_equals(p, le, anchor_alt))) {
        snprintf(err, errsz,
                 "site 0x%08X line %d does not match anchor '%s'",
                 va, line, anchor);
        return -1;
    }

    if (buf_append(out, p, (size_t)(le - p)) != 0)
        return -1;
    *pp = le;
    if (insert_follow(out, pp, end, p, le, marker, ins, ins_count,
                      k, va, line, counts, sites, err, errsz) != 0)
        return -1;

    *handled = 1;
    return 0;
}

static int handle_fill_block(Buf *out, const char **pp, const char *end,
                             int line, Counts *counts, Sites *sites,
                             int *handled, char *err, size_t errsz)
{
    const char *p = *pp;
    const char *le = line_end(p, end);
    const char *q;
    const char *term;
    size_t tlen;
    char before[65];
    char after[65];
    int i;

    if (contains_sub(p, (size_t)(le - p), "wc3_sel_panel_fill")) {
        const char *ns = le;
        const char *ne = line_end(ns, end);
        uint32_t nv;

        if (parse_va(ns, ne, &nv) && is_fill_va(nv) &&
            code_equals(ns, ne, FILL_CODE[0])) {
            snprintf(err, errsz,
                     "site 0x6F3C7E78 line %d: helper line followed by the "
                     "original fill block", line);
            return -1;
        }
        hash_hex(p, (size_t)(le - p), before);
        if (buf_append(out, p, (size_t)(le - p)) != 0)
            return -1;
        sites_add(sites, K_FILL_BLOCK, VA_FILL_BLOCK, "already", line,
                  before, before);
        counts->n[K_FILL_BLOCK]++;
        *pp = le;
        *handled = 1;
        return 0;
    }

    if (!code_equals(p, le, FILL_CODE[0])) {
        snprintf(err, errsz,
                 "site 0x6F3C7E78 line %d does not match the fill block",
                 line);
        return -1;
    }

    hash_hex(p, (size_t)(le - p), before);
    q = p;
    for (i = 0; i < 13; ++i) {
        const char *qe = line_end(q, end);
        uint32_t v = 0;
        int match = code_equals(q, qe, FILL_CODE[i]);

        if (!match && FILL_CODE_ALT[i])
            match = code_equals(q, qe, FILL_CODE_ALT[i]);
        if (!match && i == 12)
            match = code_equals(q, qe, FILL_CALL_DIRECT);
        if (!parse_va(q, qe, &v) || v != FILL_VA[i] || !match) {
            snprintf(err, errsz,
                     "fill block line %d (0x%08X) does not match template",
                     i + 1, FILL_VA[i]);
            return -1;
        }
        q = qe;
    }

    tlen = term_len(p, le);
    term = (tlen == 2) ? "\r\n" : "\n";
    if (tlen == 0)
        term = "\n";
    if (buf_append(out, INSERT_FILL, strlen(INSERT_FILL)) != 0)
        return -1;
    if (buf_append(out, term, strlen(term)) != 0)
        return -1;
    hash_hex(INSERT_FILL, strlen(INSERT_FILL), after);
    sites_add(sites, K_FILL_BLOCK, VA_FILL_BLOCK, "block", line,
              before, after);
    counts->n[K_FILL_BLOCK]++;
    *pp = q;
    *handled = 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Buffer processing                                                   */
/* ------------------------------------------------------------------ */

/* ------------------------------------------------------------------ */

#endif /* WC3_LIFT_SELECTION_SITES_H */
