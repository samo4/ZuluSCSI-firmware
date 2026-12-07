# SdFat cache bug: log text written into the exFAT root directory

A card that showed SDIO CRC errors had the start of its exFAT root directory
overwritten with text from `zululog.txt`. Windows and Linux could no longer
mount it. This note gives the cause, the workaround in this fork, and how to
send the fix upstream.

## What was seen

- The card would no longer mount on Windows or Linux, and `fsck` gave up on it.
- The first sector of the root directory held ZuluSCSI log text. In exFAT,
  that sector holds the volume label, allocation bitmap and up-case table
  entries. The later directory entries (disk images, `zuluscsi.ini`,
  `zululog.txt`) could still be read in the raw data.
- The log on the card reported `SD card write failed` and
  `SDIO card reports write CRC error`.

## Cause

`FsCache::prepare()` in SdFat (`src/common/FsCache.cpp`):

```cpp
if (m_sector != sector) {
  if (!sync()) {
    goto fail;
  }
  if (!(option & CACHE_OPTION_NO_READ)) {
    if (!m_blockDev->readSector(sector, m_buffer)) {
      goto fail;            // m_sector and m_status still describe the OLD sector
    }
  }
  m_status = 0;
  m_sector = sector;
}
```

When reading the new sector fails, `m_buffer` may already hold part of the new
sector, but `m_sector` still names the old one. The next `prepare()` of the old
sector is treated as a cache hit and returns the buffer without reading it
again. The caller changes a few bytes, marks the buffer dirty, and `sync()`
writes the new sector's data over the old sector.

On exFAT, directory entries and the partial sectors of file data share
`ExFatPartition::m_dataCache`. One failed read while appending to the log,
followed by a directory update (the file size changes on every flush), is
enough to write log text into the root directory. The FAT32 FAT cache and the
exFAT bitmap cache use the same class, so they can be hit the same way.

Two ZuluSCSI behaviours made it more likely:

- `save_logfile()` ignored write errors, so it kept appending to the log and
  updating the directory every few seconds on a card that was failing.
- On repeated CRC errors, the RP2MCU SDIO driver reinitializes the card at a
  lower clock while it is in use. Reads fail during that time.

The bug is still present in `greiman/SdFat` master (checked 2026-12-05) and in
`rabbitholecomputing/SdFat#2.2.3-gpt-exfat-vdl`, the version ZuluSCSI uses.

How sure this is: the code path is clear, and the damage on the card matches
it. It has **not** been reproduced in a controlled test yet; see below.

## Fix

Invalidate the cache when the read fails. `sync()` has already written any
dirty data at that point, so nothing is lost:

```diff
     if (!(option & CACHE_OPTION_NO_READ)) {
       if (!m_blockDev->readSector(sector, m_buffer)) {
+        invalidate();
         DBG_FAIL_MACRO;
         goto fail;
       }
     }
```

## What this fork does

| Commit | Change |
|---|---|
| `2110673` | `src/patch_sdfat.py`, run from `extra_scripts` in both platform groups of `platformio.ini`, applies the fix above to the downloaded SdFat. It does nothing if the fix is already there, does nothing for builds without SdFat, and fails the build if the code it patches has changed. CI showed it applied for all 7 RP2MCU builds. |
| `a67e1e5` | `save_logfile()` checks the write and the sync. After the first failure it stops writing the log to the card and logs a warning, which stays in RAM and on the console. Reinserting the card or restarting turns logging back on. The write now uses the exact length from `log_get_buffer()` instead of `strlen()`. |

Neither change has been tested on hardware.

## Sending it upstream

The fix belongs in SdFat, not in a build script. In order:

