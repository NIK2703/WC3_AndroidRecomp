/* zip_tool.c - dependency-free ZIP extraction/verification for build scripts.
 *
 * Replaces the Python zipfile one-liners in the Android launchers:
 *
 *   zip_tool extract-all <zip> <dest-dir>
 *       Extract every entry (stored or deflate), CRC-checked, with the same
 *       path sanitising rules as zipfile.extractall().
 *
 *   zip_tool extract-hooks <zip> <out-dir>
 *       Extract lib/arm64-v8a/libmain_hook.so and libhook_impl.so flat into
 *       out-dir (APK or built APK hook seeding).
 *
 *   zip_tool verify-apk <apk> <expected-so-sha256>
 *       Require the four native libraries to be stored, verify the
 *       packaged .so matches the fresh native build and reject >8 MiB of
 *       unreferenced container padding.
 *
 *   zip_tool --self-test
 *
 * The inflater is the classic RFC 1951 puff algorithm (small, bounded, no
 * external zlib dependency on Termux, Linux or MSYS2).
 */
#include "sha256.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32) && !defined(WC3_FORCE_POSIX)
#include <direct.h>
#include <io.h>
#include <sys/stat.h>
#define ZT_MKDIR(p) _mkdir(p)
#define ZT_STAT _stat
#else
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#define ZT_MKDIR(p) mkdir((p), 0775)
#define ZT_STAT stat
#endif

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) {
        fprintf(stderr, "zip_tool: out of memory\n");
        exit(2);
    }
    return p;
}

static uint16_t rd16(const unsigned char *p)
{
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}

static uint32_t rd32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int mkdir_p(const char *path)
{
    char tmp[4096];
    size_t i, n = strlen(path);
    struct stat st;
    if (n == 0 || n >= sizeof tmp) return -1;
    memcpy(tmp, path, n + 1);
    for (i = 1; i <= n; i++) {
        if (i == n || tmp[i] == '/' || tmp[i] == '\\') {
            char saved = tmp[i];
            tmp[i] = 0;
            if (tmp[0]) {
                if (ZT_STAT(tmp, &st) != 0) {
                    if (ZT_MKDIR(tmp) != 0 && errno != EEXIST) return -1;
                } else if (!S_ISDIR(st.st_mode)) {
                    return -1;
                }
            }
            tmp[i] = saved;
        }
    }
    return 0;
}

static int read_at(FILE *f, uint64_t off, void *buf, size_t len)
{
    if (fseek(f, (long)off, SEEK_SET) != 0) return -1;
    return fread(buf, 1, len, f) == len ? 0 : -1;
}

typedef struct {
    char *name;
    uint16_t method;
    uint32_t crc;
    uint32_t csize;
    uint32_t usize;
    uint64_t local_off;
} zip_entry;

typedef struct {
    FILE *fp;
    zip_entry *entries;
    size_t count;
    uint64_t file_size;
} zip_archive;

static void zip_close(zip_archive *z)
{
    size_t i;
    for (i = 0; i < z->count; i++) free(z->entries[i].name);
    free(z->entries);
    if (z->fp) fclose(z->fp);
    memset(z, 0, sizeof *z);
}

