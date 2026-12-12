// SPDX-License-Identifier: MIT
#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include "objects.h"
#include "log.h"
#include "saves.h"

static Obj* g_objs;          // handle h lives at g_objs[h - 1]
static uint32_t g_count, g_cap;
static uint32_t* g_table;    // open addressing: handle or 0
static uint32_t g_tableSize; // power of two
static uint32_t g_tableUsed;
static char g_root[16];
static bool g_savesMode;   // the tree is games and saves (saves.h), not the SD card

static uint32_t hashKey(uint32_t parent, const char* name) {
    uint32_t h = 2166136261u ^ parent;
    for (const unsigned char* p = (const unsigned char*)name; *p; p++) h = (h ^ *p) * 16777619u;
    return h;
}

static void tableInsert(uint32_t handle);

static void tableGrow(void) {
    uint32_t oldSize = g_tableSize;
    uint32_t* old = g_table;
    g_tableSize = oldSize ? oldSize * 2 : 4096;
    g_table = calloc(g_tableSize, sizeof(uint32_t));
    g_tableUsed = 0;
    for (uint32_t i = 0; i < oldSize; i++)
        if (old[i] && g_objs[old[i] - 1].valid) tableInsert(old[i]);
    free(old);
}

static void tableInsert(uint32_t handle) {
    if ((g_tableUsed + 1) * 2 > g_tableSize) tableGrow();
    const Obj* o = &g_objs[handle - 1];
    uint32_t i = hashKey(o->parent, o->name) & (g_tableSize - 1);
    while (g_table[i]) i = (i + 1) & (g_tableSize - 1);
    g_table[i] = handle;
    g_tableUsed++;
}

static uint32_t tableFind(uint32_t parent, const char* name) {
    if (!g_tableSize) return 0;
    uint32_t i = hashKey(parent, name) & (g_tableSize - 1);
    while (g_table[i]) {
        const Obj* o = &g_objs[g_table[i] - 1];
        if (o->valid && o->parent == parent && strcmp(o->name, name) == 0) return g_table[i];
        i = (i + 1) & (g_tableSize - 1);
    }
    return 0;
}

void objInit(const char* rootPath) {
    snprintf(g_root, sizeof(g_root), "%s", rootPath);
}

void objReset(bool savesMode) {
    for (uint32_t i = 0; i < g_count; i++) free(g_objs[i].name);
    free(g_objs);
    free(g_table);
    g_objs = NULL;
    g_table = NULL;
    g_count = g_cap = g_tableSize = g_tableUsed = 0;
    g_savesMode = savesMode;
}

static int depthOf(uint32_t handle) {
    int d = 0;
    for (uint32_t h = handle; h != OBJ_ROOT && d < 64; d++) {
        const Obj* o = objGet(h);
        if (!o) return -1;
        h = o->parent;
    }
    return d;
}

// Saves mode: each game folder has a "Create cache storage" folder with one
// folder per size; listing a size folder creates a cache storage of that
// size (once per game and size while the app runs) and shows the result as
// a folder inside it.
#define CREATE_DIR "Create cache storage"
static const struct { const char* name; s64 size; } k_sizes[] = {
    { "1 GB", 1ll << 30 }, { "2.5 GB", 5ll << 29 }, { "5 GB", 5ll << 30 },
};
#define MAX_CREATED 64
static struct { char game[160]; int size; char result[128]; } g_created[MAX_CREATED];
static int g_nCreated;

// Names from the root down: out[0] is the game. Returns the depth, or -1.
static int chainOf(uint32_t handle, const char** out, int max) {
    const char* up[64];
    int n = 0;
    for (uint32_t h = handle; h != OBJ_ROOT; ) {
        const Obj* o = objGet(h);
        if (!o || n == 64) return -1;
        up[n++] = o->name;
        h = o->parent;
    }
    for (int i = 0; i < n && i < max; i++) out[i] = up[n - 1 - i];
    return n;
}

// In the "Create cache storage" folder or below it.
static bool inCreate(uint32_t handle) {
    const char* c[2];
    return g_savesMode && chainOf(handle, c, 2) >= 2 && strcmp(c[1], CREATE_DIR) == 0;
}

bool objIsVirtual(uint32_t handle) { return g_savesMode && (depthOf(handle) <= 1 || inCreate(handle)); }
bool objIsProtected(uint32_t handle) { return g_savesMode && (depthOf(handle) <= 2 || inCreate(handle)); }

