/* psprecomp -- sceUtility's save data and message dialogs, module loading,
 * and the subsystems a port reports as absent (wireless, MPEG video).
 *
 * Save data is a directory per save on the host Memory Stick:
 *   <root>/ms/PSP/SAVEDATA/<gameName><saveName>/<fileName>
 * Files are stored as the game wrote them; the real firmware encrypts
 * "secure" files, but nothing but this runtime ever reads them back.
 *
 * Dialogs (save data, message) are never drawn: the work happens at
 * InitStart, GetStatus walks the usual init -> visible -> finished ->
 * shutdown -> none sequence one call at a time, and a message dialog is
 * answered "yes". Layouts are pspsdk's SceUtilitySavedataParam and
 * pspUtilityMsgDialogParams. */

#include "psprecomp/hle.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#  include <direct.h>
#  define make_dir(p) _mkdir(p)
#else
#  define make_dir(p) mkdir(p, 0755)
#endif

/* ---- the dialog status machine --------------------------------------------- */

enum { ST_NONE = 0, ST_INIT, ST_VISIBLE, ST_FINISHED, ST_SHUTDOWN };

static uint32_t step(int *st) {
    const int was = *st;
    if (was == ST_INIT) *st = ST_VISIBLE;
    else if (was == ST_VISIBLE) *st = ST_FINISHED;
    else if (was == ST_SHUTDOWN) *st = ST_NONE;
    return (uint32_t)was;
}

/* pspUtilityDialogCommon: size, language, buttonSwap, four thread priorities,
 * then the result the caller reads once the dialog has finished. */
#define DLG_RESULT 28u

/* ---- save data -------------------------------------------------------------- */

#define SD_MODE         48u
#define SD_GAMENAME     60u   /* char[13] */
#define SD_SAVENAME     76u   /* char[20] */
#define SD_SAVENAMELIST 96u   /* char (*)[20], an empty name ends it */
#define SD_FILENAME     100u  /* char[13] */
#define SD_DATABUF      116u
#define SD_DATABUFSIZE  120u
#define SD_DATASIZE     124u
#define SD_MSFREE       1488u /* SIZES: SceUtilitySavedataMsFreeInfo * */
#define SD_MSDATA       1492u /*        SceUtilitySavedataMsDataInfo * */
#define SD_UTILITYDATA  1496u /*        SceUtilitySavedataUsedDataInfo * */

enum { SD_AUTOLOAD, SD_AUTOSAVE, SD_LOAD, SD_SAVE, SD_LISTLOAD, SD_LISTSAVE,
       SD_LISTDELETE, SD_LISTALLDELETE, SD_SIZES, SD_AUTODELETE, SD_DELETE };

#define SD_ERR_LOAD_NO_DATA 0x80110307u
#define SD_ERR_LOAD_BROKEN  0x80110306u
#define SD_ERR_SAVE_FAILED  0x80110385u
#define SD_ERR_PARAM        0x80110308u
#define SD_ERR_SIZES_NO_DATA 0x801103C7u

static int g_sd_status, g_msg_status;

static void sd_dir(uint32_t p, const char *save, char *out, size_t cap) {
    char game[14] = {0}, guest[96];
    psp_mem_read_block(game, p + SD_GAMENAME, 13);
    snprintf(guest, sizeof guest, "ms0:/PSP/SAVEDATA/%s%s", game, save);
    psp_io_host_path(guest, out, cap);
}

static int exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}

/* mkdir -p, for the save directory and the Memory Stick above it. */
static void make_dirs(char *path) {
    for (char *c = path + 1; *c; c++) {
        if (*c != '/' && *c != '\\') continue;
        const char keep = *c;
        *c = '\0';
        make_dir(path);
        *c = keep;
    }
    make_dir(path);
}

/* The save a list mode works on: the given name if there is one, else for a
 * load the first listed save that exists, else the first listed. It is
 * written back, as the dialog does when the player picks one. */
static void sd_pick(uint32_t p, int load, char save[21]) {
    memset(save, 0, 21);
    psp_mem_read_block(save, p + SD_SAVENAME, 20);
    const uint32_t list = psp_read32(p + SD_SAVENAMELIST);
    if (save[0] || !list) return;
    char first[21] = {0};
    for (uint32_t i = 0; i < 64; i++) {
        char name[21] = {0}, dir[1024];
        psp_mem_read_block(name, list + i * 20, 20);
        if (!name[0]) break;
        if (!first[0]) memcpy(first, name, 21);
        sd_dir(p, name, dir, sizeof dir);
        if (!load || exists(dir)) { memcpy(save, name, 21); break; }
    }
    if (!save[0]) memcpy(save, first, 21);
    psp_mem_write_block(p + SD_SAVENAME, save, 20);
}

