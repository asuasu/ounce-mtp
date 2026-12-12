// SPDX-License-Identifier: MIT
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <switch.h>
#include <zlib.h>
#include "log.h"
#include "saves.h"

typedef struct {
    char name[96];               // folder name inside the game's folder
    FsSaveDataSpaceId space;
    FsSaveDataAttribute attr;
    u64 id;                      // save_data_id
    s64 step;                    // write step from the journal size (0: unknown yet)
    int slot;                    // mount slot, or -1
} Save;

typedef struct {
    u64 appId;
    char name[160];              // folder name
    int first, count;            // its saves: g_saves[first .. first + count)
} Game;

#define MAX_SLOTS 8              // saves mounted at once ("sv0:" .. "sv7:")

static Save* g_saves;
static int g_nSaves;
static Game* g_games;
static int g_nGames;
static int g_slotSave[MAX_SLOTS] = { -1, -1, -1, -1, -1, -1, -1, -1 };
static u64 g_slotUse[MAX_SLOTS], g_clock;
static bool g_inited, g_nsOk, g_accOk;

// Folder names: no path separators or control characters, no trailing dots
// or spaces. Names are ours (not on the SD card), so other Unicode is fine.
// At most `max` bytes, cut on a UTF-8 character boundary.
static void cleanName(char* s, size_t max) {
    // "Zelda: Breath of the Wild" -> "Zelda - Breath of the Wild"
    for (char* c; (c = strstr(s, ": ")); ) {
        memmove(c + 3, c + 2, strlen(c + 2) + 1);
        memcpy(c, " - ", 3);
    }
    for (unsigned char* p = (unsigned char*)s; *p; p++)
        if (*p < 0x20 || *p == '/' || *p == '\\' || *p == ':') *p = ' ';
    // Invalid UTF-8 would make the whole name unsendable: replace it.
    for (unsigned char* p = (unsigned char*)s; *p; ) {
        int len = *p < 0x80 ? 1 : (*p & 0xE0) == 0xC0 ? 2 : (*p & 0xF0) == 0xE0 ? 3 : (*p & 0xF8) == 0xF0 ? 4 : 0;
        int ok = len > 0;
        for (int i = 1; ok && i < len; i++) ok = (p[i] & 0xC0) == 0x80;
        if (!ok) { *p++ = '?'; continue; }
        p += len;
    }
    size_t n = strlen(s);
    if (n > max) {
        n = max;
        while (n && ((unsigned char)s[n] & 0xC0) == 0x80) n--;   // s[n] continues a character
        s[n] = 0;
    }
    while (n && (s[n - 1] == ' ' || s[n - 1] == '.')) s[--n] = 0;
}

// Newer games keep their names DEFLATE-compressed (raw, wbits -15), as 32
// language entries. Takes the first language that has a name.
static void compressedTitle(const NacpStruct* nacp, char* out, size_t outSize) {
    const u16 inLen = nacp->lang_data.compressed_data.buffer_size;
    if (!inLen || inLen > sizeof(nacp->lang_data.compressed_data.buffer)) return;
    NacpLanguageEntry* langs = calloc(32, sizeof(NacpLanguageEntry));
    if (!langs) return;
    z_stream z = {0};
    if (inflateInit2(&z, -15) == Z_OK) {
        z.next_in = (Bytef*)nacp->lang_data.compressed_data.buffer;
        z.avail_in = inLen;
        z.next_out = (Bytef*)langs;
        z.avail_out = 32 * sizeof(NacpLanguageEntry);
        int zr = inflate(&z, Z_FINISH);
        inflateEnd(&z);
        if (zr == Z_STREAM_END || zr == Z_OK || zr == Z_BUF_ERROR)
            for (int i = 0; !out[0] && i < 32; i++)
                if (langs[i].name[0]) snprintf(out, outSize, "%.*s", (int)sizeof(langs[i].name), langs[i].name);
    }
    free(langs);
}

// Control data is a 0x4000-byte NACP followed by the icon. Some Switch 2
// games' control data is larger than NsApplicationControlData, and ns then
// fails the whole call (0x5010) instead of returning the NACP, so the buffer
// is bigger than that struct.
#define CONTROL_BUF (1u << 20)

