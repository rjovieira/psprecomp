/* Save data round trip through sceUtilitySavedata, on a synthetic param block:
 * a load before any save reports "no data", a save writes the file under
 * ms0:/PSP/SAVEDATA/<game><save>/, and a load brings the same bytes back. */
#include "psprecomp/hle.h"
#include "crypto/sha1.h"

#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(c, ...) do { if (!(c)) { printf("FAIL %s:%d: ", __FILE__, __LINE__); \
    printf(__VA_ARGS__); printf("\n"); failures++; } } while (0)

#define P   0x08900000u   /* the param block */
#define BUF 0x08A00000u

static uint32_t call(const char *name, uint32_t a0) {
    uint8_t h[20];
    sha1(name, strlen(name), h);
    psp_cpu.r[PSP_REG_A0] = a0;
    psp_hle_call((uint32_t)h[0] | (uint32_t)h[1] << 8 | (uint32_t)h[2] << 16 | (uint32_t)h[3] << 24);
    return psp_cpu.r[PSP_REG_V0];
}

/* Run one save data dialog to the end, as a game's loop does; its result. */
static uint32_t run(uint32_t mode) {
    psp_write32(P + 48, mode);
    CHECK(call("sceUtilitySavedataInitStart", P) == 0, "InitStart accepts the params");
    int seen_finished = 0;
    for (int i = 0; i < 16; i++) {
        const uint32_t st = call("sceUtilitySavedataGetStatus", 0);
        if (st == 2) call("sceUtilitySavedataUpdate", 1);
        if (st == 3) { seen_finished = 1; call("sceUtilitySavedataShutdownStart", 0); }
        if (st == 0) break;
    }
    CHECK(seen_finished, "the dialog reaches finished, then none");
    return psp_read32(P + 28);
}

int main(int argc, char **argv) {
    if (argc != 2) { printf("usage: test_utility <scratch-dir>\n"); return 2; }
    if (psp_mem_init() != 0) return 1;
    psp_cpu_reset();
    psp_hle_init();
    psp_io_set_root(argv[1]);

    static const char save[] = "SAVE01", game[] = "TEST00001", file[] = "DATA.BIN";
    psp_mem_write_block(P + 60, game, sizeof game);
    psp_mem_write_block(P + 76, save, sizeof save);
    psp_mem_write_block(P + 100, file, sizeof file);
    psp_write32(P + 116, BUF);
    psp_write32(P + 120, 4096);

    char path[1024];
    psp_io_host_path("ms0:/PSP/SAVEDATA/TEST00001SAVE01/DATA.BIN", path, sizeof path);
    remove(path);
    CHECK(run(0) == 0x80110307u, "autoload before any save: no data");

    static const char data[] = "bomb the bricks";
    psp_mem_write_block(BUF, data, sizeof data);
    psp_write32(P + 124, sizeof data);
    CHECK(run(1) == 0, "autosave succeeds");
    FILE *f = fopen(path, "rb");
    CHECK(f != NULL, "the save is at %s", path);
    if (f) fclose(f);

    psp_mem_write_block(BUF, "xxxxxxxxxxxxxxxx", 16);
    psp_write32(P + 124, 0);
    CHECK(run(0) == 0, "autoload finds it");
    char back[sizeof data];
    psp_mem_read_block(back, BUF, sizeof back);
    CHECK(!memcmp(back, data, sizeof data), "the same bytes come back");
    CHECK(psp_read32(P + 124) == sizeof data, "dataSize is what was read");

    printf(failures ? "utility: %d failure(s)\n" : "utility: passed\n", failures);
    return failures != 0;
}
