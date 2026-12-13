/*
 * patch_eh_frame.c - escape hatch for one CFI encoding that llvm-bolt 21.0.0
 * (NDK r29) cannot read.
 *
 * BOLT's BinaryFunction::annotateCFIState() replays an FDE's CFI program and
 * pops a state stack on DW_CFA_restore_state.  It assumes every
 * DW_CFA_remember_state is preceded by a location advance, because
 * addCFIInstruction() sends the directives that sit at the function entry
 * offset into CIEFrameInstructions instead of FrameInstructions, and the guard
 * that keeps a remember_state out of that list ("Operation !=
 * OpRememberState") exists in llvm-project 21.1.x but not in the 21.0.0 build
 * shipped with the NDK.  A DW_CFA_remember_state at offset 0 is therefore
 * dropped, the replayed program starts with DW_CFA_restore_state, and the pop
 * reads an empty std::stack: assert() is compiled out under NDEBUG and libc++
 * dereferences a null deque map, so BOLT dies with SIGSEGV.
 *
 * The binary itself is correct - the FDE is balanced and the remember_state
 * legitimately precedes the first advance.  Rebuilding BOLT is out of scope and
 * the FDE comes from a vendored prebuilt archive, so the fix is a size
 * preserving rewrite of that single CFI program:
 *
 *     ... remember_state, advance_loc(N), ...
 *  -> ... advance_loc(n1), remember_state, advance_loc(n2), ...
 *
 * with n1 + n2 == N, both in [1, 63] and n1 a multiple of 4 so the
 * remember_state lands on an instruction boundary of the same (4 byte aligned)
 * function.  The byte count of the record does not change, so .eh_frame,
 * .eh_frame_hdr, section offsets and program headers stay valid and every
 * other FDE keeps its offset.
 *
 * The shape of the program is discovered by walking the DWARF CFI opcodes, not
 * by matching a hardcoded byte pattern at a hardcoded address; each FDE that
 * could not be scanned is counted and reported.
 *
 * Usage: patch_eh_frame <ELF64 little-endian shared object>
 * Exit:  0 patched or nothing to patch (reported), 2 unreadable/unsupported.
 */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *prog = "patch_eh_frame";

static void die(const char *msg)
{
    fprintf(stderr, "%s: %s\n", prog, msg);
    exit(2);
}