// One attempt: 0 if it gave control data (NACP in d), else the result.
static Result controlData(int how, u64 id, NsApplicationControlData* d, u64* size) {
    u32 unk = 0;
    switch (how) {
    case 0: return nsGetApplicationControlData(NsApplicationControlSource_Storage, id, d, CONTROL_BUF, size);
    case 1: return nsGetApplicationControlData2(NsApplicationControlSource_Storage, id, d, CONTROL_BUF, 0, 0, size, &unk);
    case 2: return nsGetApplicationControlData2(NsApplicationControlSource_Storage, id, d, CONTROL_BUF, 1, 0, size, &unk);
    default: return nsGetApplicationControlData2(NsApplicationControlSource_Storage, id, d, CONTROL_BUF, 0, 1, size, &unk);
    }
}

// The game's name from its control data, or "" (with the last ns result in *rc).
static void titleOf(u64 id, char* title, size_t titleSize, Result* rc) {
    title[0] = 0;
    *rc = 0;
    if (!g_nsOk) return;
    NsApplicationControlData* d = malloc(CONTROL_BUF);
    if (!d) return;
    for (int how = 0; !title[0] && how < 4; how++) {
        u64 size = 0;
        memset(&d->nacp, 0, sizeof(d->nacp));
        *rc = controlData(how, id, d, &size);
        if (R_FAILED(*rc) || size < sizeof(d->nacp)) {
            logPrintf("saves: %016lX: control data (way %d): rc 0x%x (module %d, desc %d), %lu bytes\n", id, how, *rc,
                      R_MODULE(*rc), R_DESCRIPTION(*rc), size);
            if (R_SUCCEEDED(*rc)) *rc = MAKERESULT(Module_Libnx, LibnxError_BadInput);
            continue;
        }
        if (d->nacp.titles_data_format == 0) {
            NacpLanguageEntry* e = NULL;
            if (R_SUCCEEDED(nacpGetLanguageEntry(&d->nacp, &e)) && e && e->name[0])
                snprintf(title, titleSize, "%s", e->name);
            for (int i = 0; !title[0] && i < 16; i++)   // else any language that has a name
                if (d->nacp.lang_data.lang[i].name[0])
                    snprintf(title, titleSize, "%s", d->nacp.lang_data.lang[i].name);
        } else {
            compressedTitle(&d->nacp, title, titleSize);
        }
        if (!title[0])
            logPrintf("saves: %016lX: control data (way %d, %lu bytes, format %d) has no name\n", id, how, size,
                      d->nacp.titles_data_format);
        else if (how)
            logPrintf("saves: %016lX: named by way %d (%lu bytes)\n", id, how, size);
    }
    free(d);
}

// Names come from the installed game only. A save left behind by a Switch 1
// game (01...) is named after its installed Switch 2 Edition (04..., the
// same ID otherwise), and the other way round.
static void gameName(u64 id, char* out, size_t outSize) {
    char title[0x300];   // room for ": " -> " - "
    Result rc;
    titleOf(id, title, sizeof(title), &rc);
    const char* tag = "";
    u8 top = id >> 56;
    if (!title[0] && (top == 0x01 || top == 0x04)) {
        u64 other = (id & 0x00FFFFFFFFFFFFFFull) | ((u64)(top == 0x01 ? 0x04 : 0x01) << 56);
        Result orc;
        titleOf(other, title, sizeof(title), &orc);
        if (title[0]) tag = top == 0x01 ? " (Switch 1)" : " (Switch 2)";
    }
    if (!title[0]) logPrintf("saves: no name for %016lX (not installed? ns rc 0x%x)\n", id, rc);
    cleanName(title, 100);
    if (title[0]) snprintf(out, outSize, "%.100s%s [%016lX]", title, tag, id);
    else snprintf(out, outSize, "%016lX", id);
}

static void userName(AccountUid uid, char* out, size_t outSize) {
    out[0] = 0;
    AccountProfile prof;
    if (g_accOk && R_SUCCEEDED(accountGetProfile(&prof, uid))) {
        AccountProfileBase base;
        if (R_SUCCEEDED(accountProfileGet(&prof, NULL, &base))) snprintf(out, outSize, "%.32s", base.nickname);
        accountProfileClose(&prof);
    }
    cleanName(out, outSize - 1);
    if (!out[0]) snprintf(out, outSize, "User %016lX%016lX", uid.uid[1], uid.uid[0]);
}

static int typeOrder(u8 type) {
    return type == FsSaveDataType_Account ? 0 : type == FsSaveDataType_Device ? 1 : 2;
}