/* {clusters, KB, "KB" string[8], 32KB units, string[8]}: a size, the way the
 * dialog reports one. */
static void sd_used(uint32_t at, uint32_t kb) {
    char str[8];
    psp_write32(at, (kb + 31) / 32);
    psp_write32(at + 4, kb);
    snprintf(str, sizeof str, "%uKB", kb);
    psp_mem_write_block(at + 8, str, sizeof str);
    psp_write32(at + 16, (kb + 31) / 32 * 32);
    snprintf(str, sizeof str, "%uKB", (kb + 31) / 32 * 32);
    psp_mem_write_block(at + 20, str, sizeof str);
}

/* SIZES: the Memory Stick's free space, a save's size, and the space a new
 * save needs. A 4 GB stick with nearly all of it free; 1 MB a save. */
static uint32_t sd_sizes(uint32_t p) {
    const uint32_t ms_free = psp_read32(p + SD_MSFREE), ms_data = psp_read32(p + SD_MSDATA);
    const uint32_t util = psp_read32(p + SD_UTILITYDATA);
    if (ms_free) {
        psp_write32(ms_free, 32768);                 /* cluster size */
        psp_write32(ms_free + 4, 0x1E000);           /* free clusters */
        psp_write32(ms_free + 8, 0x1E000 * 32);      /* free KB */
        psp_mem_write_block(ms_free + 12, "3840 MB", 8);
    }
    if (util) sd_used(util, 1024);
    if (!ms_data) return 0;
    char save[21] = {0}, dir[1024];
    psp_mem_read_block(save, ms_data + 16, 20);       /* gameName[13], pad, saveName[20] */
    char game[14] = {0}, guest[96];
    psp_mem_read_block(game, ms_data, 13);
    snprintf(guest, sizeof guest, "ms0:/PSP/SAVEDATA/%s%s", game, save);
    psp_io_host_path(guest, dir, sizeof dir);
    const int there = exists(dir);
    sd_used(ms_data + 36, there ? 1024 : 0);
    return there ? 0 : SD_ERR_SIZES_NO_DATA;
}

static uint32_t sd_run(uint32_t p) {
    const uint32_t mode = psp_read32(p + SD_MODE);
    if (mode == SD_SIZES) return sd_sizes(p);
    const int load = mode == SD_AUTOLOAD || mode == SD_LOAD || mode == SD_LISTLOAD;
    const int save = mode == SD_AUTOSAVE || mode == SD_SAVE || mode == SD_LISTSAVE;
    const int del  = mode == SD_LISTDELETE || mode == SD_AUTODELETE || mode == SD_DELETE;
    if (!load && !save && !del) {
        fprintf(stderr, "sceUtilitySavedata: mode %u not modelled\n", mode);
        return SD_ERR_PARAM;
    }
    char name[21], file[14] = {0}, dir[1024], path[1100];
    sd_pick(p, load, name);
    psp_mem_read_block(file, p + SD_FILENAME, 13);
    sd_dir(p, name, dir, sizeof dir);
    snprintf(path, sizeof path, "%s/%s", dir, file);
    const uint32_t buf = psp_read32(p + SD_DATABUF);

    if (del) return remove(path) == 0 || !exists(path) ? 0 : SD_ERR_PARAM;
    if (load) {
        FILE *f = fopen(path, "rb");
        if (!f) return SD_ERR_LOAD_NO_DATA;
        static uint8_t tmp[4u << 20];
        const uint32_t cap = psp_read32(p + SD_DATABUFSIZE);
        const size_t n = fread(tmp, 1, cap < sizeof tmp ? cap : sizeof tmp, f);
        fclose(f);
        if (buf) psp_mem_write_block(buf, tmp, (uint32_t)n);
        psp_write32(p + SD_DATASIZE, (uint32_t)n);
        fprintf(stderr, "savedata: loaded %zu bytes from %s\n", n, path);
        return 0;
    }
    make_dirs(dir);
    FILE *f = fopen(path, "wb");
    if (!f) return SD_ERR_SAVE_FAILED;
    static uint8_t tmp[4u << 20];
    uint32_t n = psp_read32(p + SD_DATASIZE);
    if (n > sizeof tmp) n = sizeof tmp;
    if (buf) psp_mem_read_block(tmp, buf, n);
    const int ok = fwrite(tmp, 1, n, f) == n;
    fclose(f);
    fprintf(stderr, "savedata: saved %u bytes to %s\n", n, path);
    return ok ? 0 : SD_ERR_SAVE_FAILED;
}

