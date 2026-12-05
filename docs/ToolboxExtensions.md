# Toolbox extensions: proposal

The Toolbox already lets a host on the SCSI bus list, download and upload files
on the SD card and switch CD images. This proposal adds a few small firmware
pieces, about 300 lines in total, so that the host can also:

- put files anywhere on the card, including disk images and firmware updates
- choose which disk image a target boots from, then reboot
- switch images on any removable target, not only CD-ROMs
- delete and rename files
- do all of this without risking the image a running OS is using

A portable host client that already speaks the current protocol (Linux, Solaris,
SunOS 4, with a simulator) is at
[samo4/zulutoolbox](https://github.com/samo4/zulutoolbox). Each feature below
lists the client work it needs.

## What exists today

| Opcode | Command | Notes |
|---|---|---|
| `D0` / `D2` | LIST / COUNT_FILES | shared dir only, max 100 entries, names cut to 32 chars |
| `D1` | GET_FILE | 4 KiB blocks, up to 16 per command |
| `D3` `D4` `D5` | SEND_FILE PREP / 10 / END | shared dir only |
| `D6` | TOGGLE_DEBUG | |
| `D7` / `DA` / `D8` | LIST / COUNT / SET_NEXT_CD | only the `CD<ID>` folder, only CD-ROM semantics |
| `D9` | METADATA | `00` list devices, `01` capabilities (reports `0x03`) |

Code: [src/Toolbox.cpp](../src/Toolbox.cpp), dispatch from
[lib/SCSI2SD/src/firmware/scsi.c](../lib/SCSI2SD/src/firmware/scsi.c) and
[vendor.c](../lib/SCSI2SD/src/firmware/vendor.c).

## Design rule: no new opcodes

Opcodes `D0`-`DA` already override Apple CD audio and Plextor extensions when
the Toolbox is on. To avoid taking more of the vendor range, all new functions
are **METADATA (`D9`) subcommands**, numbered from `0x10` so they don't collide
with BlueSCSI's own `0x02`/`0x03`. Each one is advertised by a capability bit,
so old clients and old firmware keep working. The numbers should be agreed with
BlueSCSI before merging.

`onMetadataCommand()` currently rejects any allocation length above 8 for every
subcommand. The first step is to move that check into the subcommands that need
it.

---

## 1. Set / get working directory (BlueSCSI compatible)

**Why:** this is the key that opens everything else. Uploads can go straight
into an image folder (`HD3/`, `CD4/`) or into `/` for a firmware update.
BlueSCSI already defines it, so its clients work unchanged.

| | |
|---|---|
| Subcommands | `0x02` SET_WORKING_DIR (DATA OUT, CDB[8] = length ≤ 64, NUL-terminated; empty = back to `ToolBoxSharedDir`), `0x03` GET_WORKING_DIR (DATA IN, CDB[8] = alloc ≤ 256) |
| Capability | `0x04` CAP_SET_WORKING_DIR (already defined by BlueSCSI) |
| Firmware | ~50 lines |
| Client | ~30 lines: `zulutoolbox cd-dir PATH`, `pwd` |

```cpp
static char g_toolboxDir[MAX_FILE_PATH] = "";   // "" = use ToolBoxSharedDir

static int getToolBoxSharedDir(char *dir_name)
{
    if (g_toolboxDir[0]) { strcpy(dir_name, g_toolboxDir); return strlen(dir_name); }
    return ini_gets("SCSI", "ToolBoxSharedDir", "/shared", dir_name, MAX_FILE_PATH, CONFIGFILE);
}

static void onSetWorkingDir()
{
    uint8_t len = scsiDev.cdb[8];
    char path[65] = {0};
    if (len > 64) { illegalRequest(); return; }
    scsiEnterPhase(DATA_OUT);
    scsiRead((uint8_t*)path, len, NULL);
    if (path[0] && (!SD.exists(path) || strstr(path, ".."))) { illegalRequest(); return; }
    strcpy(g_toolboxDir, path);
    scsiDev.phase = STATUS;
}
```

## 2. Reboot

**Why:** a new firmware file or a new boot-image choice only takes effect at
boot. Today someone has to power-cycle the box.

| | |
|---|---|
| Subcommand | `0x10` REBOOT (no data) |
| Capability | `0x08` CAP_REBOOT |
| Firmware | ~15 lines |
| Client | ~10 lines: `zulutoolbox reboot` |

The main loop already has a safe reboot path. `g_rebooting` makes
`spin_for_reboot()` wait for transfers to finish, close the images, save the
log, sync the card and reset the MCU
([src/ZuluSCSI.cpp](../src/ZuluSCSI.cpp), `spin_for_reboot`). The command only
needs to set the flag after the status phase, so the host still gets GOOD:

```cpp
extern bool g_rebooting;
case TOOLBOX_SUBCMD_REBOOT:
    logmsg("Toolbox: reboot requested by host");
    g_rebooting = true;          // acted on by the main loop after STATUS
    scsiDev.phase = STATUS;
    break;
```

## 3. Firmware update from the host

**Why:** you can update a ZuluSCSI that's built into a machine without opening
the case or pulling the SD card.

| | |
|---|---|
| Firmware | **none** beyond features 1 and 2 |
| Client | ~40 lines: `zulutoolbox update ZuluSCSI_*.zip` |

The client does SET_WORKING_DIR `/`, then `put` under a name of 32 characters
or less that keeps the `ZuluSCSI` prefix and the `.zip` extension, then
SET_WORKING_DIR back, then REBOOT. The existing boot-time `firmware_update()`
checks the CRC, unpacks and flashes the bundle; a rejected `.bin` is renamed to
`.bad` by the bootloader. Nothing new has to be trusted.

**Workaround today:** setting `ToolBoxSharedDir = /` in the INI lets the
current firmware accept the upload. Only the reboot is missing.

## 4. Boot-image selection ("OS switcher")

**Why:** this is the headline feature. Keep several bootable disks for a
machine on one card, pick one from the running OS, reboot into it. Swapping the
disk under a running OS is not safe, so the choice takes effect at the next
power-up or reboot.

| | |
|---|---|
| Subcommands | `0x11` SET_BOOT_IMAGE (CDB[2] = SCSI ID, DATA OUT = path relative to the card root, CDB[8] = length; empty = clear), `0x12` GET_BOOT_IMAGE (CDB[2] = ID, DATA IN path) |
| Capability | `0x10` CAP_BOOT_IMAGE |
| Firmware | ~80 lines |
| Client | ~50 lines: `zulutoolbox boot [ID] [IMAGE\|--clear]` |

**Storage.** minIni is built read-only (`INI_READONLY` in
[lib/minIni/minGlue.h](../lib/minIni/minGlue.h)), and `zuluscsi.ini` is the
user's file, so the firmware shouldn't rewrite it. Instead it keeps a separate
small file, `/zuluboot.txt`, with one line per target:

```
3=HD/macos9.hda
5=CD5/install.iso
```

**Applying it.** In `scsiDiskReadImgX()`
([src/ZuluSCSI_disk.cpp](../src/ZuluSCSI_disk.cpp)), for `index == 0`, check
`zuluboot.txt` first. If there is an entry for this target and the file exists,
return it in place of `IMG0`. Everything downstream (block size from the file
name, type detection, `IMGn` cycling) keeps working, because the override looks
exactly like an `IMG0 =` line. If the file is missing, log it and fall back, so
a bad choice can't leave the target without a disk.

```cpp
static bool bootOverride(int target, char *buf, size_t buflen)
{
    FsFile f = SD.open("/zuluboot.txt", O_RDONLY);
    char line[MAX_FILE_PATH + 4];
    while (f.isOpen() && f.fgets(line, sizeof(line)) > 0) {
        char *eq = strchr(line, '=');
        if (!eq || scsiParseId(line[0]) != target) continue;
        strtok(eq + 1, "\r\n");
        if (SD.exists(eq + 1)) { strlcpy(buf, eq + 1, buflen); f.close(); return true; }
        logmsg("zuluboot.txt: ", eq + 1, " not found, using normal config");
    }
    f.close();
    return false;
}
```

The writer rewrites the file with the line for that target replaced (at most 16
short lines) and refuses while `scsiDiskExposesCardFileSystem()` is true.

**Usage:**
```sh
zulutoolbox /dev/sg3 images            # list candidate images (feature 5)
zulutoolbox /dev/sg3 boot 3 HD/netbsd.hda
zulutoolbox /dev/sg3 reboot             # or just shut down the host
```

## 5. List and switch images for any target

**Why:** `LIST_CDS` and `SET_NEXT_CD` only look in `CD<ID>`. They should cover
whatever the target is actually set up with: `ImgDir`, the `IMG0`..`IMG99`
list, or the `CD<ID>`/`HD<ID>` default folders. They should also work for
removable disks, MO, Zip and tape, not just CD-ROM.

| | |
|---|---|
| Subcommands | `0x13` LIST_IMAGES (CDB[2] = ID, 40-byte entries as in LIST_FILES, with the full path in a longer entry variant if CDB[3] = 1), `0x14` SET_NEXT_IMAGE (CDB[2] = ID, CDB[3] = index) |
| Capability | `0x20` CAP_IMAGES |
| Firmware | ~60 lines, mostly calling existing functions |
| Client | ~40 lines: `images [ID]`, `insert [ID] NAME` |

`switchNextImage()` already does the work, including the eject/re-insert and
CD media-change events. For removable media it can be applied at once. For
fixed disks the firmware should refuse with ILLEGAL REQUEST, because swapping a
mounted disk corrupts it. The client then suggests `boot` + `reboot`.
`ManualMediaLoad` targets already accept "Toolbox image selection" (see
[ManualMediaLoad.md](ManualMediaLoad.md)), so this fits the current model.

## 6. Delete and rename

**Why:** keeps the card manageable from the host: remove old images, rename an
upload into a default name like `HD30_512.hda`.

| | |
|---|---|
| Subcommands | `0x15` DELETE (DATA OUT name), `0x16` RENAME (DATA OUT `old\0new\0`) in the working dir |
| Capability | `0x40` CAP_FILE_OPS |
| Firmware | ~40 lines |
| Client | ~30 lines: `rm NAME`, `mv OLD NEW` |

## 7. Write safety

**Why:** the Toolbox currently lets a host overwrite or truncate the very image
it's running from, or write the FAT while the host has raw access to the card.

| | |
|---|---|
| Firmware | ~25 lines; no protocol change |
| Client | none (the client reports the CHECK CONDITION) |

- In SEND_FILE_PREP, DELETE and RENAME: refuse when the target path is the open
  file of any `g_DiskImages[i]`.
- Refuse all file-modifying commands while `scsiDiskExposesCardFileSystem()` is
  true (same reason the firmware already avoids writing its log there).
- Use ASC `0x27` (WRITE PROTECTED) so clients can show a useful message.

## 8. Small protocol fixes

| Fix | Lines | Notes |
|---|---|---|
| GET_FILE above 4 GiB | ~3 | Do `byte_offset` and `file_total` in `uint64_t`. The CDB offset is already in 4 KiB units, so the wire format doesn't change. |
| Document the directory flag | 0 | The firmware sends `0x00` for a directory and `0x01` for a file, the opposite of the BlueSCSI wiki. Fix the docs, not the firmware, because existing clients depend on it. |
| Document the relative SEND offset | 0 | `onSendFile10()` uses `seekCur()`, so CDB[3-5] is relative. Clients must send 0 for sequential writes. |
| More than 100 files | ~15 | Optional: CDB[2] = start index for LIST_FILES, so clients can page. |

---

## Summary

| # | Feature | Firmware | Client | Depends on |
|---|---|---|---|---|
| 1 | Working directory (BlueSCSI compatible) | ~50 | ~30 | |
| 2 | Reboot | ~15 | ~10 | |
| 3 | Firmware update from host | 0 | ~40 | 1, 2 |
| 4 | Boot-image selection | ~80 | ~50 | (5 for listing) |
| 5 | List and switch images, any target | ~60 | ~40 | |
| 6 | Delete / rename | ~40 | ~30 | 1 |
| 7 | Write safety | ~25 | 0 | |
| 8 | Protocol fixes | ~20 | 0 | |
| | **Total** | **~290** | **~200** | |

Suggested order:
1. Features 7 and 2: tiny, and they make everything after them safe and usable.
2. Feature 1, which brings feature 3 for free.
3. Features 5 and 4: the OS switcher.
4. Features 6 and 8.

Each step can be its own pull request.