static int cmpSave(const void* a, const void* b) {
    const Save* x = a;
    const Save* y = b;
    if (x->attr.application_id != y->attr.application_id) return x->attr.application_id < y->attr.application_id ? -1 : 1;
    int t = typeOrder(x->attr.save_data_type) - typeOrder(y->attr.save_data_type);
    if (t) return t;
    if (x->space != y->space) return x->space < y->space ? -1 : 1;
    if (x->attr.save_data_index != y->attr.save_data_index) return x->attr.save_data_index - y->attr.save_data_index;
    return memcmp(&x->attr.uid, &y->attr.uid, sizeof(x->attr.uid));
}

static int cmpGame(const void* a, const void* b) {
    return strcasecmp(((const Game*)a)->name, ((const Game*)b)->name);
}

static void collect(FsSaveDataSpaceId space, int* cap) {
    FsSaveDataInfoReader r;
    Result rc = fsOpenSaveDataInfoReader(&r, space);
    if (R_FAILED(rc)) {
        logPrintf("saves: cannot list space %d: rc 0x%x\n", space, rc);
        return;
    }
    FsSaveDataInfo info[32];
    s64 got = 0;
    while (R_SUCCEEDED(fsSaveDataInfoReaderRead(&r, info, 32, &got)) && got > 0) {
        for (s64 i = 0; i < got; i++) {
            u8 type = info[i].save_data_type;
            if (!info[i].application_id || (type != FsSaveDataType_Account && type != FsSaveDataType_Device &&
                                             type != FsSaveDataType_Cache))
                continue;
            if (g_nSaves == *cap) {
                *cap = *cap ? *cap * 2 : 64;
                Save* n = realloc(g_saves, *cap * sizeof(Save));
                if (!n) break;
                g_saves = n;
            }
            Save* s = &g_saves[g_nSaves++];
            memset(s, 0, sizeof(*s));
            s->space = space;
            s->slot = -1;
            s->attr.application_id = info[i].application_id;
            s->attr.uid = info[i].uid;
            s->attr.save_data_type = type;
            s->attr.save_data_rank = info[i].save_data_rank;
            s->attr.save_data_index = info[i].save_data_index;
            s->id = info[i].save_data_id;
        }
    }
    fsSaveDataInfoReaderClose(&r);
}

int savesScan(void) {
    savesClear();
    if (!g_inited) {
        Result rc = nsInitialize();
        g_nsOk = R_SUCCEEDED(rc);
        if (!g_nsOk) logPrintf("saves: ns unavailable (rc 0x%x): games shown by title ID\n", rc);
        rc = accountInitialize(AccountServiceType_Application);
        g_accOk = R_SUCCEEDED(rc);
        if (!g_accOk) logPrintf("saves: account unavailable (rc 0x%x): users shown by ID\n", rc);
        g_inited = true;
    }
    int cap = 0;
    collect(FsSaveDataSpaceId_User, &cap);
    collect(FsSaveDataSpaceId_SdUser, &cap);
    if (!g_nSaves) return 0;
    qsort(g_saves, g_nSaves, sizeof(Save), cmpSave);

    // Group by game, and name each save inside its game.
    g_games = calloc(g_nSaves, sizeof(Game));
    if (!g_games) return -1;
    for (int i = 0; i < g_nSaves; i++) {
        Save* s = &g_saves[i];
        if (!g_nGames || g_games[g_nGames - 1].appId != s->attr.application_id) {
            Game* g = &g_games[g_nGames++];
            g->appId = s->attr.application_id;
            g->first = i;
            gameName(g->appId, g->name, sizeof(g->name));
        }
        Game* g = &g_games[g_nGames - 1];
        g->count++;
        char base[80];
        if (s->attr.save_data_type == FsSaveDataType_Account) userName(s->attr.uid, base, sizeof(base));
        else if (s->attr.save_data_type == FsSaveDataType_Device) snprintf(base, sizeof(base), "Device");
        else snprintf(base, sizeof(base), "Cache %u", s->attr.save_data_index);
        if (s->space == FsSaveDataSpaceId_SdUser) strncat(base, " (SD)", sizeof(base) - strlen(base) - 1);
        // Two users with the same nickname get " (2)", " (3)", ...
        snprintf(s->name, sizeof(s->name), "%s", base);
        for (int k = 2; savesFindSave(g_nGames - 1, s->name) != g->count - 1; k++)
            snprintf(s->name, sizeof(s->name), "%s (%d)", base, k);
    }
    qsort(g_games, g_nGames, sizeof(Game), cmpGame);
    return g_nSaves;
}

