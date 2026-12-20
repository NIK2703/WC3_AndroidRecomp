/* Minimal self-contained zlib codec. */
#include "zmini.h"

#include <stdlib.h>
#include <string.h>

/* ---------- adler32 ---------- */

static uint32_t adler32_calc(const uint8_t *p, size_t n)
{
    uint32_t a = 1, b = 0;
    while (n) {
        size_t chunk = n > 5552 ? 5552 : n;
        n -= chunk;
        while (chunk--) {
            a += *p++;
            b += a;
        }
        a %= 65521u;
        b %= 65521u;
    }
    return (b << 16) | a;
}

int wc3_zlib_compress(const uint8_t *src, size_t len, uint8_t **out,
                      size_t *outlen)
{
    size_t blocks = len ? (len + 65534) / 65535 : 1;
    size_t cap = 2 + blocks * 5 + len + 4;
    size_t pos = 0, off = 0;
    uint8_t *buf = malloc(cap);
    uint32_t ad;
    if (!buf) return -1;
    buf[pos++] = 0x78;
    buf[pos++] = 0x01;
    if (len == 0) {
        buf[pos++] = 0x01; /* BFINAL=1, BTYPE=00 */
        buf[pos++] = 0;
        buf[pos++] = 0;
        buf[pos++] = 0xff;
        buf[pos++] = 0xff;
    } else {
        while (off < len) {
            size_t n = len - off;
            int last;
            if (n > 65535) n = 65535;
            last = (off + n == len);
            buf[pos++] = last ? 0x01 : 0x00;
            buf[pos++] = (uint8_t)(n & 0xff);
            buf[pos++] = (uint8_t)((n >> 8) & 0xff);
            buf[pos++] = (uint8_t)((~n) & 0xff);
            buf[pos++] = (uint8_t)(((~n) >> 8) & 0xff);
            memcpy(buf + pos, src + off, n);
            pos += n;
            off += n;
        }
    }
    ad = adler32_calc(src, len);
    buf[pos++] = (uint8_t)(ad >> 24);
    buf[pos++] = (uint8_t)(ad >> 16);
    buf[pos++] = (uint8_t)(ad >> 8);
    buf[pos++] = (uint8_t)ad;
    *out = buf;
    *outlen = pos;
    return 0;
}

/* ---------- inflate ---------- */

typedef struct {
    const uint8_t *src;
    size_t len, pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *dst;
    size_t dlen, dcap, dmax;
    int err;
} zstate;

static int zbit(zstate *z)
{
    if (z->bitcnt == 0) {
        if (z->pos >= z->len) {
            z->err = 1;
            return 0;
        }
        z->bitbuf = z->src[z->pos++];
        z->bitcnt = 8;
    }
    {
        int b = (int)(z->bitbuf & 1);
        z->bitbuf >>= 1;
        z->bitcnt--;
        return b;
    }
}

static uint32_t zbits(zstate *z, int n)
{
    uint32_t v = 0;
    int i;
    for (i = 0; i < n; i++) v |= (uint32_t)zbit(z) << i;
    return v;
}

static int zput(zstate *z, uint8_t b)
{
    if (z->dmax && z->dlen >= z->dmax) {
        z->err = 1;
        return 0;
    }
    if (z->dlen == z->dcap) {
        size_t nc = z->dcap ? z->dcap * 2 : 4096;
        uint8_t *n;
        if (z->dmax && nc > z->dmax) nc = z->dmax;
        n = realloc(z->dst, nc);
        if (!n) {
            z->err = 1;
            return 0;
        }
        z->dst = n;
        z->dcap = nc;
    }
    z->dst[z->dlen++] = b;
    return 1;
}

typedef struct {
    int count[16];
    int first[16];
    int off[16];
    int maxlen;
    uint16_t *sym;
} zhuff;

static void zhuff_free(zhuff *h)
{
    free(h->sym);
    h->sym = NULL;
}

