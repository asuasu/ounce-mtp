// SPDX-License-Identifier: MIT
// End-to-end test of ounce-mtp through libmtp, in one MTP session.
//
//   mtp-selftest UPLOAD_DIR DOWNLOAD_DIR
//
// Uploads every file in UPLOAD_DIR to /ounce-mtp-test on the SD card,
// lists it, downloads everything to DOWNLOAD_DIR (compare with cmp/md5
// afterwards), tests a partial read, mkdir, rename, move, and finally deletes
// /ounce-mtp-test. Build: cc mtp-selftest.c $(pkg-config --cflags --libs libmtp)
#include <dirent.h>
#include <libmtp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#define TEST_DIR "ounce-mtp-test"

static int g_fail;
#define CHECK(cond, ...) do { if (cond) printf("  ok    "); else { printf("  FAIL  "); g_fail++; } \
                              printf(__VA_ARGS__); printf("\n"); } while (0)

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static LIBMTP_file_t* find(LIBMTP_file_t* list, const char* name) {
    for (LIBMTP_file_t* f = list; f; f = f->next)
        if (strcmp(f->filename, name) == 0) return f;
    return NULL;
}

static void freeList(LIBMTP_file_t* f) {
    while (f) { LIBMTP_file_t* n = f->next; LIBMTP_destroy_file_t(f); f = n; }
}

static void dumpErrors(LIBMTP_mtpdevice_t* dev) {
    LIBMTP_Dump_Errorstack(dev);
    LIBMTP_Clear_Errorstack(dev);
}

