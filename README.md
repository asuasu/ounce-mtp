# ounce-mtp

Use a Switch 2's SD card from a computer over USB, as an **MTP** device (the
way an Android phone works). It is homebrew for consoles running kaiHEN, built
with [ounce-devkit](https://github.com/ouncebrew/ounce-devkit).

```
console/   ounce-mtp.nro: the MTP device (C, libounce)
host/      small libmtp command-line tools for testing and deploying from a computer
```

## Use it

1. Copy `ounce-mtp.nro` to `sdmc:/switch/ounce-mtp/` and start it from hbmenu.
2. Connect the console to the computer with a USB data cable. Use a USB 3
   cable if you have one: it is about 4x faster.
3. Open it as you would open an Android phone:
   - **Windows:** it shows up as "Nintendo Switch 2" in File Explorer.
   - **Linux:** it should show up in the file manager (not tested yet).
   - **macOS:** use an MTP app (for example OpenMTP), or the tools in `host/`.
     Quit Image Capture and Photos first, so they do not take the device.
4. Press **+** on the console to exit.

The top of the console's screen shows the connection status and the controls;
the log scrolls below it.

The `Nintendo` folder (system data and saves) is hidden and cannot be changed.

### Game saves

Press **X** (when no transfer is running) to show the games' saves instead of
the SD card; press it again to go back. The storage is then called "Saves":

```
/<Game name> [title ID]/<save>/<the save's files>
```

A save folder is a user's save (named after the user), `Device`, or the
game's cache storage (`Cache`, `Cache 2`, ...); ` (SD)` marks one kept on the
SD card. Saves of games that are no longer installed are named by title ID.

Inside a save, files can be downloaded, uploaded, deleted, renamed and moved,
and folders made. Every change is committed to the save at once. Game and
save folders cannot be deleted, renamed or moved, except that a whole cache
storage folder can be deleted.

Each game folder also has a `Create cache storage` folder with `1 GB`,
`2.5 GB` and `5 GB` folders in it. Opening one of them creates a cache
storage of that size for the game on the SD card (at the next free index),
and shows a `Created Cache N (SD)` folder; reopen the game's folder to see
the new cache. Each size is created at most once per game while the app
runs, since some clients list folders before they are opened. Download a save's folder
before changing it, as a backup, and change saves only while the game is not
running.

If the computer does not see the console, press **Y** to register the USB
device again. The app also does this when it detects that the cable was pulled
out. If the screen's `usb state` lines stay at `0`, the console sees no
connection at all: try another cable or computer port. Some ports and
charge-only cables carry no data.

## What works

Tested on hardware with libmtp 1.1.23 on macOS. Windows' own client (File
Explorer) was tested over USB 3: downloads up to 25 GB, uploads up to 6 GB at
about 105 MiB/s.

| | USB 3 | USB 2 |
|---|---|---|
| Browse folders, with sizes and dates | yes | yes |
| Download, including partial reads (also with 64-bit offsets) | ~105–116 MiB/s | ~25.5 MiB/s |
| Upload | ~100–103 MiB/s (also for files of 4 GiB or more) | ~26 MiB/s |
| New folder, rename, move, delete (folders recursively) | yes | yes |
| Folder listing in one request (GetObjectPropList, used by Windows) | yes, with `host/mtp-proplist` | |
| Upload with a 64-bit size (SendObjectPropList, used by Windows) | ~103 MiB/s, with `host/mtp-proplist -u` | |
| Names with non-ASCII characters (é, ü, ✓, Japanese, …) | refused, see Limits | |

Speeds are for single 1 GiB, 4 GiB and 5 GiB files. Files of 4 GiB and more
were tested at 5 GiB, at 4 GiB − 6 bytes (the header pushes the transfer just
past 32 bits) and at a size whose transfer ends exactly on a USB packet. All
came back byte-identical, and listings show their 64-bit size. Files of 4 GiB
and more need an exFAT SD card.

`host/mtp-selftest` checks all of this, including sizes that end exactly on a
USB packet (500 B, 1012 B) or on the 1 MiB dataset buffer.

## Limits

- **Non-ASCII names are refused.** The Switch 2's SD filesystem service
  creates such names, but then leaves them out of every directory listing,
  even its own raw `fsDirRead`. It also refuses to rename anything to such a
  name, and a recursive delete fails on a folder that contains one. An MTP
  client could not see or remove such a file afterwards, so ounce-mtp rejects
  the name ("refused '…': the SD card cannot list non-ASCII names" on the
  console). Entries like that can still be opened and deleted by their exact
  name, for example over FTP: `DELE /dir/café.txt`, `RMD /dir/ü`.
