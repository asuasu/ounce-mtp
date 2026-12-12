// SPDX-License-Identifier: MIT
// A minimal MTP responder exposing the SD card as one storage.
// References: "Media Transfer Protocol v1.1" (USB-IF) and PTP (ISO 15740).
#include <dirent.h>
#include <errno.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <switch.h>
#include "log.h"

#include "mtp.h"
#include "objects.h"
#include "saves.h"
#include "usb.h"

// Container types
#define CT_COMMAND  1
#define CT_DATA     2
#define CT_RESPONSE 3
#define HDR 12

// Operations
#define OP_GetDeviceInfo            0x1001
#define OP_OpenSession              0x1002
#define OP_CloseSession             0x1003
#define OP_GetStorageIDs            0x1004
#define OP_GetStorageInfo           0x1005
#define OP_GetNumObjects            0x1006
#define OP_GetObjectHandles         0x1007
#define OP_GetObjectInfo            0x1008
#define OP_GetObject                0x1009
#define OP_DeleteObject             0x100B
#define OP_SendObjectInfo           0x100C
#define OP_SendObject               0x100D
#define OP_GetDevicePropDesc        0x1014
#define OP_GetDevicePropValue       0x1015
#define OP_MoveObject               0x1019
#define OP_GetPartialObject         0x101B
#define OP_GetObjectPropsSupported  0x9801
#define OP_GetObjectPropDesc        0x9802
#define OP_GetObjectPropValue       0x9803
#define OP_SetObjectPropValue       0x9804
#define OP_GetObjectPropList        0x9805
#define OP_SendObjectPropList       0x9808
#define OP_GetPartialObject64       0x95C1

// Responses
#define RC_OK                       0x2001
#define RC_GeneralError             0x2002
#define RC_SessionNotOpen           0x2003
#define RC_InvalidTransactionID     0x2004
#define RC_OperationNotSupported    0x2005
#define RC_IncompleteTransfer       0x2007
#define RC_InvalidStorageID         0x2008
#define RC_InvalidObjectHandle      0x2009
#define RC_DevicePropNotSupported   0x200A
#define RC_StoreFull                0x200C
#define RC_AccessDenied             0x200F
#define RC_ObjectWriteProtected     0x200D
#define RC_NoValidObjectInfo        0x2015
#define RC_InvalidParentObject      0x201A
#define RC_InvalidParameter         0x201D
#define RC_InvalidObjectPropCode    0xA801
#define RC_InvalidDataset           0xA806
#define RC_SpecByGroupUnsupported   0xA807
#define RC_SpecByDepthUnsupported   0xA808

// Formats
#define FMT_Undefined   0x3000
#define FMT_Association 0x3001

// Data types
#define DT_UINT16  0x0004
#define DT_UINT32  0x0006
#define DT_UINT64  0x0008
#define DT_UINT128 0x000A
#define DT_STR     0xFFFF

// Object properties
#define PR_StorageID        0xDC01
#define PR_ObjectFormat     0xDC02
#define PR_ProtectionStatus 0xDC03
#define PR_ObjectSize       0xDC04
#define PR_ObjectFileName   0xDC07
#define PR_DateCreated      0xDC08
#define PR_DateModified     0xDC09
#define PR_ParentObject     0xDC0B
#define PR_PersistentUID    0xDC41
#define PR_Name             0xDC44

#define DPR_FriendlyName    0xD402

static bool g_saves;   // the storage is the games' saves (saves.h), not the SD card
#define CREATE_REPLY 64   // size of a "Create cache storage" file
#define STORAGE_ID (g_saves ? 0x00020001u : 0x00010001u)
#define ROOT       "sdmc:"
#define DEVICE_NAME "Nintendo Switch 2"

static const u16 k_ops[] = {
    OP_GetDeviceInfo, OP_OpenSession, OP_CloseSession, OP_GetStorageIDs,
    OP_GetStorageInfo, OP_GetNumObjects, OP_GetObjectHandles, OP_GetObjectInfo,
    OP_GetObject, OP_DeleteObject, OP_SendObjectInfo, OP_SendObject,
    OP_GetDevicePropDesc, OP_GetDevicePropValue, OP_MoveObject,
    OP_GetPartialObject, OP_GetObjectPropsSupported, OP_GetObjectPropDesc,
    OP_GetObjectPropValue, OP_SetObjectPropValue, OP_GetObjectPropList,
    OP_SendObjectPropList, OP_GetPartialObject64,
};
static const u16 k_props[] = {
    PR_StorageID, PR_ObjectFormat, PR_ProtectionStatus, PR_ObjectSize,
    PR_ObjectFileName, PR_DateCreated, PR_DateModified, PR_ParentObject,
    PR_PersistentUID, PR_Name,
};

typedef struct {
    u32 len;
    u16 type;
    u16 code;
    u32 tid;
    u32 p[5];
} NX_PACKED Container;

static u8* g_cmd;     // command container (0x1000)
static u8* g_rsp;     // response container (0x1000)
static u8* g_buf[2];  // MTP_XFER each
static bool g_session;

// SendObjectInfo leaves the object that SendObject then fills.
static u32 g_sendHandle;
static u64 g_sendSize;   // UINT64_MAX when the host did not say

//---------------------------------------------------------------------------
// Dataset writer / reader
//---------------------------------------------------------------------------
typedef struct { u8* p; u32 n, cap; bool overflow; } W;

static void wput(W* w, const void* v, u32 n) {
    if (w->n + n > w->cap) { w->overflow = true; return; }
    memcpy(w->p + w->n, v, n);
    w->n += n;
}
static void w8(W* w, u8 v)   { wput(w, &v, 1); }
static void w16(W* w, u16 v) { wput(w, &v, 2); }
static void w32(W* w, u32 v) { wput(w, &v, 4); }
static void w64(W* w, u64 v) { wput(w, &v, 8); }

static void wstr(W* w, const char* s) {
    if (!s || !*s) { w8(w, 0); return; }
    u16 tmp[256];
    ssize_t n = utf8_to_utf16(tmp, (const u8*)s, 254);
    if (n < 0) n = 0;
    tmp[n++] = 0;
    w8(w, (u8)n);
    wput(w, tmp, n * 2);
}

static void warr16(W* w, const u16* v, u32 n) {
    w32(w, n);
    for (u32 i = 0; i < n; i++) w16(w, v[i]);
}

// Read a PTP string at *off. Returns false when it runs past `len`.
static bool rstr(const u8* p, u32 len, u32* off, char* out, size_t outSize) {
    if (*off >= len) return false;
    u32 n = p[(*off)++];
    if (*off + n * 2 > len) return false;
    u16 tmp[256];
    memcpy(tmp, p + *off, n * 2);
    *off += n * 2;
    if (n == 0) { out[0] = 0; return true; }
    tmp[n - 1] = 0;
    ssize_t m = utf16_to_utf8((u8*)out, tmp, outSize - 1);
    if (m < 0) return false;
    out[m] = 0;
    return true;
}

