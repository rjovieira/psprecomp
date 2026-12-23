/* psprecomp -- sceAtrac3plus.
 *
 * A game hands the firmware a RIFF/WAVE file of ATRAC3 or ATRAC3plus frames
 * and asks for PCM a frame at a time. The header is parsed for the codec,
 * sample count, frame size and loop points; decoding advances through the
 * track, loops as many times as asked and reports the end.
 *
 * The codec itself is the frontend's: psprecomp has no ATRAC decoder, and
 * psp_atrac_set_codec() plugs one in. Without one every frame is silence,
 * and a game whose music thread finds the track it expects keeps running.
 *
 * Sample positions are the file's own: the fact chunk's second word is where
 * the audible track starts (the codec's delay), and the smpl loop points
 * count from the first sample of the first frame, not from that start. Each
 * decode stops at a frame boundary, so the first returns only the tail of the
 * frame holding the start, as does the first after a loop.
 *
 * Every track is reported as entirely in memory (GetRemainFrame -1,
 * GetStreamDataInfo asks for nothing): streaming is not implemented. */

#include "psprecomp/hle.h"
#include "psprecomp/mem.h"

#include <string.h>

#define MAX_ATRAC 6
#define MAX_FRAME 2048

#define ATRAC_ERR_BAD_ID       0x80630005u
#define ATRAC_ERR_UNKNOWN_FMT  0x80630006u
#define ATRAC_ERR_NO_ID        0x80630003u
#define ATRAC_ERR_ALL_DECODED  0x80630024u
#define ATRAC_ALL_IN_MEMORY    0xFFFFFFFFu   /* GetRemainFrame's -1 */

typedef struct {
    int      used;
    uint32_t channels;
    uint32_t frame_samples;   /* 1024 for ATRAC3, 2048 for ATRAC3plus */
    uint32_t block;           /* bytes per frame */
    uint32_t data, data_len;  /* guest address of the first frame, and the bytes there */
    uint32_t first, end;      /* first audible sample, last sample (inclusive) */
    uint32_t loop_start, loop_end;
    int      has_loop;
    int32_t  loop_num;        /* -1: for ever */
    uint32_t pos;             /* next sample to decode */
    void    *dec;             /* the codec's, or NULL */
    int64_t  decoded;         /* the frame dec decoded last, -1 for none */
} atrac;

static atrac g_atrac[MAX_ATRAC];
static const psp_atrac_codec *g_codec;

void psp_atrac_set_codec(const psp_atrac_codec *codec) { g_codec = codec; }

static uint32_t rd16(uint32_t a) { return psp_read8(a) | (uint32_t)psp_read8(a + 1) << 8; }
static uint32_t rd32(uint32_t a) { return rd16(a) | rd16(a + 2) << 16; }

/* The RIFF chunks that matter: fmt (codec, channels, block size, and for
 * ATRAC3 its extra bytes), fact (sample count and start), smpl (the loop) and
 * data. 0 on success, with the codec opened. */
static int parse(atrac *t, uint32_t buf, uint32_t size) {
    if (size < 12 || rd32(buf) != 0x46464952u || rd32(buf + 8) != 0x45564157u) return -1;   /* RIFF WAVE */
    uint32_t codec = 0, fact = 0, extra_len = 0;
    uint8_t extra[32];
    for (uint32_t at = 12; at + 8 <= size;) {
        const uint32_t id = rd32(buf + at), len = rd32(buf + at + 4), body = buf + at + 8;
        if (id == 0x20746D66u && len >= 14) {                     /* "fmt " */
            codec = rd16(body);
            t->channels = rd16(body + 2);
            t->block = rd16(body + 12);
            if (len >= 18) {
                extra_len = rd16(body + 16);
                if (extra_len > sizeof extra || 18 + extra_len > len) extra_len = 0;
                for (uint32_t i = 0; i < extra_len; i++) extra[i] = psp_read8(body + 18 + i);
            }
        } else if (id == 0x74636166u && len >= 4) {               /* "fact" */
            fact = rd32(body);
            if (len >= 8) t->first = rd32(body + 4);
        } else if (id == 0x6C706D73u && len >= 36 + 24 && rd32(body + 28)) {   /* "smpl" */
            t->loop_start = rd32(body + 36 + 8);
            t->loop_end = rd32(body + 36 + 12);
            t->has_loop = 1;
        } else if (id == 0x61746164u) {                           /* "data" */
            t->data = body;
            t->data_len = len <= size - (at + 8) ? len : size - (at + 8);
            break;
        }
        at += 8 + ((len + 1) & ~1u);
    }
    if (codec == 0x0270) t->frame_samples = 1024;                 /* ATRAC3 */
    else if (codec == 0xFFFE) t->frame_samples = 2048;            /* ATRAC3plus, as WAVE_FORMAT_EXTENSIBLE */
    else return -1;
    if (!t->data || !t->block) return -1;
    if (t->channels < 1 || t->channels > 2) t->channels = 2;
    const uint32_t in_file = t->data_len / t->block * t->frame_samples;
    const uint32_t total = fact ? fact : in_file - t->first;
    t->end = t->first + (total ? total - 1 : 0);
    if (t->has_loop && (t->loop_end > t->end || t->loop_start > t->loop_end || t->loop_start < t->first))
        t->has_loop = 0;
    t->pos = t->first;
    t->decoded = -1;
    t->dec = g_codec ? g_codec->open(codec, t->channels, t->block, extra, extra_len) : NULL;
    return 0;
}

