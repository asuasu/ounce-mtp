// SPDX-License-Identifier: MIT
// Copy one file from an MTP device, walking the remote path folder by folder.
//   mtp-get /remote/path/file LOCAL_FILE
// Build: cc mtp-get.c $(pkg-config --cflags --libs libmtp)
#include <libmtp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char** argv) {
    if (argc != 3 || argv[1][0] != '/') { fprintf(stderr, "usage: %s /remote/file LOCAL\n", argv[0]); return 2; }
    LIBMTP_Init();
    LIBMTP_raw_device_t* raw;
    int nraw;
    if (LIBMTP_Detect_Raw_Devices(&raw, &nraw) != LIBMTP_ERROR_NONE || nraw == 0) { fprintf(stderr, "no MTP device\n"); return 1; }
    LIBMTP_mtpdevice_t* dev = LIBMTP_Open_Raw_Device_Uncached(&raw[0]);
    if (!dev) return 1;
    LIBMTP_Get_Storage(dev, LIBMTP_STORAGE_SORTBY_NOTSORTED);
    uint32_t sid = dev->storage->id, parent = LIBMTP_FILES_AND_FOLDERS_ROOT, id = 0;
    char* p = strdup(argv[1]);
    for (char* part = strtok(p, "/"); part; part = strtok(NULL, "/")) {
        LIBMTP_file_t* files = LIBMTP_Get_Files_And_Folders(dev, sid, parent);
        id = 0;
        for (LIBMTP_file_t* f = files; f; f = f->next)
            if (!id && strcmp(f->filename, part) == 0) id = f->item_id;
        while (files) { LIBMTP_file_t* n = files->next; LIBMTP_destroy_file_t(files); files = n; }
        if (!id) { fprintf(stderr, "not found: %s\n", part); return 1; }
        parent = id;
    }
    int rc = LIBMTP_Get_File_To_File(dev, id, argv[2], NULL, NULL);
    if (rc) LIBMTP_Dump_Errorstack(dev);
    LIBMTP_Release_Device(dev);
    return rc ? 1 : 0;
}