static void dateStr(time_t t, char* out, size_t size) {
    struct tm tm;
    gmtime_r(&t, &tm);
    strftime(out, size, "%Y%m%dT%H%M%S", &tm);
}

//---------------------------------------------------------------------------
// Progress
//---------------------------------------------------------------------------
static u64 g_t0, g_lastDraw;

static void progressStart(void) { g_t0 = g_lastDraw = armTicksToNs(armGetSystemTick()); }

static void progress(const char* verb, u64 done, u64 total, bool force) {
    u64 now = armTicksToNs(armGetSystemTick());
    if (!force && now - g_lastDraw < 250000000ull) return;
    g_lastDraw = now;
    double secs = (now - g_t0) / 1e9;
    double mbs = secs > 0 ? done / 1048576.0 / secs : 0;
    if (total == UINT64_MAX)
        logPrintf("\r  %s %.1f MiB  %.1f MiB/s   ", verb, done / 1048576.0, mbs);
    else
        logPrintf("\r  %s %.1f/%.1f MiB  %.1f MiB/s   ", verb, done / 1048576.0, total / 1048576.0, mbs);
    consoleUpdate(NULL);
}

//---------------------------------------------------------------------------
// Transport
//---------------------------------------------------------------------------
static bool respond(const Container* cmd, u16 code, int np, u32 a, u32 b, u32 c) {
    Container* r = (Container*)g_rsp;
    memset(r, 0, sizeof(*r));
    r->len = HDR + np * 4;
    r->type = CT_RESPONSE;
    r->code = code;
    r->tid = cmd->tid;
    r->p[0] = a; r->p[1] = b; r->p[2] = c;
    if (code != RC_OK) logPrintf("  -> error 0x%04x\n", code);
    return R_SUCCEEDED(usbMtpWrite(r, r->len));
}

static void fillHeader(u8* buf, const Container* cmd, u64 total) {
    Container* h = (Container*)buf;
    h->len = total > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)total;
    h->type = CT_DATA;
    h->code = cmd->code;
    h->tid = cmd->tid;
}

// Data phase for a dataset built in g_buf[0] (header space reserved).
static bool sendDataset(const Container* cmd, W* w) {
    if (w->overflow) return false;
    fillHeader(w->p - HDR, cmd, w->n + HDR);
    u32 total = w->n + HDR;
    return R_SUCCEEDED(usbMtpWriteLast(w->p - HDR, total, total % usbMtpPacketSize() == 0));
}

static W datasetWriter(void) {
    return (W){ g_buf[0] + HDR, 0, MTP_CHUNK - HDR, false };
}

// Receive a small data phase (a dataset) into g_buf[0]; *payload points at
// the bytes after the container header.
static bool recvDataset(const u8** payload, u32* len) {
    u32 pkt = usbMtpPacketSize();
    u32 got = 0;
    Result rc0 = usbMtpRead(g_buf[0], pkt, &got);
    if (R_FAILED(rc0) || got < HDR) {
        logPrintf("  dataset: first read failed: rc 0x%x, %u bytes\n", rc0, got);
        return false;
    }
    Container* h = (Container*)g_buf[0];
    if (h->type != CT_DATA || h->len < HDR || h->len > MTP_CHUNK - 0x1000) {
        logPrintf("  dataset: unexpected container type %u code 0x%04x length %u (%u bytes)\n",
                  h->type, h->code, h->len, got);
        return false;
    }
    // Keep the data contiguous: the first packet goes right before the page
    // where the rest of the data lands.
    u8* base = g_buf[0] + 0x1000 - got;
    memmove(base, g_buf[0], got);
    u32 total = ((Container*)base)->len;
    if (got < total) {
        // base + got is g_buf[0] + 0x1000: page-aligned, as usb:ds requires.
        u32 more = 0;
        Result rc1 = got == pkt ? usbMtpRead(base + got, total - got, &more) : 0;
        if (got != pkt || R_FAILED(rc1) || got + more < total) {
            logPrintf("  dataset: short: %u of %u bytes (rc 0x%x)\n", got + more, total, rc1);
            return false;
        }
    }
    // The host follows a phase that fills its last packet with a zero-length
    // packet; it waits for us to take it before it reads our response.
    if (total % pkt == 0) usbMtpReadZlp(2000000000ull);
    *payload = base + HDR;
    *len = total - HDR;
    return true;
}

typedef bool (*Sink)(void* ctx, const u8* data, u32 len);

// Receive the data phase of SendObject in MTP_XFER pieces, overlapping USB
// with `sink` (the SD card write). `expected` is the object size from
// SendObjectInfo/SendObjectPropList, UINT64_MAX when the host did not say
// (SendObjectInfo for 4 GiB or more). A known size sets the length; the
// container length is not trusted past 4 GiB (libmtp wraps it to 32 bits,
// Windows sends an unrelated small number). With an unknown size the phase
// ends on the first short packet.
static bool recvStream(Sink sink, void* ctx, u64* outBytes, const char* verb, u64 expected, bool largeObject) {
    u32 pkt = usbMtpPacketSize();
    u32 got = 0;
    Result rc0 = usbMtpRead(g_buf[1], pkt, &got);
    if (R_FAILED(rc0) || got < HDR) {
        logPrintf("  data phase: first read failed: rc 0x%x, %u bytes\n", rc0, got);
        return false;
    }
    // Copy what we need from the header: g_buf[1] is reused for file data.
    const Container* h = (const Container*)g_buf[1];
    if (h->type != CT_DATA) {
        logPrintf("  data phase: expected data, got container type %u code 0x%04x length %u (%u bytes)\n",
                  h->type, h->code, h->len, got);
        return false;
    }
    const u32 containerLen = h->len;
    u64 len64 = containerLen;
    bool known = containerLen != 0xFFFFFFFFu && !largeObject;
    // A size from SendObjectInfo/SendObjectPropList decides the length, as
    // in Android's MTP server: hosts do not agree on the container length
    // past 4 GiB (libmtp wraps it to 32 bits, Windows sends a small
    // unrelated number, the spec says 0xFFFFFFFF).
    if (expected != UINT64_MAX) {
        len64 = expected + HDR;
        known = true;
        if (containerLen != (u32)len64 && containerLen != 0xFFFFFFFFu)
            logPrintf("  container length %u ignored: using the announced size\n", containerLen);
    }
    if (known && len64 < got) {
        logPrintf("  data phase: container length %u but the first packet has %u bytes (expected %llu)\n",
                  containerLen, got, (unsigned long long)expected);
        return false;
    }
    const u64 total = known ? len64 - HDR : UINT64_MAX;
    u64 remaining = known ? len64 - got : UINT64_MAX;
    u64 bytes = got - HDR;
    progressStart();
    if (got - HDR && sink && !sink(ctx, g_buf[1] + HDR, got - HDR)) sink = NULL;

    // With a known length, the length alone ends the phase (hosts may split
    // their writes so that short packets appear mid-stream). With an unknown
    // length (> 4 GiB) a short packet ends it, except that libmtp sends the
    // 12-byte header on its own first.
    bool done = known ? remaining == 0 : (got < pkt && got != HDR);
    int cur = 0;
    u32 urb = 0, want = 0;
    if (!done) {
        want = (u32)(remaining < MTP_XFER ? remaining : MTP_XFER);
        if (R_FAILED(usbMtpReadPost(g_buf[cur], want, &urb))) return false;
    }
    while (!done) {
        u32 n = 0;
        Result rc = usbMtpReadWait(urb, &n);
        if (R_FAILED(rc)) {
            logPrintf("  USB read failed: rc 0x%x after %llu bytes\n", rc, (unsigned long long)bytes);
            return false;
        }
        if (known) {
            remaining -= n;
            done = remaining == 0;
            if (n == 0 && !done) {   // zero-length packet before the end: host gave up
                logPrintf("  data phase ended early: %llu bytes left\n", (unsigned long long)remaining);
                return false;
            }
        } else {
            done = n < want;
        }
        const u8* data = g_buf[cur];
        if (!done) {
            cur ^= 1;
            want = (u32)(remaining < MTP_XFER ? remaining : MTP_XFER);
            if (R_FAILED(usbMtpReadPost(g_buf[cur], want, &urb))) return false;
        }
        if (n && sink && !sink(ctx, data, n)) sink = NULL; // keep draining
        bytes += n;
        progress(verb, bytes, total, false);
    }
    // Over a known length the host follows a phase that fills its last
    // packet with a zero-length packet.
    if (known && len64 % pkt == 0) usbMtpReadZlp(2000000000ull);
    if (!known) logPrintf("  unknown-length phase: %llu bytes (first transfer %u bytes)\n",
                          (unsigned long long)bytes, got);
    progress(verb, bytes, bytes, true);
    logPrintf("\n");
    *outBytes = bytes;
    return true;
}