/* Frame f, as frame_samples x channels s16 in pcm. A codec decodes each frame
 * on top of the one before (the transform overlaps), so a jump decodes the
 * frame ahead of f first, and that output is dropped. */
static void decode_frame(atrac *t, uint32_t f, int16_t *pcm) {
    memset(pcm, 0, (size_t)t->frame_samples * t->channels * 2);
    if (!t->dec || (uint64_t)(f + 1) * t->block > t->data_len) return;
    uint8_t block[4096];
    const uint32_t len = t->block < sizeof block ? t->block : sizeof block;
    if (t->decoded != (int64_t)f - 1) {
        g_codec->reset(t->dec);
        if (f > 0 && psp_mem_read_block(block, t->data + (f - 1) * t->block, len) == 0)
            g_codec->decode(t->dec, block, len, pcm);
        memset(pcm, 0, (size_t)t->frame_samples * t->channels * 2);
    }
    t->decoded = f;
    if (psp_mem_read_block(block, t->data + f * t->block, len) == 0 &&
        g_codec->decode(t->dec, block, len, pcm) != 0)
        memset(pcm, 0, (size_t)t->frame_samples * t->channels * 2);
}

static atrac *get(uint32_t id) { return id < MAX_ATRAC && g_atrac[id].used ? &g_atrac[id] : NULL; }

static void release(atrac *t) {
    if (t->dec) g_codec->close(t->dec);
    memset(t, 0, sizeof *t);
}

static void set_data(uint32_t buf, uint32_t size) {
    int id = -1;
    for (int i = 0; i < MAX_ATRAC && id < 0; i++) if (!g_atrac[i].used) id = i;
    if (id < 0) { psp_ret(ATRAC_ERR_NO_ID); return; }
    atrac t = { .used = 1 };
    if (parse(&t, buf, size) != 0) { release(&t); psp_ret(ATRAC_ERR_UNKNOWN_FMT); return; }
    g_atrac[id] = t;
    psp_ret((uint32_t)id);
}

/* (buf, size) and (buf, readsize, bufsize): what has been read is what there is. */
static void hle_SetDataAndGetID(void)           { set_data(psp_arg(0), psp_arg(1)); }
static void hle_SetHalfwayBufferAndGetID(void)  { set_data(psp_arg(0), psp_arg(1)); }

static void hle_ReleaseAtracID(void) {
    atrac *t = get(psp_arg(0));
    if (!t) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    release(t);
    psp_ret(0);
}

/* (id, s16 *out, int *samples, int *end, int *remainFrame) */
static void hle_DecodeData(void) {
    atrac *t = get(psp_arg(0));
    const uint32_t out = psp_arg(1), nout = psp_arg(2), end = psp_arg(3), remain = psp_arg(4);
    if (!t) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (t->pos > t->end) {
        if (nout) psp_write32(nout, 0);
        if (end) psp_write32(end, 1);
        psp_ret(ATRAC_ERR_ALL_DECODED);
        return;
    }
    const uint32_t stop = t->has_loop && t->loop_num != 0 ? t->loop_end : t->end;
    const uint32_t off = t->pos % t->frame_samples;
    uint32_t n = t->frame_samples - off;
    if (t->pos + n > stop + 1) n = stop + 1 - t->pos;
    if (out) {
        static int16_t pcm[MAX_FRAME * 2];
        decode_frame(t, t->pos / t->frame_samples, pcm);
        psp_mem_write_block(out, pcm + off * t->channels, n * t->channels * 2);
    }
    t->pos += n;
    int done = 0;
    if (t->pos > stop) {
        if (t->has_loop && t->loop_num != 0) {
            if (t->loop_num > 0) t->loop_num--;
            t->pos = t->loop_start;
        } else {
            done = 1;
        }
    }
    if (nout) psp_write32(nout, n);
    if (end) psp_write32(end, (uint32_t)done);
    if (remain) psp_write32(remain, ATRAC_ALL_IN_MEMORY);
    psp_ret(0);
}

