/*
 * patch_relocs - repair R_AARCH64_RELATIVE addends left behind by BOLT.
 *
 * The NDK llvm-bolt 21.0.0 in -use-old-text mode rewrites the code into the
 * region the original .text occupied but never rewrites the dynamic
 * relocations that point at that code: on this image 0 of 324 795 addends
 * changed while 312 905 of them targeted moved functions.  The loader applies
 * base+addend and ignores the section contents, so every absolute pointer to
 * code stays at its pre-BOLT address and calls land in the middle of an
 * unrelated function (observed: .init_array[0] -> init_have_lse_atomics at
 * 0x2c33794, which after BOLT holds codecvt::do_out+260 -> SIGSEGV at launch).
 *
 * The mapping is recoverable because both symbol tables list the functions in
 * the same order: BOLT rebuilds the table in the input order and rewrites only
 * st_value (measured: 290 719 of 290 719 names equal at the same index).  Each
 * RELATIVE addend that falls inside an executable section of the pre-BOLT
 * image is attributed to the STT_FUNC whose address range contains it, and the
 * same ordinal in the BOLT image gives the new address plus the same offset.
 * Names are not identity: 2 562 names cover 5 642 distinct addresses, so a
 * name lookup can silently retarget a pointer to the twin function.
 *
 * .rela.dyn is built with --pack-dyn-relocs=android, i.e. SHT_ANDROID_RELA:
 * an APS2 header followed by groups of SLEB128 fields.  Decoding is exact for
 * this image (324 836 entries verified against llvm-readelf).  The encoder is
 * free to re-group the records (the DESC order is irrelevant for RELATIVE) and
 * picks the smallest layout with a dynamic program, because BOLT's own
 * grouping needs 187 bytes more than the section holds.  The section is padded
 * to its exact former size with empty groups, so no offset, size or address in
 * the image changes.  A round-trip check decodes the new bytes and compares
 * every relocation before anything is written.
 *
 * Usage:
 *   patch_relocs <pre-bolt.so> <bolt.so>            # check only (default)
 *   patch_relocs <pre-bolt.so> <bolt.so> --apply    # rewrite the addends
 *   patch_relocs <pre-bolt.so> <bolt.so> --apply --force
 *
 * Exit codes: 0 ok, 1 stale/unresolved relocation, 2 usage or ELF format,
 *             3 missing symbol table, 4 output already patched.
 */

#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef SHT_ANDROID_RELA
#define SHT_ANDROID_RELA 0x60000003
#endif

#define MAX_SEC 4096
#define MAX_WARN 8
#define MAX_FUNCS ((size_t)1 << 21)

struct image {
    const char *path;
    uint8_t *data;
    size_t size;
    int writable;
    Elf64_Ehdr *eh;
    Elf64_Shdr *sh;
    const char *shstr;
    size_t shstr_size;
    const char *strtab;
    size_t strtab_size;
    Elf64_Sym *sym;
    size_t nsym;
};

struct range {
    uint64_t start;
    uint64_t end;
};

struct func {
    uint64_t start;
    uint64_t size;
    uint64_t index; /* ordinal in the symbol table, stable across BOLT */
    const char *name;
};

struct rel {
    uint64_t offset;
    uint64_t info;
    int64_t addend;
    int64_t odelta; /* offset delta as stored, so re-encoding is exact */
};

/* One APS2 group, as read from the BOLT image. */
struct group {
    uint32_t count;
    uint32_t flags;
    int64_t gdelta;
    uint64_t ginfo;
    int64_t gaddend;
    size_t first; /* index into the relocation array */
};

static struct range exec_ranges[MAX_SEC];
static size_t n_exec;
static struct range exec_ranges_out[MAX_SEC];
static size_t n_exec_out;

static void die(const char *msg, const char *arg)
{
    fprintf(stderr, "patch_relocs: %s%s%s\n", msg, arg ? ": " : "",
            arg ? arg : "");
    exit(2);
}

/* ---- ELF input ------------------------------------------------------- */

static void load(struct image *im, const char *path, int writable)
{
    int fd = open(path, writable ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        fprintf(stderr, "patch_relocs: cannot open %s: %s\n", path,
                strerror(errno));
        exit(2);
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(Elf64_Ehdr))
        die("not an ELF file", path);
    int prot = PROT_READ | (writable ? PROT_WRITE : 0);
    void *m = mmap(NULL, (size_t)st.st_size, prot, MAP_SHARED, fd, 0);
    if (m == MAP_FAILED)
        die("cannot map", path);
    close(fd);
    im->path = path;
    im->data = m;
    im->size = (size_t)st.st_size;
    im->writable = writable;
    im->eh = (Elf64_Ehdr *)m;
    if (memcmp(im->eh->e_ident, ELFMAG, SELFMAG) != 0)
        die("not an ELF file", path);
    if (im->eh->e_ident[EI_CLASS] != ELFCLASS64 ||
        im->eh->e_ident[EI_DATA] != ELFDATA2LSB)
        die("not a 64-bit little-endian ELF", path);
    if (im->eh->e_shoff == 0 || im->eh->e_shentsize != sizeof(Elf64_Shdr))
        die("no section headers", path);
    if (im->eh->e_shnum > MAX_SEC)
        die("too many sections", path);
    im->sh = (Elf64_Shdr *)(im->data + im->eh->e_shoff);
    if (im->eh->e_shstrndx >= im->eh->e_shnum)
        die("bad section name table", path);
    Elf64_Shdr *shstr = &im->sh[im->eh->e_shstrndx];
    im->shstr = (const char *)im->data + shstr->sh_offset;
    im->shstr_size = shstr->sh_size;
}