static int zhuff_build(zhuff *h, const int *lens, int n)
{
    int i, len, total = 0, base[16];
    memset(h, 0, sizeof *h);
    for (i = 0; i < n; i++) {
        if (lens[i] < 0 || lens[i] > 15) return -1;
        if (lens[i]) {
            h->count[lens[i]]++;
            if (lens[i] > h->maxlen) h->maxlen = lens[i];
        }
    }
    for (len = 1; len <= 15; len++) total += h->count[len];
    if (total == 0) return 0;
    /* check over-subscribed/under-subscribed */
    {
        int left = 1;
        for (len = 1; len <= 15; len++) {
            left <<= 1;
            left -= h->count[len];
            if (left < 0) return -1;
        }
    }
    base[1] = 0;
    for (len = 2; len <= 15; len++) {
        /* compute first code of each length (unused for decode) */
    }
    /* canonical: codes of length len start after all shorter codes */
    {
        int code = 0, idx = 0;
        for (len = 1; len <= 15; len++) {
            h->first[len] = code;
            h->off[len] = idx;
            code = (code + h->count[len]) << 1;
            idx += h->count[len];
        }
    }
    h->sym = malloc((size_t)(total ? total : 1) * sizeof *h->sym);
    if (!h->sym) return -1;
    {
        int fill[16];
        for (len = 1; len <= 15; len++) fill[len] = 0;
        for (i = 0; i < n; i++) {
            int l = lens[i];
            if (l) h->sym[h->off[l] + fill[l]++] = (uint16_t)i;
        }
    }
    (void)base;
    return 0;
}

static int zhuff_decode(zstate *z, const zhuff *h)
{
    int code = 0, len;
    for (len = 1; len <= h->maxlen; len++) {
        code = (code << 1) | zbit(z);
        if (z->err) return -1;
        if (h->count[len] && code - h->first[len] >= 0 &&
            code - h->first[len] < h->count[len])
            return h->sym[h->off[len] + (code - h->first[len])];
    }
    z->err = 1;
    return -1;
}

static int inflate_block(zstate *z, const zhuff *lit, const zhuff *dist)
{
    static const int lbase[29] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
        35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258
    };
    static const int lextra[29] = {
        0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
        3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0
    };
    static const int dbase[30] = {
        1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
        257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
        8193, 12289, 16385, 24577
    };
    static const int dextra[30] = {
        0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
        7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13
    };
    for (;;) {
        int sym = zhuff_decode(z, lit);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (!zput(z, (uint8_t)sym)) return -1;
        } else if (sym == 256) {
            return 0;
        } else {
            int len, dsym;
            unsigned length, distance;
            sym -= 257;
            if (sym >= 29) {
                z->err = 1;
                return -1;
            }
            length = (unsigned)lbase[sym] + zbits(z, lextra[sym]);
            dsym = zhuff_decode(z, dist);
            if (dsym < 0 || dsym >= 30) {
                z->err = 1;
                return -1;
            }
            distance = (unsigned)dbase[dsym] + zbits(z, dextra[dsym]);
            if (z->err || distance == 0 || distance > z->dlen) {
                z->err = 1;
                return -1;
            }
            for (len = 0; len < (int)length; len++) {
                uint8_t b = z->dst[z->dlen - distance];
                if (!zput(z, b)) return -1;
            }
        }
    }
}

static int inflate_fixed(zstate *z)
{
    int litlens[288], distlens[32], i;
    zhuff lit, dist;
    int rc;
    for (i = 0; i < 144; i++) litlens[i] = 8;
    for (; i < 256; i++) litlens[i] = 9;
    for (; i < 280; i++) litlens[i] = 7;
    for (; i < 288; i++) litlens[i] = 8;
    for (i = 0; i < 32; i++) distlens[i] = 5;
    if (zhuff_build(&lit, litlens, 288) != 0) return -1;
    if (zhuff_build(&dist, distlens, 32) != 0) {
        zhuff_free(&lit);
        return -1;
    }
    rc = inflate_block(z, &lit, &dist);
    zhuff_free(&lit);
    zhuff_free(&dist);
    return rc;
}