static void hle_GetRemainFrame(void) {
    if (!get(psp_arg(0))) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (psp_arg(1)) psp_write32(psp_arg(1), ATRAC_ALL_IN_MEMORY);
    psp_ret(0);
}

/* (id, u8 **write, u32 *writable, u32 *readOffset): nothing more is wanted. */
static void hle_GetStreamDataInfo(void) {
    if (!get(psp_arg(0))) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (psp_arg(1)) psp_write32(psp_arg(1), 0);
    if (psp_arg(2)) psp_write32(psp_arg(2), 0);
    if (psp_arg(3)) psp_write32(psp_arg(3), 0);
    psp_ret(0);
}

static void hle_AddStreamData(void) {
    psp_ret(get(psp_arg(0)) ? 0 : ATRAC_ERR_BAD_ID);
}

/* (id, int *endSample, int *loopStart, int *loopEnd), counted from the first
 * audible sample; -1 for no loop. */
static void hle_GetSoundSample(void) {
    atrac *t = get(psp_arg(0));
    if (!t) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (psp_arg(1)) psp_write32(psp_arg(1), t->end - t->first);
    if (psp_arg(2)) psp_write32(psp_arg(2), t->has_loop ? t->loop_start - t->first : 0xFFFFFFFFu);
    if (psp_arg(3)) psp_write32(psp_arg(3), t->has_loop ? t->loop_end - t->first : 0xFFFFFFFFu);
    psp_ret(0);
}

static void hle_SetLoopNum(void) {
    atrac *t = get(psp_arg(0));
    if (!t) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    t->loop_num = (int32_t)psp_arg(1);
    psp_ret(0);
}

/* (id, int *loopNum, u32 *loopStatus) */
static void hle_GetLoopStatus(void) {
    atrac *t = get(psp_arg(0));
    if (!t) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (psp_arg(1)) psp_write32(psp_arg(1), (uint32_t)t->loop_num);
    if (psp_arg(2)) psp_write32(psp_arg(2), t->has_loop ? 1u : 0u);
    psp_ret(0);
}

static void hle_GetInternalErrorInfo(void) {
    if (!get(psp_arg(0))) { psp_ret(ATRAC_ERR_BAD_ID); return; }
    if (psp_arg(1)) psp_write32(psp_arg(1), 0);
    psp_ret(0);
}

void psp_atrac_reset(void) {
    for (int i = 0; i < MAX_ATRAC; i++) if (g_atrac[i].used) release(&g_atrac[i]);
}

void psp_atrac_register(void) {
    psp_atrac_reset();
    psp_hle_register(0x7A20E7AF, "sceAtrac3plus", "sceAtracSetDataAndGetID",          hle_SetDataAndGetID);
    psp_hle_register(0x0FAE370E, "sceAtrac3plus", "sceAtracSetHalfwayBufferAndGetID", hle_SetHalfwayBufferAndGetID);
    psp_hle_register(0x61EB33F5, "sceAtrac3plus", "sceAtracReleaseAtracID",           hle_ReleaseAtracID);
    psp_hle_register(0x6A8C3CD5, "sceAtrac3plus", "sceAtracDecodeData",               hle_DecodeData);
    psp_hle_register(0x9AE849A7, "sceAtrac3plus", "sceAtracGetRemainFrame",           hle_GetRemainFrame);
    psp_hle_register(0x5D268707, "sceAtrac3plus", "sceAtracGetStreamDataInfo",        hle_GetStreamDataInfo);
    psp_hle_register(0x7DB31251, "sceAtrac3plus", "sceAtracAddStreamData",            hle_AddStreamData);
    psp_hle_register(0xA2BBA8BE, "sceAtrac3plus", "sceAtracGetSoundSample",           hle_GetSoundSample);
    psp_hle_register(0x868120B5, "sceAtrac3plus", "sceAtracSetLoopNum",               hle_SetLoopNum);
    psp_hle_register(0xFAA4F89B, "sceAtrac3plus", "sceAtracGetLoopStatus",            hle_GetLoopStatus);
    psp_hle_register(0xE88F759B, "sceAtrac3plus", "sceAtracGetInternalErrorInfo",     hle_GetInternalErrorInfo);
}
