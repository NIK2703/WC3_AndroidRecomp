/* Debug-only selection trace helpers for selection.c.  Moved verbatim out
 * of the translation unit to keep selection.c under R4.  selection.c
 * includes this header inside its WC3_DEBUG && WC3_DEBUG_SELECTION guard,
 * so release never sees these definitions. */
#ifndef WC3_FEATURES_SELECTION_TRACE_H
#define WC3_FEATURES_SELECTION_TRACE_H

/* Sequence of the point-order request currently being built.  The Android
 * game issues group orders on the control thread; the counter only ties the
 * formation/list/unit records of one request together in the log. */
static uint32_t g_sel_order_seq;

/*
 * The LiftPass inserts this call immediately after the original AddUnit cap
 * comparison.  The following `jae` still needs the flags, so the trace saves
 * and restores the full integer CPU state before printing.
 */
void wc3_sel_trace_addunit(CPU *c, uint32_t group, uint32_t unit,
                             uint32_t count)
{
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] addunit this=%08X unit=%08X count=%u\n",
            group, unit, count);
    sel_restore_state(c, &saved);
}

/*
 * Read-only replica of the handle table lookup at 0x6F054530, used only to
 * say which of its three checks rejects the pair.  The table layout is
 *   [0x6FD68610] + 0x0C -> array  for handles with bit 31 clear
 *   [0x6FD68610] + 0x1C -> count  for handles with bit 31 clear
 *   [0x6FD68610] + 0x2C -> array  for handles with bit 31 set
 *   [0x6FD68610] + 0x3C -> count  for handles with bit 31 set
 * Each entry is {state, object}; state 0xFFFFFFFE marks a live slot, and the
 * lookup succeeds only when object+0x18 equals the serial it was given.
 */
#define SEL_HANDLE_TABLE 0x6FD68610u
#define SEL_HANDLE_LIVE  0xFFFFFFFEu
#define SEL_HANDLE_MAX   0x00100000u

static int sel_mapped(uint32_t addr, uint32_t size);
static uint32_t sel_rd(uint32_t base, uint32_t offset);

static void sel_describe_handle(uint32_t handle, uint32_t serial, char *out,
                                  size_t outsz, int *ok)
{
    uint32_t table;
    uint32_t index;
    uint32_t count;
    uint32_t base;
    uint32_t entry;
    uint32_t state;
    uint32_t object;

    *ok = 0;
    table = rd32(GVA(SEL_HANDLE_TABLE));
    if (table == 0u) {
        snprintf(out, outsz, "table=0");
        return;
    }
    if (!sel_mapped(table, 0x40u)) {
        snprintf(out, outsz, "table=%08X unmapped", table);
        return;
    }
    if ((int32_t)handle < 0) {
        /*
         * The game keeps a second slot array for negative ids at +0x2C/+0x3C
         * and addresses it through the complement of the id, so 0xFFFFFFFE is
         * slot 1 of that array.  Masking the sign bit (the earlier version)
         * produced the meaningless index 0x7FFFFFFE and reported every
         * negative handle as out of range.
         */
        index = ~handle;
        count = rd32(table + 0x3Cu);
        base = rd32(table + 0x2Cu);
    } else {
        index = handle;
        count = rd32(table + 0x1Cu);
        base = rd32(table + 0x0Cu);
    }
    if (count > SEL_HANDLE_MAX) {
        snprintf(out, outsz, "table=%08X count=%u suspect", table, count);
        return;
    }
    if (index >= count) {
        snprintf(out, outsz,
                 "table=%08X index=%u out-of-range count=%u base=%08X",
                 table, index, count, base);
        return;
    }
    if (base == 0u) {
        snprintf(out, outsz, "table=%08X index=%u base=0", table, index);
        return;
    }
    entry = base + index * 8u;
    if (!sel_mapped(entry, 8u)) {
        snprintf(out, outsz, "table=%08X index=%u entry=%08X unmapped", table,
                 index, entry);
        return;
    }
    state = rd32(entry);
    if (state != SEL_HANDLE_LIVE) {
        snprintf(out, outsz,
                 "table=%08X index=%u slot-free state=%08X", table, index,
                 state);
        return;
    }
    object = rd32(entry + 4u);
    if (object == 0u) {
        snprintf(out, outsz, "table=%08X index=%u slot-null", table, index);
        return;
    }
    if (!sel_mapped(object, 0x1Cu)) {
        snprintf(out, outsz, "table=%08X index=%u object=%08X unmapped", table,
                 index, object);
        return;
    }
    if (rd32(object + 0x18u) != serial) {
        snprintf(out, outsz,
                 "table=%08X index=%u serial=%u mismatch live=%u object=%08X",
                 table, index, serial, rd32(object + 0x18u), object);
        return;
    }
    *ok = 1;
    snprintf(out, outsz, "table=%08X index=%u object=%08X", table, index,
             object);
}

/*
 * Read-only dump of the event descriptor and the guest EBP chain for the
 * failing event.  The descriptor built by 0x6F691F20 lives at [ebp-0x3C] and
 * carries the target unit at +0xC; the two order builders keep their record
 * count and current index at [ebp-0x1C4] and [ebp-0x200].  The stack walk is
 * confined to the guest stack range and every pointer is range- and
 * mapping-checked before it is dereferenced, so a corrupted chain cannot turn
 * the diagnostic into a second fault.
 */
#define SEL_GUEST_STACK_LO 0x30000000u
#define SEL_GUEST_STACK_HI 0x40000000u
#define SEL_GUEST_HEAP_LO  0x40000000u
#define SEL_GUEST_HEAP_HI  0x50000000u
#define SEL_LOCAL_MAGIC    0x2B61676Cu

static int sel_in_range(uint32_t value, uint32_t lo, uint32_t hi)
{
    return value >= lo && value < hi;
}

/* A window is not a map.  VA2 (0x40000000-0x60000000) is reserved in one piece
 * and committed page by page; both the runtime range table and the HLE layout
 * table are seeded with the whole arena, so every table in the process calls an
 * untouched page "ok".  A stale stack word such as 0x49AFC800 passes all of
 * them and faults on the read, turning a bad game state into a fault inside the
 * diagnostic.
 *
 * The guest window is one 4 GiB PROT_NONE VMA as well, so mincore() reports a
 * reserved page as present and cannot answer whether the read is safe.
 * /proc/self/maps is the local source that reports both the mapping and its
 * protection; only a page with the read bit may be dereferenced.  Positive
 * results are cached per thread because consecutive words of one object share
 * a page; a negative result is never cached, since the guest may commit that
 * page later. */
#if defined(__ANDROID__)
static _Thread_local uint32_t sel_mapped_page; /* 0 = nothing cached */

static int sel_host_readable(uintptr_t addr)
{
    char line[256];
    unsigned long lo, hi;
    char perms[8];
    FILE *maps = fopen("/proc/self/maps", "r");
    int readable = 0;

    if (!maps) return 0;
    while (fgets(line, sizeof(line), maps)) {
        if (sscanf(line, "%lx-%lx %7s", &lo, &hi, perms) == 3 &&
            (unsigned long)addr >= lo && (unsigned long)addr < hi) {
            readable = perms[0] == 'r';
            break;
        }
    }
    fclose(maps);
    return readable;
}

static int sel_mapped(uint32_t addr, uint32_t size)
{
    const uint32_t base = addr & ~0xFFFu;
    const uint32_t span = (addr - base) + size;
    uint32_t pages = (span + 0xFFFu) >> 12;

    if (pages == 0u) pages = 1u;
    if (pages > 2u) pages = 2u; /* callers read at most 0x40 bytes */
    if (pages == 1u && base != 0u && base == sel_mapped_page) return 1;
    for (uint32_t i = 0; i < pages; i++) {
        uintptr_t host = (uintptr_t)guest_host_ptr(base + (i << 12));
        if (!sel_host_readable(host)) return 0;
    }
    if (pages == 1u) sel_mapped_page = base;
    return 1;
}
#else
/* Only the Android build runs the game.  The host build exists for a syntax
 * check, where the two windows above stay in charge. */
static int sel_mapped(uint32_t addr, uint32_t size)
{
    (void)addr;
    (void)size;
    return 1;
}
#endif

static int sel_stack_word(uint32_t value)
{
    return sel_in_range(value, SEL_GUEST_STACK_LO,
                          SEL_GUEST_STACK_HI) &&
           (value & 3u) == 0u && sel_mapped(value, 4u);
}

static int sel_heap_word(uint32_t value)
{
    return sel_in_range(value, SEL_GUEST_HEAP_LO,
                          SEL_GUEST_HEAP_HI) &&
           (value & 3u) == 0u && sel_mapped(value, 4u);
}

/* Any guest address this diagnostic may dereference: the guest stack or the
 * identity-mapped heap window.  Everything else is printed as a raw value. */
static int sel_readable(uint32_t value)
{
    return sel_stack_word(value) || sel_heap_word(value);
}

/* Word read that turns an unreadable pointer into 0 instead of a second
 * fault; the trace must never be the reason a run dies. */
static uint32_t sel_rd(uint32_t base, uint32_t offset)
{
    return sel_readable(base) && sel_mapped(base + offset, 4u)
               ? rd32(base + offset)
               : 0u;
}

static void sel_trace_object_line(const char *tag, uint32_t object,
                                    unsigned words)
{
    unsigned i;

    fprintf(SEL_OUT, "[select24] %s object=%08X", tag, object);
    for (i = 0; i < words; ++i)
        fprintf(SEL_OUT, " +%02X=%08X", i * 4u,
                sel_rd(object, i * 4u));
    fputc('\n', SEL_OUT);
}