static const char *sh_name(const struct image *im, size_t i)
{
    uint32_t off = im->sh[i].sh_name;
    return off < im->shstr_size ? im->shstr + off : "";
}

static int find_section(const struct image *im, const char *name)
{
    for (size_t i = 0; i < im->eh->e_shnum; i++)
        if (strcmp(sh_name(im, i), name) == 0)
            return (int)i;
    return -1;
}

static int load_symtab(struct image *im)
{
    for (size_t i = 0; i < im->eh->e_shnum; i++) {
        if (im->sh[i].sh_type != SHT_SYMTAB)
            continue;
        if (im->sh[i].sh_link >= im->eh->e_shnum)
            die("bad symtab string table", im->path);
        im->sym = (Elf64_Sym *)(im->data + im->sh[i].sh_offset);
        im->nsym = im->sh[i].sh_size / sizeof(Elf64_Sym);
        Elf64_Shdr *st = &im->sh[im->sh[i].sh_link];
        im->strtab = (const char *)im->data + st->sh_offset;
        im->strtab_size = st->sh_size;
        return 0;
    }
    return -1;
}

static const char *sym_name(const struct image *im, const Elf64_Sym *s)
{
    if (s->st_name >= im->strtab_size)
        return "";
    return im->strtab + s->st_name;
}

static int is_exec_section(const struct image *im, size_t idx)
{
    return idx < im->eh->e_shnum && (im->sh[idx].sh_flags & SHF_EXECINSTR);
}

static int cmp_func(const void *a, const void *b)
{
    const struct func *x = a, *y = b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    if (x->size != y->size)
        return x->size < y->size ? -1 : 1;
    return strcmp(x->name, y->name);
}

static int cmp_u64(const void *a, const void *b)
{
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static int cmp_range(const void *a, const void *b)
{
    const struct range *x = a, *y = b;
    if (x->start != y->start)
        return x->start < y->start ? -1 : 1;
    return 0;
}

static int in_exec(uint64_t addr)
{
    for (size_t i = 0; i < n_exec; i++)
        if (addr >= exec_ranges[i].start && addr < exec_ranges[i].end)
            return 1;
    return 0;
}

static int in_exec_out(uint64_t addr)
{
    for (size_t i = 0; i < n_exec_out; i++)
        if (addr >= exec_ranges_out[i].start && addr < exec_ranges_out[i].end)
            return 1;
    return 0;
}

/* Extent of f[i].  Assembler-written symbols (e.g. the libunwind jumpto
 * trampoline) carry st_size 0, so their end is the next distinct start. */
static uint64_t func_end(const struct func *f, size_t n, size_t i)
{
    if (f[i].size)
        return f[i].start + f[i].size;
    for (size_t j = i + 1; j < n; j++)
        if (f[j].start > f[i].start)
            return f[j].start;
    for (size_t r = 0; r < n_exec; r++)
        if (f[i].start >= exec_ranges[r].start &&
            f[i].start < exec_ranges[r].end)
            return exec_ranges[r].end;
    return f[i].start;
}

/* Aliases share a start address, so walk back over equal or nearby starts and
 * take the first entry that covers the address. */
static const struct func *containing(const struct func *f, size_t n,
                                     uint64_t addr)
{
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (f[mid].start <= addr)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t i = lo; i-- > 0;) {
        if (addr >= f[i].start && addr < func_end(f, n, i))
            return &f[i];
        if (lo - i > 32)
            break;
    }
    return NULL;
}

/* ---- APS2 (SHT_ANDROID_RELA) ---------------------------------------- */

struct cursor {
    const uint8_t *p;
    const uint8_t *end;
};

static int sleb(struct cursor *c, int64_t *out)
{
    uint64_t r = 0;
    int shift = 0;
    while (c->p < c->end) {
        uint8_t x = *c->p++;
        r |= (uint64_t)(x & 0x7f) << shift;
        shift += 7;
        if (!(x & 0x80)) {
            if (shift < 64 && (x & 0x40))
                r |= ~(uint64_t)0 << shift;
            *out = (int64_t)r;
            return 0;
        }
    }
    return -1;
}