static int zip_open(const char *path, zip_archive *z)
{
    FILE *f;
    unsigned char *tail = NULL;
    size_t tail_len, i;
    uint64_t size, eocd_pos;
    unsigned char eocd[22];
    int found = 0;
    memset(z, 0, sizeof *z);
    f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "zip_tool: cannot open %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return -1;
    }
    {
        long sz = ftell(f);
        if (sz < 22) {
            fprintf(stderr, "zip_tool: %s is too small to be a zip\n", path);
            fclose(f);
            return -1;
        }
        size = (uint64_t)sz;
    }
    z->fp = f;
    z->file_size = size;
    tail_len = size < 65557 ? (size_t)size : 65557;
    tail = xmalloc(tail_len);
    if (read_at(f, size - tail_len, tail, tail_len) != 0) {
        free(tail);
        zip_close(z);
        return -1;
    }
    for (i = tail_len; i >= 22; i--) {
        size_t pos = i - 22;
        if (tail[pos] == 0x50 && tail[pos + 1] == 0x4b &&
            tail[pos + 2] == 0x05 && tail[pos + 3] == 0x06) {
            /* The comment length must exactly reach EOF. */
            if (pos + 22 + rd16(tail + pos + 20) == tail_len) {
                memcpy(eocd, tail + pos, 22);
                eocd_pos = size - tail_len + pos;
                found = 1;
                break;
            }
        }
    }
    free(tail);
    if (!found) {
        fprintf(stderr, "zip_tool: %s: end-of-central-directory record not found\n",
                path);
        zip_close(z);
        return -1;
    }
    {
        uint16_t entries_disk = rd16(eocd + 8);
        uint16_t entries_total = rd16(eocd + 10);
        uint32_t cd_size = rd32(eocd + 12);
        uint32_t cd_off = rd32(eocd + 16);
        unsigned char *cd;
        size_t pos = 0;
        if (entries_disk != entries_total || entries_total == 0xFFFF ||
            cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu ||
            (uint64_t)cd_off + cd_size > size) {
            fprintf(stderr, "zip_tool: %s: unsupported or corrupt central directory\n",
                    path);
            zip_close(z);
            return -1;
        }
        (void)eocd_pos;
        cd = xmalloc(cd_size ? cd_size : 1);
        if (read_at(f, cd_off, cd, cd_size) != 0) {
            fprintf(stderr, "zip_tool: %s: cannot read central directory\n", path);
            free(cd);
            zip_close(z);
            return -1;
        }
        z->entries = xmalloc((entries_total ? entries_total : 1) *
                             sizeof *z->entries);
        z->count = entries_total;
        for (i = 0; i < entries_total; i++) {
            unsigned char *p;
            uint16_t nlen, elen, clen;
            if (pos + 46 > cd_size || memcmp(cd + pos, "PK\x01\x02", 4) != 0) {
                fprintf(stderr, "zip_tool: %s: bad central directory entry %zu\n",
                        path, i);
                free(cd);
                zip_close(z);
                return -1;
            }
            p = cd + pos;
            nlen = rd16(p + 28);
            elen = rd16(p + 30);
            clen = rd16(p + 32);
            if (pos + 46 + nlen + elen + clen > cd_size) {
                fprintf(stderr, "zip_tool: %s: truncated central directory\n", path);
                free(cd);
                zip_close(z);
                return -1;
            }
            z->entries[i].method = rd16(p + 10);
            z->entries[i].crc = rd32(p + 16);
            z->entries[i].csize = rd32(p + 20);
            z->entries[i].usize = rd32(p + 24);
            z->entries[i].local_off = rd32(p + 42);
            z->entries[i].name = xmalloc(nlen + 1);
            memcpy(z->entries[i].name, p + 46, nlen);
            z->entries[i].name[nlen] = 0;
            if (z->entries[i].csize == 0xFFFFFFFFu ||
                z->entries[i].usize == 0xFFFFFFFFu ||
                z->entries[i].local_off == 0xFFFFFFFFu) {
                fprintf(stderr, "zip_tool: %s: zip64 entries are not supported\n",
                        path);
                free(cd);
                zip_close(z);
                return -1;
            }
            pos += 46 + nlen + elen + clen;
        }
        free(cd);
    }
    return 0;
}

static const zip_entry *zip_find(const zip_archive *z, const char *name)
{
    size_t i;
    for (i = 0; i < z->count; i++)
        if (strcmp(z->entries[i].name, name) == 0) return &z->entries[i];
    return NULL;
}