/* The batch record of 0x6F6B98F0 / 0x6F6B9F70 is nine dwords at stride 0x24;
 * the order loop reads +0x00 (unit) and +0x1C (event handle), and the writer
 * fills +0x04, +0x08 and +0x0C..+0x20 as well.  Print all of them, so a record
 * that was never written is distinguishable from one with a stale handle. */
#define SEL_ORDER_RECORD_STRIDE 0x24u
#define SEL_ORDER_RECORD_MAX    SEL_STRUCT_CAP
#define SEL_ORDER_ARRAY_OFF     0xBA0u
#define SEL_ORDER_FRAME_MIN     0xBE8u

static void sel_trace_order_record(const char *tag, uint32_t index,
                                     uint32_t record)
{
    fprintf(SEL_OUT,
            "[select24] %s idx=%u rec=%08X "
            "e00=%08X e04=%08X e08=%08X e0C=%08X e10=%08X "
            "e14=%08X e18=%08X e1C=%08X e20=%08X\n",
            tag, index, record,
            sel_rd(record, 0x00u), sel_rd(record, 0x04u),
            sel_rd(record, 0x08u), sel_rd(record, 0x0Cu),
            sel_rd(record, 0x10u), sel_rd(record, 0x14u),
            sel_rd(record, 0x18u), sel_rd(record, 0x1Cu),
            sel_rd(record, 0x20u));
}

/*
 * Walk the +0x08 chain of the interface objects that carry {handle, serial}
 * at +0x14/+0x18.  The chain is what links the rejected event to the previous
 * interface that still resolved, so the transition from a live generation to
 * the out-of-range one is visible in one place.  The walk is bounded and
 * cycle-safe; it never follows a pointer outside the guest heap range.
 */
static void sel_trace_self_chain(uint32_t self)
{
    uint32_t seen[8];
    uint32_t node = self;
    unsigned count = 0u;

    while (node != 0u && sel_heap_word(node) && count < 8u) {
        uint32_t ref = sel_rd(node, 4u);
        uint32_t prev = sel_rd(node, 8u);
        uint32_t handle = sel_rd(node, 0x14u);
        uint32_t serial = sel_rd(node, 0x18u);
        uint32_t klass = sel_rd(node, 0x10u);
        unsigned i;
        int duplicate = 0;

        for (i = 0u; i < count; ++i)
            if (seen[i] == node)
                duplicate = 1;
        if (duplicate)
            break;
        seen[count] = node;
        fprintf(SEL_OUT,
                "[select24] selfchain i=%u self=%08X handle=%08X serial=%u "
                "ref=%08X prev=%08X class=%08X link2C=%08X link3C=%08X\n",
                count, node, handle, serial, ref, prev, klass,
                sel_rd(node, 0x2Cu), sel_rd(node, 0x3Cu));
        ++count;
        node = prev;
    }
    if (count == 0u)
        fprintf(SEL_OUT, "[select24] selfchain self=%08X not-in-heap\n",
                self);
}

/*
 * Read-only scan of the live half of the handle table.  The rejected index is
 * past the end of the array, so the entry itself cannot be inspected.  The
 * scan answers the two questions the single entry cannot:
 *   - does the pair's serial belong to another live object (a stale handle
 *     copied from a different generation), and
 *   - is the target/ref/self registered under a different index (the lookup
 *     used the wrong handle, not an unregistered object)?
 * Output is capped per category; the summary keeps the true hit counts.
 */
static void sel_scan_handle_table(uint32_t self, uint32_t handle,
                                    uint32_t serial, uint32_t ref)
{
    uint32_t root = rd32(GVA(SEL_HANDLE_TABLE));
    uint32_t count;
    uint32_t base;
    uint32_t unit = 0u;
    uint32_t i;
    unsigned self_hits = 0u;
    unsigned ref_hits = 0u;
    unsigned unit_hits = 0u;
    unsigned serial_hits = 0u;
    unsigned self_printed = 0u;
    unsigned ref_printed = 0u;
    unsigned unit_printed = 0u;
    unsigned serial_printed = 0u;

    if (root == 0u || !sel_mapped(root, 0x40u)) {
        fprintf(SEL_OUT, "[select24] scan table=%08X unmapped\n", root);
        return;
    }
    if ((int32_t)handle < 0) {
        count = rd32(root + 0x3Cu);
        base = rd32(root + 0x2Cu);
    } else {
        count = rd32(root + 0x1Cu);
        base = rd32(root + 0x0Cu);
    }
    if (count > SEL_HANDLE_MAX ||
        (count != 0u &&
         (base < SEL_GUEST_HEAP_LO || base >= SEL_GUEST_HEAP_HI ||
          count > (SEL_GUEST_HEAP_HI - base) / 8u))) {
        fprintf(SEL_OUT,
                "[select24] scan root=%08X base=%08X count=%u suspect\n",
                root, base, count);
        return;
    }
    if (ref >= 0x50u)
        unit = ref - 0x50u;
    fprintf(SEL_OUT,
            "[select24] scan root=%08X base=%08X count=%u handle=%08X "
            "serial=%u self=%08X ref=%08X unit=%08X\n",
            root, base, count, handle, serial, self, ref, unit);
    for (i = 0u; i < count; ++i) {
        uint32_t entry = base + i * 8u;
        uint32_t state = sel_rd(entry, 0u);
        uint32_t object;
        uint32_t object_serial;

        if (state != SEL_HANDLE_LIVE)
            continue;
        object = sel_rd(entry, 4u);
        if (!sel_heap_word(object))
            continue;
        object_serial = sel_rd(object, 0x18u);
        if (self != 0u && object == self) {
            ++self_hits;
            if (self_printed < 4u) {
                fprintf(SEL_OUT,
                        "[select24] scan self-hit index=%u object=%08X "
                        "serial=%u\n", i, object, object_serial);
                ++self_printed;
            }
        }
        if (ref != 0u && object == ref) {
            ++ref_hits;
            if (ref_printed < 4u) {
                fprintf(SEL_OUT,
                        "[select24] scan ref-hit index=%u object=%08X "
                        "serial=%u\n", i, object, object_serial);
                ++ref_printed;
            }
        }
        if (unit != 0u && object == unit) {
            ++unit_hits;
            if (unit_printed < 4u) {
                fprintf(SEL_OUT,
                        "[select24] scan unit-hit index=%u object=%08X "
                        "serial=%u\n", i, object, object_serial);
                ++unit_printed;
            }
        }
        if (serial != 0u && object_serial == serial) {
            ++serial_hits;
            if (serial_printed < 4u) {
                fprintf(SEL_OUT,
                        "[select24] scan serial-hit index=%u object=%08X "
                        "serial=%u\n", i, object, object_serial);
                ++serial_printed;
            }
        }
    }
    fprintf(SEL_OUT,
            "[select24] scan done self-hits=%u ref-hits=%u unit-hits=%u "
            "serial-hits=%u\n",
            self_hits, ref_hits, unit_hits, serial_hits);
}