static void unmountSlot(int slot) {
    if (g_slotSave[slot] < 0) return;
    char dev[16];
    snprintf(dev, sizeof(dev), "sv%d", slot);
    fsdevUnmountDevice(dev);
    g_saves[g_slotSave[slot]].slot = -1;
    g_slotSave[slot] = -1;
}

void savesClear(void) {
    for (int i = 0; i < MAX_SLOTS; i++) unmountSlot(i);
    free(g_saves);
    free(g_games);
    g_saves = NULL;
    g_games = NULL;
    g_nSaves = g_nGames = 0;
}

int savesGameCount(void) { return g_nGames; }
const char* savesGameName(int game) { return game >= 0 && game < g_nGames ? g_games[game].name : NULL; }
int savesSaveCount(int game) { return game >= 0 && game < g_nGames ? g_games[game].count : 0; }

const char* savesSaveName(int game, int save) {
    if (save < 0 || save >= savesSaveCount(game)) return NULL;
    return g_saves[g_games[game].first + save].name;
}

int savesFindGame(const char* name) {
    for (int i = 0; i < g_nGames; i++)
        if (strcmp(g_games[i].name, name) == 0) return i;
    return -1;
}

int savesFindSave(int game, const char* name) {
    for (int i = 0; i < savesSaveCount(game); i++)
        if (strcmp(g_saves[g_games[game].first + i].name, name) == 0) return i;
    return -1;
}

bool savesRoot(int game, int save, char* out, int outSize) {
    if (save < 0 || save >= savesSaveCount(game)) return false;
    int idx = g_games[game].first + save;
    Save* s = &g_saves[idx];
    if (s->slot < 0) {
        int slot = 0;
        for (int i = 0; i < MAX_SLOTS; i++) {      // a free slot, else the least recently used
            if (g_slotSave[i] < 0) { slot = i; break; }
            if (g_slotUse[i] < g_slotUse[slot]) slot = i;
        }
        unmountSlot(slot);
        FsFileSystem fs;
        Result rc = fsOpenSaveDataFileSystem(&fs, s->space, &s->attr);
        if (R_FAILED(rc)) {
            logPrintf("saves: cannot open %s / %s: rc 0x%x (module %d, desc %d)\n", g_games[game].name, s->name, rc,
                      R_MODULE(rc), R_DESCRIPTION(rc));
            return false;
        }
        char dev[16];
        snprintf(dev, sizeof(dev), "sv%d", slot);
        if (fsdevMountDevice(dev, fs) < 0) {         // fsdev closes fs on failure
            logPrintf("saves: cannot mount %s\n", dev);
            return false;
        }
        s->slot = slot;
        g_slotSave[slot] = idx;
        if (!s->step) {
            // Half the journal (the rest is the FS's own bookkeeping).
            FsSaveDataExtraData extra;
            Result xrc = fsReadSaveDataFileSystemExtraDataBySaveDataSpaceId(&extra, sizeof(extra), s->space, s->id);
            s64 j = R_SUCCEEDED(xrc) ? extra.journal_size : 0;
            s->step = j >= (64 << 10) ? j / 2 : 16 << 10;
            if (s->step > (8 << 20)) s->step = 8 << 20;
            logPrintf("saves: %s / %s: journal %.0f KiB%s\n", g_games[game].name, s->name, j / 1024.0,
                      R_FAILED(xrc) ? " (unknown)" : "");
        }
    }
    g_slotUse[s->slot] = ++g_clock;
    snprintf(out, outSize, "sv%d:/", s->slot);
    return true;
}

// "svN:..." -> N, or -1.
static int slotOf(const char* path) {
    if (strncmp(path, "sv", 2) != 0 || !isdigit((unsigned char)path[2]) || path[3] != ':') return -1;
    int slot = path[2] - '0';
    return slot < MAX_SLOTS && g_slotSave[slot] >= 0 ? slot : -1;
}

bool savesIsSavePath(const char* path) { return slotOf(path) >= 0; }

s64 savesWriteStep(const char* path) {
    int slot = slotOf(path);
    return slot < 0 ? INT64_MAX : g_saves[g_slotSave[slot]].step;
}