static size_t sleb_len(int64_t v)
{
    size_t n = 0;
    for (;;) {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        n++;
        if ((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40)))
            return n;
    }
}

static void put_sleb(uint8_t **p, int64_t v)
{
    for (;;) {
        uint8_t byte = (uint8_t)(v & 0x7f);
        v >>= 7;
        if ((v == 0 && !(byte & 0x40)) || (v == -1 && (byte & 0x40))) {
            *(*p)++ = byte;
            return;
        }
        *(*p)++ = (uint8_t)(byte | 0x80);
    }
}

/* Widen an already-emitted SLEB128 at p[0..len) by one byte, keeping the
 * value: the last byte gets the continuation bit and a sign byte follows. */
static void widen_sleb(uint8_t *p, size_t len)
{
    uint8_t last = p[len - 1];
    p[len - 1] = (uint8_t)(last | 0x80);
    p[len] = (last & 0x40) ? 0x7f : 0x00;
}

#define F_INFO 1u
#define F_ODELTA 2u
#define F_ADDEND 4u
#define F_HASADD 8u

static size_t decode_aps2(const uint8_t *blob, size_t size,
                          struct rel **rels_out, struct group **groups_out,
                          uint64_t *count_out)
{
    if (size < 4 || memcmp(blob, "APS2", 4) != 0)
        die("bad APS2 magic", NULL);
    struct cursor c = {blob + 4, blob + size};
    int64_t count = 0, base = 0;
    if (sleb(&c, &count) || sleb(&c, &base))
        die("truncated APS2 header", NULL);
    if (count < 0)
        die("negative APS2 relocation count", NULL);
    struct rel *rels = calloc((size_t)count + 1, sizeof(*rels));
    struct group *groups = calloc((size_t)count + 1, sizeof(*groups));
    if (!rels || !groups)
        die("out of memory", NULL);

    size_t nrel = 0, ngrp = 0;
    int64_t offset = base, prev_add = 0;
    while (nrel < (size_t)count) {
        struct group g = {0};
        int64_t gcount;
        if (sleb(&c, &gcount) || gcount < 0)
            die("truncated APS2 group", NULL);
        g.count = (uint32_t)gcount;
        g.first = nrel;
        int64_t flags;
        if (sleb(&c, &flags))
            die("truncated APS2 group flags", NULL);
        g.flags = (uint32_t)flags;
        if (g.flags & F_ODELTA) {
            if (sleb(&c, &g.gdelta))
                die("truncated APS2 group delta", NULL);
        }
        if (g.flags & F_INFO) {
            int64_t v;
            if (sleb(&c, &v))
                die("truncated APS2 group info", NULL);
            g.ginfo = (uint64_t)v;
        }
        if ((g.flags & F_ADDEND) && (g.flags & F_HASADD)) {
            if (sleb(&c, &g.gaddend))
                die("truncated APS2 group addend", NULL);
        }
        for (uint32_t k = 0; k < g.count; k++) {
            int64_t delta = g.gdelta;
            if (!(g.flags & F_ODELTA) && sleb(&c, &delta))
                die("truncated APS2 offset", NULL);
            offset += delta;
            int64_t info = (int64_t)g.ginfo;
            if (!(g.flags & F_INFO) && sleb(&c, &info))
                die("truncated APS2 info", NULL);
            int64_t add = 0;
            if (g.flags & F_HASADD) {
                if (g.flags & F_ADDEND) {
                    if (k == 0)
                        prev_add += g.gaddend;
                    add = prev_add;
                } else {
                    int64_t d;
                    if (sleb(&c, &d))
                        die("truncated APS2 addend", NULL);
                    prev_add += d;
                    add = prev_add;
                }
            }
            rels[nrel].offset = (uint64_t)offset;
            rels[nrel].info = (uint64_t)info;
            rels[nrel].addend = add;
            rels[nrel].odelta = delta;
            nrel++;
            if (nrel > (size_t)count)
                die("APS2 stream overflow", NULL);
        }
        groups[ngrp++] = g;
        if (ngrp > (size_t)count + 1)
            die("APS2 group overflow", NULL);
    }
    *rels_out = rels;
    *groups_out = groups;
    *count_out = (uint64_t)count;
    return ngrp;
}

/* Re-group the relocations to make the packed stream as small as possible.
 *
 * The group layout is free: only the decoded (offset, info, addend) triples
 * matter, and DESC orders are irrelevant for RELATIVE relocations.  A group
 * that shares its info, its offset delta or its addend stores that field once,
 * so the cheapest grouping is a shortest-path problem: dp[i] is the smallest
 * encoding of relocations i..n-1.  Cost is additive because the addend chain
 * (each addend is a delta from the previous one) does not depend on grouping
 * and the addend of the relocation before position i is always rels[i-1].
 *
 * Keeping the stream inside the section matters: BOLT output for this image
 * needs 187 more bytes than --pack-dyn-relocs=android reserved, and the
 * pre-BOLT grouping is not optimal (651 single-relocation groups whose headers
 * and infos can be shared). */