1. **greiman/SdFat**: open an issue with the three-line fix, and offer a PR.
   The maintainer seems to apply most fixes himself, so a clear issue matters
   more than the PR. Suggested text:

   > **FsCache::prepare() keeps a stale sector number after a failed read, so
   > a later write can corrupt another sector**
   >
   > When `prepare()` switches to a new sector, `sync()` succeeds and then
   > `readSector()` fails. `m_buffer` may already hold part of the new sector,
   > but `m_sector` and `m_status` still describe the old one. The next
   > `prepare()` of the old sector is a cache hit and returns that buffer
   > unread. A caller that modifies it and marks it dirty then writes the new
   > sector's data over the old sector.
   >
   > On exFAT, directory entries and partial file sectors share
   > `m_dataCache`. With a card that gave CRC errors, one failed read while
   > appending to a file, followed by a directory update, wrote file data over
   > the start of the root directory. The card could then not be mounted on
   > Windows or Linux. The FAT cache and the exFAT bitmap cache are exposed the
   > same way.
   >
   > Fix: call `invalidate()` before `goto fail` in the read-failure path.
   > `sync()` has already succeeded there, so no dirty data is lost.

2. **rabbitholecomputing/SdFat**: the same commit on the
   `2.2.3-gpt-exfat-vdl` base. Link the greiman issue and ask for a new tag,
   so ZuluSCSI gets the fix without waiting for upstream.

3. **ZuluSCSI-firmware**: two small, separate PRs, apart from the Toolbox
   extensions:
   - bump the SdFat tag in `lib_deps` once step 2 is tagged. Do not upstream
     `patch_sdfat.py`; offer it only as a stopgap if the maintainers do not
     want to wait for the tag.
   - the `save_logfile()` change (`a67e1e5`). It stands on its own: "stop
     rewriting a failing card every few seconds".

### Before posting: a reproduction test

Maintainers will ask for proof. A test on the host, with no hardware, would
give it:

- a fake `FsBlockDevice` that keeps sectors in RAM and can be made to fail
  one chosen `readSector()` call;
- format or mount an exFAT image, create a file, and make the read of the
  file's last partial sector fail while appending;
- close or sync the file (a directory update), then check that the root
  directory sector still holds its original entries.

It should fail without the fix and pass with it. A FAT32 variant (FAT cache)
would show that the problem is not limited to exFAT.

## 2026-12-07: it happened again, after a failed write

With `a67e1e5` (and the cache fix) on the card, the first sector of the
root directory was overwritten again: entries for `zululog.txt` and
`zululog_prev.txt`, then log text ending `SDIO card reports unknown write
status 0x03F` (no CRC status token from the card), then the old
directory bytes shifted by 444. So a write of image data failed, and the
log save that followed wrote into the root directory. Whether the cache
was involved again or another path did it is not known; `a67e1e5` could
not help, because it only reacts to a failed *log* write.

`ebdd9f9` stops all log writes after any SD read/write error: the
RP2MCU SDIO driver counts failed commands and transfers once the card is
up (`g_sd_io_error_count`), and `save_logfile()` stops when the count
has changed since the log was opened. Applied from the host with
zulutoolbox `update` (no card removal) and running on the ZuluSCSI Pico.
The card itself (SanDisk-OID "SD", name SR64G, 11/2024) keeps reporting
write errors and should be replaced.

## Recovering a damaged card

- Do not put the card back in the ZuluSCSI: every boot rotates and writes the
  log files.
- Make a full image of the card (`dd ... conv=noerror,sync`) and work only on
  the image.
- Check whether the card reports more capacity than it really has. The label
  said 16 GB, but the card reported 63.9 GB. On a fake card, reading at the
  real-capacity boundary often returns sector 0 again (compare a hash of
  sector 0 with sectors at 8, 16 and 32 GiB). Data beyond the real capacity
  was never stored.
- Rebuild the three system entries (volume label, allocation bitmap, up-case
  table) in the image, using values from the boot sector. Check them against
  the data on the card: the standard up-case table has checksum `0xE619D30D`.
  File entries that were also overwritten are lost, but their data can be
  found by the image headers.
- Mount the image read-only, copy the files off, and check each disk image on
  the machine that uses it.
- Replace the card with a genuine one, format it with the SD Association
  formatter, and copy the files back.
