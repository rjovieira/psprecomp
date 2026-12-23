/* sceAtrac on a synthetic ATRAC3plus RIFF: 5000 samples in 2048-sample frames
 * decode as 2048, 2048, 904 and then "all decoded"; a loop over samples
 * 1000..2999 played once more comes back to 1000, and that last pass runs on
 * through 2999 to the end of the track. Decodes stop at frame boundaries.
 *
 * Then a fake codec, whose samples name the frame they came from: a fact
 * start of 100 skips that much of frame 0, and a loop back into frame 1 has
 * the codec reset and fed frame 0 first, because frames overlap. */
#include "psprecomp/hle.h"
#include "crypto/sha1.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

#define FILE_ 0x08900000u
#define PCM   0x08A00000u
#define OUTS  0x08B00000u   /* samples, end, remain */

static uint32_t call(const char *name, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3, uint32_t t0) {
    uint8_t h[20];
    sha1(name, strlen(name), h);
    psp_cpu.r[PSP_REG_A0] = a0; psp_cpu.r[PSP_REG_A1] = a1;
    psp_cpu.r[PSP_REG_A2] = a2; psp_cpu.r[PSP_REG_A3] = a3; psp_cpu.r[PSP_REG_T0] = t0;
    psp_hle_call((uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24);
    return psp_cpu.r[PSP_REG_V0];
}

static uint32_t at;
static void put32(uint32_t v) { psp_write32(FILE_ + at, v); at += 4; }
static void put16(uint32_t v) { psp_write16(FILE_ + at, (uint16_t)v); at += 2; }

static uint32_t decode(uint32_t id, uint32_t *end) {
    const uint32_t r = call("sceAtracDecodeData", id, PCM, OUTS, OUTS + 4, OUTS + 8);
    *end = psp_read32(OUTS + 4);
    return r == 0 ? psp_read32(OUTS) : r;
}

static uint32_t riff_at(int loop, uint32_t first, uint32_t ls, uint32_t le) {
    at = 0;
    put32(0x46464952u); put32(0); put32(0x45564157u);                 /* RIFF ... WAVE */
    put32(0x20746D66u); put32(16); put16(0xFFFE); put16(2);           /* fmt: ATRAC3plus stereo */
    put32(44100); put32(0); put16(0x230); put16(0);
    put32(0x74636166u); put32(8); put32(5000); put32(first);          /* fact: 5000 samples */
    if (loop) {
        put32(0x6C706D73u); put32(60);                                 /* smpl, one loop */
        for (int i = 0; i < 7; i++) put32(i == 7 ? 1 : 0);
        put32(1); put32(0);                                            /* loop count 1 at +28 */
        put32(0); put32(0); put32(ls); put32(le); put32(0); put32(0);
    }
    put32(0x61746164u); put32(0x230 * 3);                              /* data: three frames */
    for (uint32_t f = 0; f < 3; f++) psp_write8(FILE_ + at + f * 0x230, (uint8_t)(f + 1));
    return at + 0x230 * 3;
}
static uint32_t riff(int loop) { return riff_at(loop, 0, 1000, 2999); }

/* The fake codec: every sample is the frame's first byte; it logs what it is
 * asked to do, frames as their number and a reset as 'R'. */
static char g_log[64];
static void logc(char c) { size_t n = strlen(g_log); if (n + 1 < sizeof g_log) g_log[n] = c; }
static int dummy;
static void *f_open(uint32_t codec, uint32_t ch, uint32_t block, const uint8_t *x, uint32_t xl) {
    (void)x; (void)xl;
    return codec == 0xFFFE && ch == 2 && block == 0x230 ? &dummy : NULL;
}
static int f_decode(void *d, const uint8_t *frame, uint32_t len, int16_t *out) {
    (void)d; (void)len;
    for (int i = 0; i < 2048 * 2; i++) out[i] = frame[0];
    logc((char)('0' + frame[0] - 1));
    return 0;
}
static void f_reset(void *d) { (void)d; logc('R'); }
static void f_close(void *d) { (void)d; }
static const psp_atrac_codec FAKE = { f_open, f_decode, f_reset, f_close };

int main(void) {
    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();

    uint32_t end, id = call("sceAtracSetDataAndGetID", FILE_, riff(0), 0, 0, 0);
    CHECK(id < 6, "an id for a valid file: 0x%08X", id);
    CHECK(call("sceAtracGetSoundSample", id, OUTS, OUTS + 4, OUTS + 8, 0) == 0 &&
          psp_read32(OUTS) == 4999 && psp_read32(OUTS + 4) == 0xFFFFFFFFu, "end sample 4999, no loop");
    psp_write32(PCM, 0x12345678);
    CHECK(decode(id, &end) == 2048 && !end, "a full frame first");
    CHECK(psp_read32(PCM) == 0, "the frame is silence");
    CHECK(decode(id, &end) == 2048 && !end, "a second full frame");
    CHECK(decode(id, &end) == 904 && end, "the last 904 samples, and the end");
    CHECK(decode(id, &end) == 0x80630024u && end, "then everything is decoded");
    CHECK(call("sceAtracReleaseAtracID", id, 0, 0, 0, 0) == 0, "release");

    id = call("sceAtracSetDataAndGetID", FILE_, riff(1), 0, 0, 0);
    call("sceAtracSetLoopNum", id, 1, 0, 0, 0);
    CHECK(decode(id, &end) == 2048 && !end, "loop: 0..2047");
    CHECK(decode(id, &end) == 952 && !end, "up to the loop end, 2999, then back");
    CHECK(decode(id, &end) == 1048 && !end, "the last pass starts at 1000, to the frame's end");
    CHECK(decode(id, &end) == 2048 && !end, "and does not stop at 2999");
    CHECK(decode(id, &end) == 904 && end, "4096..4999, and the end");
    call("sceAtracReleaseAtracID", id, 0, 0, 0, 0);

    psp_atrac_set_codec(&FAKE);
    id = call("sceAtracSetDataAndGetID", FILE_, riff_at(1, 100, 2500, 4500), 0, 0, 0);
    CHECK(call("sceAtracGetSoundSample", id, OUTS, OUTS + 4, OUTS + 8, 0) == 0 &&
          psp_read32(OUTS) == 4999 && psp_read32(OUTS + 4) == 2400 && psp_read32(OUTS + 8) == 4400,
          "end and loop counted from the start: %u %u %u",
          psp_read32(OUTS), psp_read32(OUTS + 4), psp_read32(OUTS + 8));
    call("sceAtracSetLoopNum", id, 1, 0, 0, 0);
    CHECK(decode(id, &end) == 1948 && psp_read16(PCM) == 1, "100..2047, from frame 0");
    CHECK(decode(id, &end) == 2048 && psp_read16(PCM) == 2, "frame 1");
    CHECK(decode(id, &end) == 405 && psp_read16(PCM) == 3, "frame 2 up to the loop end, 4500");
    CHECK(decode(id, &end) == 1596 && psp_read16(PCM) == 2, "back to 2500, in frame 1");
    CHECK(strcmp(g_log, "012R01") == 0, "sequential, then reset and frame 0 ahead of 1: %s", g_log);
    call("sceAtracReleaseAtracID", id, 0, 0, 0, 0);
    psp_atrac_set_codec(NULL);

    CHECK(call("sceAtracSetDataAndGetID", FILE_ + 4, 64, 0, 0, 0) == 0x80630006u, "not RIFF: unknown format");
    printf(failures ? "atrac: %d failure(s)\n" : "atrac: passed\n", failures);
    return failures != 0;
}