- **One transfer at a time.** The console is busy during a transfer, and +
  only works while it is idle. **Y** cancels a transfer that hangs (for
  example after the computer's MTP app crashed) and restarts USB.
- **Speed is set by the computer's MTP client and the SD card, not by MTP.**
  Measured over USB 3 during development:

  | | the console can do | through libmtp |
  |---|---|---|
  | USB, console receiving | ~359 MiB/s (8 MiB host transfers) | ~131 MiB/s (16 KiB transfers) |
  | USB, console sending | ~352 MiB/s | ~120 MiB/s |
  | SD write | ~120 MiB/s | |
  | SD read | ~600–760 MiB/s (read right after writing; may include caching) | |

  Uploads are close to the SD card's write speed. Downloads are held back by
  libmtp moving data in 16 KiB USB transfers. Over USB 2 the same libmtp
  limit gives about 26 MiB/s both ways; a raw test with 1 MiB transfers
  reached about 40 MiB/s on that link. A client that uses larger transfers
  can be faster.
- **Reconnecting after swapping cables while the app runs** has not been fully
  worked out. Restarting the app always works.
- **libmtp's own `mtp-*` tools** scan the whole SD card when they connect
  (about a minute with many files). `mtp-sendfile` also reads a remote path
  without a leading `/` as an object ID, so the file ends up in the root. The
  tools in `host/` walk paths one folder at a time and connect in about 0.1 s.

## Build

The console app, with the `ounce-devkit` Docker image:

```sh
cd console
docker run --rm -v "$PWD:/build/console" -w /build/console ounce-devkit make
```

or `make` in `console/` with ounce-devkit installed in devkitPro.

The host tools (macOS: `brew install libmtp libusb pkg-config`):

```sh
make -C host
```

| Tool | Does |
|---|---|
| `mtp-put LOCAL /remote/folder` | upload (replaces a file of the same name; creates folders) |
| `mtp-get /remote/file LOCAL` | download |
| `mtp-ls [-r] /remote/folder` | list |
| `mtp-rm /remote/path` | delete a file or folder |
| `mtp-selftest UPLOAD_DIR DOWNLOAD_DIR` | end-to-end test in `/ounce-mtp-test`; compare the downloads with `cmp` |
| `mtp-proplist [/remote/folder]` | list a folder with GetObjectPropList over raw USB (libusb) and check it against the other operations |
| `mtp-proplist -u FILE...` | upload into `/ounce-mtp-pltest` with SendObjectPropList over raw USB (4 GiB and more with a `0xFFFFFFFF` container length); `-uw` sends Windows' length (11) instead |
| `make-testfiles.sh DIR [LARGE_MIB]` | create the self-test's files: edge-case sizes plus a large file (1024 MiB by default) |

To update the app on the console while it runs:
`host/mtp-put console/ounce-mtp.nro /switch/ounce-mtp`, then restart it.

## Log

The app writes what it does, and the details of any filesystem error, to
`sdmc:/switch/ounce-mtp/ounce-mtp.log`. You can read it over MTP:
`host/mtp-get /switch/ounce-mtp/ounce-mtp.log ./ounce-mtp.log`. The previous
run's log is kept as `ounce-mtp.log.1`.

## How it works

- **USB** (`usb.c`): one interface of class 6/1/1 (still image, "MTP") with
  bulk IN, bulk OUT and interrupt IN endpoints on `usb:ds`, as `057e:201d`.
  On Switch 2, `usb:ds` needs page-aligned transfer buffers; libounce has the
  other Switch 2 fixes. Transfers have no time limit: Windows pauses a
  download in bursts while it writes to its own disk, and a time limit cut
  such downloads off. Like Android's MTP server, the app waits as long as the
  computer stays connected; a disconnect, a USB reset or **Y** ends the
  transfer.
- **Zero-length packets:** a data phase whose length is a multiple of the
  packet size ends with a zero-length packet, in both directions. When
  sending, zero-length termination is turned on for the last chunk. When
  receiving, the computer's zero-length packet is read before the response;
  otherwise the computer blocks.
- **MTP** (`mtp.c`): 23 operations, including GetObjectPropValue,
  SetObjectPropValue (rename), MoveObject, GetPartialObject64,
  GetObjectPropList and SendObjectPropList. GetObjectPropList returns all properties of a folder's
  children in one request (depth 1) or of one object (depth 0); Windows uses
  it to list folders. A listing of the whole card (deeper levels) is refused,
  and clients fall back to listing folder by folder. SendObjectPropList starts
  an upload like SendObjectInfo, but with the size as 64 bits; only the file
  name is taken from its list. libmtp never sends either operation to this
  USB ID (it applies its Android workarounds to `057e:201d`), so
  `host/mtp-proplist` tests them over raw USB. File data
  moves in 8 MiB USB transfers, with USB and SD access overlapping. Uploads go
  to the FS service directly, into a file created at its final size. Writing
  through `fwrite` in 1 MiB pieces reached only 64 MiB/s on the SD card; this
  reaches about 120 MiB/s.
- **Uploads of 4 GiB and more:** MTP's container length field is 32 bits.
  The standard way to send more is to put `0xFFFFFFFF` there. Clients do
  not agree: libmtp (1.1.23) writes `htod32(12 + size)`, which wraps around
  (a 5 GiB file announces about 1 GiB), and Windows wrote 11 for a 25 GB
  file. Like Android's MTP server, ounce-mtp ignores the container length
  whenever the client announced the size first:
  - **SendObjectPropList** (Windows) gives the size as 64 bits. The file is
    created at its final size, and exactly that many bytes are read.
  - **SendObjectInfo** has a 32-bit size; below 4 GiB it is used the same
    way. For 4 GiB or more it says `0xFFFFFFFF` (libmtp does this), so the
    upload ends on the first short packet instead. The file is then grown
    ahead of the data in 1 GiB steps (never past the free space) and
    trimmed to the real size at the end; the console shows no total for it.
- **Objects** (`objects.c`): each file or folder gets a handle the first time
  its folder is listed, and keeps it until the app exits. A hash map finds a
  handle from (parent, name).