static void sel_trace_event_context(CPU *c, uint32_t self, uint32_t arg,
                                      int ok)
{
    uint32_t ebp = c->ebp;
    unsigned frame;
    int local_seen = 0;

    for (frame = 0; frame < 32u; ++frame) {
        uint32_t next;
        uint32_t ra;

        if (!sel_stack_word(ebp))
            break;
        next = rd32(ebp);
        ra = rd32(ebp + 4u);

        /*
         * L_6F691F20 keeps the event descriptor at [ebp-0x3C]:
         *   +0x00 magic, +0x04 magic, +0x08 zero,
         *   +0x0C target unit, +0x10 event type.
         * The magic is unique enough to find the frame without relying on a
         * return address that differs between callers.
         */
        if (ebp >= SEL_GUEST_STACK_LO + 0x40u &&
            rd32(ebp - 0x3Cu) == SEL_LOCAL_MAGIC) {
            uint32_t unit = rd32(ebp - 0x30u);
            uint32_t event = rd32(ebp - 0x2Cu);
            uint32_t vtbl = sel_heap_word(unit) ? rd32(unit) : 0u;
            uint32_t u14 = sel_heap_word(unit) ? rd32(unit + 0x14u) : 0u;
            uint32_t u18 = sel_heap_word(unit) ? rd32(unit + 0x18u) : 0u;

            local_seen = 1;
            fprintf(SEL_OUT,
                    "[select24] local f%u ebp=%08X unit=%08X event=%08X "
                    "vtbl=%08X unit14=%08X unit18=%08X self=%08X "
                    "arg0=%08X arg1=%08X arg2=%08X\n",
                    frame, ebp, unit, event, vtbl, u14, u18, self,
                    rd32(ebp + 8u), rd32(ebp + 0xCu), rd32(ebp + 0x10u));
            if (!ok && sel_heap_word(unit)) {
                sel_trace_object_line("unit", unit, 17u);
                fprintf(SEL_OUT,
                        "[select24] unit2 unit=%08X u44=%08X u48=%08X "
                        "u4C=%08X u50=%08X u54=%08X\n",
                        unit, sel_rd(unit, 0x44u), sel_rd(unit, 0x48u),
                        sel_rd(unit, 0x4Cu), sel_rd(unit, 0x50u),
                        sel_rd(unit, 0x54u));
            }
        }

        /*
         * Builder 0x6F6B98F0 keeps the same object at [ebp-0x20C] and
         * [ebp-0x204], its record count at [ebp-0x1C4] and the current index
         * at [ebp-0x208].  The object repeats the count at +0x40, which makes
         * the match specific; the record array was moved to [ebp-0xBA0].
         * [ebp-0x200] in this frame is a pointer to a local handed to the
         * event lookup, so reading it as the index would make the check
         * unsatisfiable.
         */
        if (ebp >= SEL_GUEST_STACK_LO + SEL_ORDER_FRAME_MIN) {
            uint32_t object = rd32(ebp - 0x204u);
            uint32_t alias = rd32(ebp - 0x20Cu);
            uint32_t count = rd32(ebp - 0x1C4u);
            uint32_t index = rd32(ebp - 0x208u);
            int strict = object == alias && count <= 40u && index <= count &&
                         sel_heap_word(object) &&
                         sel_rd(object, 0x40u) == count;

            if (strict) {
                uint32_t array = ebp - SEL_ORDER_ARRAY_OFF;
                uint32_t element = array + index * 0x24u;
                uint32_t i;

                fprintf(SEL_OUT,
                        "[select24] builderB f%u ebp=%08X count=%u index=%u "
                        "object=%08X object14=%08X object18=%08X "
                        "object1C=%08X array=%08X element=%08X\n",
                        frame, ebp, count, index, object,
                        sel_rd(object, 0x14u), sel_rd(object, 0x18u),
                        sel_rd(object, 0x1Cu), array, element);
                if (sel_stack_word(array) &&
                    sel_stack_word(element) &&
                    element + 0x24u <= SEL_GUEST_STACK_HI) {
                    fprintf(SEL_OUT,
                            "[select24] element e00=%08X e04=%08X e08=%08X "
                            "e0C=%08X e10=%08X e14=%08X e18=%08X "
                            "e1C=%08X e20=%08X\n",
                            sel_rd(element, 0x00u),
                            sel_rd(element, 0x04u),
                            sel_rd(element, 0x08u),
                            sel_rd(element, 0x0Cu),
                            sel_rd(element, 0x10u),
                            sel_rd(element, 0x14u),
                            sel_rd(element, 0x18u),
                            sel_rd(element, 0x1Cu),
                            sel_rd(element, 0x20u));
                }
                /*
                 * Dump the whole batch as it stands when the failure is
                 * reported.  The loop trace prints the same array on its first
                 * iteration; this copy covers the case where the guard fires
                 * on a frame the loop trace never reached (a chunk that was
                 * compiled without it, or a batch whose loop already exited).
                 */
                if (sel_stack_word(array)) {
                    uint32_t total = count;

                    if (total > SEL_ORDER_RECORD_MAX)
                        total = SEL_ORDER_RECORD_MAX;
                    fprintf(SEL_OUT,
                            "[select24] builderB array base=%08X count=%u\n",
                            array, count);
                    for (i = 0; i < total; ++i) {
                        uint32_t rec = array + i * SEL_ORDER_RECORD_STRIDE;

                        if (!sel_stack_word(rec) ||
                            rec + SEL_ORDER_RECORD_STRIDE >
                                SEL_GUEST_STACK_HI)
                            break;
                        sel_trace_order_record("builderB", i, rec);
                    }
                }
            } else if (!ok &&
                       (sel_heap_word(object) || sel_heap_word(alias) ||
                        count != 0u || index != 0u)) {
                /*
                 * The strict identity check misses the failing frame when the
                 * producer stores a different alias or the count copy is
                 * already damaged.  Print the raw candidates and the record at
                 * the current index anyway; this is what distinguishes "the
                 * builder frame was not walked" from "the record itself is
                 * wrong".
                 */
                uint32_t object40 = sel_rd(object, 0x40u);

                fprintf(SEL_OUT,
                        "[select24] builderB? f%u ebp=%08X object=%08X "
                        "alias=%08X count=%u index=%u object40=%08X "
                        "strict=%d\n",
                        frame, ebp, object, alias, count, index, object40,
                        strict);
                if (index <= 64u) {
                    uint32_t array = ebp - SEL_ORDER_ARRAY_OFF;
                    uint32_t element = array + index * 0x24u;

                    if (sel_stack_word(array) &&
                        element + 0x24u <= SEL_GUEST_STACK_HI) {
                        fprintf(SEL_OUT,
                                "[select24] builderB? element "
                                "e00=%08X e04=%08X e08=%08X e0C=%08X "
                                "e10=%08X e14=%08X e18=%08X e1C=%08X "
                                "e20=%08X\n",
                                sel_rd(element, 0x00u),
                                sel_rd(element, 0x04u),
                                sel_rd(element, 0x08u),
                                sel_rd(element, 0x0Cu),
                                sel_rd(element, 0x10u),
                                sel_rd(element, 0x14u),
                                sel_rd(element, 0x18u),
                                sel_rd(element, 0x1Cu),
                                sel_rd(element, 0x20u));
                    }
                }
            }
        }

        /*
         * L_6F146D30 is called from L_6F146C10 with the source interface at
         * [caller_ebp+8].  Print that object when the walk reaches the
         * producer, so the rejected {handle, serial} can be compared with the
         * interface it was copied from instead of only with the new wrapper.
         */
        if (ra == 0x6F146C3Fu && sel_stack_word(next)) {
            uint32_t source = rd32(next + 8u);

            int source_readable = sel_heap_word(source) ||
                                  sel_stack_word(source);

            fprintf(SEL_OUT,
                    "[select24] source L_6F146C10 arg=%08X%s",
                    source, source_readable ? " " : "\n");
            if (source_readable) {
                fprintf(SEL_OUT,
                        "object=%08X +00=%08X +0C=%08X +10=%08X "
                        "+14=%08X +18=%08X\n",
                        source, sel_rd(source, 0x00u),
                        sel_rd(source, 0x0Cu), sel_rd(source, 0x10u),
                        sel_rd(source, 0x14u), sel_rd(source, 0x18u));
            }
        }

        if (!ok) {
            fprintf(SEL_OUT, "[select24] stack f%u ebp=%08X ra=%08X\n",
                    frame, ebp, ra);
        }

        if (next <= ebp || next - ebp > 0x10000u ||
            !sel_stack_word(next))
            break;
        ebp = next;
    }

    if (!ok && !local_seen) {
        fprintf(SEL_OUT,
                "[select24] local not found in guest stack (cpu ebp=%08X "
                "esp=%08X eip=%08X)\n",
                c->ebp, c->esp, c->eip);
    }
}

/*
 * Inserted at the entry of 0x6F146D30, which packs {self+0x14, self+0x18}
 * into the selection event.  self == 0 is the "no object" path that sends
 * the {-1, -1} pair from 0x6F146D48.
 */
void wc3_sel_trace_evt2(CPU *c, uint32_t self, uint32_t arg)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    char probe[160];
    uint32_t handle = 0u;
    uint32_t serial = 0u;
    uint32_t ref = 0u;
    uint32_t prev = 0u;
    uint32_t klass = 0u;
    uint32_t ra = 0u;
    int ok;

    sel_save_state(c, &saved);
    if (self != 0u && sel_heap_word(self)) {
        handle = sel_rd(self, 0x14u);
        serial = sel_rd(self, 0x18u);
        ref = sel_rd(self, 4u);
        prev = sel_rd(self, 8u);
        klass = sel_rd(self, 0x10u);
    }
    if (sel_stack_word(c->ebp))
        ra = rd32(c->ebp + 4u);
    sel_describe_handle(handle, serial, probe, sizeof(probe), &ok);
    fprintf(SEL_OUT,
            "[select24] evt2 self=%08X arg=%08X handle=%08X serial=%u "
            "ref=%08X prev=%08X class=%08X ra=%08X %s\n",
            self, arg, handle, serial, ref, prev, klass, ra, probe);
    if (!ok && self != 0u && sel_heap_word(self)) {
        sel_trace_object_line("self", self, 17u);
        if (sel_heap_word(ref))
            sel_trace_object_line("selfref", ref, 17u);
        if (sel_heap_word(arg))
            sel_trace_object_line("arg", arg, 9u);
        sel_trace_self_chain(self);
        sel_scan_handle_table(self, handle, serial, ref);
        /*
         * L_6F146D30 is called from L_6F146C10 with the source interface at
         * [caller_ebp+8].  Scan for that object too: a source hit means the
         * rejected pair came from a registered interface; a miss means the
         * producer was given a temporary or stale wrapper.  The helper has no
         * separate "probe" argument, so pass source+0x50 as ref; it derives
         * unit=ref-0x50 and searches the table for source.
         */
        if (sel_stack_word(c->ebp)) {
            uint32_t caller = rd32(c->ebp);
            uint32_t source = sel_stack_word(caller) ? rd32(caller + 8u) : 0u;

            if (source != 0u && sel_heap_word(source)) {
                uint32_t source_handle = sel_rd(source, 0x14u);

                fprintf(SEL_OUT,
                        "[select24] scan source object=%08X handle=%08X "
                        "serial=%u\n", source, source_handle,
                        sel_rd(source, 0x18u));
                sel_scan_handle_table(0u, source_handle, 0u,
                                        source + 0x50u);
            }
        }
    }
    sel_trace_event_context(c, self, arg, ok);
    sel_restore_state(c, &saved);
}