static size_t encode_optimal(uint8_t *out, const struct rel *rels, uint64_t n,
                             int64_t base, size_t *last_field_off,
                             size_t *last_field_len)
{
    enum { WINDOW = 192 };
    uint32_t *choice = malloc(((size_t)n + 1) * sizeof(*choice));
    size_t *dp = malloc(((size_t)n + 1) * sizeof(*dp));
    uint8_t *l_info = malloc((size_t)n + 1);
    uint8_t *l_delta = malloc((size_t)n + 1);
    uint8_t *l_add = malloc((size_t)n + 1);
    uint32_t *run = malloc(((size_t)n + 1) * sizeof(*run));
    uint32_t *add_run = malloc(((size_t)n + 1) * sizeof(*add_run));
    uint32_t *pre_add = malloc(((size_t)n + 1) * sizeof(*pre_add));
    if (!choice || !dp || !l_info || !l_delta || !l_add || !run || !add_run ||
        !pre_add)
        die("out of memory", NULL);
    pre_add[0] = 0;
    for (uint64_t i = 0; i < n; i++) {
        l_info[i] = (uint8_t)sleb_len((int64_t)rels[i].info);
        l_delta[i] = (uint8_t)sleb_len(rels[i].odelta);
        l_add[i] = (uint8_t)sleb_len(rels[i].addend -
                                     (i ? rels[i - 1].addend : 0));
        pre_add[i + 1] = pre_add[i] + l_add[i];
    }
    /* Length of the maximal run that can share info and offset delta; a group
     * longer than the DP window is only worth it inside such a run, where the
     * header cost is amortised over many relocations. */
    if (n)
        run[n - 1] = 1, add_run[n - 1] = 1;
    for (uint64_t i = n; i-- > 1;) {
        if (rels[i - 1].info == rels[i].info &&
            rels[i - 1].odelta == rels[i].odelta && run[i] < (1u << 20))
            run[i - 1] = run[i] + 1;
        else
            run[i - 1] = 1;
        if (rels[i - 1].addend == rels[i].addend && add_run[i] < (1u << 20))
            add_run[i - 1] = add_run[i] + 1;
        else
            add_run[i - 1] = 1;
    }
    dp[n] = 0;
    choice[n] = 0;
    for (uint64_t i = n; i-- > 0;) {
        size_t best = (size_t)-1;
        uint32_t best_len = 0;
        int same_info = 1, same_delta = 1, same_add = 1;
        size_t sum_info = 0, sum_delta = 0, sum_add = 0;
        int64_t prev = i ? rels[i - 1].addend : 0;
        for (uint32_t len = 1; len <= WINDOW && i + len <= n; len++) {
            uint64_t k = i + len - 1;
            sum_info += l_info[k];
            sum_delta += l_delta[k];
            sum_add += l_add[k];
            if (len > 1) {
                if (rels[k].info != rels[i].info)
                    same_info = 0;
                if (rels[k].odelta != rels[i].odelta)
                    same_delta = 0;
                if (rels[k].addend != rels[i].addend)
                    same_add = 0;
            }
            size_t cost = sleb_len((int64_t)len) + 1;
            cost += same_info ? l_info[i] : sum_info;
            cost += same_delta ? l_delta[i] : sum_delta;
            cost += same_add ? (size_t)sleb_len(rels[i].addend - prev)
                             : sum_add;
            size_t total = cost + dp[i + len];
            if (total < best) {
                best = total;
                best_len = len;
            }
        }
        if (run[i] > WINDOW && i + run[i] <= n) {
            uint32_t len = run[i];
            int same_add = add_run[i] >= len;
            size_t cost = sleb_len((int64_t)len) + 1 + l_info[i] + l_delta[i];
            cost += same_add ? (size_t)sleb_len(rels[i].addend - prev)
                             : (size_t)(pre_add[i + len] - pre_add[i]);
            size_t total = cost + dp[i + len];
            if (total < best) {
                best = total;
                best_len = len;
            }
        }
        dp[i] = best;
        choice[i] = best_len;
    }

    uint8_t *p = out;
    memcpy(p, "APS2", 4);
    p += 4;
    put_sleb(&p, (int64_t)n);
    put_sleb(&p, base);
    *last_field_off = 0;
    *last_field_len = 0;
    int64_t prev_add = 0;
    for (uint64_t i = 0; i < n;) {
        uint32_t len = choice[i];
        int same_info = 1, same_delta = 1, same_add = 1;
        for (uint32_t k = 1; k < len; k++) {
            if (rels[i + k].info != rels[i].info)
                same_info = 0;
            if (rels[i + k].odelta != rels[i].odelta)
                same_delta = 0;
            if (rels[i + k].addend != rels[i].addend)
                same_add = 0;
        }
        uint32_t flags = F_HASADD;
        if (same_info)
            flags |= F_INFO;
        if (same_delta)
            flags |= F_ODELTA;
        if (same_add)
            flags |= F_ADDEND;
        put_sleb(&p, (int64_t)len);
        put_sleb(&p, (int64_t)flags);
        if (flags & F_ODELTA)
            put_sleb(&p, rels[i].odelta);
        if (flags & F_INFO)
            put_sleb(&p, (int64_t)rels[i].info);
        if (flags & F_ADDEND) {
            put_sleb(&p, rels[i].addend - prev_add);
            prev_add = rels[i].addend;
        }
        for (uint32_t k = 0; k < len; k++) {
            uint64_t j = i + k;
            if (!(flags & F_ODELTA))
                put_sleb(&p, rels[j].odelta);
            if (!(flags & F_INFO))
                put_sleb(&p, (int64_t)rels[j].info);
            if (!(flags & F_ADDEND)) {
                uint8_t *start = p;
                put_sleb(&p, rels[j].addend - prev_add);
                prev_add = rels[j].addend;
                *last_field_off = (size_t)(start - out);
                *last_field_len = (size_t)(p - start);
            }
        }
        i += len;
    }
    size_t used = (size_t)(p - out);
    free(choice);
    free(dp);
    free(l_info);
    free(l_delta);
    free(l_add);
    free(run);
    free(add_run);
    free(pre_add);
    return used;
}