bool objSaveOf(uint32_t handle, int* game, int* save) {
    const char* c[2];
    if (!g_savesMode || chainOf(handle, c, 2) != 2 || strcmp(c[1], CREATE_DIR) == 0) return false;
    *game = savesFindGame(c[0]);
    *save = savesFindSave(*game, c[1]);
    return *save >= 0;
}

// The folder shown inside a size folder; creates the cache the first time.
static const char* createResult(const char* gameName, int size) {
    for (int i = 0; i < g_nCreated; i++)
        if (g_created[i].size == size && strcmp(g_created[i].game, gameName) == 0) return g_created[i].result;
    if (g_nCreated == MAX_CREATED) return "Not created (too many this session)";
    char name[96];
    bool ok = savesCreateCache(savesFindGame(gameName), k_sizes[size].size, name, sizeof(name));
    int i = g_nCreated++;
    snprintf(g_created[i].game, sizeof(g_created[i].game), "%s", gameName);
    g_created[i].size = size;
    if (ok) snprintf(g_created[i].result, sizeof(g_created[i].result), "Created %s", name);
    else snprintf(g_created[i].result, sizeof(g_created[i].result), "Not created (see the console log)");
    return g_created[i].result;
}

const Obj* objGet(uint32_t handle) {
    if (handle == 0 || handle > g_count) return NULL;
    const Obj* o = &g_objs[handle - 1];
    return o->valid ? o : NULL;
}

bool objPath(uint32_t handle, char* out, int outSize) {
    // Collect the chain of names from the object up to the root.
    const char* parts[64];
    int n = 0;
    for (uint32_t h = handle; h != OBJ_ROOT; ) {
        const Obj* o = objGet(h);
        if (!o || n == 64) return false;
        parts[n++] = o->name;
        h = o->parent;
    }
    int len, top = n - 1;
    if (g_savesMode && n >= 2 && strcmp(parts[n - 2], CREATE_DIR) != 0) {
        // parts[n-1] is the game, parts[n-2] the save: the rest is inside it.
        int game = savesFindGame(parts[n - 1]);
        if (!savesRoot(game, savesFindSave(game, parts[n - 2]), out, outSize)) { out[0] = 0; return false; }
        len = (int)strlen(out) - 1;              // drop the root's '/'; parts add their own
        if (n == 2) len++;
        top = n - 3;
    } else {
        // In saves mode the root and game folders are only names ("saves:/...").
        len = snprintf(out, outSize, "%s", g_savesMode ? "saves:" : g_root);
        if (n == 0) len += snprintf(out + len, outSize - len, "/");
    }
    for (int i = top; i >= 0 && len < outSize; i--)
        len += snprintf(out + len, outSize - len, "/%s", parts[i]);
    if (len >= outSize) { out[0] = 0; return false; }
    return true;
}

uint32_t objIntern(uint32_t parent, const char* name, bool isDir) {
    uint32_t h = tableFind(parent, name);
    if (h) { g_objs[h - 1].isDir = isDir; return h; }
    if (g_count == g_cap) {
        uint32_t cap = g_cap ? g_cap * 2 : 1024;
        Obj* n = realloc(g_objs, cap * sizeof(Obj));
        if (!n) return 0;
        g_objs = n;
        g_cap = cap;
    }
    Obj* o = &g_objs[g_count++];
    o->parent = parent;
    o->name = strdup(name);
    o->isDir = isDir;
    o->valid = true;
    tableInsert(g_count);
    return g_count;
}

bool objIsHidden(uint32_t parent, const char* name) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return true;
    if (g_savesMode) return false;
    // System data (saves, installed content). Never expose it for deletion.
    return parent == OBJ_ROOT && strcasecmp(name, "Nintendo") == 0;
}

typedef struct { uint32_t* v; int n, cap; } Vec;

static void vecPush(Vec* v, uint32_t x) {
    if (v->n == v->cap) {
        v->cap = v->cap ? v->cap * 2 : 256;
        v->v = realloc(v->v, v->cap * sizeof(uint32_t));
    }
    v->v[v->n++] = x;
}

// The root (games) and a game's folder (its saves) come from saves.c.
static void pushDir(uint32_t parent, const char* name, Vec* out, Vec* dirs) {
    uint32_t h = objIntern(parent, name, true);
    if (!h) return;
    vecPush(out, h);
    if (dirs) vecPush(dirs, h);
}

