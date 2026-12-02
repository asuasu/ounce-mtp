// SPDX-License-Identifier: MIT
// Copy one file to an MTP device, walking the remote path folder by folder
// (no full-device scan, unlike libmtp's mtp-sendfile). Replaces an existing
// file of the same name; creates missing folders.
//
//   mtp-put LOCAL_FILE /remote/folder
//
// Build: cc mtp-put.c $(pkg-config --cflags --libs libmtp)
#include <libmtp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static LIBMTP_file_t* findChild(LIBMTP_mtpdevice_t* dev, uint32_t sid, uint32_t parent,
                                const char* name, LIBMTP_file_t** list) {
    *list = LIBMTP_Get_Files_And_Folders(dev, sid, parent);
    for (LIBMTP_file_t* f = *list; f; f = f->next)
        if (strcmp(f->filename, name) == 0) return f;
    return NULL;
}

static void freeList(LIBMTP_file_t* f) {
    while (f) { LIBMTP_file_t* n = f->next; LIBMTP_destroy_file_t(f); f = n; }
}

static int progress(uint64_t sent, uint64_t total, void const* const data) {
    (void)data;
    if (total < (4u << 20)) return 0;
    fprintf(stderr, "\r  %llu/%llu MiB", (unsigned long long)(sent >> 20), (unsigned long long)(total >> 20));
    return 0;
}

int main(int argc, char** argv) {
    if (argc != 3 || argv[2][0] != '/') {
        fprintf(stderr, "usage: %s LOCAL_FILE /remote/folder\n", argv[0]);
        return 2;
    }
    struct stat st;
    if (stat(argv[1], &st) != 0 || !S_ISREG(st.st_mode)) { fprintf(stderr, "no file %s\n", argv[1]); return 2; }
    const char* base = strrchr(argv[1], '/') ? strrchr(argv[1], '/') + 1 : argv[1];

    LIBMTP_Init();
    LIBMTP_raw_device_t* raw;
    int nraw;
    if (LIBMTP_Detect_Raw_Devices(&raw, &nraw) != LIBMTP_ERROR_NONE || nraw == 0) {
        fprintf(stderr, "no MTP device found\n");
        return 1;
    }
    LIBMTP_mtpdevice_t* dev = LIBMTP_Open_Raw_Device_Uncached(&raw[0]);
    if (!dev) { fprintf(stderr, "could not open device\n"); return 1; }
    LIBMTP_Get_Storage(dev, LIBMTP_STORAGE_SORTBY_NOTSORTED);
    uint32_t sid = dev->storage->id;

    // Walk (and create) the remote folders.
    uint32_t parent = LIBMTP_FILES_AND_FOLDERS_ROOT;
    char* path = strdup(argv[2]);
    for (char* part = strtok(path, "/"); part; part = strtok(NULL, "/")) {
        LIBMTP_file_t* list;
        LIBMTP_file_t* f = findChild(dev, sid, parent, part, &list);
        uint32_t id;
        if (f && f->filetype == LIBMTP_FILETYPE_FOLDER) {
            id = f->item_id;
        } else {
            id = LIBMTP_Create_Folder(dev, part, parent == LIBMTP_FILES_AND_FOLDERS_ROOT ? 0 : parent, sid);
            if (!id) { LIBMTP_Dump_Errorstack(dev); fprintf(stderr, "cannot create %s\n", part); return 1; }
        }
        freeList(list);
        parent = id;
    }

    // Replace an existing file of the same name.
    LIBMTP_file_t* list;
    LIBMTP_file_t* old = findChild(dev, sid, parent, base, &list);
    if (old) LIBMTP_Delete_Object(dev, old->item_id);
    freeList(list);

    LIBMTP_file_t* fd = LIBMTP_new_file_t();
    fd->filename = strdup(base);
    fd->filesize = st.st_size;
    fd->filetype = LIBMTP_FILETYPE_UNKNOWN;
    fd->parent_id = parent == LIBMTP_FILES_AND_FOLDERS_ROOT ? 0 : parent;
    fd->storage_id = sid;
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int rc = LIBMTP_Send_File_From_File(dev, argv[1], fd, progress, NULL);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double s = (t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    fprintf(stderr, "\n");
    if (rc) { LIBMTP_Dump_Errorstack(dev); fprintf(stderr, "upload failed\n"); }
    else printf("%s -> %s/%s  (%lld bytes, %.2fs, %.1f MiB/s)\n", argv[1], argv[2], base,
                (long long)st.st_size, s, st.st_size / 1048576.0 / (s > 0 ? s : 1));
    LIBMTP_destroy_file_t(fd);
    LIBMTP_Release_Device(dev);
    free(raw);
    return rc ? 1 : 0;
}