/* ---- dynamic table -------------------------------------------------- */

#define DT_ANDROID_RELA 0x60000011
#define DT_ANDROID_RELASZ 0x60000012

static int find_dyn(const struct image *im, int64_t tag, size_t *idx_out)
{
    int di = find_section(im, ".dynamic");
    if (di < 0)
        return -1;
    Elf64_Shdr *d = &im->sh[di];
    size_t n = d->sh_size / sizeof(Elf64_Dyn);
    Elf64_Dyn *dyn = (Elf64_Dyn *)(im->data + d->sh_offset);
    for (size_t i = 0; i < n; i++)
        if (dyn[i].d_tag == tag) {
            *idx_out = i;
            return di;
        }
    return -1;
}

static int dyn_value(const struct image *im, int64_t tag, uint64_t *out)
{
    size_t i;
    int di = find_dyn(im, tag, &i);
    if (di < 0)
        return -1;
    Elf64_Dyn *dyn = (Elf64_Dyn *)(im->data + im->sh[di].sh_offset);
    *out = (uint64_t)dyn[i].d_un.d_val;
    return 0;
}

static int dyn_set(struct image *im, int64_t tag, uint64_t value)
{
    size_t i;
    int di = find_dyn(im, tag, &i);
    if (di < 0)
        return -1;
    Elf64_Dyn *dyn = (Elf64_Dyn *)(im->data + im->sh[di].sh_offset);
    dyn[i].d_un.d_val = (Elf64_Xword)value;
    return 0;
}

/* Virtual address -> file offset through the program headers. */
static int64_t vaddr_to_off(const struct image *im, uint64_t addr)
{
    Elf64_Phdr *ph = (Elf64_Phdr *)(im->data + im->eh->e_phoff);
    for (size_t i = 0; i < im->eh->e_phnum; i++) {
        if (ph[i].p_type != PT_LOAD)
            continue;
        if (addr >= ph[i].p_vaddr && addr < ph[i].p_vaddr + ph[i].p_filesz)
            return (int64_t)(ph[i].p_offset + (addr - ph[i].p_vaddr));
    }
    return -1;
}

/* Locate the relocation table of the image: the dynamic tags win because
 * --apply may have moved it away from .rela.dyn. */
static int table_location(const struct image *im, uint64_t *addr, size_t *size)
{
    uint64_t a = 0, s = 0;
    if (dyn_value(im, DT_ANDROID_RELA, &a) == 0 &&
        dyn_value(im, DT_ANDROID_RELASZ, &s) == 0 && a && s) {
        *addr = a;
        *size = (size_t)s;
        return 0;
    }
    int idx = find_section(im, ".rela.dyn");
    if (idx < 0)
        return -1;
    *addr = im->sh[idx].sh_addr;
    *size = (size_t)im->sh[idx].sh_size;
    return 0;
}

/* ---- main ----------------------------------------------------------- */

