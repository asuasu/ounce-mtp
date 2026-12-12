// SPDX-License-Identifier: MIT
// MTP object handles for files and folders on the SD card.
// Handles are assigned lazily, the first time a folder is listed, and stay
// valid until the app exits.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define OBJ_ROOT      0u           // parent of top-level objects
#define OBJ_PATH_MAX  1024

typedef struct {
    uint32_t parent;   // handle of the parent folder, OBJ_ROOT at the top
    char*    name;
    bool     isDir;
    bool     valid;
    bool     used;     // saves mode: a "Create cache storage" file that was downloaded
} Obj;

void        objInit(const char* rootPath);   // e.g. "sdmc:"
/// Forget every handle; the tree becomes the SD card or, with `savesMode`,
/// the games and their saves (saves.h).
void        objReset(bool savesMode);
/// Saves mode: the root and the game folders, which exist only as names.
bool        objIsVirtual(uint32_t handle);
/// Saves mode: the root, game and save folders, which cannot be changed.
bool        objIsProtected(uint32_t handle);
/// Saves mode: if `handle` is a save's folder, its game and save (saves.h).
bool        objSaveOf(uint32_t handle, int* game, int* save);
/// Saves mode: if `handle` is a "Create cache storage" file, its game and size.
bool        objCreateCacheOf(uint32_t handle, int* game, int64_t* size);
/// A "Create cache storage" file was downloaded: the next listing gives it a
/// new handle.
void        objCreateCacheUsed(uint32_t handle);
const Obj*  objGet(uint32_t handle);          // NULL if unknown/deleted
/// Full path ("sdmc:/a/b"); OBJ_ROOT gives the root ("sdmc:/"). In saves
/// mode a path inside a save is "svN:/a/b" (the save is mounted on demand);
/// the root and game folders give "saves:/...", which cannot be opened.
bool        objPath(uint32_t handle, char* out, int outSize);
/// Find or create the handle of `name` in `parent`.
uint32_t    objIntern(uint32_t parent, const char* name, bool isDir);
/// List a folder (OBJ_ROOT for the top level) and return its children's handles.
/// Returns the number of handles, or -1. *out is malloc'd; free it.
int         objList(uint32_t parent, bool recursive, uint32_t** out);
void        objRename(uint32_t handle, const char* newName);
void        objMove(uint32_t handle, uint32_t newParent);
/// Mark `handle` and everything under it as deleted.
void        objForget(uint32_t handle);
bool        objIsHidden(uint32_t parent, const char* name);
/// out = dir + "/" + name. False (and no path) if it does not fit.
bool        objJoin(char* out, int outSize, const char* dir, const char* name);
