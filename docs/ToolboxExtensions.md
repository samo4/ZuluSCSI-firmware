# Toolbox extensions

These extensions add to the Toolbox vendor commands (see
[src/Toolbox.cpp](../src/Toolbox.cpp)). A host on the SCSI bus can then:

- put files anywhere on the SD card, including disk images and firmware updates
- choose which image each SCSI ID starts with, then restart the ZuluSCSI
  (an "OS switcher" for machines with several bootable disks)
- list and switch the images of any target, not only CD-ROMs
- delete and rename files
- do all of this without overwriting a file that is in use

All new functions are **METADATA (`0xD9`) subcommands**. Opcodes `D0`-`DA`
already override Apple CD audio and Plextor commands when the Toolbox is
enabled, so the extensions take no more of the vendor range. Each one is
advertised by a capability bit, and the ones that change the card or the
device's state are off unless enabled in `zuluscsi.ini`.

A portable host client (Linux, Solaris/illumos, SunOS 4, with a simulator for
testing) is at [samo4/zulutoolbox](https://github.com/samo4/zulutoolbox).

## Settings

All are in `[SCSI]` and need `EnableToolbox = 1`.

| Setting | Default | Enables |
|---|---|---|
| `EnableToolboxWorkingDir` | 0 | SET/GET_WORKING_DIR: the file commands may use any folder on the card |
| `EnableToolboxReboot` | 0 | REBOOT |
| `EnableToolboxBootImage` | 0 | SET/GET_BOOT_IMAGE, and applying `zuluboot.txt` at start |
| `EnableToolboxFileOps` | 0 | DELETE_FILE, RENAME_FILE |

Listing and switching images (0x13-0x15) need no setting. They do no more
than the existing `SET_NEXT_CD`.

## Capability bits (METADATA 0x01, byte 1)

| Bit | Name | Set when |
|---|---|---|
| `0x01` | LARGE_TRANSFERS | always |
| `0x02` | LARGE_SEND | always |
| `0x04` | SET_WORKING_DIR | `EnableToolboxWorkingDir = 1` (same bit as BlueSCSI) |
| `0x08` | REBOOT | `EnableToolboxReboot = 1` |
| `0x10` | BOOT_IMAGE | `EnableToolboxBootImage = 1` |
| `0x20` | IMAGES | always |
| `0x40` | FILE_OPS | `EnableToolboxFileOps = 1` |
| `0x80` | FIRMWARE_INFO | always |

A disabled or unknown subcommand returns CHECK CONDITION, ILLEGAL REQUEST,
INVALID FIELD IN CDB.

## Subcommands

`CDB[0] = 0xD9`, `CDB[1]` = subcommand. "Target" is `CDB[2]`: a SCSI ID, or
`0xFF` for the target the command was sent to. Strings are NUL-terminated.

| Sub | Name | CDB | Data |
|---|---|---|---|
| `0x02` | SET_WORKING_DIR | `[8]` = length | OUT: absolute path; empty = back to `ToolBoxSharedDir` |
| `0x03` | GET_WORKING_DIR | `[8]` = allocation length | IN: path, zero padded |
| `0x10` | REBOOT | - | none |
| `0x11` | SET_BOOT_IMAGE | `[2]` target; `[3]` bit 0 = by index; `[4]` = index; `[8]` = length | OUT: path from the card root (when not by index); empty = clear |
| `0x12` | GET_BOOT_IMAGE | `[2]` target; `[8]` = allocation length | IN: path, empty if none |
| `0x13` | COUNT_IMAGES | `[2]` target | IN: 1 byte |
| `0x14` | LIST_IMAGES | `[2]` target; `[7-8]` = allocation length | IN: 40-byte entries, LIST_FILES format |
| `0x15` | SET_IMAGE | `[2]` target; `[3]` = index | none |
| `0x16` | DELETE_FILE | `[8]` = length | OUT: file name in the working directory |
| `0x17` | RENAME_FILE | `[8]` = total length | OUT: `old\0new\0` in the working directory |
| `0x18` | GET_FIRMWARE_INFO | `[7-8]` = allocation length | IN: `key=value` lines, NUL-terminated |

### Working directory (0x02 / 0x03)

This matches BlueSCSI's subcommands of the same numbers. LIST_FILES,
COUNT_FILES, GET_FILE, SEND_FILE_PREP, DELETE_FILE and RENAME_FILE use this
folder instead of `ToolBoxSharedDir` until it is reset or the device restarts.
The path must start with `/`, must not contain `/..` and must be an existing
folder.

### Reboot (0x10)

Sets the flag the main loop already uses for a safe restart. The command
completes with GOOD status first. The main loop then waits for transfers,
closes the images, saves the log, syncs the card and resets the MCU.

### Boot image (0x11 / 0x12)

The choice is stored in `zuluboot.txt` in the card root, one `ID=path` line
per target, e.g. `3=HD/macos9.hda`. At start, `scsiDiskLoadConfig()` uses that
image for the ID ahead of `IMG0`, `ImgDir` and the root folder scan. If the
file no longer exists, it logs this and falls back to the normal
configuration. minIni is built read-only and `zuluscsi.ini` belongs to the
user, so the firmware keeps its own file instead of editing the config.
Deleting `zuluboot.txt`, or setting `EnableToolboxBootImage = 0`, restores
the normal behaviour.

Swapping a disk under a running OS corrupts it, so the choice only takes
effect at the next start. Use REBOOT, or power cycle.

### Images of any target (0x13 - 0x15)

The list is the target's image directory (`ImgDir`, or a default per-ID folder
such as `CD3/`), or else its `IMG0`..`IMG99` list. SET_IMAGE inserts the image
now through `switchNextImage()`, including media-change reporting. It only
accepts removable media (removable disk, CD-ROM, floppy, MO, tape, Zip); for
fixed disks, use SET_BOOT_IMAGE.