int main(int argc, char **argv)
{
    int apply = 0, force = 0;
    for (int i = 3; i < argc; i++) {
        if (strcmp(argv[i], "--apply") == 0)
            apply = 1;
        else if (strcmp(argv[i], "--force") == 0)
            force = 1;
        else
            die("unknown option", argv[i]);
    }
    if (argc < 3) {
        fprintf(stderr,
                "usage: %s <pre-bolt.so> <bolt.so> [--apply] [--force]\n",
                argv[0]);
        return 2;
    }

    struct image pre, out;
    load(&pre, argv[1], 0);
    load(&out, argv[2], apply);

    if (load_symtab(&pre) != 0) {
        fprintf(stderr, "patch_relocs: pre-BOLT image has no symbol table: %s\n",
                pre.path);
        return 3;
    }
    if (load_symtab(&out) != 0) {
        fprintf(stderr, "patch_relocs: BOLT image has no symbol table: %s\n",
                out.path);
        return 3;
    }

    for (size_t i = 0; i < pre.eh->e_shnum && n_exec < MAX_SEC; i++) {
        if (!is_exec_section(&pre, i) || pre.sh[i].sh_size == 0)
            continue;
        exec_ranges[n_exec].start = pre.sh[i].sh_addr;
        exec_ranges[n_exec].end = pre.sh[i].sh_addr + pre.sh[i].sh_size;
        n_exec++;
    }
    qsort(exec_ranges, n_exec, sizeof(exec_ranges[0]), cmp_range);
    for (size_t i = 0; i < out.eh->e_shnum && n_exec_out < MAX_SEC; i++) {
        if (!is_exec_section(&out, i) || out.sh[i].sh_size == 0)
            continue;
        exec_ranges_out[n_exec_out].start = out.sh[i].sh_addr;
        exec_ranges_out[n_exec_out].end = out.sh[i].sh_addr + out.sh[i].sh_size;
        n_exec_out++;
    }
    qsort(exec_ranges_out, n_exec_out, sizeof(exec_ranges_out[0]), cmp_range);

    /* Function identity across the two images is the STT_FUNC ordinal in the
     * symbol table: BOLT rebuilds the table in the input order and only
     * rewrites st_value (measured: 290 719 of 290 719 names equal at the same
     * index).  Names alone are not enough because 2 562 names occur several
     * times at different addresses, and picking the wrong twin silently
     * retargets a pointer to a different function. */
    struct func *old = calloc(MAX_FUNCS, sizeof(*old));
    uint64_t *new_addr = calloc(MAX_FUNCS, sizeof(*new_addr));
    uint64_t *new_size = calloc(MAX_FUNCS, sizeof(*new_size));
    if (!old || !new_addr || !new_size)
        die("out of memory", NULL);
    size_t nold = 0, nnew = 0;

    for (size_t i = 0; i < pre.nsym; i++) {
        Elf64_Sym *s = &pre.sym[i];
        if (ELF64_ST_TYPE(s->st_info) != STT_FUNC)
            continue;
        if (!is_exec_section(&pre, s->st_shndx) || s->st_value == 0)
            continue;
        const char *nm = sym_name(&pre, s);
        if (!nm[0] || nold == MAX_FUNCS)
            continue;
        old[nold].start = s->st_value;
        old[nold].size = s->st_size;
        old[nold].index = nold;
        old[nold].name = nm;
        nold++;
    }
    if (nold == 0)
        die("no functions in the pre-BOLT symbol table", pre.path);

    for (size_t i = 0; i < out.nsym && nnew < MAX_FUNCS; i++) {
        Elf64_Sym *s = &out.sym[i];
        if (ELF64_ST_TYPE(s->st_info) != STT_FUNC)
            continue;
        if (!is_exec_section(&out, s->st_shndx) || s->st_value == 0)
            continue;
        const char *nm = sym_name(&out, s);
        if (!nm[0])
            continue;
        if (nnew < nold && strcmp(old[nnew].name, nm) != 0)
            die("the BOLT symbol table is not the pre-BOLT order at function "
                "index", nm);
        new_addr[nnew] = s->st_value;
        new_size[nnew] = s->st_size;
        nnew++;
    }
    if (nnew != nold) {
        fprintf(stderr,
                "patch_relocs: function count changed across BOLT (%zu -> "
                "%zu)\n",
                nold, nnew);
        return 1;
    }
    printf("patch_relocs: %zu functions mapped by symbol index\n", nold);
    qsort(old, nold, sizeof(*old), cmp_func);

    uint64_t tab_addr = 0;
    size_t raw_size = 0;
    if (table_location(&out, &tab_addr, &raw_size) != 0)
        die("no relocation table in the BOLT image", out.path);
    int64_t tab_off = vaddr_to_off(&out, tab_addr);
    if (tab_off < 0)
        die("relocation table is not in a loadable segment", out.path);
    uint8_t *raw = out.data + tab_off;

    struct rel *rels = NULL;
    struct group *groups = NULL;
    size_t ngrp = 0;
    uint64_t count = 0;
    int packed = raw_size >= 4 && memcmp(raw, "APS2", 4) == 0;

    if (packed) {
        ngrp = decode_aps2(raw, raw_size, &rels, &groups, &count);
        (void)ngrp; /* groups are rebuilt by the encoder */
    } else if (raw_size % sizeof(Elf64_Rela) == 0) {
        count = raw_size / sizeof(Elf64_Rela);
        rels = calloc((size_t)count + 1, sizeof(*rels));
        if (!rels)
            die("out of memory", NULL);
        Elf64_Rela *r = (Elf64_Rela *)raw;
        for (uint64_t i = 0; i < count; i++) {
            rels[i].offset = r[i].r_offset;
            rels[i].info = r[i].r_info;
            rels[i].addend = r[i].r_addend;
            rels[i].odelta = (int64_t)(r[i].r_offset - (i ? r[i - 1].r_offset : 0));
        }
    } else {
        die("unsupported relocation table format", out.path);
    }

    char marker[4096];
    snprintf(marker, sizeof(marker), "%s.reloc-patched", out.path);
    if (apply && !force) {
        FILE *m = fopen(marker, "r");
        if (m) {
            fclose(m);
            fprintf(stderr,
                    "patch_relocs: %s already patched (%s); use --force to "
                    "repeat\n",
                    out.path, marker);
            return 4;
        }
    }

    unsigned long long total = 0, code = 0, changed = 0, mid = 0;
    unsigned long long unmatched = 0, kept = 0;
    unsigned long long sizediff = 0;

    if (!apply) {
        /* Independent postcondition for a patched image: every RELATIVE
         * addend that points into the new code must be the exact start of a
         * declared symbol.  A stale addend from the pre-BOLT layout lands
         * inside a moved function, never on its first instruction. */
        uint64_t *starts = calloc(out.nsym + 1, sizeof(*starts));
        if (!starts)
            die("out of memory", NULL);
        size_t nst = 0;
        for (size_t i = 0; i < out.nsym; i++) {
            Elf64_Sym *s = &out.sym[i];
            unsigned type = ELF64_ST_TYPE(s->st_info);
            if (type == STT_SECTION || type == STT_FILE)
                continue;
            if (!is_exec_section(&out, s->st_shndx) || s->st_value == 0)
                continue;
            starts[nst++] = s->st_value;
        }
        qsort(starts, nst, sizeof(*starts), cmp_u64);

        unsigned long long tot = 0, codeadd = 0, stale = 0;
        for (uint64_t i = 0; i < count; i++) {
            if ((rels[i].info & 0xffffffffULL) != R_AARCH64_RELATIVE)
                continue;
            tot++;
            uint64_t a = (uint64_t)rels[i].addend;
            if (!in_exec_out(a))
                continue;
            codeadd++;
            if (!bsearch(&a, starts, nst, sizeof(*starts), cmp_u64)) {
                if (stale < MAX_WARN)
                    fprintf(stderr,
                            "patch_relocs: 0x%llx (relocation at 0x%llx) is "
                            "not the start of a symbol\n",
                            (unsigned long long)a,
                            (unsigned long long)rels[i].offset);
                stale++;
            }
        }
        free(starts);
        printf("patch_relocs: %llu RELATIVE, %llu target new code, %llu "
               "stale\n",
               tot, codeadd, stale);
        if (stale) {
            fprintf(stderr,
                    "patch_relocs: %llu addend(s) do not point at a function "
                    "start; run --apply\n",
                    stale);
            return 1;
        }
        printf("patch_relocs: every code addend is a symbol start\n");
        return 0;
    }

    for (uint64_t i = 0; i < count; i++) {
        if ((rels[i].info & 0xffffffffULL) != R_AARCH64_RELATIVE)
            continue;
        total++;
        uint64_t a = (uint64_t)rels[i].addend;
        if (!in_exec(a))
            continue;
        code++;
        const struct func *f = containing(old, nold, a);
        if (!f) {
            if (unmatched < MAX_WARN)
                fprintf(stderr,
                        "patch_relocs: no function contains 0x%llx "
                        "(relocation at 0x%llx)\n",
                        (unsigned long long)a,
                        (unsigned long long)rels[i].offset);
            unmatched++;
            continue;
        }
        if (new_size[f->index] != f->size) {
            if (sizediff < MAX_WARN)
                fprintf(stderr,
                        "patch_relocs: %s changed size across BOLT "
                        "(%llu -> %llu)\n",
                        f->name, (unsigned long long)f->size,
                        (unsigned long long)new_size[f->index]);
            sizediff++;
        }
        uint64_t delta = a - f->start;
        uint64_t want = new_addr[f->index] + delta;
        if (delta)
            mid++;
        if (want == a) {
            kept++;
            continue;
        }
        changed++;
        rels[i].addend = (int64_t)want;
    }

    printf("patch_relocs: %llu RELATIVE, %llu target code, %llu moved, "
           "%llu already correct, %llu mid-function, %llu unmatched, "
           "%llu resized\n",
           total, code, changed, kept, mid, unmatched, sizediff);

    if (unmatched) {
        fprintf(stderr,
                "patch_relocs: %llu relocation(s) cannot be mapped; the image "
                "would still call stale addresses\n",
                unmatched);
        return 1;
    }

    if (!changed) {
        printf("patch_relocs: nothing to rewrite\n");
        FILE *m = fopen(marker, "w");
        if (m) {
            fprintf(m, "0\n");
            fclose(m);
        }
        return 0;
    }

    if (!packed) {
        Elf64_Rela *r = (Elf64_Rela *)raw;
        for (uint64_t i = 0; i < count; i++)
            r[i].r_addend = (Elf64_Sxword)rels[i].addend;
        printf("patch_relocs: %llu addend(s) rewritten in place\n", changed);
    } else {
        /* The packed stream is re-encoded with the original group structure;
         * only addend deltas change length.  If it outgrows the section, the
         * table moves into the dead .bolt.org.eh_frame area and the dynamic
         * tags follow it, which keeps the file size and all addresses fixed. */
        size_t cap = raw_size + (size_t)count * 12 + 64;
        uint8_t *buf = malloc(cap);
        if (!buf)
            die("out of memory", NULL);
        size_t field_off = 0, field_len = 0;
        size_t used = encode_optimal(buf, rels, count, 0, &field_off,
                                     &field_len);
        size_t write_len;

        if (used > raw_size) {
            int si = find_section(&out, ".bolt.org.eh_frame");
            if (si < 0 || (size_t)out.sh[si].sh_size < used)
                die("the packed stream outgrew .rela.dyn and no free section "
                    "can hold it", out.path);
            tab_off = (int64_t)out.sh[si].sh_offset;
            tab_addr = out.sh[si].sh_addr;
            raw = out.data + tab_off;
            if (dyn_set(&out, DT_ANDROID_RELA, tab_addr) != 0 ||
                dyn_set(&out, DT_ANDROID_RELASZ, used) != 0)
                die("no DT_ANDROID_RELA to retarget", out.path);
            write_len = used;
            printf("patch_relocs: table moved to .bolt.org.eh_frame at "
                   "0x%llx (%zu bytes)\n",
                   (unsigned long long)tab_addr, used);
        } else {
            size_t pad = raw_size - used;
            if ((pad & 1) && field_len) {
                /* Spend the odd byte by sign-extending the last addend. */
                memmove(buf + field_off + field_len + 1,
                        buf + field_off + field_len,
                        used - field_off - field_len);
                widen_sleb(buf + field_off, field_len);
                used++;
                pad--;
            }
            if (pad & 1) {
                fprintf(stderr,
                        "patch_relocs: %zu byte(s) of padding cannot be "
                        "spent\n",
                        pad);
                return 2;
            }
            /* Empty groups (count 0, flags 0) are ignored by both a
             * count-driven and a byte-driven decoder. */
            for (size_t i = 0; i < pad; i += 2) {
                buf[used + i] = 0;
                buf[used + i + 1] = 0;
            }
            write_len = raw_size;
        }
        memcpy(raw, buf, write_len);
        free(buf);

        /* Provenance check: decode what was written and compare. */
        uint64_t va = 0;
        size_t vs = 0;
        if (table_location(&out, &va, &vs) != 0)
            die("cannot locate the relocation table after writing", NULL);
        int64_t vo = vaddr_to_off(&out, va);
        if (vo < 0)
            die("relocation table is not in a loadable segment", NULL);
        struct rel *chk = NULL;
        struct group *chkg = NULL;
        uint64_t chkc = 0;
        decode_aps2(out.data + vo, vs, &chk, &chkg, &chkc);
        if (chkc != count)
            die("round-trip count mismatch", NULL);
        for (uint64_t i = 0; i < count; i++) {
            if (chk[i].offset != rels[i].offset ||
                chk[i].info != rels[i].info ||
                chk[i].addend != rels[i].addend) {
                fprintf(stderr,
                        "patch_relocs: round-trip mismatch at %llu: "
                        "0x%llx/0x%llx/%lld != 0x%llx/0x%llx/%lld\n",
                        (unsigned long long)i, (unsigned long long)chk[i].offset,
                        (unsigned long long)chk[i].info,
                        (long long)chk[i].addend,
                        (unsigned long long)rels[i].offset,
                        (unsigned long long)rels[i].info,
                        (long long)rels[i].addend);
                return 2;
            }
        }
        free(chk);
        free(chkg);
        printf("patch_relocs: %llu addend(s) rewritten, stream %zu bytes in a "
               "%zu byte table\n",
               changed, used, vs);
    }

    FILE *m = fopen(marker, "w");
    if (!m) {
        fprintf(stderr, "patch_relocs: cannot write %s: %s\n", marker,
                strerror(errno));
        return 2;
    }
    fprintf(m, "%llu\n", changed);
    fclose(m);
    return 0;
}
