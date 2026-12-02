// SPDX-License-Identifier: MIT
// List a folder on an MTP device (recursively with -r), walking the path
// folder by folder.   mtp-ls [-r] /remote/folder
// Build: cc mtp-ls.c $(pkg-config --cflags --libs libmtp)
#include <libmtp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static LIBMTP_mtpdevice_t* g_dev;
static uint32_t g_sid;

static void list(uint32_t parent, int depth, int recursive) {
    LIBMTP_file_t* files = LIBMTP_Get_Files_And_Folders(g_dev, g_sid, parent);
    for (LIBMTP_file_t* f = files; f; ) {
        int dir = f->filetype == LIBMTP_FILETYPE_FOLDER;
        if (dir) printf("%6u  %*s%s/\n", f->item_id, depth * 2, "", f->filename);
        else printf("%6u  %*s%s  (%llu bytes)\n", f->item_id, depth * 2, "", f->filename,
                    (unsigned long long)f->filesize);
        if (dir && recursive) list(f->item_id, depth + 1, recursive);
        LIBMTP_file_t* n = f->next;
        LIBMTP_destroy_file_t(f);
        f = n;
    }
}

int main(int argc, char** argv) {
    int recursive = argc > 1 && strcmp(argv[1], "-r") == 0;
    const char* path = argc > 1 + recursive ? argv[1 + recursive] : "/";
    LIBMTP_Init();
    LIBMTP_raw_device_t* raw;
    int nraw;
    if (LIBMTP_Detect_Raw_Devices(&raw, &nraw) != LIBMTP_ERROR_NONE || nraw == 0) return 1;
    g_dev = LIBMTP_Open_Raw_Device_Uncached(&raw[0]);
    if (!g_dev) return 1;
    LIBMTP_Get_Storage(g_dev, LIBMTP_STORAGE_SORTBY_NOTSORTED);
    g_sid = g_dev->storage->id;

    uint32_t parent = LIBMTP_FILES_AND_FOLDERS_ROOT;
    char* p = strdup(path);
    for (char* part = strtok(p, "/"); part; part = strtok(NULL, "/")) {
        LIBMTP_file_t* files = LIBMTP_Get_Files_And_Folders(g_dev, g_sid, parent);
        uint32_t found = 0;
        for (LIBMTP_file_t* f = files; f; f = f->next)
            if (!found && strcmp(f->filename, part) == 0) found = f->item_id;
        while (files) { LIBMTP_file_t* n = files->next; LIBMTP_destroy_file_t(files); files = n; }
        if (!found) { fprintf(stderr, "not found: %s\n", part); return 1; }
        parent = found;
    }
    list(parent, 0, recursive);
    LIBMTP_Release_Device(g_dev);
    return 0;
}
