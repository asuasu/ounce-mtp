// SPDX-License-Identifier: MIT
// Test GetObjectPropList over raw USB, the way Windows lists folders.
// libmtp never sends it to 057e:201d (its "Android bugs" flags turn it off),
// so this talks MTP directly.
//   mtp-proplist [/remote/folder]
// Lists the folder from one GetObjectPropList and checks it against
// GetObjectHandles + GetObjectPropValue, plus the refused parameter cases.
// Quit other MTP apps first: only one program can hold the interface.
// Build: cc mtp-proplist.c $(pkg-config --cflags --libs libusb-1.0)
#include <libusb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define VID 0x057e
#define PID 0x201d
#define HDR 12

static libusb_device_handle* g_h;
static uint8_t g_in, g_out;
static int g_mps;
static uint32_t g_tid;
static int g_fail;

static uint8_t* g_data;        // last data phase (payload after the header)
static uint32_t g_dataLen;
#define DATA_CAP (64u << 20)

static uint16_t rd16(const uint8_t* p) { return p[0] | p[1] << 8; }
static uint32_t rd32(const uint8_t* p) { return rd16(p) | (uint32_t)rd16(p + 2) << 16; }
static uint64_t rd64(const uint8_t* p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static void check(int ok, const char* what) {
    printf("%s  %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) g_fail++;
}

// One transaction without a host->device data phase. Returns the response
// code (0 on a transport error); the data phase, if any, is in g_data.
static uint16_t transact(uint16_t op, int np, const uint32_t* p, uint32_t* rparams) {
    uint8_t cmd[HDR + 20];
    uint32_t len = HDR + np * 4, tid = ++g_tid;
    memset(cmd, 0, sizeof(cmd));
    memcpy(cmd, &len, 4);
    cmd[4] = 1;
    memcpy(cmd + 6, &op, 2);
    memcpy(cmd + 8, &tid, 4);
    memcpy(cmd + HDR, p, np * 4);
    int n = 0;
    if (libusb_bulk_transfer(g_h, g_out, cmd, len, &n, 5000) || n != (int)len) return 0;

    static uint8_t* buf;
    if (!buf) buf = malloc(DATA_CAP);
    g_dataLen = 0;
    for (;;) {
        if (libusb_bulk_transfer(g_h, g_in, buf, DATA_CAP, &n, 30000)) return 0;
        if (n < HDR) continue;
        uint16_t type = rd16(buf + 4);
        uint32_t clen = rd32(buf);
        if (type == 2) {                       // data: read until the container length
            uint32_t got = n;
            while (got < clen) {
                if (libusb_bulk_transfer(g_h, g_in, buf + got, DATA_CAP - got, &n, 30000)) return 0;
                got += n;
            }
            if (clen % g_mps == 0) libusb_bulk_transfer(g_h, g_in, buf + got, g_mps, &n, 1000);  // ZLP
            g_data = buf + HDR;
            g_dataLen = clen - HDR;
            continue;
        }
        if (type == 3) {
            if (rparams) memcpy(rparams, buf + HDR, n - HDR > 20 ? 20 : n - HDR);
            return rd16(buf + 6);
        }
    }
}

static const char* str(const uint8_t* p, uint32_t* off, char* out, int cap) {
    int n = p[(*off)++], k = 0;
    for (int i = 0; i < n; i++) {
        uint16_t ch = rd16(p + *off + i * 2);
        if (ch && k < cap - 1) out[k++] = ch < 0x80 ? (char)ch : '?';
    }
    out[k] = 0;
    *off += n * 2;
    return out;
}

typedef struct {
    uint32_t handle, parent, storage;
    uint16_t format;
    uint64_t size;
    char name[256], modified[32];
    int props;
} Entry;

// Parse a property list into entries (one per handle, in order).
static int parsePropList(const uint8_t* d, uint32_t len, Entry* e, int cap) {
    uint32_t count = rd32(d), off = 4;
    int n = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (off + 8 > len) return -1;
        uint32_t h = rd32(d + off);
        uint16_t pc = rd16(d + off + 4), dt = rd16(d + off + 6);
        off += 8;
        if (n == 0 || e[n - 1].handle != h) {
            if (n == cap) return -1;
            memset(&e[n], 0, sizeof(e[n]));
            e[n++].handle = h;
        }
        Entry* x = &e[n - 1];
        x->props++;
        uint64_t v = 0;
        char s[256];
        switch (dt) {
        case 0x0004: v = rd16(d + off); off += 2; break;
        case 0x0006: v = rd32(d + off); off += 4; break;
        case 0x0008: v = rd64(d + off); off += 8; break;
        case 0x000A: v = rd64(d + off); off += 16; break;
        case 0xFFFF: str(d, &off, s, sizeof(s)); break;
        default: return -1;
        }
        if (off > len) return -1;
        switch (pc) {
        case 0xDC01: x->storage = (uint32_t)v; break;
        case 0xDC02: x->format = (uint16_t)v; break;
        case 0xDC04: x->size = v; break;
        case 0xDC07: snprintf(x->name, sizeof(x->name), "%s", s); break;
        case 0xDC09: snprintf(x->modified, sizeof(x->modified), "%s", s); break;
        case 0xDC0B: x->parent = (uint32_t)v; break;
        }
    }
    return off == len ? n : -1;
}

static int propList(uint32_t handle, uint32_t prop, uint32_t depth, Entry* e, int cap, uint16_t* rc) {
    uint32_t p[5] = { handle, 0, prop, 0, depth };
    *rc = transact(0x9805, 5, p, NULL);
    if (*rc != 0x2001) return -1;
    return parsePropList(g_data, g_dataLen, e, cap);
}

int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "/";
    if (libusb_init(NULL)) return 1;
    g_h = libusb_open_device_with_vid_pid(NULL, VID, PID);
    if (!g_h) { fprintf(stderr, "console not found\n"); return 1; }
    libusb_device* dev = libusb_get_device(g_h);
    struct libusb_config_descriptor* cfg;
    if (libusb_get_active_config_descriptor(dev, &cfg)) return 1;
    const struct libusb_interface_descriptor* id = &cfg->interface[0].altsetting[0];
    for (int i = 0; i < id->bNumEndpoints; i++) {
        const struct libusb_endpoint_descriptor* ep = &id->endpoint[i];
        if ((ep->bmAttributes & 3) != LIBUSB_TRANSFER_TYPE_BULK) continue;
        if (ep->bEndpointAddress & 0x80) { g_in = ep->bEndpointAddress; g_mps = ep->wMaxPacketSize; }
        else g_out = ep->bEndpointAddress;
    }
    libusb_free_config_descriptor(cfg);
    if (libusb_claim_interface(g_h, 0)) { fprintf(stderr, "cannot claim the interface (another MTP app?)\n"); return 1; }

    uint32_t one = 1;
    if (transact(0x1002, 1, &one, NULL) != 0x2001) { fprintf(stderr, "OpenSession failed\n"); return 1; }

    static Entry e[20000];
    uint16_t rc;
    // Walk to the folder by names, listing each level with GetObjectPropList.
    uint32_t folder = 0;
    char* p = strdup(path);
    for (char* tok = strtok(p, "/"); tok; tok = strtok(NULL, "/")) {
        int n = propList(folder ? folder : 0xFFFFFFFFu, 0xFFFFFFFFu, 1, e, 20000, &rc);
        uint32_t next = 0;
        for (int i = 0; i < n; i++) if (strcmp(e[i].name, tok) == 0 && e[i].format == 0x3001) next = e[i].handle;
        if (!next) { fprintf(stderr, "no folder '%s' (rc 0x%04x)\n", tok, rc); return 1; }
        folder = next;
    }

    int n = propList(folder ? folder : 0xFFFFFFFFu, 0xFFFFFFFFu, 1, e, 20000, &rc);
    check(n >= 0, "GetObjectPropList (all properties, depth 1) parses");
    if (n < 0) { printf("     rc 0x%04x\n", rc); return 1; }
    printf("     %s: %d objects, %u bytes\n", path, n, g_dataLen);
    for (int i = 0; i < n; i++) {
        if (e[i].format == 0x3001) printf("%6u  %s/\n", e[i].handle, e[i].name);
        else printf("%6u  %s  (%llu bytes, %s)\n", e[i].handle, e[i].name, (unsigned long long)e[i].size, e[i].modified);
    }

    // Cross-check against GetObjectHandles and GetObjectPropValue.
    uint32_t gh[3] = { 0xFFFFFFFFu, 0, folder ? folder : 0xFFFFFFFFu };
    check(transact(0x1007, 3, gh, NULL) == 0x2001 && rd32(g_data) == (uint32_t)n,
          "same number of objects as GetObjectHandles");
    int good = 1;
    for (int i = 0; i < n; i++) {
        uint32_t pv[2] = { e[i].handle, 0xDC04 };
        uint64_t size = transact(0x9803, 2, pv, NULL) == 0x2001 ? rd64(g_data) : ~0ull;
        if (e[i].props != 10 || e[i].parent != folder || e[i].storage != 0x00010001u || size != e[i].size) {
            printf("     mismatch: %s (props %d, parent %u, size %llu vs %llu)\n", e[i].name, e[i].props,
                   e[i].parent, (unsigned long long)e[i].size, (unsigned long long)size);
            good = 0;
        }
    }
    check(good, "10 properties per object; parent, storage and size match GetObjectPropValue");

    if (n > 0) {
        Entry one1[2];
        int k = propList(e[0].handle, 0xFFFFFFFFu, 0, one1, 2, &rc);
        check(k == 1 && one1[0].handle == e[0].handle && one1[0].props == 10 && !strcmp(one1[0].name, e[0].name),
              "depth 0 returns the object itself");
        k = propList(e[0].handle, 0xDC07, 0, one1, 2, &rc);
        check(k == 1 && one1[0].props == 1 && !strcmp(one1[0].name, e[0].name), "a single property (file name)");
    }
    {
        Entry dummy[1];
        propList(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, dummy, 1, &rc);
        check(rc == 0xA808, "whole-card listing refused (Specification_By_Depth_Unsupported)");
        propList(folder ? folder : 0xFFFFFFFFu, 0, 1, dummy, 1, &rc);
        check(rc == 0xA807, "group codes refused (Specification_By_Group_Unsupported)");
        propList(0xFFFFFFF0u, 0xFFFFFFFFu, 0, dummy, 1, &rc);
        check(rc == 0x2009, "unknown handle refused (Invalid_ObjectHandle)");
    }

    transact(0x1003, 0, NULL, NULL);
    libusb_release_interface(g_h, 0);
    libusb_close(g_h);
    printf(g_fail ? "%d FAILED\n" : "all passed\n", g_fail);
    return g_fail != 0;
}