static uint16_t rd_u16(const unsigned char *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t rd_u32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static uint64_t rd_u64(const unsigned char *p)
{
    uint64_t v = 0;
    int i;
    for (i = 7; i >= 0; --i)
        v = (v << 8) | p[i];
    return v;
}

/* Return 0 on success, -1 when the value would run past avail. */
static int rd_uleb(const unsigned char *p, size_t avail, uint64_t *out, size_t *adv)
{
    uint64_t v = 0;
    unsigned shift = 0;
    size_t i = 0;
    while (i < avail && shift < 64) {
        unsigned char b = p[i++];
        v |= (uint64_t)(b & 0x7f) << shift;
        if (!(b & 0x80)) {
            *out = v;
            *adv = i;
            return 0;
        }
        shift += 7;
    }
    return -1;
}

static int rd_sleb(const unsigned char *p, size_t avail, int64_t *out, size_t *adv)
{
    uint64_t v = 0;
    unsigned shift = 0;
    size_t i = 0;
    unsigned char b = 0;
    while (i < avail && shift < 64) {
        b = p[i++];
        v |= (uint64_t)(b & 0x7f) << shift;
        shift += 7;
        if (!(b & 0x80)) {
            if (shift < 64 && (b & 0x40))
                v |= ~(uint64_t)0 << shift;
            *out = (int64_t)v;
            *adv = i;
            return 0;
        }
    }
    return -1;
}

/*
 * Decode one DW_EH_PE_* encoded field.  Returns the byte size, and the raw
 * value (used only to recover the function address for the alignment check).
 */
static int enc_size(const unsigned char *p, size_t avail, unsigned enc,
                    size_t *size, int64_t *value)
{
    uint64_t uv = 0;
    int64_t sv = 0;
    size_t adv = 0;

    switch (enc & 0x0f) {
    case 0x00: /* DW_EH_PE_omit / absptr-less */
        *size = 0;
        *value = 0;
        return 0;
    case 0x01: /* uleb128 */
        if (rd_uleb(p, avail, &uv, &adv))
            return -1;
        *size = adv;
        *value = (int64_t)uv;
        return 0;
    case 0x02: /* udata2 */
        if (avail < 2)
            return -1;
        *size = 2;
        *value = rd_u16(p);
        return 0;
    case 0x03: /* udata4 */
        if (avail < 4)
            return -1;
        *size = 4;
        *value = (int64_t)(uint64_t)rd_u32(p);
        return 0;
    case 0x04: /* udata8 */
        if (avail < 8)
            return -1;
        *size = 8;
        *value = (int64_t)rd_u64(p);
        return 0;
    case 0x09: /* sleb128 */
        if (rd_sleb(p, avail, &sv, &adv))
            return -1;
        *size = adv;
        *value = sv;
        return 0;
    case 0x0a: /* sdata2 */
        if (avail < 2)
            return -1;
        *size = 2;
        *value = (int16_t)rd_u16(p);
        return 0;
    case 0x0b: /* sdata4 */
        if (avail < 4)
            return -1;
        *size = 4;
        *value = (int32_t)rd_u32(p);
        return 0;
    case 0x0c: /* sdata8 */
        if (avail < 8)
            return -1;
        *size = 8;
        *value = (int64_t)rd_u64(p);
        return 0;
    default:
        return -1;
    }
}

struct cie {
    int has_z;
    unsigned fde_enc;
    size_t prog_off;
};

/* Walk a CIE record that starts at `off` (its length field). */
static int parse_cie(const unsigned char *b, size_t len, size_t off, struct cie *ci)
{
    uint32_t reclen;
    size_t rec_end, i, adv, aug_len;
    const char *aug;
    unsigned version;
    uint64_t uv;
    int64_t sv;

    if (off > len || len - off < 8)
        return -1;
    reclen = rd_u32(b + off);
    if (reclen == 0 || reclen == 0xffffffffu)
        return -1;
    rec_end = off + 4 + (size_t)reclen;
    if (rec_end > len)
        return -1;
    if (rd_u32(b + off + 4) != 0) /* not a CIE */
        return -1;

    i = off + 8;
    if (i >= rec_end)
        return -1;
    version = b[i++];
    aug = (const char *)(b + i);
    {
        const unsigned char *nul = memchr(b + i, 0, rec_end - i);
        if (!nul)
            return -1;
        i = (size_t)(nul - b) + 1;
    }
    if (rd_uleb(b + i, rec_end - i, &uv, &adv)) /* code alignment */
        return -1;
    i += adv;
    if (rd_sleb(b + i, rec_end - i, &sv, &adv)) /* data alignment */
        return -1;
    i += adv;
    if (version == 1) { /* return address register is one byte in v1 */
        if (i >= rec_end)
            return -1;
        i += 1;
    } else {
        if (rd_uleb(b + i, rec_end - i, &uv, &adv))
            return -1;
        i += adv;
    }

    ci->has_z = strchr(aug, 'z') != NULL;
    ci->fde_enc = 0x00;
    if (ci->has_z) {
        size_t aug_end, p;
        if (rd_uleb(b + i, rec_end - i, &uv, &adv))
            return -1;
        i += adv;
        aug_len = (size_t)uv;
        if (i + aug_len > rec_end)
            return -1;
        aug_end = i + aug_len;
        p = i;
        if (*aug == 'z') /* 'z' itself describes no data field */
            ++aug;
        while (p < aug_end && *aug) {
            switch (*aug++) {
            case 'L':
                p += 1;
                break;
            case 'R':
                if (p >= aug_end)
                    return -1;
                ci->fde_enc = b[p++];
                break;
            case 'P': {
                unsigned enc;
                size_t fs;
                int64_t fv;
                if (p >= aug_end)
                    return -1;
                enc = b[p++];
                if (enc_size(b + p, aug_end - p, enc, &fs, &fv))
                    return -1;
                p += fs;
                break;
            }
            case 'S':
                break;
            default:
                p = aug_end; /* unknown: stop attribute walk */
                break;
            }
        }
        i = aug_end;
    }

    ci->prog_off = i;
    return 0;
}

/* Size in bytes of an encoded advance value, or 0 when it does not fit. */
static size_t advance_size(uint64_t delta)
{
    if (delta >= 1 && delta <= 63)
        return 1;
    if (delta <= 0xff)
        return 2;
    if (delta <= 0xffff)
        return 3;
    if (delta <= 0xffffffffu)
        return 5;
    return 0;
}

static size_t emit_advance(unsigned char *out, uint64_t delta)
{
    if (delta >= 1 && delta <= 63) {
        out[0] = (unsigned char)(0x40 | delta);
        return 1;
    }
    if (delta <= 0xff) {
        out[0] = 0x02;
        out[1] = (unsigned char)delta;
        return 2;
    }
    if (delta <= 0xffff) {
        out[0] = 0x03;
        out[1] = (unsigned char)delta;
        out[2] = (unsigned char)(delta >> 8);
        return 3;
    }
    out[0] = 0x04;
    out[1] = (unsigned char)delta;
    out[2] = (unsigned char)(delta >> 8);
    out[3] = (unsigned char)(delta >> 16);
    out[4] = (unsigned char)(delta >> 24);
    return 5;
}

/*
 * Rewrite one FDE program when it opens with remember_state before the first
 * location advance.  Returns 1 when bytes were changed, 0 when the program is
 * already acceptable, -1 when it needs a rewrite but none fits (reported).
 */
static int rewrite_program(unsigned char *b, size_t prog_off, size_t prog_end,
                           uint64_t func_addr, int have_addr, const char **why)
{
    size_t i = prog_off;
    size_t remember = (size_t)-1;
    size_t adv_pos = (size_t)-1;
    unsigned char op;

    while (i < prog_end) {
        size_t adv;
        uint64_t uv;
        int64_t sv;

        op = b[i];
        if ((op & 0xc0) == 0x40) { /* DW_CFA_advance_loc */
            adv_pos = i;
            break;
        }
        if ((op & 0xc0) == 0x80) { /* DW_CFA_offset */
            if (rd_uleb(b + i + 1, prog_end - i - 1, &uv, &adv))
                return 0; /* stop scanning this FDE */
            i += 1 + adv;
            continue;
        }
        if ((op & 0xc0) == 0xc0) { /* DW_CFA_restore */
            i += 1;
            continue;
        }
        switch (op) {
        case 0x00: /* nop */
            i += 1;
            break;
        case 0x0a: /* remember_state */
            if (remember == (size_t)-1)
                remember = i;
            i += 1;
            break;
        case 0x01: /* set_loc: same encoding as the FDE pc */
        case 0x02: /* advance_loc1 */
        case 0x03: /* advance_loc2 */
        case 0x04: /* advance_loc4 */
            adv_pos = i;
            goto scan_done;
        case 0x05: /* offset_extended */
        case 0x09: /* register */
        case 0x0c: /* def_cfa */
        case 0x11: /* offset_extended_sf */
        case 0x12: /* def_cfa_sf */
        case 0x14: /* val_offset */
        case 0x15: /* val_offset_sf */
        case 0x2f: /* GNU_negative_offset_extended */
            if (rd_uleb(b + i + 1, prog_end - i - 1, &uv, &adv))
                return 0;
            i += 1 + adv;
            if (rd_sleb(b + i, prog_end - i, &sv, &adv) &&
                rd_uleb(b + i, prog_end - i, &uv, &adv))
                return 0;
            i += adv;
            break;
        case 0x0f: /* def_cfa_expression */
        case 0x10: /* expression */
        case 0x16: /* val_expression */
            if (rd_uleb(b + i + 1, prog_end - i - 1, &uv, &adv))
                return 0;
            i += 1 + adv + (size_t)uv;
            break;
        case 0x06: /* restore_extended */
        case 0x07: /* undefined */
        case 0x08: /* same_value */
        case 0x0d: /* def_cfa_register */
        case 0x0e: /* def_cfa_offset */
        case 0x2e: /* GNU_args_size */
            if (rd_uleb(b + i + 1, prog_end - i - 1, &uv, &adv))
                return 0;
            i += 1 + adv;
            break;
        case 0x2d: /* GNU_window_save / AArch64 negate_ra_state: no operand */
            i += 1;
            break;
        case 0x13: /* def_cfa_offset_sf */
            if (rd_sleb(b + i + 1, prog_end - i - 1, &sv, &adv))
                return 0;
            i += 1 + adv;
            break;
        default:
            return 0; /* unknown opcode: leave this FDE alone */
        }
    }
scan_done:
    if (remember == (size_t)-1 || adv_pos == (size_t)-1 || adv_pos < remember)
        return 0;
    if (adv_pos != remember + 1) {
        *why = "remember_state is not directly followed by the first advance";
        return -1;
    }

    /* Read the delta of the first advance and the space it occupies. */
    {
        uint64_t delta;
        size_t form_len;
        unsigned char opc = b[adv_pos];

        if ((opc & 0xc0) == 0x40) {
            delta = opc & 0x3f;
            form_len = 1;
        } else if (opc == 0x02) {
            if (adv_pos + 2 > prog_end)
                return 0;
            delta = b[adv_pos + 1];
            form_len = 2;
        } else if (opc == 0x03) {
            if (adv_pos + 3 > prog_end)
                return 0;
            delta = rd_u16(b + adv_pos + 1);
            form_len = 3;
        } else if (opc == 0x04) {
            if (adv_pos + 5 > prog_end)
                return 0;
            delta = rd_u32(b + adv_pos + 1);
            form_len = 5;
        } else {
            /* set_loc or an unexpected form: no size preserving split. */
            *why = "first advance is a set_loc, not an advance_loc";
            return -1;
        }

        {
            size_t room = 1 + form_len; /* remember_state + advance */
            uint64_t n1 = 0, n2;
            size_t need, wrote;
            unsigned char out[8];

            if (delta < 2) {
                *why = "first advance is too short to split";
                return -1;
            }
            for (n1 = (delta - 1 < 63 ? delta - 1 : 63); n1 >= 4; --n1) {
                if (n1 % 4 == 0)
                    break;
            }
            if (n1 < 4 || (have_addr && ((func_addr + n1) & 3) != 0)) {
                *why = "no instruction aligned split point for the first advance";
                return -1;
            }
            n2 = delta - n1;
            need = advance_size(n1) + 1 + advance_size(n2);
            if (need == 0 || need > room) {
                *why = "split does not fit in the original directive bytes";
                return -1;
            }
            memset(out, 0, sizeof out);
            wrote = emit_advance(out, n1);
            out[wrote++] = 0x0a;
            wrote += emit_advance(out + wrote, n2);
            memcpy(b + remember, out, wrote);
            memset(b + remember + wrote, 0x00, room - wrote); /* DW_CFA_nop */
            return 1;
        }
    }
}

int main(int argc, char **argv)
{
    const char *path;
    int fd, patched = 0, scanned = 0, unscannable = 0;
    unsigned char ehdr[64];
    uint64_t shoff, eh_off = 0, eh_addr = 0, eh_size = 0;
    uint16_t shentsize, shnum, shstrndx;
    unsigned char *shdrs = NULL, *shstr = NULL, *sec = NULL;
    size_t shstr_size = 0, shstr_off = 0;
    size_t off;
    const char *skip_why = NULL;
    int skipped = 0;

    if (argc < 2) {
        fprintf(stderr, "usage: %s <ELF64 little-endian .so>\n", prog);
        return 2;
    }
    path = argv[1];

    fd = open(path, O_RDWR);
    if (fd < 0) {
        perror(path);
        return 2;
    }

    {
        size_t got = 0;
        while (got < sizeof ehdr) {
            ssize_t r = pread(fd, ehdr + got, sizeof ehdr - got, (off_t)got);
            if (r <= 0)
                die("short read on ELF header");
            got += (size_t)r;
        }
    }
    if (ehdr[0] != 0x7f || ehdr[1] != 'E' || ehdr[2] != 'L' || ehdr[3] != 'F')
        die("not an ELF file");
    if (ehdr[4] != 2)
        die("not ELF64");
    if (ehdr[5] != 1)
        die("not little-endian");

    shoff = rd_u64(ehdr + 0x28);
    shentsize = rd_u16(ehdr + 0x3a);
    shnum = rd_u16(ehdr + 0x3c);
    shstrndx = rd_u16(ehdr + 0x3e);
    if (!shoff || shentsize < 64)
        die("no section header table");
    if (shnum == 0)
        die("extended section counts are not supported");

    shdrs = malloc((size_t)shentsize * shnum);
    if (!shdrs)
        die("out of memory");
    {
        size_t want = (size_t)shentsize * shnum, got = 0;
        while (got < want) {
            ssize_t r = pread(fd, shdrs + got, want - got, (off_t)(shoff + got));
            if (r <= 0)
                die("short read on section headers");
            got += (size_t)r;
        }
    }
    if (shstrndx >= shnum)
        die("bad section name table index");
    shstr_off = rd_u64(shdrs + (size_t)shstrndx * shentsize + 0x18);
    shstr_size = rd_u64(shdrs + (size_t)shstrndx * shentsize + 0x20);
    shstr = malloc(shstr_size);
    if (!shstr)
        die("out of memory");
    {
        size_t got = 0;
        while (got < shstr_size) {
            ssize_t r = pread(fd, shstr + got, shstr_size - got, (off_t)(shstr_off + got));
            if (r <= 0)
                die("short read on section names");
            got += (size_t)r;
        }
    }
    {
        unsigned i;
        for (i = 0; i < shnum; ++i) {
            const unsigned char *sh = shdrs + (size_t)i * shentsize;
            uint32_t nameoff = rd_u32(sh);
            if (nameoff >= shstr_size)
                continue;
            if (strcmp((const char *)shstr + nameoff, ".eh_frame") == 0) {
                eh_addr = rd_u64(sh + 0x10);
                eh_off = rd_u64(sh + 0x18);
                eh_size = rd_u64(sh + 0x20);
                break;
            }
        }
    }
    if (!eh_size)
        die("no .eh_frame section");

    sec = malloc(eh_size);
    if (!sec)
        die("out of memory");
    {
        size_t got = 0;
        while (got < eh_size) {
            ssize_t r = pread(fd, sec + got, eh_size - got, (off_t)(eh_off + got));
            if (r <= 0)
                die("short read on .eh_frame");
            got += (size_t)r;
        }
    }

    off = 0;
    while (off + 4 <= eh_size) {
        uint32_t reclen = rd_u32(sec + off);
        size_t rec_end;
        struct cie ci;
        size_t i, adv;
        uint64_t uv;
        uint64_t func_addr = 0;
        int have_addr = 0;
        const char *why = NULL;
        int r;

        if (reclen == 0)
            break; /* terminator */
        if (reclen == 0xffffffffu)
            die("64-bit .eh_frame records are not supported");
        rec_end = off + 4 + (size_t)reclen;
        if (rec_end > eh_size)
            die("truncated .eh_frame record");

        if (rd_u32(sec + off + 4) == 0) { /* CIE */
            off = rec_end;
            continue;
        }

        /* FDE: locate and parse its CIE. */
        {
            uint32_t cie_ptr = rd_u32(sec + off + 4);
            size_t cie_off = (off + 4) - (size_t)cie_ptr;
            if (cie_ptr == 0 || cie_off >= eh_size || parse_cie(sec, eh_size, cie_off, &ci)) {
                ++unscannable;
                off = rec_end;
                continue;
            }
            i = off + 8;
            if (i >= rec_end) {
                ++unscannable;
                off = rec_end;
                continue;
            }
            {
                size_t fs;
                int64_t fv;
                if (enc_size(sec + i, rec_end - i, ci.fde_enc, &fs, &fv) || fs == 0) {
                    ++unscannable;
                    off = rec_end;
                    continue;
                }
                if ((ci.fde_enc & 0x10) != 0) /* pcrel */
                    func_addr = (uint64_t)(eh_addr + i) + (uint64_t)fv;
                else
                    func_addr = (uint64_t)fv;
                have_addr = 1;
                i += fs;
                /* pc range uses the same format without the pcrel bit */
                if (enc_size(sec + i, rec_end - i, (unsigned)(ci.fde_enc & 0x7f), &fs, &fv) ||
                    fs == 0) {
                    ++unscannable;
                    off = rec_end;
                    continue;
                }
                i += fs;
            }
            if (ci.has_z) {
                if (rd_uleb(sec + i, rec_end - i, &uv, &adv)) {
                    ++unscannable;
                    off = rec_end;
                    continue;
                }
                i += adv + (size_t)uv;
                if (i > rec_end) {
                    ++unscannable;
                    off = rec_end;
                    continue;
                }
            } else if (i > rec_end) {
                ++unscannable;
                off = rec_end;
                continue;
            }

            ++scanned;
            r = rewrite_program(sec, i, rec_end, func_addr, have_addr, &why);
            if (r > 0) {
                ++patched;
                printf("%s: patched FDE at .eh_frame+0x%zx (pc 0x%llx)\n", prog,
                       off, (unsigned long long)func_addr);
            } else if (r < 0) {
                ++skipped;
                skip_why = why;
                fprintf(stderr, "%s: unpatched FDE at pc 0x%llx: %s\n", prog,
                        (unsigned long long)func_addr, why ? why : "unknown");
            }
        }
        off = rec_end;
    }

    if (patched) {
        size_t got = 0;
        while (got < eh_size) {
            ssize_t w = pwrite(fd, sec + got, eh_size - got, (off_t)(eh_off + got));
            if (w <= 0)
                die("short write on .eh_frame");
            got += (size_t)w;
        }
    }
    printf("%s: %d FDEs scanned, %d patched, %d unscannable%s%s\n", prog, scanned,
           patched, unscannable, skipped ? ", unpatched:" : "",
           skipped ? (skip_why ? skip_why : "") : "");
    if (!patched)
        printf("%s: nothing to patch (.eh_frame already acceptable)\n", prog);

    if (close(fd) != 0)
        die("close failed");
    free(sec);
    free(shstr);
    free(shdrs);
    /* An FDE that needs the rewrite but cannot take it would make BOLT crash
     * inside annotateCFIState(), so report it as a patch failure instead of
     * letting the next step die without context. */
    return skipped ? 3 : 0;
}