static bool listVirtual(uint32_t parent, Vec* out, Vec* dirs) {
    if (parent == OBJ_ROOT) {
        for (int i = 0; i < savesGameCount(); i++) pushDir(parent, savesGameName(i), out, dirs);
        return true;
    }
    const char* c[4];
    int depth = chainOf(parent, c, 4);
    int game = depth >= 1 ? savesFindGame(c[0]) : -1;
    if (game < 0) return false;
    if (depth == 1) {                                  // a game: its saves, and the create folder
        for (int i = 0; i < savesSaveCount(game); i++) pushDir(parent, savesSaveName(game, i), out, dirs);
        pushDir(parent, CREATE_DIR, out, dirs);
    } else if (depth == 2) {                           // the create folder: the sizes
        for (size_t i = 0; i < sizeof(k_sizes) / sizeof(k_sizes[0]); i++) pushDir(parent, k_sizes[i].name, out, dirs);
    } else if (depth == 3) {                           // a size: create, show the result
        for (size_t i = 0; i < sizeof(k_sizes) / sizeof(k_sizes[0]); i++)
            if (strcmp(c[2], k_sizes[i].name) == 0) pushDir(parent, createResult(c[0], (int)i), out, dirs);
    }
    return true;                                       // depth 4: the result folder is empty
}

static bool listOne(uint32_t parent, Vec* out, Vec* dirs) {
    if (objIsVirtual(parent)) return listVirtual(parent, out, dirs);
    char path[OBJ_PATH_MAX];
    if (!objPath(parent, path, sizeof(path))) return false;
    DIR* d = opendir(path);
    if (!d) return false;
    struct dirent* e;
    errno = 0;
    while ((e = readdir(d))) {
        if (objIsHidden(parent, e->d_name)) continue;
        bool isDir = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN) {
            char child[OBJ_PATH_MAX];
            struct stat st;
            isDir = objJoin(child, sizeof(child), path, e->d_name) &&
                    stat(child, &st) == 0 && S_ISDIR(st.st_mode);
        }
        uint32_t h = objIntern(parent, e->d_name, isDir);
        if (!h) continue;
        vecPush(out, h);
        if (isDir && dirs) vecPush(dirs, h);
    }
    if (errno && errno != ENOENT) logFsDiag("readdir", path, NULL);
    closedir(d);
    return true;
}

int objList(uint32_t parent, bool recursive, uint32_t** out) {
    if (parent != OBJ_ROOT) {
        const Obj* o = objGet(parent);
        if (!o || !o->isDir) return -1;
    }
    Vec res = { 0 }, todo = { 0 };
    if (!listOne(parent, &res, recursive ? &todo : NULL)) { free(res.v); return -1; }
    for (int i = 0; recursive && i < todo.n; i++) listOne(todo.v[i], &res, &todo);
    free(todo.v);
    *out = res.v;
    return res.n;
}

void objRename(uint32_t handle, const char* newName) {
    if (!objGet(handle)) return;
    Obj* o = &g_objs[handle - 1];
    free(o->name);
    o->name = strdup(newName);
    tableInsert(handle); // the old slot no longer matches and is skipped
}

void objMove(uint32_t handle, uint32_t newParent) {
    if (!objGet(handle)) return;
    g_objs[handle - 1].parent = newParent;
    tableInsert(handle);
}

static bool isUnder(uint32_t h, uint32_t ancestor) {
    for (int depth = 0; h != OBJ_ROOT && depth < 64; depth++) {
        if (h == ancestor) return true;
        if (h == 0 || h > g_count) return false;
        h = g_objs[h - 1].parent;
    }
    return false;
}

void objForget(uint32_t handle) {
    if (!objGet(handle)) return;
    bool dir = g_objs[handle - 1].isDir;
    if (dir) {
        for (uint32_t h = 1; h <= g_count; h++)
            if (h != handle && g_objs[h - 1].valid && isUnder(h, handle)) g_objs[h - 1].valid = false;
    }
    g_objs[handle - 1].valid = false;
}

bool objJoin(char* out, int outSize, const char* dir, const char* name) {
    size_t dl = strlen(dir);
    const char* sep = dl && dir[dl - 1] == '/' ? "" : "/";
    int n = snprintf(out, outSize, "%s%s%s", dir, sep, name);
    if (n < 0 || n >= outSize) { out[0] = 0; return false; }
    return true;
}