static void hle_SavedataInitStart(void) {
    const uint32_t p = psp_arg(0);
    if (!p) { psp_ret(SD_ERR_PARAM); return; }
    const uint32_t r = sd_run(p);
    psp_write32(p + DLG_RESULT, r);
    if (getenv("PSPRECOMP_TRACE_HLE")) {
        char game[14] = {0}, save[21] = {0};
        psp_mem_read_block(game, p + SD_GAMENAME, 13);
        psp_mem_read_block(save, p + SD_SAVENAME, 20);
        fprintf(stderr, "savedata: mode %u game \"%s\" save \"%s\" -> 0x%08X\n",
                psp_read32(p + SD_MODE), game, save, r);
    }
    g_sd_status = ST_INIT;
    psp_ret(0);
}
static void hle_SavedataGetStatus(void)     { psp_ret(step(&g_sd_status)); }
static void hle_SavedataShutdownStart(void) { g_sd_status = ST_SHUTDOWN; psp_ret(0); }
static void hle_DialogUpdate(void)          { psp_ret(0); }

/* ---- message dialog --------------------------------------------------------- */

#define MSG_MODE    52u   /* 0: an error code, 1: text */
#define MSG_ERROR   56u
#define MSG_TEXT    60u   /* char[512] */
#define MSG_BUTTON  576u  /* what was pressed: 1 yes, 2 no, 3 back */

static void hle_MsgDialogInitStart(void) {
    const uint32_t p = psp_arg(0);
    if (!p) { psp_ret(SD_ERR_PARAM); return; }
    char text[513] = {0};
    psp_mem_read_block(text, p + MSG_TEXT, 512);
    if (psp_read32(p + MSG_MODE) == 0)
        fprintf(stderr, "message dialog: error 0x%08X (answered yes)\n", psp_read32(p + MSG_ERROR));
    else
        fprintf(stderr, "message dialog: \"%s\" (answered yes)\n", text);
    psp_write32(p + MSG_BUTTON, 1);
    psp_write32(p + DLG_RESULT, 0);
    g_msg_status = ST_INIT;
    psp_ret(0);
}
static void hle_MsgDialogGetStatus(void)     { psp_ret(step(&g_msg_status)); }
static void hle_MsgDialogShutdownStart(void) { g_msg_status = ST_SHUTDOWN; psp_ret(0); }

/* ---- what is not there ------------------------------------------------------- */

/* Wireless (game sharing, ad hoc) and MPEG video are not implemented: each
 * call fails, which a game reads as "no wireless" or "cannot play the movie"
 * rather than as success over buffers nobody filled. */
static void hle_absent(void) { psp_ret(SCE_KERNEL_ERROR_ERROR); }