/*
 * 0x6F6926B0 reads the task payload at [factory+0x54] and silently drops the
 * order for that unit when the field is zero; the two consumers at 0x6F689FC0
 * and 0x6F691E60 then only see the resulting null.  This trace records every
 * task creation, null payload or not: the wrapper, the payload (with its
 * vtable, class tag and lifetime fields), the descriptor at [ebp-0x3C] that
 * 0x6F055D00 built (class tag at +4, resolved class factory from 0x6F055C40 at
 * +0xC, caller argument at +0x10) and the order target from [ebp+8]/[ebp+0xC].
 * `null=` tells the dropped unit apart without a second run.
 */
void wc3_sel_trace_tasknull(CPU *c, uint32_t wrapper)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    uint32_t desc;
    uint32_t payload;

    sel_save_state(c, &saved);
    desc = c->ebp - 0x3Cu;
    payload = sel_rd(wrapper, 0x54u);
    fprintf(SEL_OUT,
            "[select24] task seq=%u cap=%u wrapper=%08X payload=%08X "
            "null=%u vt=%08X class=%08X handle=%08X serial=%u "
            "f50=%08X f54=%08X p24=%08X p28=%08X p2C=%08X p30=%08X "
            "p34=%08X p38=%08X p3C=%08X "
            "unit=%08X arg=%08X desc=%08X dclass=%08X dfactory=%08X "
            "darg=%08X dpair=%08X/%08X\n",
            g_sel_order_seq, wc3_sel_cap(), wrapper, payload,
            payload == 0u ? 1u : 0u,
            sel_rd(payload, 0x00u), sel_rd(payload, 0x10u),
            sel_rd(payload, 0x14u), sel_rd(payload, 0x18u),
            sel_rd(payload, 0x50u), sel_rd(payload, 0x54u),
            sel_rd(payload, 0x24u), sel_rd(payload, 0x28u),
            sel_rd(payload, 0x2Cu), sel_rd(payload, 0x30u),
            sel_rd(payload, 0x34u), sel_rd(payload, 0x38u),
            sel_rd(payload, 0x3Cu),
            sel_rd(c->ebp, 0x08u), sel_rd(c->ebp, 0x0Cu),
            desc, sel_rd(desc, 0x04u), sel_rd(desc, 0x0Cu),
            sel_rd(desc, 0x10u), sel_rd(desc, 0x14u),
            sel_rd(desc, 0x18u));
    sel_restore_state(c, &saved);
}

/*
 * Inserted at 0x6F154B92, right after both object initialisation slots of
 * 0x6F154B60 ran (the +0x0C ctor and the +0x44 bind).  The birth record of
 * 0x6F154B76 shows the object before the slots ran; this one shows whether a
 * slot (or the virtual factory callback [manager+0x254]) filled the +0x54
 * payload that 0x6F6926B0 later reads.  `object` (edi) and `desc` (ebx) are
 * still live in the caller frame at that point.
 */
void wc3_sel_trace_evinit(CPU *c, uint32_t object, uint32_t desc)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] evinit object=%08X vt=%08X class=%08X handle=%08X "
            "serial=%u f50=%08X f54=%08X desc=%08X dclass=%08X dfactory=%08X "
            "darg=%08X dpair=%08X/%08X d24=%08X d28=%08X\n",
            object, sel_rd(object, 0x00u), sel_rd(object, 0x10u),
            sel_rd(object, 0x14u), sel_rd(object, 0x18u),
            sel_rd(object, 0x50u), sel_rd(object, 0x54u), desc,
            sel_rd(desc, 0x04u), sel_rd(desc, 0x0Cu),
            sel_rd(desc, 0x10u), sel_rd(desc, 0x14u),
            sel_rd(desc, 0x18u), sel_rd(desc, 0x24u),
            sel_rd(desc, 0x28u));
    sel_restore_state(c, &saved);
}

/*
 * Inserted at 0x6F69273F, the second silent drop of 0x6F6926B0: the result of
 * 0x6F04CDD0 (the "instance of class" check) is zero and the function jumps to
 * its shared epilogue without touching the unit.  The caller's frame still
 * holds the target unit at [ebp+8], the order argument at [ebp+0xC], the class
 * tag at [ebp-0x48] and the wrapper object in edi, so the record pairs the
 * rejected unit with the object it was rejected for.
 */
void wc3_sel_trace_orderdrop(CPU *c, uint32_t wrapper, uint32_t tag,
                               uint32_t result)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] orderdrop seq=%u cap=%u wrapper=%08X result=%08X "
            "tag=%08X unit=%08X arg=%08X vt=%08X class=%08X handle=%08X "
            "serial=%u f50=%08X f54=%08X\n",
            g_sel_order_seq, wc3_sel_cap(), wrapper, result, tag,
            sel_rd(c->ebp, 0x08u), sel_rd(c->ebp, 0x0Cu),
            sel_rd(wrapper, 0x00u), sel_rd(wrapper, 0x10u),
            sel_rd(wrapper, 0x14u), sel_rd(wrapper, 0x18u),
            sel_rd(wrapper, 0x50u), sel_rd(wrapper, 0x54u));
    sel_restore_state(c, &saved);
}

/*
 * Inserted around the 0x6F054530 call in 0x6F04D9C0: stage 0 carries the
 * {handle, serial} pair, stage 1 the lookup result.  Only the pairs that the
 * replica already rejects and the zero results are printed, so a normal run
 * stays quiet and a failing run shows both halves of the same lookup.
 */
void wc3_sel_trace_lookup(CPU *c, uint32_t stage, uint32_t a, uint32_t b)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    char probe[160];
    int ok;

    sel_save_state(c, &saved);
    if (stage == 0u) {
        sel_describe_handle(a, b, probe, sizeof(probe), &ok);
        if (!ok) {
            fprintf(SEL_OUT, "[select24] lookup handle=%08X serial=%u %s\n",
                    a, b, probe);
        }
    } else if (a == 0u) {
        fprintf(SEL_OUT, "[select24] lookup result=0\n");
    }
    sel_restore_state(c, &saved);
}

/* Index and record-cursor slots of the two order loops.  The array base is
 * [ebp-0xBA0] in both.  The cursor points past the record start by 0x18 in one
 * loop and by 0x1C in the other, which is exactly the offset the loop uses for
 * its unit read; the index slot follows the loop shape, not a builder name:
 *   cursor 0x18 -> index [ebp-0x208]  (site 0x6F6B9E8D)
 *   cursor 0x1C -> index [ebp-0x200]  (site 0x6F6BA4C2)
 * In the 0x18 frame [ebp-0x200] holds a pointer to a local passed to the event
 * lookup, and in the 0x1C frame [ebp-0x208] holds the saved edi, so the two
 * slots must not be mixed.  The batch count is [ebp-0x1C4] in both.
 */
#define SEL_ORDER_COUNT      0xFFFFFE3Cu /* [ebp-0x1C4] */
#define SEL_ORDER_CURSOR_18  0x18u
#define SEL_ORDER_CURSOR_1C  0x1Cu
#define SEL_ORDER_INDEX_18   0xFFFFFDF8u /* [ebp-0x208], cursor 0x18 */
#define SEL_ORDER_INDEX_1C   0xFFFFFE00u /* [ebp-0x200], cursor 0x1C */

/*
 * Inserted after `mov ebx, ecx` in the two point-order handlers
 * (0x6F6B991E for message 0x12 and 0x6F6B9F9E for message 0x13).  ecx/ebx is
 * the request object.  The request layout is:
 *   +0x15 byte  target/order kind
 *   +0x18 word  flags
 *   +0x1C dword command
 *   +0x20/+0x24 second object handle/serial
 *   +0x28/+0x2C ground point
 *   +0x30/+0x34 first object handle/serial
 * This line is emitted once per issued point order and is the header every
 * later formation record refers to by seq.
 */
void wc3_sel_trace_order_begin(CPU *c, uint32_t request, uint32_t source)
{
    Sel24CpuState saved;
    uint32_t seq = ++g_sel_order_seq;
    uint32_t cap = wc3_sel_cap();

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] orderbegin seq=%u src=%u req=%08X cap=%u "
            "o00=%08X o04=%08X o08=%08X o0C=%08X o10=%08X o14=%08X "
            "t15=%02X flags=%04X cmd=%08X "
            "o20=%08X o24=%08X pt=%08X,%08X o30=%08X o34=%08X "
            "o38=%08X o3C=%08X\n",
            seq, source, request, cap,
            sel_rd(request, 0x00u), sel_rd(request, 0x04u),
            sel_rd(request, 0x08u), sel_rd(request, 0x0Cu),
            sel_rd(request, 0x10u), sel_rd(request, 0x14u),
            (uint32_t)(sel_rd(request, 0x14u) >> 8) & 0xFFu,
            sel_rd(request, 0x18u) & 0xFFFFu,
            sel_rd(request, 0x1Cu),
            sel_rd(request, 0x20u), sel_rd(request, 0x24u),
            sel_rd(request, 0x28u), sel_rd(request, 0x2Cu),
            sel_rd(request, 0x30u), sel_rd(request, 0x34u),
            sel_rd(request, 0x38u), sel_rd(request, 0x3Cu));
    sel_restore_state(c, &saved);
}