/* ---------------- CRC32 ---------------- */

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void)
{
    uint32_t i;
    if (crc_ready) return;
    for (i = 0; i < 256; i++) {
        uint32_t c = i;
        int k;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
    crc_ready = 1;
}

static uint32_t crc32_buf(const unsigned char *data, size_t len)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;
    crc_init();
    for (i = 0; i < len; i++)
        c = crc_table[(c ^ data[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

/* ---------------- deflate (RFC 1951) ---------------- */

typedef struct {
    const unsigned char *in;
    size_t inlen, inpos;
    uint64_t bitbuf;
    int bitcnt;
    int error;
} bitreader;

static unsigned br_bits(bitreader *br, int need)
{
    unsigned val;
    while (br->bitcnt < need) {
        if (br->inpos >= br->inlen) {
            br->error = 1;
            return 0;
        }
        br->bitbuf |= (uint64_t)br->in[br->inpos++] << br->bitcnt;
        br->bitcnt += 8;
    }
    val = (unsigned)(br->bitbuf & ((1u << need) - 1u));
    br->bitbuf >>= need;
    br->bitcnt -= need;
    return val;
}

typedef struct {
    unsigned short *count;
    unsigned short *symbol;
} huffman;

static int huff_decode(bitreader *br, const huffman *h)
{
    int len, code = 0, first = 0, index = 0, count;
    for (len = 1; len <= 15; len++) {
        code |= (int)br_bits(br, 1);
        if (br->error) return -1;
        count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    br->error = 1;
    return -1;
}

static int huff_build(huffman *h, const unsigned char *lengths, int n)
{
    int i, left;
    h->count = xmalloc(16 * sizeof *h->count);
    memset(h->count, 0, 16 * sizeof *h->count);
    h->symbol = xmalloc((size_t)(n ? n : 1) * sizeof *h->symbol);
    for (i = 0; i < n; i++) {
        if (lengths[i] > 15) return -1;
        h->count[lengths[i]]++;
    }
    if (h->count[0] == n) return 0;
    left = 1;
    for (i = 1; i <= 15; i++) {
        left <<= 1;
        left -= h->count[i];
        if (left < 0) return -1;
    }
    {
        unsigned short offs[16];
        offs[1] = 0;
        for (i = 1; i < 15; i++) offs[i + 1] = offs[i] + h->count[i];
        for (i = 0; i < n; i++)
            if (lengths[i]) h->symbol[offs[lengths[i]]++] = (unsigned short)i;
    }
    return left;
}

static void huff_free(huffman *h)
{
    free(h->count);
    free(h->symbol);
    h->count = NULL;
    h->symbol = NULL;
}

static int inflate_raw(const unsigned char *in, size_t inlen, unsigned char *out,
                       size_t outlen, size_t *out_pos)
{
    static const unsigned short len_base[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const unsigned char len_extra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const unsigned short dist_base[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const unsigned char dist_extra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    static const unsigned char order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    bitreader br;
    size_t pos = 0;
    int last = 0;
    memset(&br, 0, sizeof br);
    br.in = in;
    br.inlen = inlen;
    while (!last) {
        int type;
        last = (int)br_bits(&br, 1);
        type = (int)br_bits(&br, 2);
        if (br.error) goto fail;
        if (type == 0) {
            unsigned len, nlen;
            /* discard remainder of byte */
            br.bitbuf = 0;
            br.bitcnt = 0;
            if (br.inpos + 4 > br.inlen) goto fail;
            len = (unsigned)br.in[br.inpos] | ((unsigned)br.in[br.inpos + 1] << 8);
            nlen = (unsigned)br.in[br.inpos + 2] |
                   ((unsigned)br.in[br.inpos + 3] << 8);
            br.inpos += 4;
            if ((len ^ 0xFFFFu) != nlen) goto fail;
            if (br.inpos + len > br.inlen || pos + len > outlen) goto fail;
            memcpy(out + pos, br.in + br.inpos, len);
            br.inpos += len;
            pos += len;
        } else if (type == 1 || type == 2) {
            huffman lit, dist;
            unsigned char lens[288 + 32];
            unsigned nlen_lit, ndist;
            int i;
            memset(&lit, 0, sizeof lit);
            memset(&dist, 0, sizeof dist);
            if (type == 1) {
                nlen_lit = 288;
                ndist = 32;
                for (i = 0; i < 144; i++) lens[i] = 8;
                for (; i < 256; i++) lens[i] = 9;
                for (; i < 280; i++) lens[i] = 7;
                for (; i < 288; i++) lens[i] = 8;
                for (i = 0; i < 32; i++) lens[288 + i] = 5;
            } else {
                unsigned nlit = br_bits(&br, 5) + 257;
                unsigned nd = br_bits(&br, 5) + 1;
                unsigned ncode = br_bits(&br, 4) + 4;
                unsigned char clens[19];
                huffman cl;
                unsigned idx = 0;
                unsigned total;
                int rc;
                memset(clens, 0, sizeof clens);
                if (br.error || nlit > 286 || nd > 30) goto fail;
                for (i = 0; i < (int)ncode; i++)
                    clens[order[i]] = (unsigned char)br_bits(&br, 3);
                if (br.error) goto fail;
                memset(&cl, 0, sizeof cl);
                rc = huff_build(&cl, clens, 19);
                if (rc < 0 || rc > 0) {
                    huff_free(&cl);
                    goto fail;
                }
                nlen_lit = nlit + nd;
                total = nlen_lit;
                while (idx < total) {
                    int sym = huff_decode(&br, &cl);
                    if (sym < 0) {
                        huff_free(&cl);
                        goto fail;
                    }
                    if (sym < 16) {
                        lens[idx++] = (unsigned char)sym;
                    } else {
                        int rep;
                        unsigned char val = 0;
                        if (sym == 16) {
                            if (idx == 0) {
                                huff_free(&cl);
                                goto fail;
                            }
                            val = lens[idx - 1];
                            rep = 3 + (int)br_bits(&br, 2);
                        } else if (sym == 17) {
                            rep = 3 + (int)br_bits(&br, 3);
                        } else {
                            rep = 11 + (int)br_bits(&br, 7);
                        }
                        if (br.error || idx + (unsigned)rep > total) {
                            huff_free(&cl);
                            goto fail;
                        }
                        while (rep--) lens[idx++] = val;
                    }
                }
                huff_free(&cl);
                if (lens[256] == 0) goto fail;
                nlen_lit = nlit;
                ndist = nd;
            }
            if (huff_build(&lit, lens, (int)nlen_lit) < 0 ||
                huff_build(&dist, lens + nlen_lit, (int)ndist) < 0) {
                huff_free(&lit);
                huff_free(&dist);
                goto fail;
            }
            for (;;) {
                int sym = huff_decode(&br, &lit);
                if (sym < 0) {
                    huff_free(&lit);
                    huff_free(&dist);
                    goto fail;
                }
                if (sym < 256) {
                    if (pos >= outlen) {
                        huff_free(&lit);
                        huff_free(&dist);
                        goto fail;
                    }
                    out[pos++] = (unsigned char)sym;
                } else if (sym == 256) {
                    break;
                } else {
                    int li = sym - 257;
                    int di;
                    unsigned length, distance;
                    if (li >= 29) {
                        huff_free(&lit);
                        huff_free(&dist);
                        goto fail;
                    }
                    length = len_base[li] +
                             (len_extra[li] ? br_bits(&br, len_extra[li]) : 0);
                    di = huff_decode(&br, &dist);
                    if (di < 0 || di >= 30) {
                        huff_free(&lit);
                        huff_free(&dist);
                        goto fail;
                    }
                    distance = dist_base[di] +
                               (dist_extra[di] ? br_bits(&br, dist_extra[di]) : 0);
                    if (br.error || distance == 0 || pos < distance ||
                        pos + length > outlen) {
                        huff_free(&lit);
                        huff_free(&dist);
                        goto fail;
                    }
                    while (length--) {
                        out[pos] = out[pos - distance];
                        pos++;
                    }
                }
            }
            huff_free(&lit);
            huff_free(&dist);
        } else {
            goto fail;
        }
    }
    *out_pos = pos;
    return 0;
fail:
    return -1;
}

/* Read one entry's decompressed bytes.  Caller frees *out. */
static int zip_read(const zip_archive *z, const zip_entry *e,
                    unsigned char **out, size_t *outlen)
{
    unsigned char hdr[30];
    unsigned char *comp = NULL, *data = NULL;
    uint16_t nlen, elen;
    uint64_t data_off;
    size_t got = 0;

    if (read_at(z->fp, e->local_off, hdr, 30) != 0 ||
        memcmp(hdr, "PK\x03\x04", 4) != 0) {
        fprintf(stderr, "zip_tool: bad local header for %s\n", e->name);
        return -1;
    }
    nlen = rd16(hdr + 26);
    elen = rd16(hdr + 28);
    data_off = e->local_off + 30 + nlen + elen;
    if (data_off + e->csize > z->file_size) {
        fprintf(stderr, "zip_tool: entry %s extends past end of archive\n", e->name);
        return -1;
    }
    comp = xmalloc(e->csize ? e->csize : 1);
    if (e->csize && read_at(z->fp, data_off, comp, e->csize) != 0) {
        fprintf(stderr, "zip_tool: cannot read %s\n", e->name);
        free(comp);
        return -1;
    }
    if (e->method == 0) {
        if (e->csize != e->usize) {
            fprintf(stderr, "zip_tool: stored entry %s has mismatched sizes\n",
                    e->name);
            free(comp);
            return -1;
        }
        data = comp;
        comp = NULL;
        got = e->usize;
    } else if (e->method == 8) {
        data = xmalloc(e->usize ? e->usize : 1);
        if (inflate_raw(comp, e->csize, data, e->usize, &got) != 0 ||
            got != e->usize) {
            fprintf(stderr, "zip_tool: cannot inflate %s\n", e->name);
            free(comp);
            free(data);
            return -1;
        }
        free(comp);
    } else {
        fprintf(stderr, "zip_tool: unsupported compression method %u for %s\n",
                e->method, e->name);
        free(comp);
        return -1;
    }
    if (crc32_buf(data, got) != e->crc) {
        fprintf(stderr, "zip_tool: CRC mismatch for %s\n", e->name);
        free(data);
        return -1;
    }
    *out = data;
    *outlen = got;
    return 0;
}

static int write_whole(const char *path, const unsigned char *data, size_t len)
{
    FILE *f = fopen(path, "wb");
    if (!f) {
        fprintf(stderr, "zip_tool: cannot write %s: %s\n", path, strerror(errno));
        return -1;
    }
    if (len && fwrite(data, 1, len, f) != len) {
        fclose(f);
        fprintf(stderr, "zip_tool: cannot write %s\n", path);
        return -1;
    }
    if (fclose(f) != 0) return -1;
    return 0;
}

/* Normalise an archive member name into a safe relative extraction path. */
static int sanitize_entry_name(const char *name, char *out, size_t outcap)
{
    size_t o = 0;
    const char *p = name;
    if (!*p) return -1;
    while (*p) {
        const char *seg;
        size_t slen;
        while (*p == '/') p++;
        if (!*p) break;
        seg = p;
        while (*p && *p != '/') p++;
        slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') return -1;
        if (o && o + 1 < outcap) out[o++] = '/';
        if (o + slen >= outcap) return -1;
        memcpy(out + o, seg, slen);
        o += slen;
    }
    if (o == 0) return -1;
    out[o] = 0;
    /* Keep trailing slash for directories. */
    if (name[strlen(name) - 1] == '/' && o + 1 < outcap) {
        out[o] = '/';
        out[o + 1] = 0;
    }
    return 0;
}

static int cmd_extract_all(const char *zip, const char *dest)
{
    zip_archive z;
    size_t i;
    int rc = 0;
    if (zip_open(zip, &z) != 0) return 1;
    if (mkdir_p(dest) != 0) {
        fprintf(stderr, "zip_tool: cannot create %s: %s\n", dest, strerror(errno));
        zip_close(&z);
        return 1;
    }
    for (i = 0; i < z.count; i++) {
        const zip_entry *e = &z.entries[i];
        char rel[4096], full[8192];
        size_t namelen = strlen(e->name);
        if (namelen && e->name[namelen - 1] == '/') {
            if (sanitize_entry_name(e->name, rel, sizeof rel) == 0 &&
                snprintf(full, sizeof full, "%s/%s", dest, rel) < (int)sizeof full &&
                mkdir_p(full) != 0) {
                fprintf(stderr, "zip_tool: cannot create %s\n", full);
                rc = 1;
                break;
            }
            continue;
        }
        if (sanitize_entry_name(e->name, rel, sizeof rel) != 0) {
            fprintf(stderr, "zip_tool: unsafe entry name %s\n", e->name);
            rc = 1;
            break;
        }
        if (snprintf(full, sizeof full, "%s/%s", dest, rel) >= (int)sizeof full) {
            rc = 1;
            break;
        }
        {
            char *slash = strrchr(full, '/');
            if (slash) {
                *slash = 0;
                if (mkdir_p(full) != 0) {
                    fprintf(stderr, "zip_tool: cannot create %s\n", full);
                    rc = 1;
                    break;
                }
                *slash = '/';
            }
        }
        {
            unsigned char *data = NULL;
            size_t len = 0;
            if (zip_read(&z, e, &data, &len) != 0 ||
                write_whole(full, data, len) != 0) {
                free(data);
                rc = 1;
                break;
            }
            free(data);
        }
    }
    zip_close(&z);
    return rc;
}

static int extract_named(const zip_archive *z, const char *entry,
                         const char *dest_dir, const char *basename)
{
    const zip_entry *e = zip_find(z, entry);
    unsigned char *data = NULL;
    size_t len = 0;
    char full[8192];
    int rc;
    if (!e) {
        fprintf(stderr, "zip_tool: archive lacks %s\n", entry);
        return -1;
    }
    if (zip_read(z, e, &data, &len) != 0) return -1;
    if (snprintf(full, sizeof full, "%s/%s", dest_dir, basename) >=
        (int)sizeof full) {
        free(data);
        return -1;
    }
    rc = write_whole(full, data, len);
    free(data);
    return rc;
}

static int cmd_extract_hooks(const char *zip, const char *outdir)
{
    zip_archive z;
    int rc = 1;
    if (zip_open(zip, &z) != 0) return 1;
    if (mkdir_p(outdir) != 0) {
        fprintf(stderr, "zip_tool: cannot create %s: %s\n", outdir,
                strerror(errno));
        zip_close(&z);
        return 1;
    }
    if (extract_named(&z, "lib/arm64-v8a/libmain_hook.so", outdir,
                      "libmain_hook.so") == 0 &&
        extract_named(&z, "lib/arm64-v8a/libhook_impl.so", outdir,
                      "libhook_impl.so") == 0)
        rc = 0;
    zip_close(&z);
    return rc;
}

static int cmd_verify_apk(const char *apk, const char *so_hash)
{
    static const char *required[] = {
        "lib/arm64-v8a/libwc3gameactivity.so",
        "lib/arm64-v8a/libc++_shared.so",
        "lib/arm64-v8a/libmain_hook.so",
        "lib/arm64-v8a/libhook_impl.so"
    };
    zip_archive z;
    size_t i;
    uint64_t live = 0;
    int rc = 0;
    if (zip_open(apk, &z) != 0) return 1;
    for (i = 0; i < 4; i++) {
        const zip_entry *e = zip_find(&z, required[i]);
        if (!e) {
            fprintf(stderr, "[apk] APK lacks %s\n", required[i]);
            rc = 1;
            break;
        }
        if (e->method != 0) {
            fprintf(stderr, "[apk] %s is compressed; extractNativeLibs=false needs stored\n",
                    required[i]);
            rc = 1;
            break;
        }
        printf("[apk] lib     %s (%u bytes, stored)\n", required[i], e->usize);
        if (i == 0) {
            unsigned char *data = NULL;
            size_t len = 0;
            if (zip_read(&z, e, &data, &len) != 0) {
                rc = 1;
                break;
            }
            {
                unsigned char digest[32];
                char hex[65];
                sha256_ctx ctx;
                sha256_init(&ctx);
                sha256_update(&ctx, data, len);
                sha256_final(&ctx, digest);
                sha256_hex(digest, hex);
                free(data);
                if (strcmp(hex, so_hash) != 0) {
                    fprintf(stderr,
                            "[apk] packaged .so does not match the native build\n");
                    rc = 1;
                    break;
                }
            }
        }
    }
    if (rc == 0) {
        uint64_t container = z.file_size;
        uint64_t total_csize = 0;
        for (i = 0; i < z.count; i++) {
            total_csize += z.entries[i].csize;
            live += z.entries[i].csize;
        }
        printf("[apk] zip     live=%llu container=%llu overhead=%lld\n",
               (unsigned long long)live, (unsigned long long)container,
               (long long)(container - live));
        (void)total_csize;
        if (container > live && container - live > 8ull * 1024ull * 1024ull) {
            fprintf(stderr,
                    "[apk] APK contains unreferenced padding; stale package rejected\n");
            rc = 1;
        }
    }
    zip_close(&z);
    return rc;
}

static int self_test(void)
{
    /* Build a tiny stored + deflate archive in memory by hand?  We test the
     * inflater against a fixed raw deflate stream of "hello hello hello\n"
     * generated from zlib level 6 (fixed Huffman block) and the CRC32. */
    static const unsigned char deflated[] = {
        0xcb, 0x48, 0xcd, 0xc9, 0xc9, 0x57, 0xc8, 0x40, 0x90, 0x5c, 0x00
    };
    const char *want = "hello hello hello\n";
    char out[64];
    size_t got = 0;
    if (inflate_raw(deflated, sizeof deflated, (unsigned char *)out, sizeof out, &got) != 0 ||
        got != strlen(want) || memcmp(out, want, got) != 0 ||
        crc32_buf((const unsigned char *)out, got) != 0xdf8a7c3b) {
        fprintf(stderr, "zip_tool self-test: inflate/crc mismatch\n");
        return 1;
    }
    if (sanitize_entry_name("a/../b", out, sizeof out) == 0 ||
        sanitize_entry_name("/ok/./x", out, sizeof out) != 0 ||
        strcmp(out, "ok/x") != 0) {
        fprintf(stderr, "zip_tool self-test: name sanitising failed\n");
        return 1;
    }
    printf("zip_tool self-test: ok\n");
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--self-test") == 0) return self_test();
    if (argc == 4 && strcmp(argv[1], "extract-all") == 0)
        return cmd_extract_all(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "extract-hooks") == 0)
        return cmd_extract_hooks(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "verify-apk") == 0)
        return cmd_verify_apk(argv[2], argv[3]);
    fprintf(stderr,
            "usage: zip_tool extract-all <zip> <dir>\n"
            "       zip_tool extract-hooks <zip> <dir>\n"
            "       zip_tool verify-apk <apk> <so-sha256>\n"
            "       zip_tool --self-test\n");
    return 2;
}