// Send `size` bytes of `f` from `offset` as a data phase, reading the next
// chunk from SD while the current one goes over USB.
static bool sendFile(const Container* cmd, FILE* f, u64 offset, u64 size, bool* ioError) {
    u32 pkt = usbMtpPacketSize();
    u64 total = size + HDR;
    bool needZlp = total % pkt == 0;
    *ioError = false;
    if (fseeko(f, offset, SEEK_SET) != 0) *ioError = true;

    int cur = 0;
    fillHeader(g_buf[cur], cmd, total);
    u64 left = size;
    u32 first = (u32)(left < MTP_XFER - HDR ? left : MTP_XFER - HDR);
    if (!*ioError && fread(g_buf[cur] + HDR, 1, first, f) != first) *ioError = true;
    u32 n = first + HDR;
    left -= first;
    u64 sent = 0;
    progressStart();

    for (;;) {
        if (left == 0) {
            if (R_FAILED(usbMtpWriteLast(g_buf[cur], n, needZlp))) return false;
            break;
        }
        u32 urb;
        if (R_FAILED(usbMtpWritePost(g_buf[cur], n, &urb))) return false;
        int nxt = cur ^ 1;
        u32 m = (u32)(left < MTP_XFER ? left : MTP_XFER);
        if (*ioError) memset(g_buf[nxt], 0, m);
        else if (fread(g_buf[nxt], 1, m, f) != m) { *ioError = true; memset(g_buf[nxt], 0, m); }
        u32 got = 0;
        if (R_FAILED(usbMtpWriteWait(urb, &got)) || got != n) return false;
        sent += n;
        progress("send", sent, total, false);
        left -= m;
        cur = nxt;
        n = m;
    }
    progress("send", total, total, true);
    logPrintf("\n");
    return true;
}

//---------------------------------------------------------------------------
// Helpers
//---------------------------------------------------------------------------
static u32 parentParam(u32 p) { return (p == 0xFFFFFFFFu) ? OBJ_ROOT : p; }

static bool storageOk(u32 id) { return id == STORAGE_ID || id == 0xFFFFFFFFu || id == 0; }

// The Switch 2's SD filesystem accepts names with non-ASCII characters when
// creating them, but then leaves them out of directory listings and refuses
// to rename to them, so nothing could list or delete such a file afterwards.
static bool asciiOnly(const char* name) {
    for (const unsigned char* p = (const unsigned char*)name; *p; p++)
        if (*p >= 0x80) return false;
    return true;
}

static bool validName(const char* name) {
    if (!name[0] || !strcmp(name, ".") || !strcmp(name, "..") || strchr(name, '/') ||
        strchr(name, '\\') || strchr(name, ':'))
        return false;
    if (!asciiOnly(name)) {
        logPrintf("refused '%s': the SD card cannot list non-ASCII names\n", name);
        return false;
    }
    return true;
}

// A path for the log: SD card paths without "sdmc:".
static const char* shown(const char* path) { return strncmp(path, "sdmc:", 5) == 0 ? path + 5 : path; }

// "dev:/a/b" -> the device's FS ("sdmc", or a save's "svN") and "/a/b" in
// fsPath (FS_MAX_PATH bytes). NULL for a path the FS cannot take whole.
static FsFileSystem* fsOfPath(const char* path, char* fsPath) {
    const char* colon = strchr(path, ':');
    if (!colon || colon - path >= 16) return NULL;
    char dev[16];
    memcpy(dev, path, colon - path);
    dev[colon - path] = 0;
    const char* p = colon + 1;
    if (p[0] != '/' || strlen(p) >= FS_MAX_PATH) return NULL;   // never act on a truncated path
    memset(fsPath, 0, FS_MAX_PATH);
    memcpy(fsPath, p, strlen(p) + 1);
    return fsdevGetDeviceFileSystem(dev);
}

// Delete a file, or a folder and everything in it. Folders go through the FS
// service's recursive delete, which also removes entries a listing hides.
static int rmTree(const char* path) {
    char fsPath[FS_MAX_PATH];
    FsFileSystem* fs = fsOfPath(path, fsPath);
    if (!fs) return -1;
    // Never the top of a device: on the SD card that is everything, in saves
    // mode it is a whole save (game and save folders are refused before
    // this, so reaching here would be a bug).
    if (strspn(fsPath, "/") == strlen(fsPath)) {
        logPrintf("  refused: will not delete the root of %s\n", path);
        return -1;
    }
    FsDirEntryType type;
    Result rc = fsFsGetEntryType(fs, fsPath, &type);
    if (R_SUCCEEDED(rc))
        rc = type == FsDirEntryType_Dir ? fsFsDeleteDirectoryRecursively(fs, fsPath)
                                        : fsFsDeleteFile(fs, fsPath);
    if (R_FAILED(rc)) {
        logPrintf("  delete failed: rc 0x%x (module %d, desc %d)\n", rc, R_MODULE(rc), R_DESCRIPTION(rc));
        return -1;
    }
    return 0;
}