/*
 * Inserted on the 0x6F16966D `cmovne eax, esi` line, immediately before the
 * PrClGen pointer write at 0x6F169670.  The insertion routine 0x6F169620 uses
 * a slot index (`edx`) that is -1 when both the existing-slot lookup and the
 * free-slot lookup failed; the original code then writes the pointer array
 * out of bounds.  `list` is the PrClGen object (edi), `index` is edx, `value`
 * is the pointer about to be stored in the widened array at +0x1FC, `unit`
 * is the function argument and `store` is the "store pointer" flag.
 * `slot`/`serial` show the slot's {handle, serial} pair and `used` counts
 * occupied slots across the runtime cap, so a path that still stops at twelve
 * is visible even when the batch has 24 records.
 */
void wc3_sel_trace_listadd(CPU *c, uint32_t list, uint32_t index,
                             uint32_t value, uint32_t unit, uint32_t store)
{
    Sel24CpuState saved;
    uint32_t cap = wc3_sel_cap();
    int32_t idx = (int32_t)index;
    uint32_t ptr = 0u;
    uint32_t handle = 0u;
    uint32_t serial = 0u;
    unsigned used = 0u;
    unsigned i;

    sel_save_state(c, &saved);
    if (idx >= 0 && (uint32_t)idx < cap && sel_readable(list)) {
        ptr = sel_rd(list, SEL_CLUSTER_PTRS + (uint32_t)idx * 4u);
        handle = sel_rd(list, 0x1Cu + (uint32_t)idx * 0xCu);
        serial = sel_rd(list, 0x20u + (uint32_t)idx * 0xCu);
    }
    if (sel_readable(list)) {
        for (i = 0u; i < cap; ++i)
            if (sel_rd(list, 0x1Cu + i * 0xCu) != 0xFFFFFFFFu)
                ++used;
    }
    fprintf(SEL_OUT,
            "[select24] listadd seq=%u list=%08X cap=%u idx=%d unit=%08X "
            "value=%08X store=%u used=%u ptr=%08X slot=%08X/%08X "
            "tgt=%08X/%08X pt=%08X,%08X,%08X flags=%08X\n",
            g_sel_order_seq, list, cap, idx, unit, value, store, used, ptr,
            handle, serial,
            sel_rd(list, SEL_CLUSTER_TAIL),
            sel_rd(list, SEL_CLUSTER_TAIL + 4u),
            sel_rd(list, SEL_CLUSTER_TAIL + 8u),
            sel_rd(list, SEL_CLUSTER_TAIL + 12u),
            sel_rd(list, SEL_CLUSTER_TAIL + 16u),
            sel_rd(list, SEL_CLUSTER_FLAGS));
    sel_restore_state(c, &saved);
}

/*
 * Inserted after 0x6F16B306 (`mov edi, ecx`) at the entry of the ground-order
 * solver 0x6F16B2F0.  ecx/edi is the CPrCluster.  The member vector uses the
 * widened layout:
 *   +0x28 base, +0x30 grow flag, +0x34 capacity, +0x38 count
 * and each member record is 0x2C bytes with the unit pointer at +0x14.  The
 * trace dumps every member up to the runtime cap before the solver touches
 * the index/pair workspace.  A cluster that already stops at twelve is
 * visible here; the same header prints its target point and flags.
 *
 * The solver runs for every active cluster on every frame.  The full dump is
 * kept for groups at or above the ten-member diagnostic floor and only once
 * per (order, cluster, count); repeated identical frames are what turned the
 * first debug run into a 164 MB trace.  A count change (12 -> 13 -> 14) is a
 * new record and is still printed.
 */
static int sel_formation_seen(uint32_t cluster, uint32_t count)
{
    static uint32_t keys[128];
    static unsigned used;
    uint32_t key = cluster ^ (count * 0x9E3779B1u) ^
                   (g_sel_order_seq * 0x85EBCA6Bu);
    unsigned i;

    for (i = 0u; i < used; ++i)
        if (keys[i] == key)
            return 1;
    if (used < 128u)
        keys[used++] = key;
    return 0;
}

void wc3_sel_trace_formation_begin(CPU *c, uint32_t cluster)
{
    Sel24CpuState saved;
    uint32_t cap = wc3_sel_cap();
    uint32_t vcap = 0u;
    uint32_t count = 0u;
    uint32_t base = 0u;
    uint32_t i;

    sel_save_state(c, &saved);
    if (sel_readable(cluster)) {
        vcap = sel_rd(cluster, 0x34u);
        count = sel_rd(cluster, 0x38u);
        base = sel_rd(cluster, 0x28u);
    }
    if (count < 10u || sel_formation_seen(cluster, count)) {
        sel_restore_state(c, &saved);
        return;
    }
    fprintf(SEL_OUT,
            "[select24] formation seq=%u cluster=%08X cap=%u vcap=%u count=%u "
            "grow=%08X base=%08X tgt=%08X/%08X pt=%08X,%08X,%08X "
            "flags=%08X\n",
            g_sel_order_seq, cluster, cap, vcap, count,
            sel_rd(cluster, 0x30u), base,
            sel_rd(cluster, SEL_CLUSTER_TAIL),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 4u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 8u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 12u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 16u),
            sel_rd(cluster, SEL_CLUSTER_FLAGS));
    if (count > cap)
        fprintf(SEL_OUT,
                "[select24] formation seq=%u OVER count=%u cap=%u vcap=%u\n",
                g_sel_order_seq, count, cap, vcap);
    for (i = 0u; i < count && i < cap; ++i) {
        uint32_t rec = base + i * 0x2Cu;
        uint32_t unit;

        if (!sel_readable(base) || !sel_readable(rec))
            break;
        unit = sel_rd(rec, 0x14u);
        fprintf(SEL_OUT,
                "[select24] formationrec seq=%u i=%u rec=%08X unit=%08X "
                "h=%08X s=%08X r28=%08X r2C=%08X\n",
                g_sel_order_seq, i, rec, unit,
                sel_rd(unit, 0x14u), sel_rd(unit, 0x18u),
                sel_rd(rec, 0x28u), sel_rd(rec, 0x2Cu));
    }
    sel_restore_state(c, &saved);
}

/*
 * Inserted at the entry of the member-vector insertion 0x6F16C077.  `vector`
 * is esi (the embedded vector at cluster+0x1C), `add` is edi (number of
 * members the caller wants to append, normally one).  The vector fields are
 *   +0x0C base, +0x14 grow flag, +0x18 capacity, +0x1C count.
 * `over` is the exact branch condition of 0x6F16C083: count+add > capacity.
 * When the grow flag is zero and over is one, the insertion returns zero at
 * 0x6F16C0AA; the caller 0x6F16B7B0 ignores that result and unlinks the unit
 * from PrClGen anyway.  Printing the live fields here is what separates a
 * still-12 cluster from a failure later in the solver.
 */
void wc3_sel_trace_cluster_try(CPU *c, uint32_t vector, uint32_t add)
{
    Sel24CpuState saved;
    uint32_t cap = wc3_sel_cap();
    uint32_t vcap = 0u;
    uint32_t count = 0u;
    uint32_t grow = 0u;
    uint32_t base = 0u;
    uint32_t want = 0u;
    uint32_t cluster = vector >= 0x1Cu ? vector - 0x1Cu : 0u;

    sel_save_state(c, &saved);
    if (sel_readable(vector)) {
        vcap = sel_rd(vector, 0x18u);
        count = sel_rd(vector, 0x1Cu);
        grow = sel_rd(vector, 0x14u);
        base = sel_rd(vector, 0x0Cu);
    }
    want = count + add;
    fprintf(SEL_OUT,
            "[select24] clustertry seq=%u vector=%08X cluster=%08X cv=%08X "
            "cap=%u vcap=%u count=%u add=%u want=%u over=%u grow=%08X "
            "base=%08X tgt=%08X/%08X pt=%08X,%08X,%08X flags=%08X\n",
            g_sel_order_seq, vector, cluster, sel_rd(cluster, 0u), cap,
            vcap, count, add, want, want > vcap ? 1u : 0u, grow, base,
            sel_rd(cluster, SEL_CLUSTER_TAIL),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 4u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 8u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 12u),
            sel_rd(cluster, SEL_CLUSTER_TAIL + 16u),
            sel_rd(cluster, SEL_CLUSTER_FLAGS));
    sel_restore_state(c, &saved);
}

/*
 * Inserted after the 0x6F16C060 member-vector insertion at 0x6F16B7ED.  This
 * is the call whose zero result is ignored by the original code: the unit is
 * then unlinked from PrClGen anyway.  `result` is eax immediately after the
 * call, `unit` is edi (the PrClGen slot pointer), `list` is ebx, `slot` is
 * esi and `cluster` is the CPrCluster argument.  The cluster count/capacity
 * after the insertion tells whether the 13th..24th members were accepted.
 */
void wc3_sel_trace_cluster_insert(CPU *c, uint32_t cluster, uint32_t unit,
                                    uint32_t list, uint32_t slot,
                                    uint32_t result)
{
    Sel24CpuState saved;
    uint32_t cap = wc3_sel_cap();
    int32_t idx = (int32_t)slot;
    uint32_t handle = 0u;
    uint32_t serial = 0u;
    uint32_t count = 0u;
    uint32_t base = 0u;
    uint32_t last = 0u;

    sel_save_state(c, &saved);
    if (sel_readable(cluster)) {
        count = sel_rd(cluster, 0x38u);
        base = sel_rd(cluster, 0x28u);
    }
    if (idx >= 0 && (uint32_t)idx < cap && sel_readable(list)) {
        handle = sel_rd(list, 0x1Cu + (uint32_t)idx * 0xCu);
        serial = sel_rd(list, 0x20u + (uint32_t)idx * 0xCu);
    }
    if (count > 0u && count <= cap)
        last = sel_rd(base + (count - 1u) * 0x2Cu, 0x14u);
    fprintf(SEL_OUT,
            "[select24] clusterins seq=%u cluster=%08X cap=%u unit=%08X "
            "list=%08X slot=%d result=%08X vcap=%u count=%u "
            "slotpair=%08X/%08X base=%08X last=%08X\n",
            g_sel_order_seq, cluster, cap, unit, list, idx, result,
            sel_rd(cluster, 0x34u), count, handle, serial, base, last);
    sel_restore_state(c, &saved);
}