static int inflate_dynamic(zstate *z)
{
    static const int order[19] = {
        16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15
    };
    int hlit = (int)zbits(z, 5) + 257;
    int hdist = (int)zbits(z, 5) + 1;
    int hclen = (int)zbits(z, 4) + 4;
    int lens[288 + 32];
    int clens[19];
    zhuff code, lit, dist;
    int i, n = hlit + hdist, rc = -1;
    if (hlit > 286 || hdist > 30) {
        z->err = 1;
        return -1;
    }
    for (i = 0; i < 19; i++) clens[i] = 0;
    for (i = 0; i < hclen; i++) clens[order[i]] = (int)zbits(z, 3);
    if (z->err) return -1;
    if (zhuff_build(&code, clens, 19) != 0) return -1;
    i = 0;
    while (i < n) {
        int sym = zhuff_decode(z, &code);
        if (sym < 0) goto done;
        if (sym < 16) {
            lens[i++] = sym;
        } else {
            int rep, val = 0;
            if (sym == 16) {
                if (i == 0) goto done;
                val = lens[i - 1];
                rep = 3 + (int)zbits(z, 2);
            } else if (sym == 17) {
                rep = 3 + (int)zbits(z, 3);
            } else {
                rep = 11 + (int)zbits(z, 7);
            }
            if (z->err || i + rep > n) goto done;
            while (rep--) lens[i++] = val;
        }
    }
    if (lens[256] == 0) goto done;
    if (zhuff_build(&lit, lens, hlit) != 0) goto done;
    if (zhuff_build(&dist, lens + hlit, hdist) != 0) {
        zhuff_free(&lit);
        goto done;
    }
    rc = inflate_block(z, &lit, &dist);
    zhuff_free(&lit);
    zhuff_free(&dist);
done:
    zhuff_free(&code);
    return rc;
}

int wc3_zlib_decompress(const uint8_t *src, size_t len, size_t max_out,
                        uint8_t **out, size_t *outlen)
{
    zstate z;
    uint32_t got_ad, want_ad;
    int final;
    if (len < 6) return -1;
    if ((src[0] & 0x0f) != 8) return -1;
    if ((((unsigned)src[0] << 8) | src[1]) % 31 != 0) return -1;
    if (src[1] & 0x20) return -1; /* preset dictionary unsupported */
    memset(&z, 0, sizeof z);
    z.src = src;
    z.len = len;
    z.pos = 2;
    z.dmax = max_out;
    do {
        int bfinal = zbit(&z);
        int btype = (int)zbits(&z, 2);
        if (z.err) goto fail;
        if (btype == 0) {
            unsigned nlen, n;
            z.bitcnt = 0;
            if (z.pos + 4 > z.len) goto fail;
            n = (unsigned)z.src[z.pos] | ((unsigned)z.src[z.pos + 1] << 8);
            nlen = (unsigned)z.src[z.pos + 2] |
                   ((unsigned)z.src[z.pos + 3] << 8);
            z.pos += 4;
            if ((n ^ 0xffffu) != nlen) goto fail;
            if (z.pos + n > z.len) goto fail;
            while (n--) {
                if (!zput(&z, z.src[z.pos++])) goto fail;
            }
        } else if (btype == 1) {
            if (inflate_fixed(&z) != 0) goto fail;
        } else if (btype == 2) {
            if (inflate_dynamic(&z) != 0) goto fail;
        } else {
            goto fail;
        }
        if (z.err) goto fail;
        final = bfinal;
    } while (!final);
    /* discard remaining bits of the current byte, trailer follows */
    z.bitcnt = 0;
    if (z.pos + 4 > z.len) goto fail;
    want_ad = ((uint32_t)z.src[z.pos] << 24) |
              ((uint32_t)z.src[z.pos + 1] << 16) |
              ((uint32_t)z.src[z.pos + 2] << 8) |
              (uint32_t)z.src[z.pos + 3];
    got_ad = adler32_calc(z.dst, z.dlen);
    if (got_ad != want_ad) goto fail;
    if (!z.dst) {
        z.dst = malloc(1);
        if (!z.dst) return -1;
    }
    *out = z.dst;
    *outlen = z.dlen;
    return 0;
fail:
    free(z.dst);
    return -1;
}