// Space on the device that `path` is on (the SD card, or one save).
static void storageSpace(const char* path, u64* total, u64* free) {
    struct statvfs st;
    char root[24];
    const char* colon = strchr(path, ':');
    snprintf(root, sizeof(root), "%.*s:/", colon ? (int)(colon - path) : 4, colon ? path : "sdmc");
    *total = *free = 0;
    if (statvfs(root, &st) == 0) {
        *total = (u64)st.f_blocks * st.f_frsize;
        *free = (u64)st.f_bavail * st.f_frsize;
    }
}

static bool propValue(W* w, u32 handle, const Obj* o, const struct stat* st, u16 prop) {
    char date[32];
    switch (prop) {
    case PR_StorageID:        w32(w, STORAGE_ID); return true;
    case PR_ObjectFormat:     w16(w, o->isDir ? FMT_Association : FMT_Undefined); return true;
    case PR_ProtectionStatus: w16(w, 0); return true;
    case PR_ObjectSize:       w64(w, o->isDir ? 0 : (u64)st->st_size); return true;
    case PR_ObjectFileName:
    case PR_Name:             wstr(w, o->name); return true;
    case PR_DateCreated:
    case PR_DateModified:     dateStr(st->st_mtime, date, sizeof(date)); wstr(w, date); return true;
    case PR_ParentObject:     w32(w, o->parent); return true;
    case PR_PersistentUID:    w64(w, handle); w64(w, 0); return true;
    default:                  return false;
    }
}

static u16 propType(u16 prop) {
    switch (prop) {
    case PR_StorageID: case PR_ParentObject: return DT_UINT32;
    case PR_ObjectFormat: case PR_ProtectionStatus: return DT_UINT16;
    case PR_ObjectSize: return DT_UINT64;
    case PR_PersistentUID: return DT_UINT128;
    case PR_ObjectFileName: case PR_Name: case PR_DateCreated: case PR_DateModified: return DT_STR;
    default: return 0;
    }
}