/*
 * Ground-order base trace (diagnostic).  The order loop reads
 * [selection+0x28] as the unit-record base and indexes it by
 * group_index * 0x2C.  The member vector at selection+0x1C has the same base
 * at +0x0C, so printing both separates a stale 12-entry record array from a
 * member vector that grew to 24.  idx is the absolute group index
 * (cursor + loop counter); the group index array is at group+4.
 */
void wc3_sel_trace_order_base(CPU *c, uint32_t sel, uint32_t group,
                                uint32_t cursor, uint32_t idx)
{
    Sel24CpuState saved;
    uint32_t base = 0u;
    uint32_t vec = 0u;
    uint32_t vcap = 0u;
    uint32_t vcnt = 0u;
    uint32_t vgrow = 0u;
    uint32_t gidx = 0u;

    sel_save_state(c, &saved);
    /* The CPrCluster member vector is embedded at sel+0x1C: its vtable is at
     * sel+0x1C, the data base at sel+0x28 (= vector+0x0C), the growth chunk at
     * sel+0x30, capacity at sel+0x34 and count at sel+0x38. */
    vec = sel + 0x1Cu;
    if (sel_readable(sel)) {
        base = sel_rd(sel, 0x28u);
        vcap = sel_rd(vec, 0x18u);
        vcnt = sel_rd(vec, 0x1Cu);
        vgrow = sel_rd(vec, 0x14u);
    }
    if (sel_readable(group) && idx < 64u) {
        /* The batch writer increments its loop counter before the trace, so
         * idx is 1-based and the slot it just consumed is cursor+idx-1.  The
         * builder-entry call passes idx 0 and reads slot 0. */
        uint32_t slot = (idx == 0u) ? 0u : cursor + idx - 1u;

        if (slot < 64u)
            gidx = sel_rd(group, 4u + slot * 4u);
    }
    fprintf(SEL_OUT,
            "[select24] orderbase seq=%u sel=%08X base=%08X vec=%08X "
            "vcap=%u vcnt=%u vgrow=%08X group=%08X cur=%u idx=%u gidx=%08X\n",
            g_sel_order_seq, sel, base, vec, vcap, vcnt, vgrow,
            group, cursor, idx, gidx);
    sel_restore_state(c, &saved);
}

/*
 * Inserted at the entry of the two batch writers 0x6F6BA590 and 0x6F6BA800
 * after `mov esi, [edi]`.  `object` is the object the writer fills, `self` the
 * handler object it was called with, `pair_off` the offset of the handle/serial
 * pair the writer later pushes: 0x38 for the 0x6F6BA590 site, 0x30 for the
 * 0x6F6BA800 site.  Both pairs are printed, so a writer that reads a stale
 * pair is visible even if the offset assumption is wrong.  The first line also
 * prints the full request fields, including the target pair at +0x30/+0x34
 * and the ground point at +0x28/+0x2C, so a unit-target order is
 * distinguishable from a point order before any per-unit record is emitted.
 */
void wc3_sel_trace_order_unit(CPU *c, uint32_t pair_off, uint32_t object,
                                uint32_t self)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    uint32_t first = 0u;
    uint32_t cap = wc3_sel_cap();

    sel_save_state(c, &saved);
    if (sel_readable(object))
        first = rd32(object);
    fprintf(SEL_OUT,
            "[select24] orderunit seq=%u cap=%u pair=%02X self=%08X "
            "object=%08X first=%08X "
            "o00=%08X o04=%08X o08=%08X o0C=%08X o10=%08X o14=%08X "
            "t15=%02X flags=%04X cmd=%08X "
            "o20=%08X o24=%08X pt=%08X,%08X o30=%08X o34=%08X "
            "o38=%08X o3C=%08X\n",
            g_sel_order_seq, cap, pair_off, self, object, first,
            sel_rd(object, 0x00u), sel_rd(object, 0x04u),
            sel_rd(object, 0x08u), sel_rd(object, 0x0Cu),
            sel_rd(object, 0x10u), sel_rd(object, 0x14u),
            (uint32_t)(sel_rd(object, 0x14u) >> 8) & 0xFFu,
            sel_rd(object, 0x18u) & 0xFFFFu,
            sel_rd(object, 0x1Cu),
            sel_rd(object, 0x20u), sel_rd(object, 0x24u),
            sel_rd(object, 0x28u), sel_rd(object, 0x2Cu),
            sel_rd(object, 0x30u), sel_rd(object, 0x34u),
            sel_rd(object, 0x38u), sel_rd(object, 0x3Cu));
    if (sel_readable(first))
        fprintf(SEL_OUT,
                "[select24] orderunit seq=%u pair=%02X first14=%08X "
                "first18=%08X first1C=%08X\n",
                g_sel_order_seq, pair_off, rd32(first + 0x14u),
                rd32(first + 0x18u), rd32(first + 0x1Cu));
    sel_restore_state(c, &saved);
}

/*
 * Inserted after `mov edx, eax` in the two order loops (0x6F6B9E8D and
 * 0x6F6BA4C2).  eax is the event object the per-unit lookup returned and ecx
 * the target unit; a zero event is the unit that silently drops out of the
 * order.  `cursor_off` is 0x18 or 0x1C and selects the matching index slot.
 * The first iteration also dumps the sorted array, so the log shows whether
 * the writer produced twenty-four records at all or only twelve.
 */
void wc3_sel_trace_order_loop(CPU *c, uint32_t cursor_off, uint32_t cursor,
                                uint32_t unit, uint32_t event)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    uint32_t record = cursor - cursor_off;
    uint32_t index_slot = (cursor_off == SEL_ORDER_CURSOR_18)
                              ? SEL_ORDER_INDEX_18
                              : SEL_ORDER_INDEX_1C;
    int frame_ok = sel_stack_word(c->ebp);
    uint32_t index = frame_ok ? rd32(c->ebp + index_slot) : 0u;
    uint32_t count = frame_ok ? rd32(c->ebp + SEL_ORDER_COUNT) : 0u;
    uint32_t object = c->edi;
    uint32_t o15 = 0u;
    uint32_t o18 = 0u;
    uint32_t i;

    sel_save_state(c, &saved);
    if (sel_readable(object)) {
        o15 = (uint32_t)rd8(object + 0x15u);
        o18 = (uint32_t)rd16(object + 0x18u);
    }
    fprintf(SEL_OUT,
            "[select24] orderloop seq=%u cap=%u cu=%02X idx=%u count=%u "
            "rec=%08X unit=%08X event=%08X object=%08X o14=%08X o15=%02X "
            "o18=%04X o1C=%08X\n",
            g_sel_order_seq, wc3_sel_cap(), cursor_off, index, count,
            record, unit, event, object, sel_rd(object, 0x14u), o15, o18,
            sel_rd(object, 0x1Cu));
    fprintf(SEL_OUT,
            "[select24] orderloopev seq=%u event=%08X "
            "e00=%08X e04=%08X e08=%08X e0C=%08X e10=%08X e14=%08X "
            "e18=%08X e1C=%08X e20=%08X e24=%08X e28=%08X e2C=%08X "
            "e30=%08X e34=%08X e38=%08X e3C=%08X e54=%08X\n",
            g_sel_order_seq, event,
            sel_rd(event, 0x00u), sel_rd(event, 0x04u),
            sel_rd(event, 0x08u), sel_rd(event, 0x0Cu),
            sel_rd(event, 0x10u), sel_rd(event, 0x14u),
            sel_rd(event, 0x18u), sel_rd(event, 0x1Cu),
            sel_rd(event, 0x20u), sel_rd(event, 0x24u),
            sel_rd(event, 0x28u), sel_rd(event, 0x2Cu),
            sel_rd(event, 0x30u), sel_rd(event, 0x34u),
            sel_rd(event, 0x38u), sel_rd(event, 0x3Cu),
            sel_rd(event, 0x54u));
    if (sel_stack_word(record) &&
        record + SEL_ORDER_RECORD_STRIDE <= SEL_GUEST_STACK_HI)
        sel_trace_order_record("orderrec", index, record);

    if (index == 0u && sel_stack_word(record)) {
        uint32_t total = count;

        if (total > SEL_ORDER_RECORD_MAX)
            total = SEL_ORDER_RECORD_MAX;
        fprintf(SEL_OUT,
                "[select24] orderdump cu=%02X count=%u base=%08X max=%u\n",
                cursor_off, count, record, SEL_ORDER_RECORD_MAX);
        for (i = 0; i < total; ++i) {
            uint32_t rec = record + i * SEL_ORDER_RECORD_STRIDE;

            if (!sel_stack_word(rec) ||
                rec + SEL_ORDER_RECORD_STRIDE > SEL_GUEST_STACK_HI)
                break;
            sel_trace_order_record("orderdump", i, rec);
        }
    }
    sel_restore_state(c, &saved);
}

