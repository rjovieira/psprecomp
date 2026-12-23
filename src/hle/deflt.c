/* psprecomp -- sceDeflt: the firmware's zlib decompressor.
 *
 * Games keep their assets compressed and ask the firmware to unpack them.
 * Unimplemented, sceZlibDecompress "succeeded" with nothing written, and
 * Bomberman (ULES00469) loaded every asset empty and drew a black screen.
 *
 * The inflater is written here from RFC 1951 (deflate) and RFC 1950 (the zlib
 * wrapper) so the runtime stays dependency-free and MIT: canonical Huffman
 * decoding one bit at a time, which is slow per symbol but small, and asset
 * loading is not the hot path. */

#include "psprecomp/hle.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t src, inpos, inlen;   /* guest input, read a byte at a time */
    uint32_t bitbuf, bitcnt;
    uint8_t *out;
    uint32_t outpos, outcap;
    int err;
} inflater;

static uint32_t bits(inflater *s, uint32_t n) {
    uint32_t v = s->bitbuf;
    while (s->bitcnt < n) {
        if (s->inpos >= s->inlen) { s->err = 1; return 0; }
        v |= (uint32_t)psp_read8(s->src + s->inpos++) << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = v >> n;
    s->bitcnt -= n;
    return v & ((1u << n) - 1);
}

/* Canonical Huffman: how many codes of each length, and the symbols in code
 * order. */
typedef struct { uint16_t count[16], sym[288]; } huffman;

static int build(huffman *h, const uint8_t *len, int n) {
    uint16_t offs[16];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    h->count[0] = 0;
    int left = 1;                                  /* codes still unassigned */
    for (int l = 1; l < 16; l++) {
        left = (left << 1) - h->count[l];
        if (left < 0) return -1;                   /* over-subscribed */
    }
    offs[1] = 0;
    for (int l = 1; l < 15; l++) offs[l + 1] = (uint16_t)(offs[l] + h->count[l]);
    for (int i = 0; i < n; i++) if (len[i]) h->sym[offs[len[i]]++] = (uint16_t)i;
    return 0;
}

static int decode(inflater *s, const huffman *h) {
    int code = 0, first = 0, index = 0;
    for (int l = 1; l < 16; l++) {
        code |= (int)bits(s, 1);
        const int count = h->count[l];
        if (code - first < count) return h->sym[index + code - first];
        index += count;
        first = (first + count) << 1;
        code <<= 1;
    }
    s->err = 1;                                    /* no such code */
    return 0;
}

static const uint16_t LBASE[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                    35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const uint8_t  LEXT[29]  = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                                    3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const uint16_t DBASE[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193,
                                    257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145,
                                    8193, 12289, 16385, 24577 };
static const uint8_t  DEXT[30]  = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6,
                                    7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(inflater *s, const huffman *lit, const huffman *dist) {
    for (;;) {
        int sym = decode(s, lit);
        if (s->err) return -1;
        if (sym < 256) {
            if (s->outpos >= s->outcap) return -1;
            s->out[s->outpos++] = (uint8_t)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -1;
            const uint32_t len = LBASE[sym] + bits(s, LEXT[sym]);
            const int d = decode(s, dist);
            if (s->err || d >= 30) return -1;
            const uint32_t back = DBASE[d] + bits(s, DEXT[d]);
            if (s->err || back > s->outpos || len > s->outcap - s->outpos) return -1;
            for (uint32_t i = 0; i < len; i++, s->outpos++)   /* may overlap itself */
                s->out[s->outpos] = s->out[s->outpos - back];
        }
    }
}

static int block_stored(inflater *s) {
    s->bitbuf = s->bitcnt = 0;                     /* to the byte boundary */
    if (s->inlen - s->inpos < 4) return -1;
    const uint32_t len = psp_read8(s->src + s->inpos) | (uint32_t)psp_read8(s->src + s->inpos + 1) << 8;
    const uint32_t nlen = psp_read8(s->src + s->inpos + 2) | (uint32_t)psp_read8(s->src + s->inpos + 3) << 8;
    s->inpos += 4;
    if ((len ^ 0xFFFFu) != nlen || len > s->inlen - s->inpos || len > s->outcap - s->outpos) return -1;
    psp_mem_read_block(s->out + s->outpos, s->src + s->inpos, len);
    s->inpos += len;
    s->outpos += len;
    return 0;
}

static int block_fixed(inflater *s) {
    static huffman lit, dist;
    static int built;
    if (!built) {
        uint8_t l[288];
        memset(l, 8, 144); memset(l + 144, 9, 112); memset(l + 256, 7, 24); memset(l + 280, 8, 8);
        build(&lit, l, 288);
        memset(l, 5, 30);
        build(&dist, l, 30);
        built = 1;
    }
    return codes(s, &lit, &dist);
}

static int block_dynamic(inflater *s) {
    static const uint8_t ORDER[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    const int nlit = (int)bits(s, 5) + 257, ndist = (int)bits(s, 5) + 1, nclen = (int)bits(s, 4) + 4;
    if (s->err || nlit > 286 || ndist > 30) return -1;
    uint8_t len[320] = {0};
    huffman lit, dist;
    for (int i = 0; i < nclen; i++) len[ORDER[i]] = (uint8_t)bits(s, 3);
    if (build(&lit, len, 19) != 0) return -1;      /* the code-length code */
    for (int i = 0; i < nlit + ndist;) {
        const int sym = decode(s, &lit);
        if (s->err) return -1;
        if (sym < 16) { len[i++] = (uint8_t)sym; continue; }
        uint8_t v = 0;
        int rep;
        if (sym == 16) { if (i == 0) return -1; v = len[i - 1]; rep = 3 + (int)bits(s, 2); }
        else if (sym == 17) rep = 3 + (int)bits(s, 3);
        else rep = 11 + (int)bits(s, 7);
        if (i + rep > nlit + ndist) return -1;
        while (rep--) len[i++] = v;
    }
    if (len[256] == 0) return -1;                  /* no end-of-block code */
    if (build(&lit, len, nlit) != 0 || build(&dist, len + nlit, ndist) != 0) return -1;
    return codes(s, &lit, &dist);
}

static int inflate(inflater *s) {
    int last;
    do {
        last = (int)bits(s, 1);
        const uint32_t type = bits(s, 2);
        if (s->err) return -1;
        const int r = type == 0 ? block_stored(s) : type == 1 ? block_fixed(s)
                    : type == 2 ? block_dynamic(s) : -1;
        if (r != 0) return -1;
    } while (!last);
    return 0;
}

static uint32_t adler32(const uint8_t *p, uint32_t n) {
    uint32_t a = 1, b = 0;
    for (uint32_t i = 0; i < n; i++) { a = (a + p[i]) % 65521u; b = (b + a) % 65521u; }
    return b << 16 | a;
}

/* (out, outlen, in, u32 *adler): the decompressed size, or an error. The
 * input length is not passed, so the stream's own end bounds the read. */
static void hle_ZlibDecompress(void) {
    const uint32_t dst = psp_arg(0), cap = psp_arg(1), src = psp_arg(2), sum = psp_arg(3);
    inflater s = { .src = src, .inpos = 2, .inlen = 0xFFFFFFFFu - src, .outcap = cap };
    const uint8_t cmf = psp_read8(src), flg = psp_read8(src + 1);
    if ((cmf & 0x0F) != 8 || (cmf * 256u + flg) % 31u || (flg & 0x20)) {
        psp_ret(SCE_KERNEL_ERROR_ERROR);           /* not zlib, or wants a dictionary */
        return;
    }
    s.out = (uint8_t *)malloc(cap ? cap : 1);
    if (!s.out || inflate(&s) != 0) { free(s.out); psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    /* The Adler-32 trailer follows on the next byte boundary, big-endian. */
    const uint32_t at = s.inpos;
    const uint32_t want = (uint32_t)psp_read8(src + at) << 24 | (uint32_t)psp_read8(src + at + 1) << 16 |
                          (uint32_t)psp_read8(src + at + 2) << 8 | psp_read8(src + at + 3);
    const uint32_t got = adler32(s.out, s.outpos);
    if (got != want) { free(s.out); psp_ret(SCE_KERNEL_ERROR_ERROR); return; }
    psp_mem_write_block(dst, s.out, s.outpos);
    if (sum) psp_write32(sum, got);
    free(s.out);
    psp_ret(s.outpos);
}

void psp_deflt_register(void) {
    psp_hle_register(0xA9E4FB28, "sceDeflt", "sceZlibDecompress", hle_ZlibDecompress);
}
