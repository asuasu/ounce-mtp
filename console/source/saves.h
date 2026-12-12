// SPDX-License-Identifier: MIT
// Game saves and cache storage, shown as a folder tree:
//   /<game> [<title id>]/<save>/...
// where <save> is a user's nickname, "Device", or "Cache" / "Cache N".
// Each save is mounted on demand as its own fsdev device ("sv0:" ...), so
// the files inside it use ordinary paths. Every change must be committed
// (savesCommit), or the console throws it away.
#pragma once
#include <stdbool.h>
#include <stdint.h>

/// Read the list of saves (and the game and user names). Returns the number
/// of saves, or -1.
int  savesScan(void);
/// Unmount every save and forget the list.
void savesClear(void);

int         savesGameCount(void);
const char* savesGameName(int game);
int         savesSaveCount(int game);
const char* savesSaveName(int game, int save);

/// Find a game / a save of `game` by its folder name; -1 if none.
int  savesFindGame(const char* name);
int  savesFindSave(int game, const char* name);

/// Mount the save if needed and write its root ("svN:/") to `out`.
bool savesRoot(int game, int save, char* out, int outSize);
/// Commit the save that `path` ("svN:/...") is in. Paths elsewhere succeed.
bool savesCommit(const char* path);
/// Is this save a cache storage (which may be deleted and created here)?
bool savesIsCache(int game, int save);
/// Delete a cache storage and scan again (indexes change).
bool savesDeleteCache(int game, int save);
/// Create a cache storage of `size` bytes for `game` (on the SD card) and
/// scan again; its folder name goes to `name`.
bool savesCreateCache(int game, s64 size, char* name, int nameSize);
/// The cache index savesCreateCache would use for `game` (the lowest free one).
int  savesNextCacheIndex(int game);
/// Most bytes to write to the save that `path` is in between commits (it
/// keeps uncommitted changes in a journal of fixed size).
s64  savesWriteStep(const char* path);
/// True if `path` is inside a mounted save.
bool savesIsSavePath(const char* path);