/*
 * Inserted after the element write of the three per-unit assignment lists:
 *   0x6F6BB731  writer 0x6F6BB5F0, class A layout (count +0x4C, array +0x50)
 *   0x6F6BB90C  writer 0x6F6BB8F0, class A layout
 *   0x6F6BBFCC  writer 0x6F6BBEB0, old layout (count +0x28, array +0x2C)
 * The first two share the container the pass already grew to twenty-four
 * slots; the third one still has twelve and its array ends at the security
 * cookie.  tag selects the array base, so the derived index is correct for
 * both layouts, and both counts are printed from the same object.  A point
 * order of fourteen units that leaves the +0x28 list at twelve shows which
 * container the order actually uses; a list whose unit dwords repeat shows a
 * writer that wraps instead of skipping.
 */
void wc3_sel_trace_order_slots(CPU *c, uint32_t tag, uint32_t list,
                                 uint32_t element)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    uint32_t base = (tag == 3u) ? 0x2Cu : 0x50u;
    uint32_t index = 0u;
    uint32_t command;
    uint32_t unit;

    sel_save_state(c, &saved);
    if (list != 0u && element >= list + base)
        index = (element - list - base) >> 5;
    command = sel_rd(list, 0x00u);
    unit = sel_rd(element, 0x00u);
    fprintf(SEL_OUT,
            "[select24] slots tag=%u list=%08X elem=%08X idx=%u cmd=%08X "
            "t15=%02X o18=%04X c28=%08X c4C=%08X unit=%08X\n",
            tag, list, element, index, command,
            (sel_rd(command, 0x14u) >> 8) & 0xFFu,
            sel_rd(command, 0x18u) & 0xFFFFu,
            sel_rd(list, 0x28u), sel_rd(list, 0x4Cu), unit);
    sel_restore_state(c, &saved);
}

/*
 * Type 0x11 point-order handler (0x6F6BB980) and its own order container.
 *
 * This is a separate function from the type 0x14/0x15 handlers.  It has its
 * own 0x200 frame, its own security cookie at ebp-0x10 and its own container
 * at ebp-0x1E0.  The container is the same class as the 0x14/0x15 one
 * (descriptor at +0, count at +0x4C, 0x20-byte records at +0x50), but it is
 * constructed through 0x6F6B8960 with this = container+0x24, and that
 * constructor still writes the original capacity 12 at [this+0x28]
 * (= container+0x4C).  The selection pass widens the 0x14/0x15 constructor
 * 0x6F6B8720, not this one.
 *
 * Stages:
 *   0  entry 0x6F6BB9AE: request fields, order type, command, target point
 *   1  constructor 0x6F6B89CB: this = container+0x24, capacity +0x28
 *   3  array walk 0x6F6BBD71: count, array, distance to the cookie, records
 *   4  append 0x6F6BBFCC: list, element, index, count, unit
 *   5  constructor 0x6F6B87A1: this = container, capacity +0x4C
 *
 * Stages 1 and 5 also print the caller frame distance (caller_ebp - base).
 * That one number shows whether a container moved without its frame, or the
 * frame grew without the container: the original type 0x11 distance is
 * 0x1E0 (frame 0x200), the 40-unit distance is 0x7A4 (frame 0x7C4).
 */
void wc3_sel_trace_h11(CPU *c, uint32_t stage, uint32_t a, uint32_t b,
                       uint32_t d)
{
    Sel24CpuState saved;
    uint32_t base;
    uint32_t cap;
    uint32_t array;
    uint32_t count;
    uint32_t caller_ebp;
    uint32_t dist;
    uint32_t room;
    uint32_t i;

    sel_save_state(c, &saved);
    if (stage == 0u) {
        fprintf(SEL_OUT,
                "[select24] h11 enter seq=%u req=%08X t15=%02X flags=%04X "
                "cmd=%08X o20=%08X o24=%08X pt=%08X,%08X "
                "o30=%08X o34=%08X o38=%08X o3C=%08X "
                "o40=%08X o44=%08X o48=%08X o4C=%08X o50=%08X o54=%08X\n",
                g_sel_order_seq, a,
                (sel_rd(a, 0x14u) >> 8) & 0xFFu,
                sel_rd(a, 0x18u) & 0xFFFFu, sel_rd(a, 0x1Cu),
                sel_rd(a, 0x20u), sel_rd(a, 0x24u),
                sel_rd(a, 0x28u), sel_rd(a, 0x2Cu),
                sel_rd(a, 0x30u), sel_rd(a, 0x34u),
                sel_rd(a, 0x38u), sel_rd(a, 0x3Cu),
                sel_rd(a, 0x40u), sel_rd(a, 0x44u),
                sel_rd(a, 0x48u), sel_rd(a, 0x4Cu),
                sel_rd(a, 0x50u), sel_rd(a, 0x54u));
    } else if (stage == 1u || stage == 5u) {
        base = (stage == 1u) ? a - 0x24u : a;
        cap = (stage == 1u) ? sel_rd(a, 0x28u) : sel_rd(a, 0x4Cu);
        array = (stage == 1u) ? a + 0x2Cu : a + 0x50u;
        caller_ebp = sel_rd(c->ebp, 0x00u);
        dist = (caller_ebp > base) ? caller_ebp - base : 0u;
        fprintf(SEL_OUT,
                "[select24] h11 ctor seq=%u stage=%u this=%08X base=%08X "
                "cap=%u array=%08X ret=%08X caller_ebp=%08X dist=%u\n",
                g_sel_order_seq, stage, a, base, cap, array, b,
                caller_ebp, dist);
    } else if (stage == 3u) {
        count = b;
        array = a;
        room = (d > 0x10u && array < d - 0x10u)
                   ? (d - 0x10u - array) / 0x20u
                   : 0u;
        fprintf(SEL_OUT,
                "[select24] h11 walk seq=%u array=%08X count=%u room=%u "
                "over=%u ebp=%08X\n",
                g_sel_order_seq, array, count, room,
                count > room ? 1u : 0u, d);
        for (i = 0u; i < count && i < 48u; ++i) {
            uint32_t elem = array + i * 0x20u;
            fprintf(SEL_OUT,
                    "[select24] h11 elem seq=%u idx=%u addr=%08X "
                    "f00=%08X f04=%08X f08=%08X f0C=%08X "
                    "f10=%08X f14=%08X f18=%08X f1C=%08X\n",
                    g_sel_order_seq, i, elem,
                    sel_rd(elem, 0x00u), sel_rd(elem, 0x04u),
                    sel_rd(elem, 0x08u), sel_rd(elem, 0x0Cu),
                    sel_rd(elem, 0x10u), sel_rd(elem, 0x14u),
                    sel_rd(elem, 0x18u), sel_rd(elem, 0x1Cu));
        }
    } else if (stage == 4u) {
        count = sel_rd(a, 0x28u);
        fprintf(SEL_OUT,
                "[select24] h11 append seq=%u list=%08X elem=%08X idx=%u "
                "count=%u unit=%08X f04=%08X f08=%08X f0C=%08X\n",
                g_sel_order_seq, a, b + 0x2Cu,
                (b >= a) ? (b - a) >> 5 : 0u, count,
                sel_rd(b, 0x2Cu), sel_rd(b, 0x30u),
                sel_rd(b, 0x34u), sel_rd(b, 0x38u));
    }
    sel_restore_state(c, &saved);
}

/*
 * Inserted in 0x6F6B93A0 after the calls to 0x6F04CDD0, which are the last
 * points where a per-unit order can still be rejected: the caller returns
 * without touching the unit when the result is zero.  A unit with result=0
 * is a unit that received the order event but did not get the order, which
 * is exactly the class of defect the 12-unit symptom needs.  The function
 * has two delivery phases; phase says which one this result belongs to.
 */
void wc3_sel_trace_order_apply(CPU *c, uint32_t unit, uint32_t event,
                                 uint32_t result, uint32_t phase)
{
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] apply seq=%u cap=%u phase=%u unit=%08X event=%08X "
            "result=%08X unit14=%08X unit18=%08X uD8=%08X u1FC=%08X "
            "u200=%08X e14=%08X e18=%08X e24=%08X e28=%08X e2C=%08X "
            "e30=%08X e34=%08X e54=%08X\n",
            g_sel_order_seq, wc3_sel_cap(), phase, unit, event, result,
            sel_rd(unit, 0x14u), sel_rd(unit, 0x18u),
            sel_rd(unit, 0xD8u), sel_rd(unit, 0x1FCu),
            sel_rd(unit, 0x200u),
            sel_rd(event, 0x14u), sel_rd(event, 0x18u),
            sel_rd(event, 0x24u), sel_rd(event, 0x28u),
            sel_rd(event, 0x2Cu), sel_rd(event, 0x30u),
            sel_rd(event, 0x34u), sel_rd(event, 0x54u));
    sel_restore_state(c, &saved);
}

/*
 * Inserted in 0x6F6B93A0 around the virtual call that hands the order event
 * to the unit.  Stage 0 prints the unit, the event object, its vtable and the
 * handler that is about to run; stage 1 prints the handler result.  The
 * handler is the implementation that decides what the unit does with the
 * order, so a handler that fails or returns nothing for a particular unit is
 * the remaining explanation for a unit that ignores an accepted order.
 */
