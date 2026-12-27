// SPDX-License-Identifier: MIT
#include <errno.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "log.h"

#define LOG_PATH "sdmc:/switch/ounce-mtp/ounce-mtp.log"
#define LOG_PREV LOG_PATH ".1"   // the previous run's log
// Opened per line: a file held open for writing cannot be stat'ed (or read
// over MTP) on this system.
static FILE* g_log;
static bool g_logOn;
static bool g_dirty;   // printed since the last logTakeDirty

static void logBegin(void) { if (g_logOn) g_log = fopen(LOG_PATH, "a"); }
static void logEnd(void) { if (g_log) fclose(g_log); g_log = NULL; }

void logOpen(void) {
    remove(LOG_PREV);
    rename(LOG_PATH, LOG_PREV);
    FILE* f = fopen(LOG_PATH, "w");
    if (f) fclose(f);
    g_logOn = f != NULL;
}

void logClose(void) { g_logOn = false; }

bool logTakeDirty(void) {
    bool d = g_dirty;
    g_dirty = false;
    return d;
}

void logPrintf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    g_dirty = true;
    if (fmt[0] != '\r') {
        bool nested = g_log != NULL;
        if (!nested) logBegin();
        if (g_log) {
            va_start(ap, fmt);
            vfprintf(g_log, fmt, ap);
            va_end(ap);
        }
        if (!nested) logEnd();
    }
}

static const char* strip(const char* p) {
    return strncmp(p, "sdmc:", 5) == 0 ? p + 5 : p;
}

static void hexName(const char* s) {
    char buf[1024];
    int n = snprintf(buf, sizeof(buf), "    bytes:");
    for (const unsigned char* p = (const unsigned char*)s; *p && n < (int)sizeof(buf) - 4; p++)
        n += snprintf(buf + n, sizeof(buf) - n, " %02x", *p);
    logPrintf("%s\n", buf);
}

void logFsDiag(const char* what, const char* sdPath, const char* sdPath2) {
    int err = errno;
    FsFileSystem* fs = fsdevGetDeviceFileSystem("sdmc");
    char a[FS_MAX_PATH] = {0}, b[FS_MAX_PATH] = {0};
    snprintf(a, sizeof(a), "%s", strip(sdPath));
    if (sdPath2) snprintf(b, sizeof(b), "%s", strip(sdPath2));
    Result rc = 0;
    FsDirEntryType type;
    Result rcType = fs ? fsFsGetEntryType(fs, a, &type) : 0;
    if (fs && strcmp(what, "stat") == 0) {
        rc = rcType;
        if (R_SUCCEEDED(rcType) && type == FsDirEntryType_File) {
            FsFile f;
            rc = fsFsOpenFile(fs, a, FsOpenMode_Read, &f);
            if (R_SUCCEEDED(rc)) fsFileClose(&f);
        }
    } else if (fs && strcmp(what, "readdir") == 0) {
        FsDir dir;
        rc = fsFsOpenDirectory(fs, a, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir);
        if (R_SUCCEEDED(rc)) {
            FsDirectoryEntry ent[8];
            s64 n = 0;
            int total = 0;
            while (R_SUCCEEDED(rc = fsDirRead(&dir, &n, 8, ent)) && n > 0) {
                for (s64 i = 0; i < n; i++, total++) {
                    logPrintf("    raw entry %d: type %d '%s'\n", total, ent[i].type, ent[i].name);
                    hexName(ent[i].name);
                }
            }
            logPrintf("    raw fsDirRead: %d entries, last rc 0x%x\n", total, rc);
            fsDirClose(&dir);
        }
    }
    logPrintf("  %s failed: errno %d (%s); native rc 0x%x (module %d, desc %d); entry type rc 0x%x\n",
              what, err, strerror(err), rc, R_MODULE(rc), R_DESCRIPTION(rc), rcType);
    logPrintf("    path '%s'%s%s%s\n", a, sdPath2 ? " -> '" : "", sdPath2 ? b : "", sdPath2 ? "'" : "");
    hexName(sdPath2 ? b : a);
}