### Delete / rename (0x16 / 0x17)

Only plain file names in the working directory: no `/`, no hidden files, no
folders.

### Firmware info (0x18)

Says exactly which build is running, so a host can check that a firmware
update took effect:

```
version=2026.12.03-devel
built=2026-12-07T12:00:00
commit=<full 40-digit git commit>[-dirty]
ref=feature/toolbox-extensions
board=ZuluSCSI_Pico
platform=ZuluSCSI Pico
```

`commit` is `git rev-parse HEAD` at build time (`src/inject_build_info.py`),
`-dirty` if the tree had uncommitted changes; `ref` is the branch or tag
(`GITHUB_REF_NAME` in CI). `board` is the prefix a firmware `.bin` on the
card must have to be flashed. The log also gets a `FW Commit:` line at start.
Lines may be added later: clients should look keys up, not count lines.

## Write safety (all file-changing commands)

SEND_FILE_PREP, DELETE_FILE, RENAME_FILE and SET_BOOT_IMAGE are refused with
DATA PROTECT / WRITE PROTECTED when:

- a target gives the host raw access to the card's own file system
  (`scsiDiskExposesCardFileSystem()`), or
- the file name matches an open image, cue sheet or multi-bin folder of any
  target, the log file or `zuluscsi.ini`. Only base names are compared, so the
  check errs on the side of refusing.

## Other fixes

- GET_FILE uses 64-bit offsets, so files over 4 GiB can be downloaded (the CDB
  already counts 4 KiB blocks).
- GET_FILE rejects folders, unknown indexes and a non-zero offset without a
  download in progress, and reports read errors.
- These existing wire-format details are now documented in
  [src/Toolbox.h](../src/Toolbox.h):
  - LIST_FILES marks a directory with `0x00` and a file with `0x01`.
  - The SEND_FILE_10 offset is relative to the current write position.

## Using it from a host

With [zulutoolbox](https://github.com/samo4/zulutoolbox):

```sh
zulutoolbox /dev/sg3 info                  # shows the enabled extensions
zulutoolbox /dev/sg3 wd /HD3               # upload straight into an image folder
zulutoolbox /dev/sg3 put netbsd.hda
zulutoolbox -i 3 /dev/sg3 images           # images of ID 3
zulutoolbox -i 3 /dev/sg3 boot netbsd.hda  # start ID 3 with it next time
zulutoolbox /dev/sg3 reboot
zulutoolbox -i 4 /dev/sr0 insert debian.iso  # change a CD now
zulutoolbox /dev/sg3 update ZuluSCSI-FW_2026-12-05_389f37b.zip  # firmware update + restart
```

## Open points before proposing upstream

- Agree subcommand and capability numbers `0x10`-`0x18` / `0x08`-`0x80` with
  BlueSCSI, so clients work with both.
- The hardware (RP2040, RP2350) has not been tested yet. CI only checks that it
  builds.