void wc3_sel_trace_order_exec(CPU *c, uint32_t stage, uint32_t unit,
                                uint32_t event, uint32_t vtbl,
                                uint32_t handler, uint32_t result)
{
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    if (stage == 0u) {
        fprintf(SEL_OUT,
                "[select24] exec seq=%u cap=%u unit=%08X event=%08X "
                "vtbl=%08X handler=%08X unit14=%08X unit18=%08X "
                "uD8=%08X u1FC=%08X u200=%08X "
                "e14=%08X e18=%08X e24=%08X e28=%08X e2C=%08X "
                "e30=%08X e34=%08X e54=%08X\n",
                g_sel_order_seq, wc3_sel_cap(), unit, event, vtbl,
                handler, sel_rd(unit, 0x14u), sel_rd(unit, 0x18u),
                sel_rd(unit, 0xD8u), sel_rd(unit, 0x1FCu),
                sel_rd(unit, 0x200u),
                sel_rd(event, 0x14u), sel_rd(event, 0x18u),
                sel_rd(event, 0x24u), sel_rd(event, 0x28u),
                sel_rd(event, 0x2Cu), sel_rd(event, 0x30u),
                sel_rd(event, 0x34u), sel_rd(event, 0x54u));
    } else {
        fprintf(SEL_OUT,
                "[select24] exec seq=%u result unit=%08X event=%08X "
                "result=%08X unit14=%08X unit18=%08X uD8=%08X u1FC=%08X "
                "u200=%08X e14=%08X e18=%08X e24=%08X e28=%08X e2C=%08X "
                "e30=%08X e34=%08X e54=%08X\n",
                g_sel_order_seq, unit, event, result,
                sel_rd(unit, 0x14u), sel_rd(unit, 0x18u),
                sel_rd(unit, 0xD8u), sel_rd(unit, 0x1FCu),
                sel_rd(unit, 0x200u),
                sel_rd(event, 0x14u), sel_rd(event, 0x18u),
                sel_rd(event, 0x24u), sel_rd(event, 0x28u),
                sel_rd(event, 0x2Cu), sel_rd(event, 0x30u),
                sel_rd(event, 0x34u), sel_rd(event, 0x54u));
    }
    sel_restore_state(c, &saved);
}

/*
 * Traces of the selection group removal path.
 *
 * 0x6F28EEF0 removes one unit from the group: it walks the group's unit list
 * and, when the entry is found, decrements the counter at +0x1F8 and unlinks
 * the entry.  The counter is the number the UI and the order builder see, so
 * a unit that dies but is never removed stays in the selection and later
 * receives an order with a dead target.
 *
 * phase 0 is the entry of the removal function (only the group is known
 * there), phase 1 is the actual removal (group, unit and the counter after
 * the decrement).  A removal that enters the function but never reaches
 * phase 1 means the unit was not found in the group's list.
 */
void wc3_sel_trace_remove(CPU *c, uint32_t phase, uint32_t group,
                            uint32_t unit)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    if (phase == 0u) {
        fprintf(SEL_OUT,
                "[select24] remove entry group=%08X head=%08X count=%u\n",
                group, sel_rd(group, 0x1F4u), sel_rd(group, 0x1F8u));
    } else if (phase == 2u) {
        fprintf(SEL_OUT,
                "[select24] remove node head=%08X node=%08X count=%u\n",
                group, unit, sel_rd(group, 0x1F8u));
    } else {
        fprintf(SEL_OUT,
                "[select24] removeunit group=%08X unit=%08X head=%08X "
                "count=%u\n",
                group, unit, sel_rd(group, 0x1F4u),
                sel_rd(group, 0x1F8u));
    }
    sel_restore_state(c, &saved);
}

/*
 * Traces of the per-unit order application.
 *
 * 0x6F04CDD0 applies the order to one unit and returns 0 when the unit did
 * not take it; L_6F69BD80 then keeps a null event for that unit and the
 * delivery dereferences it (SIGSEGV at 0x0 in L_6F6857E0).  With more than
 * twelve selected units the apply fails for the units past the limit, which
 * is the observed "units beyond twelve obey at random" plus the crash.
 *
 * phase 0 prints the order object and its class tag (0x2B616761 is what the
 * game checks), phase 1 prints the object the apply returned and its +0x78
 * field, which has to point back at the order object for success.
 */
void wc3_sel_trace_apply(CPU *c, uint32_t phase, uint32_t a, uint32_t b)
{
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    if (phase == 0u) {
        fprintf(SEL_OUT,
                "[select24] orderapply result=%08X source=%08X\n", a, b);
    } else {
        fprintf(SEL_OUT,
                "[select24] orderev event=%08X source=%08X\n", a, b);
    }
    sel_restore_state(c, &saved);
}

/*
 * 0x6F154B60 creates a task object through a virtual factory and receives it
 * in eax at 0x6F154B76.  Everything the event chain later resolves goes
 * through the object's +0x10 class tag, +0x14 handle and +0x18 serial, so the
 * birth record separates a registration defect (stale handle at birth) from a
 * lifetime defect (valid handle at birth, stale by the time of delivery).
 * The +0x50/+0x54 fields are printed because 0x6F6926B0 later reads the task
 * payload from +0x54: a zero here means no initialisation slot filled it.
 * `desc` is the descriptor that 0x6F055D00 built (ebx at the call site).
 */
void wc3_sel_trace_evbirth(CPU *c, uint32_t object, uint32_t desc)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    char probe[160];
    uint32_t klass = 0u;
    uint32_t handle = 0u;
    uint32_t serial = 0u;
    int ok;

    sel_save_state(c, &saved);
    if (sel_heap_word(object)) {
        klass = rd32(object + 0x10u);
        handle = rd32(object + 0x14u);
        serial = rd32(object + 0x18u);
    }
    sel_describe_handle(handle, serial, probe, sizeof(probe), &ok);
    fprintf(SEL_OUT,
            "[select24] evbirth object=%08X vt=%08X class=%08X handle=%08X "
            "serial=%u f50=%08X f54=%08X desc=%08X dclass=%08X dfactory=%08X "
            "darg=%08X d24=%08X d28=%08X %s\n",
            object, sel_rd(object, 0x00u), klass, handle, serial,
            sel_rd(object, 0x50u), sel_rd(object, 0x54u), desc,
            sel_rd(desc, 0x04u), sel_rd(desc, 0x0Cu),
            sel_rd(desc, 0x10u), sel_rd(desc, 0x24u),
            sel_rd(desc, 0x28u), probe);
    sel_restore_state(c, &saved);
}

/*
 * 0x6F1CBFB0 releases a slot of the negative handle table.  0x6F1CBFF0 links
 * the slot into the free list with `entry[index].value = *head; *head =
 * index`, so a second release of the same index links it to itself and the
 * next pop moves the head to 0xFFFFFFFE.  `handle` is the signed handle the
 * caller passed (negative for this table), `slotval` is the value stored in
 * the slot right now: 0xFFFFFFFE means the index was already released.
 */
void wc3_sel_trace_evrelease(CPU *c, uint32_t table, uint32_t handle)
{
    if (!sel_verbose_trace())
        return;
    Sel24CpuState saved;
    uint32_t index = ~handle; /* negative table: id is the complement of the slot */
    uint32_t base = 0u;
    uint32_t head = 0u;
    uint32_t count = 0u;
    uint32_t slotval = 0u;
    char probe[96];
    int ok;

    sel_save_state(c, &saved);
    if (sel_readable(table)) {
        base = sel_rd(table, 0x2Cu);
        head = sel_rd(table, 0x44u);
        count = sel_rd(table, 0x4Cu);
        if (sel_readable(base) && index < count)
            slotval = sel_rd(base, index * 8u);
    }
    sel_describe_handle(handle, 0u, probe, sizeof(probe), &ok);
    fprintf(SEL_OUT,
            "[select24] evrelease table=%08X handle=%08X index=%u head=%08X "
            "count=%u slotval=%08X %s\n",
            table, handle, index, head, count, slotval, probe);
    sel_restore_state(c, &saved);
}

/*
 * Formation order application.  0x6F16E250 writes record+0x18/+0x1C from the
 * order point plus the writer's record+0xC/+0x10 offset; 0x6F16A790 then
 * hands that point to the unit.  Stage 0 is inserted after the target write
 * at 0x6F16E297 and prints the final target, the offset and the flags.
 * Stage 1 is inserted after the move call at 0x6F16A91F and prints the move
 * result in eax.  record is the cluster member record (stride 0x2C), unit is
 * record+0x14.  This trace is deliberately not gated by WC3_SEL_VERBOSE: it
 * is two lines per unit and is the only place that shows whether the
 * formation target was actually accepted.
 */
void wc3_sel_trace_formation_unit(CPU *c, uint32_t stage, uint32_t record,
                                    uint32_t unit, uint32_t result)
{
    Sel24CpuState saved;

    sel_save_state(c, &saved);
    fprintf(SEL_OUT,
            "[select24] formunit seq=%u stage=%u rec=%08X unit=%08X "
            "off=%08X,%08X tgt=%08X,%08X a20=%08X a24=%08X a28=%08X res=%08X\n",
            g_sel_order_seq, stage, record, unit,
            sel_rd(record, 0x0Cu), sel_rd(record, 0x10u),
            sel_rd(record, 0x18u), sel_rd(record, 0x1Cu),
            sel_rd(record, 0x20u), sel_rd(record, 0x24u),
            sel_rd(record, 0x28u), result);
    sel_restore_state(c, &saved);
}

#endif /* WC3_FEATURES_SELECTION_TRACE_H */