static const struct { uint32_t nid; const char *lib, *name; } ABSENT[] = {
    { 0x39AF39A6, "sceNet", "sceNetInit" },
    { 0x281928A9, "sceNet", "sceNetTerm" },
    { 0x89360950, "sceNet", "sceNetEtherNtostr" },
    { 0xD27961C9, "sceNet", "sceNetEtherStrton" },
    { 0x0BF0A3AE, "sceNet", "sceNetGetLocalEtherAddr" },
    { 0xCC393E48, "sceNet", "sceNetGetMallocStat" },
    { 0xE1D621D7, "sceNetAdhoc", "sceNetAdhocInit" },
    { 0xA62C6F57, "sceNetAdhoc", "sceNetAdhocTerm" },
    { 0x6F92741B, "sceNetAdhoc", "sceNetAdhocPdpCreate" },
    { 0x7F27BB5E, "sceNetAdhoc", "sceNetAdhocPdpDelete" },
    { 0xABED3790, "sceNetAdhoc", "sceNetAdhocPdpSend" },
    { 0xDFE53E03, "sceNetAdhoc", "sceNetAdhocPdpRecv" },
    { 0x7F75C338, "sceNetAdhoc", "sceNetAdhocGameModeCreateMaster" },
    { 0x3278AB0C, "sceNetAdhoc", "sceNetAdhocGameModeCreateReplica" },
    { 0x98C204C8, "sceNetAdhoc", "sceNetAdhocGameModeUpdateMaster" },
    { 0xFA324B4E, "sceNetAdhoc", "sceNetAdhocGameModeUpdateReplica" },
    { 0xE26F226E, "sceNetAdhocctl", "sceNetAdhocctlInit" },
    { 0x9D689E13, "sceNetAdhocctl", "sceNetAdhocctlTerm" },
    { 0x0AD043ED, "sceNetAdhocctl", "sceNetAdhocctlConnect" },
    { 0x34401D65, "sceNetAdhocctl", "sceNetAdhocctlDisconnect" },
    { 0x20B317A0, "sceNetAdhocctl", "sceNetAdhocctlAddHandler" },
    { 0x6402490B, "sceNetAdhocctl", "sceNetAdhocctlDelHandler" },
    { 0x75ECD386, "sceNetAdhocctl", "sceNetAdhocctlGetState" },
    { 0xE162CB14, "sceNetAdhocctl", "sceNetAdhocctlGetPeerList" },
    { 0xDED9D28E, "sceNetAdhocctl", "sceNetAdhocctlGetParameter" },
    { 0x8916C003, "sceNetAdhocctl", "sceNetAdhocctlGetNameByAddr" },
    { 0xA5C055CE, "sceNetAdhocctl", "sceNetAdhocctlCreateEnterGameMode" },
    { 0x1FF89745, "sceNetAdhocctl", "sceNetAdhocctlJoinEnterGameMode" },
    { 0xCF8E084D, "sceNetAdhocctl", "sceNetAdhocctlExitGameMode" },
    { 0x2A2A1E07, "sceNetAdhocMatching", "sceNetAdhocMatchingInit" },
    { 0x7945ECDA, "sceNetAdhocMatching", "sceNetAdhocMatchingTerm" },
    { 0xCA5EDA6F, "sceNetAdhocMatching", "sceNetAdhocMatchingCreate" },
    { 0xF16EAF4F, "sceNetAdhocMatching", "sceNetAdhocMatchingDelete" },
    { 0x93EF3843, "sceNetAdhocMatching", "sceNetAdhocMatchingStart" },
    { 0x32B156B3, "sceNetAdhocMatching", "sceNetAdhocMatchingStop" },
    { 0x5E3D4B79, "sceNetAdhocMatching", "sceNetAdhocMatchingSelectTarget" },
    { 0xEA3C6108, "sceNetAdhocMatching", "sceNetAdhocMatchingCancelTarget" },
    { 0x8F58BEDF, "sceNetAdhocMatching", "sceNetAdhocMatchingCancelTargetWithOpt" },
    { 0xC58BCD9E, "sceNetAdhocMatching", "sceNetAdhocMatchingGetMembers" },
    { 0xB58E61B7, "sceNetAdhocMatching", "sceNetAdhocMatchingSetHelloOpt" },
    { 0x682A619B, "sceMpeg", "sceMpegInit" },
    { 0x874624D6, "sceMpeg", "sceMpegFinish" },
    { 0xC132E22F, "sceMpeg", "sceMpegQueryMemSize" },
    { 0xD8C5F121, "sceMpeg", "sceMpegCreate" },
    { 0x606A4649, "sceMpeg", "sceMpegDelete" },
    { 0x42560F23, "sceMpeg", "sceMpegRegistStream" },
    { 0x591A4AA2, "sceMpeg", "sceMpegUnRegistStream" },
    { 0xA780CF7E, "sceMpeg", "sceMpegMallocAvcEsBuf" },
    { 0xCEB870B1, "sceMpeg", "sceMpegFreeAvcEsBuf" },
    { 0x167AFD9E, "sceMpeg", "sceMpegInitAu" },
    { 0xA11C7026, "sceMpeg", "sceMpegAvcDecodeMode" },
    { 0xD7A29F46, "sceMpeg", "sceMpegRingbufferQueryMemSize" },
    { 0x37295ED8, "sceMpeg", "sceMpegRingbufferConstruct" },
    { 0x13407F13, "sceMpeg", "sceMpegRingbufferDestruct" },
    { 0xB240A59E, "sceMpeg", "sceMpegRingbufferPut" },
    { 0xB5F6DC87, "sceMpeg", "sceMpegRingbufferAvailableSize" },
    { 0x707B7629, "sceMpeg", "sceMpegFlushAllStream" },
    { 0xF8DCB679, "sceMpeg", "sceMpegQueryAtracEsSize" },
    { 0x4571CC64, "sceMpeg", "sceMpegAvcDecodeFlush" },
    { 0x740FCCD1, "sceMpeg", "sceMpegAvcDecodeStop" },
    { 0xE1CE83A7, "sceMpeg", "sceMpegGetAtracAu" },
    { 0x800C44DF, "sceMpeg", "sceMpegAtracDecode" },
    { 0xFE246728, "sceMpeg", "sceMpegGetAvcAu" },
    { 0x0E3C2E9D, "sceMpeg", "sceMpegAvcDecode" },
    { 0x21FF80E4, "sceMpeg", "sceMpegQueryStreamOffset" },
    { 0x611E9E11, "sceMpeg", "sceMpegQueryStreamSize" },
    { 0xC492F751, "sceUtility", "sceUtilityGameSharingInitStart" },
    { 0x946963F3, "sceUtility", "sceUtilityGameSharingGetStatus" },
    { 0x7853182D, "sceUtility", "sceUtilityGameSharingUpdate" },
    { 0xEFC6F80F, "sceUtility", "sceUtilityGameSharingShutdownStart" },
    { 0x1579A159, "sceUtility", "sceUtilityLoadNetModule" },
    { 0x64D50C56, "sceUtility", "sceUtilityUnloadNetModule" },
};