//---------------------------------------------------------------------------
// Operations
//---------------------------------------------------------------------------
static bool opGetDeviceInfo(const Container* c) {
    W w = datasetWriter();
    w16(&w, 100);                         // standard version
    w32(&w, 6);                           // vendor extension: Microsoft
    w16(&w, 100);
    wstr(&w, "microsoft.com: 1.0; android.com: 1.0;");
    w16(&w, 0);                           // functional mode
    warr16(&w, k_ops, sizeof(k_ops) / 2);
    static const u16 events[] = { 0x4002, 0x4003 };
    warr16(&w, events, 2);
    static const u16 devProps[] = { DPR_FriendlyName };
    warr16(&w, devProps, 1);
    warr16(&w, NULL, 0);                  // capture formats
    static const u16 formats[] = { FMT_Undefined, FMT_Association };
    warr16(&w, formats, 2);
    wstr(&w, "Nintendo");
    wstr(&w, DEVICE_NAME);
    wstr(&w, "ounce-mtp 0.0.4");
    wstr(&w, "ounce-mtp");
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetStorageIDs(const Container* c) {
    W w = datasetWriter();
    w32(&w, 1);
    w32(&w, STORAGE_ID);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetStorageInfo(const Container* c) {
    if (c->p[0] != STORAGE_ID) return respond(c, RC_InvalidStorageID, 0, 0, 0, 0);
    u64 total, free;
    if (g_saves) total = free = 1ull << 30;   // each save has its own space; uploads check it
    else storageSpace(ROOT, &total, &free);
    W w = datasetWriter();
    w16(&w, 0x0004);   // removable RAM
    w16(&w, 0x0002);   // generic hierarchical
    w16(&w, 0x0000);   // read-write
    w64(&w, total);
    w64(&w, free);
    w32(&w, 0xFFFFFFFFu);
    wstr(&w, g_saves ? "Saves" : "SD Card");
    wstr(&w, "");
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

// GetObjectHandles / GetNumObjects share the listing.
static int listFor(const Container* c, uint32_t** out, u16* err) {
    if (!storageOk(c->p[0])) { *err = RC_InvalidStorageID; return -1; }
    u32 parent = c->p[2];
    bool recursive = parent == 0;            // 0 = every object in the storage
    parent = parentParam(parent);
    int n = objList(parent, recursive, out);
    if (n < 0) { *err = RC_InvalidParentObject; return -1; }
    u32 fmt = c->p[1];
    if (fmt && fmt != 0xFFFFFFFFu) {         // filter by format
        int k = 0;
        for (int i = 0; i < n; i++) {
            const Obj* o = objGet((*out)[i]);
            u16 f = o && o->isDir ? FMT_Association : FMT_Undefined;
            if (f == fmt) (*out)[k++] = (*out)[i];
        }
        n = k;
    }
    return n;
}

static bool opGetObjectHandles(const Container* c) {
    uint32_t* hs = NULL;
    u16 err = 0;
    int n = listFor(c, &hs, &err);
    if (n < 0) return respond(c, err, 0, 0, 0, 0);
    W w = datasetWriter();
    w32(&w, n);
    for (int i = 0; i < n; i++) w32(&w, hs[i]);
    free(hs);
    if (w.overflow) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetNumObjects(const Container* c) {
    uint32_t* hs = NULL;
    u16 err = 0;
    int n = listFor(c, &hs, &err);
    free(hs);
    if (n < 0) return respond(c, err, 0, 0, 0, 0);
    return respond(c, RC_OK, 1, n, 0, 0);
}

static bool statObj(u32 handle, const Obj** o, struct stat* st, char* path) {
    *o = objGet(handle);
    if (*o && objIsProtected(handle)) {          // saves mode: game and save folders, create files
        memset(st, 0, sizeof(*st));
        st->st_mode = (*o)->isDir ? S_IFDIR : S_IFREG;
        if (!(*o)->isDir) {                      // dated now, so a client never sees a cached copy as current
            st->st_size = CREATE_REPLY;
            st->st_mtime = time(NULL);
        }
        path[0] = 0;
        return true;
    }
    if (!*o || !objPath(handle, path, OBJ_PATH_MAX)) return false;
    if (stat(path, st) == 0) return true;
    logFsDiag("stat", path, NULL);
    return false;
}

static bool opGetObjectInfo(const Container* c) {
    const Obj* o;
    struct stat st;
    char path[OBJ_PATH_MAX], date[32];
    if (!statObj(c->p[0], &o, &st, path)) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    W w = datasetWriter();
    w32(&w, STORAGE_ID);
    w16(&w, o->isDir ? FMT_Association : FMT_Undefined);
    w16(&w, 0);                                         // protection (game/save folders are guarded per operation)
    u64 size = o->isDir ? 0 : (u64)st.st_size;
    w32(&w, size > 0xFFFFFFFFull ? 0xFFFFFFFFu : (u32)size);
    w16(&w, 0); w32(&w, 0); w32(&w, 0); w32(&w, 0);     // thumb format/size/w/h
    w32(&w, 0); w32(&w, 0); w32(&w, 0);                 // image w/h/depth
    w32(&w, o->parent);
    w16(&w, o->isDir ? 0x0001 : 0x0000);                // association: generic folder
    w32(&w, 0);
    w32(&w, 0);                                         // sequence number
    wstr(&w, o->name);
    dateStr(st.st_mtime, date, sizeof(date));
    wstr(&w, date);
    wstr(&w, date);
    wstr(&w, "");
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

// A "Create cache storage" file: each download creates a cache storage (a
// download in pieces creates it on the first one) and returns one line,
// padded to CREATE_REPLY bytes, saying what happened.
static bool getCreateFile(const Container* c, int game, s64 cacheSize, u64 offset, u64 max, bool partial) {
    static char reply[CREATE_REPLY + 1];
    if (offset == 0 || !reply[0]) {
        char name[48], line[CREATE_REPLY + 1];
        if (savesCreateCache(game, cacheSize, name, sizeof(name))) snprintf(line, sizeof(line), "Created %s", name);
        else snprintf(line, sizeof(line), "Not created: see the console log");
        snprintf(reply, sizeof(reply), "%-*.*s\n", CREATE_REPLY - 1, CREATE_REPLY - 1, line);
    }
    u64 n = offset >= CREATE_REPLY ? 0 : CREATE_REPLY - offset;
    if (partial && n > max) n = max;
    W w = datasetWriter();
    wput(&w, reply + offset, (u32)n);
    if (!sendDataset(c, &w)) return false;
    return partial ? respond(c, RC_OK, 1, (u32)n, 0, 0) : respond(c, RC_OK, 0, 0, 0, 0);
}

static bool getObjectRange(const Container* c, u32 handle, u64 offset, u64 max, bool partial) {
    int game;
    s64 cacheSize;
    if (objCreateCacheOf(handle, &game, &cacheSize)) {
        objCreateCacheUsed(handle);
        return getCreateFile(c, game, cacheSize, offset, max, partial);
    }
    const Obj* o;
    struct stat st;
    char path[OBJ_PATH_MAX];
    if (!statObj(handle, &o, &st, path) || o->isDir) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    u64 size = (u64)st.st_size;
    u64 n = offset >= size ? 0 : size - offset;
    if (partial && n > max) n = max;
    FILE* f = fopen(path, "rb");
    if (!f) return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    setvbuf(f, NULL, _IONBF, 0);
    if (!partial || n > (8u << 20)) logPrintf("GET %s (%.1f MiB)\n", shown(path), n / 1048576.0);
    bool ioError;
    bool ok = sendFile(c, f, offset, n, &ioError);
    fclose(f);
    if (!ok) return false;
    if (ioError) return respond(c, RC_IncompleteTransfer, 0, 0, 0, 0);
    return partial ? respond(c, RC_OK, 1, (u32)n, 0, 0) : respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opDeleteObject(const Container* c) {
    u32 h = c->p[0];
    if (h == 0xFFFFFFFFu) return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    int game, save;
    if (objGet(h) && objSaveOf(h, &game, &save) && savesIsCache(game, save)) {   // a whole cache storage
        logPrintf("DELETE cache storage %s / %s\n", savesGameName(game), savesSaveName(game, save));
        bool ok = savesDeleteCache(game, save);
        if (ok) objForget(h);
        return respond(c, ok ? RC_OK : RC_GeneralError, 0, 0, 0, 0);
    }
    if (objGet(h) && objIsProtected(h)) {
        logPrintf("DELETE refused: game and save folders are protected\n");
        return respond(c, RC_ObjectWriteProtected, 0, 0, 0, 0);
    }
    char path[OBJ_PATH_MAX];
    if (!objGet(h) || !objPath(h, path, sizeof(path))) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    logPrintf("DELETE %s\n", shown(path));
    int rc = rmTree(path);
    objForget(h);
    if (!savesCommit(path)) rc = -1;
    return respond(c, rc == 0 ? RC_OK : RC_GeneralError, 0, 0, 0, 0);
}

// Create the object announced by SendObjectInfo or SendObjectPropList: a
// folder right away, a file that the following SendObject fills. `size` is
// UINT64_MAX when the host did not say (4 GiB or more in SendObjectInfo).
static bool beginSend(const Container* c, u32 parent, u16 format, u64 size, const char* name) {
    if (objIsVirtual(parent)) return respond(c, RC_AccessDenied, 0, 0, 0, 0);   // only inside a save
    if (!validName(name) || objIsHidden(parent, name)) return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    char ppath[OBJ_PATH_MAX], path[OBJ_PATH_MAX];
    if (!objPath(parent, ppath, sizeof(ppath)) || !objJoin(path, sizeof(path), ppath, name))
        return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    bool isDir = format == FMT_Association;

    if (isDir) {
        logPrintf("MKDIR %s\n", shown(path));
        if (mkdir(path, 0777) != 0 && errno != EEXIST) {
            logFsDiag("mkdir", path, NULL);
            return respond(c, RC_AccessDenied, 0, 0, 0, 0);
        }
        if (!savesCommit(path)) return respond(c, RC_GeneralError, 0, 0, 0, 0);
        g_sendHandle = 0;
    } else {
        u64 total, free;
        storageSpace(path, &total, &free);
        if (size != UINT64_MAX && size > free) return respond(c, RC_StoreFull, 0, 0, 0, 0);
        FILE* f = fopen(path, "wb");
        if (!f) return respond(c, RC_AccessDenied, 0, 0, 0, 0);
        fclose(f);
    }
    u32 h = objIntern(parent, name, isDir);
    if (!h) return respond(c, RC_GeneralError, 0, 0, 0, 0);
    if (!isDir) {
        g_sendHandle = h;
        g_sendSize = size;
    }
    return respond(c, RC_OK, 3, STORAGE_ID, parent == OBJ_ROOT ? 0xFFFFFFFFu : parent, h);
}

// Storage and parent parameters shared by both operations: 0 when they are
// valid, else the response code.
static u16 sendTarget(const Container* c, u32* parent) {
    if (!storageOk(c->p[0])) return RC_InvalidStorageID;
    *parent = parentParam(c->p[1]);
    if (*parent != OBJ_ROOT) {
        const Obj* po = objGet(*parent);
        if (!po || !po->isDir) return RC_InvalidParentObject;
    }
    return 0;
}

static bool opSendObjectInfo(const Container* c) {
    const u8* d;
    u32 len;
    if (!recvDataset(&d, &len)) return false;
    u32 parent;
    u16 err = sendTarget(c, &parent);
    if (err) return respond(c, err, 0, 0, 0, 0);
    if (len < 53) return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    u16 format;
    u32 size32;
    memcpy(&format, d + 4, 2);
    memcpy(&size32, d + 8, 4);
    u32 off = 52;
    char name[768];
    if (!rstr(d, len, &off, name, sizeof(name))) return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    return beginSend(c, parent, format, size32 == 0xFFFFFFFFu ? UINT64_MAX : size32, name);
}

// Skip one property value of `type`; false when it runs past `len`.
static bool skipValue(const u8* d, u32 len, u32* off, u16 type) {
    static const u8 sizes[] = { 0, 1, 1, 2, 2, 4, 4, 8, 8, 16, 16 };
    if (type == DT_STR) {
        if (*off >= len) return false;
        *off += 1 + d[*off] * 2;
        return *off <= len;
    }
    if (type >= 1 && type <= 10) {
        *off += sizes[type];
        return *off <= len;
    }
    if (type >= 0x4001 && type <= 0x400A) {     // arrays: count, then elements
        u32 n;
        if (*off + 4 > len) return false;
        memcpy(&n, d + *off, 4);
        *off += 4;
        u64 bytes = (u64)n * sizes[type - 0x4000];
        if (bytes > len - *off) return false;
        *off += (u32)bytes;
        return true;
    }
    return false;
}

// SendObjectPropList: like SendObjectInfo, but the size comes as 64 bits in
// the parameters (Windows uses it). Only the file name is used from the list.
static bool opSendObjectPropList(const Container* c) {
    const u8* d;
    u32 len;
    if (!recvDataset(&d, &len)) return false;
    u32 parent;
    u16 err = sendTarget(c, &parent);
    if (err) return respond(c, err, 0, 0, 0, 0);
    u16 format = (u16)c->p[2];
    u64 size = ((u64)c->p[3] << 32) | c->p[4];
    char name[768];
    bool haveName = false;
    u32 count, off = 4;
    if (len < 4) return respond(c, RC_InvalidDataset, 0, 0, 0, 0);
    memcpy(&count, d, 4);
    for (u32 i = 0; i < count; i++) {
        u16 pc, dt;
        if (off + 8 > len) return respond(c, RC_InvalidDataset, 0, 0, 0, 0);
        memcpy(&pc, d + off + 4, 2);
        memcpy(&dt, d + off + 6, 2);
        off += 8;
        bool ok = (pc == PR_ObjectFileName && dt == DT_STR)
                      ? (haveName = rstr(d, len, &off, name, sizeof(name)))
                      : skipValue(d, len, &off, dt);
        if (!ok) return respond(c, RC_InvalidDataset, 0, 0, 0, 0);
    }
    if (!haveName) return respond(c, RC_InvalidDataset, 0, 0, 0, 0);
    logPrintf("SendObjectPropList: format 0x%04x, size %llu, %u properties, %u bytes\n", format,
              (unsigned long long)size, count, len);
    return beginSend(c, parent, format, size, name);
}

// SendObject's data goes to the FS service directly (not stdio), into a file
// created at its final size when that is known. Measured over USB 3: fwrite
// in 1 MiB pieces wrote 64 MiB/s, this writes about 120 MiB/s.
// When the size is unknown (4 GiB or more), the file is grown ahead of the
// data in GROW_STEP pieces instead of by every write, and trimmed at the end.
#define GROW_STEP (1ull << 30)

typedef struct {
    FsFile file;
    s64 off;      // bytes written
    s64 size;     // current file size (>= off)
    Result rc;
    const char* path;
    FsFileSystem* fs;     // for reopening in a save
    char fsPath[FS_MAX_PATH];
    bool save;            // in a save: written empty-first and committed in steps
    s64 committed;        // bytes already committed (saves)
    s64 step;             // commit after this many bytes (saves.h savesWriteStep)
} FileSink;

// Make the file at least `end` bytes long, reserving up to GROW_STEP more
// (never more than the free space). On failure the write that follows
// extends the file itself (append mode) and reports a full card.
static void sinkReserve(FileSink* s, s64 end) {
    // Not in saves: their journal cannot hold a GiB of reserved space, and
    // the files are small anyway. Append mode extends the file as it goes.
    if (end <= s->size || savesIsSavePath(s->path)) return;
    u64 total, free;
    storageSpace(s->path, &total, &free);
    s64 want = end + (s64)GROW_STEP;
    if ((u64)(want - s->size) > free) want = s->size + (s64)free;
    if (want < end) return;
    if (R_SUCCEEDED(fsFileSetSize(&s->file, want))) s->size = want;
}

static bool sinkWrite(FileSink* s, const u8* data, u32 len) {
    sinkReserve(s, s->off + len);
    Result rc = fsFileWrite(&s->file, s->off, data, len, FsWriteOption_None);
    if (R_FAILED(rc)) { s->rc = rc; return false; }
    s->off += len;
    if (s->off > s->size) s->size = s->off;
    if (s->save && s->off - s->committed >= s->step) {
        // Commit needs the file closed; reopen to append the rest.
        rc = fsFileFlush(&s->file);
        fsFileClose(&s->file);
        if (R_SUCCEEDED(rc) && !savesCommit(s->path)) rc = MAKERESULT(Module_Libnx, LibnxError_IoError);
        if (R_SUCCEEDED(rc)) rc = fsFsOpenFile(s->fs, s->fsPath, FsOpenMode_Write | FsOpenMode_Append, &s->file);
        if (R_FAILED(rc)) {
            s->rc = rc;
            s->fs = NULL;    // the file is closed
            return false;
        }
        s->committed = s->off;
    }
    return true;
}

static bool fileSink(void* ctx, const u8* data, u32 len) {
    FileSink* s = ctx;
    if (!s->save) return sinkWrite(s, data, len);
    // In a save, never put more than a step in the journal before a commit.
    while (len) {
        s64 room = s->step - (s->off - s->committed);
        u32 n = len < room ? len : (u32)room;
        if (!sinkWrite(s, data, n)) return false;
        data += n;
        len -= n;
    }
    return true;
}

// Create `path` for writing; `size` may be UINT64_MAX (4 GiB or more).
static bool sinkOpen(FileSink* s, const char* path, u64 size) {
    memset(s, 0, sizeof(*s));
    s->path = path;
    char* p = s->fsPath;
    FsFileSystem* fs = fsOfPath(path, p);
    if (!fs) return false;
    s->fs = fs;
    s->save = savesIsSavePath(path);
    s->step = savesWriteStep(path);
    if (s->save) {
        u64 total, free;
        storageSpace(path, &total, &free);
        logPrintf("  save: %.1f of %.1f MiB free\n", free / 1048576.0, total / 1048576.0);
    }
    s->size = size != UINT64_MAX && !s->save ? (s64)size : 0;
    fsFsDeleteFile(fs, p);
    Result rc = fsFsCreateFile(fs, p, s->size, 0);
    if (R_SUCCEEDED(rc)) rc = fsFsOpenFile(fs, p, FsOpenMode_Write | FsOpenMode_Append, &s->file);
    if (R_FAILED(rc)) { logPrintf("  open failed: rc 0x%x\n", rc); return false; }
    return true;
}

// Close; trims the file to what was written.
static void sinkClose(FileSink* s) {
    if (!s->fs) return;   // a save commit failed and left the file closed
    Result rc = 0;
    if (s->size != s->off) rc = fsFileSetSize(&s->file, s->off);
    if (R_SUCCEEDED(rc)) rc = fsFileFlush(&s->file);
    if (R_FAILED(rc) && !s->rc) s->rc = rc;
    fsFileClose(&s->file);
}

static bool opSendObject(const Container* c) {
    u32 h = g_sendHandle;
    g_sendHandle = 0;
    char path[OBJ_PATH_MAX];
    FileSink s;
    bool open = h && objGet(h) && objPath(h, path, sizeof(path)) && sinkOpen(&s, path, g_sendSize);
    if (open) {
        if (g_sendSize != UINT64_MAX) logPrintf("PUT %s (%.1f MiB)\n", shown(path), g_sendSize / 1048576.0);
        else logPrintf("PUT %s\n", shown(path));
    }
    u64 bytes = 0;
    u64 t0 = armTicksToNs(armGetSystemTick());
    bool ok = recvStream(open ? fileSink : NULL, &s, &bytes, "recv", g_sendSize, g_sendSize == UINT64_MAX);
    if (open) sinkClose(&s);
    u64 ns = armTicksToNs(armGetSystemTick()) - t0;
    if (!ok) {
        if (open) { unlink(path); objForget(h); savesCommit(path); }
        return false;
    }
    if (!open) return respond(c, RC_NoValidObjectInfo, 0, 0, 0, 0);
    if (bytes > (8u << 20))
        logPrintf("  %.1f MiB in %.2fs = %.1f MiB/s\n", bytes / 1048576.0, ns / 1e9,
                  bytes / 1048576.0 / (ns / 1e9));
    if (R_FAILED(s.rc)) {
        logPrintf("  write failed: rc 0x%x (module %d, desc %d)\n", s.rc, R_MODULE(s.rc), R_DESCRIPTION(s.rc));
        unlink(path);
        objForget(h);
        savesCommit(path);
        // FS "not enough free space" is 2-30..2-45 on Horizon; report it as a full store.
        bool full = R_MODULE(s.rc) == 2 && R_DESCRIPTION(s.rc) >= 30 && R_DESCRIPTION(s.rc) <= 45;
        return respond(c, full ? RC_StoreFull : RC_GeneralError, 0, 0, 0, 0);
    }
    if (!savesCommit(path)) {                    // a save that cannot keep the file
        unlink(path);
        objForget(h);
        savesCommit(path);
        return respond(c, RC_StoreFull, 0, 0, 0, 0);
    }
    return respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opMoveObject(const Container* c) {
    u32 h = c->p[0];
    u32 parent = parentParam(c->p[2]);
    const Obj* o = objGet(h);
    if (!o) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    if (parent != OBJ_ROOT) {
        const Obj* po = objGet(parent);
        if (!po || !po->isDir) return respond(c, RC_InvalidParentObject, 0, 0, 0, 0);
    }
    // Saves mode: only within one save (across saves the rename fails).
    if (objIsProtected(h) || objIsVirtual(parent)) return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    char from[OBJ_PATH_MAX], ppath[OBJ_PATH_MAX], to[OBJ_PATH_MAX];
    if (!objPath(h, from, sizeof(from)) || !objPath(parent, ppath, sizeof(ppath)) ||
        !objJoin(to, sizeof(to), ppath, o->name))
        return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    // Moving a folder into itself would detach it from the tree.
    for (u32 p = parent; p != OBJ_ROOT; ) {
        if (p == h) return respond(c, RC_InvalidParentObject, 0, 0, 0, 0);
        const Obj* po = objGet(p);
        if (!po) break;
        p = po->parent;
    }
    logPrintf("MOVE %s -> %s\n", shown(from), shown(to));
    if (rename(from, to) != 0) {
        logFsDiag("rename", from, to);
        return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    }
    objMove(h, parent);
    return respond(c, savesCommit(to) ? RC_OK : RC_GeneralError, 0, 0, 0, 0);
}

static bool opGetObjectPropsSupported(const Container* c) {
    W w = datasetWriter();
    warr16(&w, k_props, sizeof(k_props) / 2);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetObjectPropDesc(const Container* c) {
    u16 prop = (u16)c->p[0];
    u16 type = propType(prop);
    if (!type) return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);
    W w = datasetWriter();
    w16(&w, prop);
    w16(&w, type);
    w8(&w, prop == PR_ObjectFileName ? 1 : 0);   // get/set
    switch (type) {                              // default value
    case DT_UINT16:  w16(&w, 0); break;
    case DT_UINT32:  w32(&w, 0); break;
    case DT_UINT64:  w64(&w, 0); break;
    case DT_UINT128: w64(&w, 0); w64(&w, 0); break;
    default:         w8(&w, 0); break;
    }
    w32(&w, 0);    // group code
    w8(&w, 0);     // form: none
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetObjectPropValue(const Container* c) {
    const Obj* o;
    struct stat st;
    char path[OBJ_PATH_MAX];
    if (!statObj(c->p[0], &o, &st, path)) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    W w = datasetWriter();
    if (!propValue(&w, c->p[0], o, &st, (u16)c->p[1])) return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opSetObjectPropValue(const Container* c) {
    const u8* d;
    u32 len;
    if (!recvDataset(&d, &len)) return false;
    u32 h = c->p[0];
    const Obj* o = objGet(h);
    if (!o) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    if (c->p[1] != PR_ObjectFileName || objIsProtected(h)) return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    u32 off = 0;
    char name[768];
    if (!rstr(d, len, &off, name, sizeof(name)) || !validName(name) || objIsHidden(o->parent, name))
        return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    char from[OBJ_PATH_MAX], ppath[OBJ_PATH_MAX], to[OBJ_PATH_MAX];
    if (!objPath(h, from, sizeof(from)) || !objPath(o->parent, ppath, sizeof(ppath)) ||
        !objJoin(to, sizeof(to), ppath, name))
        return respond(c, RC_InvalidParameter, 0, 0, 0, 0);
    logPrintf("RENAME %s -> %s\n", shown(from), name);
    if (rename(from, to) != 0) {
        logFsDiag("rename", from, to);
        return respond(c, RC_AccessDenied, 0, 0, 0, 0);
    }
    objRename(h, name);
    return respond(c, savesCommit(to) ? RC_OK : RC_GeneralError, 0, 0, 0, 0);
}

// GetObjectPropList: properties of one object (depth 0) or of a folder's
// children (depth 1) in one data phase. Windows lists folders with it.
// Deeper listings (the whole card) are refused; hosts then fall back to
// GetObjectHandles.
static bool opGetObjectPropList(const Container* c) {
    u32 handle = c->p[0], fmt = c->p[1], prop = c->p[2], depth = c->p[4];
    if (prop == 0) return respond(c, RC_SpecByGroupUnsupported, 0, 0, 0, 0);
    if (prop != 0xFFFFFFFFu && !propType((u16)prop)) return respond(c, RC_InvalidObjectPropCode, 0, 0, 0, 0);

    uint32_t* hs = NULL;
    int n;
    if (depth == 0) {
        if (handle == 0 || handle == 0xFFFFFFFFu) return respond(c, RC_SpecByDepthUnsupported, 0, 0, 0, 0);
        if (!objGet(handle)) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
        hs = malloc(sizeof(*hs));
        if (!hs) return respond(c, RC_GeneralError, 0, 0, 0, 0);
        hs[0] = handle;
        n = 1;
    } else if (depth == 1) {
        u32 parent = (handle == 0 || handle == 0xFFFFFFFFu) ? OBJ_ROOT : handle;
        const Obj* po = parent == OBJ_ROOT ? NULL : objGet(parent);
        if (parent != OBJ_ROOT && !po) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
        n = (po && !po->isDir) ? 0 : objList(parent, false, &hs);
        if (n < 0) return respond(c, RC_InvalidObjectHandle, 0, 0, 0, 0);
    } else {
        return respond(c, RC_SpecByDepthUnsupported, 0, 0, 0, 0);
    }

    // File data buffers are free here; a folder of ~10,000 entries fits.
    W w = { g_buf[0] + HDR, 0, MTP_XFER - HDR, false };
    w32(&w, 0);                                   // element count, filled in below
    u32 count = 0;
    for (int i = 0; i < n && !w.overflow; i++) {
        const Obj* o;
        struct stat st;
        char path[OBJ_PATH_MAX];
        if (!statObj(hs[i], &o, &st, path)) continue;   // vanished since the listing
        if (fmt && fmt != 0xFFFFFFFFu && fmt != (o->isDir ? FMT_Association : FMT_Undefined)) continue;
        for (u32 k = 0; k < sizeof(k_props) / 2; k++) {
            u16 pc = k_props[k];
            if (prop != 0xFFFFFFFFu && prop != pc) continue;
            w32(&w, hs[i]);
            w16(&w, pc);
            w16(&w, propType(pc));
            propValue(&w, hs[i], o, &st, pc);
            count++;
        }
    }
    free(hs);
    if (w.overflow) {
        logPrintf("folder too large for GetObjectPropList\n");
        return respond(c, RC_GeneralError, 0, 0, 0, 0);
    }
    memcpy(w.p, &count, 4);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetDevicePropDesc(const Container* c) {
    if (c->p[0] != DPR_FriendlyName) return respond(c, RC_DevicePropNotSupported, 0, 0, 0, 0);
    W w = datasetWriter();
    w16(&w, DPR_FriendlyName);
    w16(&w, DT_STR);
    w8(&w, 0);
    wstr(&w, DEVICE_NAME);
    wstr(&w, DEVICE_NAME);
    w8(&w, 0);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

static bool opGetDevicePropValue(const Container* c) {
    if (c->p[0] != DPR_FriendlyName) return respond(c, RC_DevicePropNotSupported, 0, 0, 0, 0);
    W w = datasetWriter();
    wstr(&w, DEVICE_NAME);
    return sendDataset(c, &w) && respond(c, RC_OK, 0, 0, 0, 0);
}

// Operations with a host->device data phase; an error before reading it
// must still drain it.
static bool hasDataOut(u16 op) {
    return op == OP_SendObjectInfo || op == OP_SendObject || op == OP_SetObjectPropValue ||
           op == 0x1016 /* SetDevicePropValue */ || op == OP_SendObjectPropList ||
           op == 0x9811 /* SetObjectReferences */;
}

static bool drainData(void) {
    u64 n;
    return recvStream(NULL, NULL, &n, "skip", UINT64_MAX, false);
}

bool mtpHandle(const u8* data, u32 len) {
    if (len < HDR) return true;                 // zero-length packet: ignore
    Container c = { 0 };
    memcpy(&c, data, len < sizeof(c) ? len : sizeof(c));
    if (c.type != CT_COMMAND) return true;      // stray data: ignore
    int np = (int)(c.len - HDR) / 4;
    for (int i = np; i < 5; i++) c.p[i] = 0;

    if (c.code != OP_GetDeviceInfo && c.code != OP_OpenSession && !g_session) {
        if (hasDataOut(c.code) && !drainData()) return false;
        return respond(&c, RC_SessionNotOpen, 0, 0, 0, 0);
    }

    switch (c.code) {
    case OP_GetDeviceInfo:   return opGetDeviceInfo(&c);
    case OP_OpenSession:
        // Re-opening is allowed: some hosts do it after a reconnect.
        logPrintf("session opened\n");
        g_session = true;
        return respond(&c, RC_OK, 0, 0, 0, 0);
    case OP_CloseSession:
        logPrintf("session closed\n");
        g_session = false;
        return respond(&c, RC_OK, 0, 0, 0, 0);
    case OP_GetStorageIDs:   return opGetStorageIDs(&c);
    case OP_GetStorageInfo:  return opGetStorageInfo(&c);
    case OP_GetNumObjects:   return opGetNumObjects(&c);
    case OP_GetObjectHandles: return opGetObjectHandles(&c);
    case OP_GetObjectInfo:   return opGetObjectInfo(&c);
    case OP_GetObject:       return getObjectRange(&c, c.p[0], 0, 0, false);
    case OP_GetPartialObject: return getObjectRange(&c, c.p[0], c.p[1], c.p[2], true);
    case OP_GetPartialObject64:
        return getObjectRange(&c, c.p[0], (u64)c.p[1] | ((u64)c.p[2] << 32), c.p[3], true);
    case OP_DeleteObject:    return opDeleteObject(&c);
    case OP_SendObjectInfo:  return opSendObjectInfo(&c);
    case OP_SendObject:      return opSendObject(&c);
    case OP_MoveObject:      return opMoveObject(&c);
    case OP_GetObjectPropsSupported: return opGetObjectPropsSupported(&c);
    case OP_GetObjectPropDesc:  return opGetObjectPropDesc(&c);
    case OP_GetObjectPropValue: return opGetObjectPropValue(&c);
    case OP_SetObjectPropValue: return opSetObjectPropValue(&c);
    case OP_GetObjectPropList:  return opGetObjectPropList(&c);
    case OP_SendObjectPropList: return opSendObjectPropList(&c);
    case OP_GetDevicePropDesc:  return opGetDevicePropDesc(&c);
    case OP_GetDevicePropValue: return opGetDevicePropValue(&c);
    default:
        logPrintf("unsupported op 0x%04x\n", c.code);
        if (hasDataOut(c.code) && !drainData()) return false;
        return respond(&c, RC_OperationNotSupported, 0, 0, 0, 0);
    }
}

bool mtpInit(void) {
    g_cmd = aligned_alloc(0x1000, 0x1000);
    g_rsp = aligned_alloc(0x1000, 0x1000);
    g_buf[0] = aligned_alloc(0x1000, MTP_XFER);
    g_buf[1] = aligned_alloc(0x1000, MTP_XFER);
    objInit(ROOT);
    return g_cmd && g_rsp && g_buf[0] && g_buf[1];
}

void mtpExit(void) {
    free(g_buf[1]); free(g_buf[0]); free(g_rsp); free(g_cmd);
}

void mtpReset(void) {
    g_session = false;
    g_sendHandle = 0;
}

uint8_t* mtpCommandBuffer(void) { return g_cmd; }

void mtpSetSavesMode(bool on) {
    mtpReset();
    g_saves = on;
    objReset(on);
}