bool savesCommit(const char* path) {
    int slot = slotOf(path);
    if (slot < 0) return true;
    char dev[16];
    snprintf(dev, sizeof(dev), "sv%d", slot);
    Result rc = fsdevCommitDevice(dev);
    if (R_FAILED(rc)) {
        logPrintf("  commit failed: rc 0x%x (module %d, desc %d)\n", rc, R_MODULE(rc), R_DESCRIPTION(rc));
        // The save may be unusable until it is opened again: drop the
        // uncommitted changes and let the next access reopen it.
        unmountSlot(slot);
        return false;
    }
    return true;
}

bool savesIsCache(int game, int save) {
    if (save < 0 || save >= savesSaveCount(game)) return false;
    return g_saves[g_games[game].first + save].attr.save_data_type == FsSaveDataType_Cache;
}

bool savesDeleteCache(int game, int save) {
    if (!savesIsCache(game, save)) return false;
    Save* s = &g_saves[g_games[game].first + save];
    if (s->slot >= 0) unmountSlot(s->slot);
    Result rc = fsDeleteSaveDataFileSystemBySaveDataSpaceId(s->space, s->id);
    if (R_FAILED(rc)) {
        logPrintf("  delete failed: rc 0x%x (module %d, desc %d)\n", rc, R_MODULE(rc), R_DESCRIPTION(rc));
        return false;
    }
    savesScan();
    return true;
}

int savesNextCacheIndex(int game) {
    if (game < 0 || game >= g_nGames) return 0;
    int index = 0;
    for (bool used = true; used; ) {
        used = false;
        for (int i = 0; i < g_games[game].count; i++) {
            const Save* s = &g_saves[g_games[game].first + i];
            if (s->attr.save_data_type == FsSaveDataType_Cache && s->space == FsSaveDataSpaceId_SdUser &&
                s->attr.save_data_index == index) { used = true; index++; break; }
        }
    }
    return index;
}

bool savesCreateCache(int game, s64 size, char* name, int nameSize) {
    if (game < 0 || game >= g_nGames) return false;
    u64 app = g_games[game].appId;
    char gname[160];
    snprintf(gname, sizeof(gname), "%s", g_games[game].name);

    u16 index = (u16)savesNextCacheIndex(game);

    // Journal size and the highest index the game uses, from its NACP.
    s64 journal = 32ll << 20;
    int indexMax = -1;
    NsApplicationControlData* d = g_nsOk ? malloc(CONTROL_BUF) : NULL;
    u64 got = 0;
    if (d && R_SUCCEEDED(controlData(0, app, d, &got)) && got >= sizeof(d->nacp)) {
        if (d->nacp.cache_storage_journal_size) journal = d->nacp.cache_storage_journal_size;
        indexMax = d->nacp.cache_storage_index_max;
    }
    free(d);
    if (indexMax >= 0 && index > indexMax)
        logPrintf("  note: the game uses cache indexes up to %d; this one is %u\n", indexMax, index);

    FsSaveDataAttribute attr = {0};
    attr.application_id = app;
    attr.save_data_type = FsSaveDataType_Cache;
    attr.save_data_rank = FsSaveDataRank_Primary;
    attr.save_data_index = index;
    FsSaveDataCreationInfo ci = {0};
    ci.save_data_size = size;
    ci.journal_size = journal;
    ci.available_size = 0x4000;
    ci.owner_id = app;
    ci.save_data_space_id = FsSaveDataSpaceId_SdUser;
    FsSaveDataMetaInfo meta = {0};
    logPrintf("CREATE cache %u for %s: %.1f GiB, journal %.0f MiB\n", index, gname, size / 1073741824.0,
              journal / 1048576.0);
    Result rc = fsCreateSaveDataFileSystem(&attr, &ci, &meta);
    if (R_FAILED(rc)) {
        logPrintf("  create failed: rc 0x%x (module %d, desc %d)\n", rc, R_MODULE(rc), R_DESCRIPTION(rc));
        return false;
    }
    savesScan();
    int g = savesFindGame(gname);
    for (int i = 0; i < savesSaveCount(g); i++) {
        const Save* s = &g_saves[g_games[g].first + i];
        if (s->attr.save_data_type == FsSaveDataType_Cache && s->space == FsSaveDataSpaceId_SdUser &&
            s->attr.save_data_index == index) {
            snprintf(name, nameSize, "%s", s->name);
            return true;
        }
    }
    snprintf(name, nameSize, "Cache %u (SD)", index);
    return true;
}