/* ---- modules and memory ------------------------------------------------------ */

/* The firmware libraries a game loads from its disc are HLE'd in place, so a
 * load succeeds without loading anything, and StartModule (misc.c) is a no-op. */
static uint32_t g_next_module = 0x00400010u;
static void hle_LoadModule(void) {
    char path[256];
    fprintf(stderr, "sceKernelLoadModule(%s): HLE, nothing loaded\n", psp_str(psp_arg(0), path, sizeof path));
    psp_ret(g_next_module++);
}

/* The game asking to end: the host decides what that means. */
static void hle_Quit(void) {
    fprintf(stderr, "the game asked to exit\n");
    psp_request_exit();
    psp_ret(0);
}

/* The 4 MB the firmware lends a game at 0x08400000 when nothing else is using
 * it: (unk, void **addr, int *size). One owner at a time. */
static int g_volatile_locked;
static void volatile_lock(int try_only) {
    if (g_volatile_locked && try_only) { psp_ret(0x802B0200u); return; }   /* already locked */
    g_volatile_locked = 1;
    if (psp_arg(1)) psp_write32(psp_arg(1), 0x08400000u);
    if (psp_arg(2)) psp_write32(psp_arg(2), 0x00400000u);
    psp_ret(0);
}
static void hle_VolatileMemLock(void)    { volatile_lock(0); }
static void hle_VolatileMemTryLock(void) { volatile_lock(1); }
static void hle_VolatileMemUnlock(void)  { g_volatile_locked = 0; psp_ret(0); }

void psp_utility_reset(void) {
    g_sd_status = g_msg_status = ST_NONE;
    g_volatile_locked = 0;
}

void psp_utility_register(void) {
    psp_utility_reset();
    psp_hle_register(0x50C4CD57, "sceUtility", "sceUtilitySavedataInitStart",      hle_SavedataInitStart);
    psp_hle_register(0x8874DBE0, "sceUtility", "sceUtilitySavedataGetStatus",      hle_SavedataGetStatus);
    psp_hle_register(0xD4B95FFB, "sceUtility", "sceUtilitySavedataUpdate",         hle_DialogUpdate);
    psp_hle_register(0x9790B33C, "sceUtility", "sceUtilitySavedataShutdownStart",  hle_SavedataShutdownStart);
    psp_hle_register(0x2AD8E239, "sceUtility", "sceUtilityMsgDialogInitStart",     hle_MsgDialogInitStart);
    psp_hle_register(0x9A1C91D7, "sceUtility", "sceUtilityMsgDialogGetStatus",     hle_MsgDialogGetStatus);
    psp_hle_register(0x95FC253B, "sceUtility", "sceUtilityMsgDialogUpdate",        hle_DialogUpdate);
    psp_hle_register(0x67AF3428, "sceUtility", "sceUtilityMsgDialogShutdownStart", hle_MsgDialogShutdownStart);

    psp_hle_register(0x977DE386, "ModuleMgrForUser", "sceKernelLoadModule",           hle_LoadModule);
    psp_hle_register(0xD675EBB8, "ModuleMgrForUser", "sceKernelSelfStopUnloadModule", hle_Quit);
    psp_hle_register(0xBD2F1094, "LoadExecForUser",  "sceKernelLoadExec",             hle_Quit);

    psp_hle_register(0x3E0271D3, "sceSuspendForUser", "sceKernelVolatileMemLock",    hle_VolatileMemLock);
    psp_hle_register(0xA14F40B2, "sceSuspendForUser", "sceKernelVolatileMemTryLock", hle_VolatileMemTryLock);
    psp_hle_register(0xA569E425, "sceSuspendForUser", "sceKernelVolatileMemUnlock",  hle_VolatileMemUnlock);

    for (size_t i = 0; i < sizeof ABSENT / sizeof ABSENT[0]; i++)
        psp_hle_register(ABSENT[i].nid, ABSENT[i].lib, ABSENT[i].name, hle_absent);
}