int main(int argc, char** argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s UPLOAD_DIR DOWNLOAD_DIR\n", argv[0]); return 2; }
    const char* upDir = argv[1];
    const char* downDir = argv[2];

    LIBMTP_Init();
    LIBMTP_raw_device_t* raw;
    int nraw;
    if (LIBMTP_Detect_Raw_Devices(&raw, &nraw) != LIBMTP_ERROR_NONE || nraw == 0) {
        fprintf(stderr, "no MTP device found\n");
        return 1;
    }
    double t = now();
    LIBMTP_mtpdevice_t* dev = LIBMTP_Open_Raw_Device_Uncached(&raw[0]);
    if (!dev) { fprintf(stderr, "could not open device\n"); return 1; }
    printf("connected in %.2fs: %s\n", now() - t, LIBMTP_Get_Modelname(dev));

    LIBMTP_Get_Storage(dev, LIBMTP_STORAGE_SORTBY_NOTSORTED);
    if (!dev->storage) { fprintf(stderr, "no storage\n"); return 1; }
    uint32_t sid = dev->storage->id;
    printf("storage %08x: %s, %.1f GiB free\n", sid, dev->storage->StorageDescription,
           dev->storage->FreeSpaceInBytes / 1073741824.0);

    // --- root listing, find or make the test folder ----------------------
    printf("\n[root listing]\n");
    t = now();
    LIBMTP_file_t* root = LIBMTP_Get_Files_And_Folders(dev, sid, LIBMTP_FILES_AND_FOLDERS_ROOT);
    int n = 0;
    for (LIBMTP_file_t* f = root; f; f = f->next) n++;
    CHECK(n > 0, "%d entries in %.2fs", n, now() - t);
    CHECK(find(root, "Nintendo") == NULL && find(root, "nintendo") == NULL, "Nintendo folder hidden");
    LIBMTP_file_t* old = find(root, TEST_DIR);
    if (old) { printf("  removing leftover %s\n", TEST_DIR); LIBMTP_Delete_Object(dev, old->item_id); }
    freeList(root);

    uint32_t dir = LIBMTP_Create_Folder(dev, TEST_DIR, 0, sid);
    CHECK(dir != 0, "mkdir /%s -> id %u", TEST_DIR, dir);
    if (!dir) { dumpErrors(dev); return 1; }

    // --- upload ------------------------------------------------------------
    printf("\n[upload]\n");
    DIR* d = opendir(upDir);
    struct dirent* e;
    char path[4096];
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", upDir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        LIBMTP_file_t* fd = LIBMTP_new_file_t();
        fd->filename = strdup(e->d_name);
        fd->filesize = st.st_size;
        fd->filetype = LIBMTP_FILETYPE_UNKNOWN;
        fd->parent_id = dir;
        fd->storage_id = sid;
        t = now();
        int rc = LIBMTP_Send_File_From_File(dev, path, fd, NULL, NULL);
        double s = now() - t;
        CHECK(rc == 0, "put %-14s %10lld B  %.2fs%s", e->d_name, (long long)st.st_size, s,
              st.st_size > (1 << 24) ? "" : "");
        if (st.st_size > (1 << 24)) printf("        %.1f MiB/s\n", st.st_size / 1048576.0 / s);
        if (rc) dumpErrors(dev);
        LIBMTP_destroy_file_t(fd);
    }
    if (d) closedir(d);

    // --- list + download ---------------------------------------------------
    printf("\n[list + download]\n");
    LIBMTP_file_t* files = LIBMTP_Get_Files_And_Folders(dev, sid, dir);
    d = opendir(upDir);
    while (d && (e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        snprintf(path, sizeof(path), "%s/%s", upDir, e->d_name);
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        LIBMTP_file_t* f = find(files, e->d_name);
        CHECK(f && f->filesize == (uint64_t)st.st_size, "listed %-14s size %lld", e->d_name,
              f ? (long long)f->filesize : -1LL);
        if (!f) continue;
        char out[4096];
        snprintf(out, sizeof(out), "%s/%s", downDir, e->d_name);
        t = now();
        int rc = LIBMTP_Get_File_To_File(dev, f->item_id, out, NULL, NULL);
        double s = now() - t;
        CHECK(rc == 0, "get %-14s %.2fs", e->d_name, s);
        if (st.st_size > (1 << 24)) printf("        %.1f MiB/s\n", st.st_size / 1048576.0 / s);
        if (rc) dumpErrors(dev);
    }
    if (d) closedir(d);

    // --- partial read ------------------------------------------------------
    printf("\n[partial read]\n");
    LIBMTP_file_t* two = find(files, "two-mib.bin");
    if (two) {
        unsigned char* data = NULL;
        unsigned int size = 0;
        int rc = LIBMTP_GetPartialObject(dev, two->item_id, 1000, 5000, &data, &size);
        snprintf(path, sizeof(path), "%s/two-mib.bin", upDir);
        FILE* fp = fopen(path, "rb");
        unsigned char ref[5000];
        fseek(fp, 1000, SEEK_SET);
        size_t r = fread(ref, 1, sizeof(ref), fp);
        fclose(fp);
        CHECK(rc == 0 && size == 5000 && r == 5000 && memcmp(data, ref, 5000) == 0,
              "GetPartialObject(two-mib.bin, 1000, 5000) -> %u B, content %s", size,
              data && size == 5000 && !memcmp(data, ref, 5000) ? "matches" : "differs");
        free(data);
    }

    // --- mkdir, rename, move -----------------------------------------------
    printf("\n[mkdir / rename / move]\n");
    uint32_t sub = LIBMTP_Create_Folder(dev, "sub folder", dir, sid);
    CHECK(sub != 0, "mkdir 'sub folder' -> id %u", sub);
    LIBMTP_file_t* z = find(files, "zlp500.bin");
    if (z) {
        int rc = LIBMTP_Set_File_Name(dev, z, "renamed file.bin");
        CHECK(rc == 0, "rename zlp500.bin -> 'renamed file.bin'");
        if (rc) dumpErrors(dev);
        rc = LIBMTP_Move_Object(dev, z->item_id, sid, sub);
        CHECK(rc == 0, "move into 'sub folder'");
        if (rc) dumpErrors(dev);
        LIBMTP_file_t* in = LIBMTP_Get_Files_And_Folders(dev, sid, sub);
        CHECK(in && find(in, "renamed file.bin") && find(in, "renamed file.bin")->filesize == 500,
              "listed in subfolder with size 500");
        freeList(in);

        // The SD card hides non-ASCII names from listings: ounce-mtp refuses them.
        uint32_t bad = LIBMTP_Create_Folder(dev, "caf\xC3\xA9", dir, sid);
        CHECK(bad == 0, "mkdir 'café' refused");
        LIBMTP_Clear_Errorstack(dev);
        LIBMTP_file_t* again = LIBMTP_Get_Filemetadata(dev, z->item_id);
        if (again) {
            rc = LIBMTP_Set_File_Name(dev, again, "check \xE2\x9C\x93.bin");
            CHECK(rc != 0, "rename to 'check ✓.bin' refused");
            LIBMTP_Clear_Errorstack(dev);
            LIBMTP_destroy_file_t(again);
        }
    }
    freeList(files);

    // --- delete --------------------------------------------------------------
    printf("\n[delete]\n");
    int rc = LIBMTP_Delete_Object(dev, dir);
    CHECK(rc == 0, "delete /%s (recursive)", TEST_DIR);
    if (rc) dumpErrors(dev);
    root = LIBMTP_Get_Files_And_Folders(dev, sid, LIBMTP_FILES_AND_FOLDERS_ROOT);
    CHECK(find(root, TEST_DIR) == NULL, "gone from root listing");
    freeList(root);

    LIBMTP_Release_Device(dev);
    free(raw);
    printf("\n%s (%d failure%s)\n", g_fail ? "FAILED" : "PASSED", g_fail, g_fail == 1 ? "" : "s");
    return g_fail ? 1 : 0;
}
