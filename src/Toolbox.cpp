/** 
 * Copyright (C) 2023 Eric Helgeson
 * Copyright (c) 2024-2025 Rabbit Hole Computing
 * Copyright (C) 2025 Niels Martin Hansen
 * 
 * This file is originally part of BlueSCSI adopted for ZuluSCSI
 * 
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version. 
 * 
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details. 
 * 
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
**/
#include "Toolbox.h"
#include "ZuluSCSI_disk.h"
#include "ZuluSCSI_cdrom.h"
#include "ZuluSCSI_log.h"
#include "ZuluSCSI_config.h"
#include "ZuluSCSI_platform.h"
#include <stdio.h>
#include <minIni.h>
#include <SdFat.h>
extern "C" {
#include <toolbox.h>
#include <scsi2sd_time.h>
#include <sd.h>
#include <mode.h>
}

extern bool g_rebooting;

extern "C" int8_t scsiToolboxEnabled()
{
    static int8_t enabled = -1;
    if (enabled == -1)
    {
        enabled = ini_getbool("SCSI", "EnableToolbox", 0, CONFIGFILE);
        logmsg("Toolbox ", enabled == 1 ? "enabled" : "disabled");
    }
    return enabled == 1;
}


static bool toolboxOption(const char *key)
{
    return ini_getbool("SCSI", key, 0, CONFIGFILE);
}

// Working directory set by the host with METADATA SET_WORKING_DIR.
// Empty: use ToolBoxSharedDir from the config file. Kept until reboot.
static char g_toolboxDir[MAX_FILE_PATH + 1] = "";

// Scratch space for path names in the upper part of the SCSI data buffer,
// which Toolbox responses (at most 4 KiB) never reach. Boards with long
// path names (MAX_FILE_PATH 260) have no RAM to spare for static buffers,
// and large stack buffers have caused overflows before.
#define TOOLBOX_SCRATCH_SLOT   1024
#define TOOLBOX_SCRATCH_BASE   16384
#define TOOLBOX_SCRATCH(n)     ((char*)&scsiDev.data[TOOLBOX_SCRATCH_BASE + (n) * TOOLBOX_SCRATCH_SLOT])
#define TOOLBOX_BOOT_ENTRIES   32768
static_assert(MAX_FILE_PATH * 2 + 2 <= TOOLBOX_SCRATCH_SLOT, "Toolbox scratch slot too small");
static_assert(TOOLBOX_BOOT_ENTRIES + S2S_MAX_TARGETS * (MAX_FILE_PATH + 1) <= sizeof(scsiDev.data),
              "SCSI data buffer too small for Toolbox scratch space");
// Slots: 0-2 image enumeration, 3 path argument, 4 second path, 5 names, 6 in-use check

static int getToolBoxSharedDir(char * dir_name)
{
  if (g_toolboxDir[0] != '\0')
  {
    strcpy(dir_name, g_toolboxDir);
    return strlen(dir_name);
  }
  return ini_gets("SCSI", "ToolBoxSharedDir", "/shared", dir_name, MAX_FILE_PATH, CONFIGFILE);
}

FsFile gFile; // global so we can keep it open while transferring.

static void toolboxCheckCondition(uint8_t sense_key, uint16_t asc)
{
    scsiDev.status = CHECK_CONDITION;
    scsiDev.target->sense.code = sense_key;
    scsiDev.target->sense.asc = asc;
    scsiDev.phase = STATUS;
}

static const char *toolboxBaseName(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

// True if a file with this name is in use by the firmware: an open disk
// image, cue sheet or multi-bin folder of any target, or the log file.
// Compares base names only, so it errs on the side of refusing.
static bool toolboxFileInUse(const char *path)
{
    const char *name = toolboxBaseName(path);
    char *buf = TOOLBOX_SCRATCH(6);
    const size_t bufsize = MAX_FILE_PATH + 1;

    if (strcasecmp(name, LOGFILE) == 0 || strcasecmp(name, LOGFILEPREV) == 0 ||
        strcasecmp(name, CONFIGFILE) == 0)
        return true;

    for (int i = 0; i < S2S_MAX_TARGETS; i++)
    {
        image_config_t &img = scsiDiskGetImageConfig(i);
        if (img.file.isOpen() && img.file.getFilename(buf, bufsize) > 0 &&
            strcasecmp(buf, name) == 0)
            return true;
        if (img.cuesheetfile.isOpen() && img.cuesheetfile.getName(buf, bufsize) > 0 &&
            strcasecmp(buf, name) == 0)
            return true;
        if (img.bin_container.isOpen() && img.bin_container.getName(buf, bufsize) > 0 &&
            strcasecmp(buf, name) == 0)
            return true;
    }
    return false;
}

// Refuses (with CHECK CONDITION, DATA PROTECT / WRITE PROTECTED) a Toolbox
// operation that would modify the SD card file system when that is unsafe:
// the host has raw access to the card's own file system, or the named file
// is in use. Returns true if the operation must not go ahead.
static bool toolboxWriteBlocked(const char *path)
{
    if (scsiDiskExposesCardFileSystem())
    {
        logmsg("Toolbox: refusing to modify the SD card while a target exposes its file system raw");
        toolboxCheckCondition(DATA_PROTECT, WRITE_PROTECTED);
        return true;
    }
    if (path && toolboxFileInUse(path))
    {
        logmsg("Toolbox: refusing to modify '", path, "', the file is in use");
        toolboxCheckCondition(DATA_PROTECT, WRITE_PROTECTED);
        return true;
    }
    return false;
}

static bool toolboxFilenameValid(const char* name, const bool isCD = false)
{
    if(strlen(name) == 0)
    {
        dbgmsg("toolbox: Ignoring filename empty file name");
        return false;
    }
    if(name[0] == '.')
    {
        dbgmsg("toolbox: Ignoring hidden file ", name);
        return false;
    }
    if (isCD)
    {
      return scsiDiskFilenameValid(name);
    }
    return true;
}

static void doCountFiles(const char * dir_name, bool isCD = false)
{
    FsFile dir;
    FsFile file;
    char name[MAX_FILE_PATH] = {0};
    dir.open(dir_name);
    dir.rewindDirectory();
    uint8_t file_count = 0;
    while (file.openNext(&dir, O_RDONLY))
    {
        if(file.getError() > 0)
        {
            file.close();
            break;
        }
        bool isDir = file.isDirectory();
        size_t len = file.getName(name, MAX_FILE_PATH);
        file.close();
        if (isCD && isDir)
            continue;
        // truncate filename the same way listing does, before validating name
        if (len > MAX_MAC_PATH)
            name[MAX_MAC_PATH] = 0x0;
        dbgmsg("TOOLBOX COUNT FILES: truncated filename is '", name, "'");
        // only count valid files.
        if(toolboxFilenameValid(name, isCD))
        {
            file_count = file_count + 1;
            if(file_count > MAX_FILE_LISTING_FILES) {
                scsiDev.status = CHECK_CONDITION;
                scsiDev.target->sense.code = ILLEGAL_REQUEST;
                scsiDev.target->sense.asc = OPEN_RETRO_SCSI_TOO_MANY_FILES;
                scsiDev.phase = STATUS;
                dir.close();
                return;
            }
        }
  }
  scsiDev.data[0] = file_count;
  scsiDev.dataLen = sizeof(file_count);
  scsiDev.phase = DATA_IN;
}

static void onListFiles(const char * dir_name, bool isCD = false) {
    FsFile dir;
    FsFile file;

    memset(scsiDev.data, 0, ENTRY_SIZE * (MAX_FILE_LISTING_FILES + 1));
    char name[MAX_FILE_PATH] = {0};
    uint8_t index = 0;
    uint8_t file_entry[ENTRY_SIZE] = {0};

    if (!dir.open(dir_name)) {
        if (!isCD && (!SD.mkdir(dir_name) || !dir.open(dir_name))) {
            logmsg("ERROR: Could not open or create BlueSCSI Toolbox shared dir: ", dir_name);
        }
    }
    dir.rewindDirectory();
    while (file.openNext(&dir, O_RDONLY))
    {   
        memset(name, 0, sizeof(name));
        // get base information
        uint8_t isDir = file.isDirectory() ? 0x00 : 0x01;
        size_t len = file.getName(name, MAX_FILE_PATH);
        uint64_t size = file.fileSize();
        file.close();
        // validate file is allowed for this listing
        if (!toolboxFilenameValid(name, isCD))
            continue;
        if (isCD && isDir == 0x00)
            continue;
        // truncate filename to fit in destination buffer
        if (len > MAX_MAC_PATH)
            name[MAX_MAC_PATH] = 0x0;
        dbgmsg("TOOLBOX LIST FILES: truncated filename is '", name, "'");
        // fill output buffer
        file_entry[0] = index;
        file_entry[1] = isDir;
        for(int i = 0; i < MAX_MAC_PATH + 1 ; i++) {
            file_entry[i + 2] = name[i];   // bytes 2 - 34
        }
        file_entry[35] = (size >> 32) & 0xff;
        file_entry[36] = (size >> 24) & 0xff;
        file_entry[37] = (size >> 16) & 0xff;
        file_entry[38] = (size >> 8) & 0xff;
        file_entry[39] = (size) & 0xff;
        // send to SCSI output buffer
        memcpy(&(scsiDev.data[ENTRY_SIZE * index]), file_entry, ENTRY_SIZE);
        // increment index
        index = index + 1;
        if (index >= MAX_FILE_LISTING_FILES) break;
    }
    dir.close();

    scsiDev.dataLen = ENTRY_SIZE * index;
    scsiDev.phase = DATA_IN;
    dbgmsg("TOOLBOX LIST FILES: returning ", index, " files for size ", scsiDev.dataLen);
}

static FsFile get_file_from_index(uint8_t index, const char * dir_name, bool isCD = false)
{
    FsFile dir;
    FsFile file_test;
    char name[MAX_FILE_PATH] = {0};

    dir.open(dir_name);
    dir.rewindDirectory(); // Back to the top
    int count = 0;
    while (file_test.openNext(&dir, O_RDONLY))
    {
        // If error there is no next file to open.
        if(file_test.getError() > 0) {
            file_test.close();
            break;
        }
        // no directories in CD image listing
        if (isCD && file_test.isDirectory())
        {
            file_test.close();
            continue;
        }
        // truncate filename the same way listing does, before validating name
        size_t len = file_test.getName(name, MAX_FILE_PATH);
        if (len > MAX_MAC_PATH)
            name[MAX_MAC_PATH] = 0x0;
        // validate filename
        if(!toolboxFilenameValid(name, isCD))
        {
            file_test.close();
            continue;
        }
        // found file?
        if (count == index)
        {
            dir.close();
            return file_test;
        }
        else
        {
            file_test.close();
        }
        count++;
    }
    file_test.close();
    dir.close();
    return file_test;
}

// Devices that are active on this SCSI device.
static void onListDevices()
{
    for (int i = 0; i < S2S_MAX_TARGETS; i++)
    {
        const S2S_TargetCfg* cfg = s2s_getConfigById(i);
        if (cfg && (cfg->scsiId & S2S_CFG_TARGET_ENABLED))
        {
            scsiDev.data[i] = static_cast<int>(cfg->deviceType); // 2 == cd
        }
        else
        {
            scsiDev.data[i] = 0xFF; // not enabled target.
        }
    }
    scsiDev.dataLen = S2S_MAX_TARGETS;
    scsiDev.phase = DATA_IN;
}

// Returns API version and capability flags
static void onGetCapabilities()
{
    memset(scsiDev.data, 0, 8);
    scsiDev.data[0] = TOOLBOX_API_VERSION;
    scsiDev.data[1] = TOOLBOX_CAP_LARGE_TRANSFERS | TOOLBOX_CAP_LARGE_SEND | TOOLBOX_CAP_IMAGES
                    | TOOLBOX_CAP_FIRMWARE_INFO;
    if (toolboxOption("EnableToolboxWorkingDir"))
        scsiDev.data[1] |= TOOLBOX_CAP_SET_WORKING_DIR;
    if (toolboxOption("EnableToolboxReboot"))
        scsiDev.data[1] |= TOOLBOX_CAP_REBOOT;
    if (toolboxOption("EnableToolboxBootImage"))
        scsiDev.data[1] |= TOOLBOX_CAP_BOOT_IMAGE;
    if (toolboxOption("EnableToolboxFileOps"))
        scsiDev.data[1] |= TOOLBOX_CAP_FILE_OPS;
    // bytes 2-7 reserved
    scsiDev.dataLen = 8;
    scsiDev.phase = DATA_IN;
}

// Receive a parameter list of len bytes from the host and NUL-terminate it.
static bool toolboxReadParam(char *buf, size_t bufsize, uint8_t len)
{
    if (len >= bufsize)
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return false;
    }
    if (len > 0)
    {
        scsiEnterPhase(DATA_OUT);
        scsiRead((uint8_t*)buf, len, NULL);
    }
    buf[len] = '\0';
    return true;
}

// Return a NUL-terminated string, zero padded to the allocation length.
static void toolboxReturnString(const char *str, uint8_t alloc_len)
{
    if (alloc_len == 0)
        return;
    size_t len = strlen(str) + 1;
    if (len > alloc_len)
        len = alloc_len;
    memset(scsiDev.data, 0, alloc_len);
    memcpy(scsiDev.data, str, len);
    scsiDev.dataLen = alloc_len;
    scsiDev.phase = DATA_IN;
}

// Absolute path, no parent references
static bool toolboxPathValid(const char *path)
{
    return path[0] == '/' && strstr(path, "/..") == NULL;
}

// METADATA 0x02: CDB[8] = length of the NUL-terminated path that follows
// (DATA OUT). A zero length or empty path returns to ToolBoxSharedDir.
static void onSetWorkingDir()
{
    char *path = TOOLBOX_SCRATCH(3);
    if (!toolboxReadParam(path, MAX_FILE_PATH + 1, scsiDev.cdb[8]))
        return;

    if (path[0] == '\0')
    {
        g_toolboxDir[0] = '\0';
        logmsg("Toolbox: working directory reset to ToolBoxSharedDir");
        return;
    }

    size_t len = strlen(path);
    while (len > 1 && path[len - 1] == '/')
        path[--len] = '\0';

    FsFile dir;
    if (!toolboxPathValid(path) || !dir.open(path) || !dir.isDir())
    {
        dir.close();
        logmsg("Toolbox: invalid working directory '", path, "'");
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    dir.close();
    strcpy(g_toolboxDir, path);
    logmsg("Toolbox: working directory set to ", g_toolboxDir);
}

// METADATA 0x03: CDB[8] = allocation length
static void onGetWorkingDir()
{
    char *path = TOOLBOX_SCRATCH(3);
    getToolBoxSharedDir(path);
    toolboxReturnString(path, scsiDev.cdb[8]);
}

// ---- Image lists for any target (METADATA 0x13 - 0x15) ----

// Called for each selectable image of a target, in listing order.
typedef void (*toolbox_image_cb)(int index, const char *path, bool isDir, uint64_t size, void *ctx);

// Enumerates the images a target can switch between: the files in its image
// directory (ImgDir or a default per-ID folder such as CD3), otherwise its
// IMG0..IMG99 list. Returns the number of images.
static int toolboxEnumImages(int target, toolbox_image_cb cb, void *ctx)
{
    char *dirname = TOOLBOX_SCRATCH(0);
    char *name = TOOLBOX_SCRATCH(1);
    char *path = TOOLBOX_SCRATCH(2);
    const size_t namesize = MAX_FILE_PATH + 1;
    const size_t pathsize = MAX_FILE_PATH * 2 + 2;
    int count = 0;

    if (scsiDiskGetImageDirName(target, dirname, namesize) > 0)
    {
        FsFile dir, file;
        if (!dir.open(dirname))
            return 0;
        while (count < MAX_FILE_LISTING_FILES && file.openNext(&dir, O_RDONLY))
        {
            bool isDir = file.isDir();
            file.getName(name, namesize);
            bool valid = name[0] != '.' &&
                (isDir ? (scsiDiskFolderContainsCueSheet(&file) || scsiDiskFolderIsTapeFolder(&file))
                       : scsiDiskFilenameValid(name, true));
            uint64_t size = isDir ? 0 : file.fileSize();
            file.close();
            size_t dirlen = strcmp(dirname, "/") == 0 ? 0 : strlen(dirname);
            size_t namelen = strlen(name);
            if (!valid || dirlen + namelen + 2 > pathsize)
                continue;
            memcpy(path, dirname, dirlen);
            path[dirlen] = '/';
            memcpy(path + dirlen + 1, name, namelen + 1);
            if (cb)
                cb(count, path, isDir, size, ctx);
            count++;
        }
        dir.close();
    }
    else
    {
        char section[SCSI_INI_SECTION_SIZE];
        scsiGetIniSection(target, section, sizeof(section));
        for (int i = 0; i <= IMAGE_INDEX_MAX && count < MAX_FILE_LISTING_FILES; i++)
        {
            if (scsiDiskReadImgX(section, i, path, pathsize) <= 0 || path[0] == '\0')
                continue;
            FsFile f = SD.open(path, O_RDONLY);
            bool isDir = f.isOpen() && f.isDir();
            uint64_t size = (f.isOpen() && !isDir) ? f.fileSize() : 0;
            f.close();
            if (cb)
                cb(count, path, isDir, size, ctx);
            count++;
        }
    }
    return count;
}

static void toolboxImageListCb(int index, const char *path, bool isDir, uint64_t size, void *ctx)
{
    (void)ctx;
    uint8_t *entry = &scsiDev.data[ENTRY_SIZE * index];
    const char *name = toolboxBaseName(path);
    memset(entry, 0, ENTRY_SIZE);
    entry[0] = index;
    entry[1] = isDir ? 0x00 : 0x01;  // same convention as LIST_FILES
    strncpy((char*)&entry[2], name, MAX_MAC_PATH);
    entry[35] = (size >> 32) & 0xff;
    entry[36] = (size >> 24) & 0xff;
    entry[37] = (size >> 16) & 0xff;
    entry[38] = (size >> 8) & 0xff;
    entry[39] = size & 0xff;
}

struct ToolboxImageFind
{
    int want;
    char *path;
    size_t pathlen;
};

static void toolboxImageFindCb(int index, const char *path, bool isDir, uint64_t size, void *ctx)
{
    (void)isDir;
    (void)size;
    ToolboxImageFind *find = (ToolboxImageFind*)ctx;
    if (index == find->want)
    {
        strncpy(find->path, path, find->pathlen - 1);
        find->path[find->pathlen - 1] = '\0';
    }
}

// Path of image number `index` of a target, false if there is none.
static bool toolboxImagePath(int target, int index, char *path, size_t pathlen)
{
    ToolboxImageFind find = {index, path, pathlen};
    path[0] = '\0';
    toolboxEnumImages(target, toolboxImageFindCb, &find);
    return path[0] != '\0';
}

// CDB[2] selects the target: a SCSI ID, or 0xFF for the addressed target.
// Returns -1 (with CHECK CONDITION set) if it is not a configured target.
static int toolboxTargetFromCdb()
{
    int target = scsiDev.cdb[2];
    if (target == 0xFF)
    {
        image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
        target = img.scsiId & S2S_CFG_TARGET_ID_BITS;
    }
    if (target >= S2S_MAX_TARGETS ||
        !(scsiDiskGetImageConfig(target).scsiId & S2S_CFG_TARGET_ENABLED))
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return -1;
    }
    return target;
}

// METADATA 0x13: CDB[2] = target, returns 1 byte image count
static void onCountImages(int target)
{
    scsiDev.data[0] = (uint8_t)toolboxEnumImages(target, NULL, NULL);
    scsiDev.dataLen = 1;
    scsiDev.phase = DATA_IN;
}

// METADATA 0x14: CDB[2] = target, CDB[7-8] = allocation length.
// Returns 40 byte entries in the LIST_FILES format.
static void onListImages(int target)
{
    uint32_t alloc_len = ((uint32_t)scsiDev.cdb[7] << 8) | scsiDev.cdb[8];
    memset(scsiDev.data, 0, ENTRY_SIZE * MAX_FILE_LISTING_FILES);
    int count = toolboxEnumImages(target, toolboxImageListCb, NULL);
    scsiDev.dataLen = ENTRY_SIZE * count;
    if (scsiDev.dataLen > alloc_len)
        scsiDev.dataLen = alloc_len;
    scsiDev.phase = DATA_IN;
}

// METADATA 0x15: CDB[2] = target, CDB[3] = image index from LIST_IMAGES.
// Inserts that image now. Only removable media: swapping the disk under a
// running OS corrupts it, use SET_BOOT_IMAGE and REBOOT for fixed disks.
static void onSetImage(int target)
{
    image_config_t &img = scsiDiskGetImageConfig(target);
    switch (img.deviceType)
    {
        case S2S_CFG_REMOVABLE:
        case S2S_CFG_OPTICAL:
        case S2S_CFG_FLOPPY_14MB:
        case S2S_CFG_MO:
        case S2S_CFG_SEQUENTIAL:
        case S2S_CFG_ZIP100:
            break;
        default:
            logmsg("Toolbox: ID ", target, " has no removable media, image not switched");
            toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            return;
    }

    char *path = TOOLBOX_SCRATCH(3);
    if (!toolboxImagePath(target, scsiDev.cdb[3], path, MAX_FILE_PATH * 2 + 2))
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return;
    }
    if (strlen(path) >= MAX_FILE_PATH || !switchNextImage(img, path))
    {
        logmsg("Toolbox: switching ID ", target, " to ", path, " failed");
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
}

// ---- Boot image selection (METADATA 0x11 / 0x12, EnableToolboxBootImage) ----
//
// The choice is kept in TOOLBOX_BOOT_FILE on the SD card, one "ID=path"
// line per target, and applied by scsiDiskLoadConfig() at the next start.
// minIni is built read-only and zuluscsi.ini belongs to the user, so the
// firmware keeps its own small file instead of editing the config.

static bool toolboxBootImageEnabled()
{
    return scsiToolboxEnabled() && toolboxOption("EnableToolboxBootImage");
}

// Reads the zuluboot.txt entry for target into buf. False if there is none.
static bool toolboxReadBootEntry(int target, char *buf, size_t buflen)
{
    char line[MAX_FILE_PATH + 8];
    bool found = false;
    buf[0] = '\0';
    FsFile f = SD.open("/" TOOLBOX_BOOT_FILE, O_RDONLY);
    if (!f.isOpen())
        return false;
    while (!found && f.fgets(line, sizeof(line)) > 0)
    {
        char *eq = strchr(line, '=');
        if (eq != line + 1 || scsiParseId(line[0]) != target)
            continue;
        char *value = eq + 1;
        size_t len = strlen(value);
        while (len > 0 && (value[len - 1] == '\n' || value[len - 1] == '\r' || value[len - 1] == ' '))
            value[--len] = '\0';
        if (len == 0 || len >= buflen)
            continue;
        strcpy(buf, value);
        found = true;
    }
    f.close();
    return found;
}

// Replaces (or with an empty path removes) the entry for target.
static bool toolboxWriteBootEntry(int target, const char *path)
{
    typedef char BootEntry[MAX_FILE_PATH + 1];
    BootEntry *entries = (BootEntry*)&scsiDev.data[TOOLBOX_BOOT_ENTRIES];
    bool any = false;
    for (int i = 0; i < S2S_MAX_TARGETS; i++)
    {
        if (i == target)
            strcpy(entries[i], path);
        else
            toolboxReadBootEntry(i, entries[i], sizeof(entries[i]));
        if (entries[i][0])
            any = true;
    }

    if (!any)
    {
        SD.remove("/" TOOLBOX_BOOT_FILE);
        return true;
    }

    FsFile f = SD.open("/" TOOLBOX_BOOT_FILE, O_WRONLY | O_CREAT | O_TRUNC);
    if (!f.isOpen())
        return false;
    const char header[] = "# Boot image per SCSI ID, written by the Toolbox (EnableToolboxBootImage)\n";
    f.write(header, sizeof(header) - 1);
    for (int i = 0; i < S2S_MAX_TARGETS; i++)
    {
        if (!entries[i][0])
            continue;
        char line[MAX_FILE_PATH + 8];
        int len = snprintf(line, sizeof(line), "%c=%s\n", scsiEncodeID(i), entries[i]);
        f.write(line, len);
    }
    bool ok = !f.getWriteError();
    f.sync();
    f.close();
    return ok;
}

bool toolboxBootImageOverride(int target_idx, char *buf, size_t buflen)
{
    if (!toolboxBootImageEnabled())
        return false;
    if (!toolboxReadBootEntry(target_idx, buf, buflen))
        return false;

    FsFile f = SD.open(buf, O_RDONLY);
    bool exists = f.isOpen();
    f.close();
    if (!exists)
    {
        logmsg(TOOLBOX_BOOT_FILE ": image ", buf, " for ID ", target_idx, " not found, using the normal configuration");
        buf[0] = '\0';
        return false;
    }
    logmsg(TOOLBOX_BOOT_FILE ": ID ", target_idx, " starts with ", buf);
    return true;
}

// Like toolboxTargetFromCdb(), but the target need not have an image yet.
static int toolboxAnyTargetFromCdb()
{
    int target = scsiDev.cdb[2];
    if (target == 0xFF)
    {
        image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
        target = img.scsiId & S2S_CFG_TARGET_ID_BITS;
    }
    if (target >= S2S_MAX_TARGETS)
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return -1;
    }
    return target;
}

// METADATA 0x11: CDB[2] = target.
// CDB[3] bit 0 = 0: path follows as DATA OUT, CDB[8] = its length; an empty
//                   path clears the choice.
// CDB[3] bit 0 = 1: use image CDB[4] from LIST_IMAGES, no data.
static void onSetBootImage()
{
    int target = toolboxAnyTargetFromCdb();
    if (target < 0)
        return;

    char *path = TOOLBOX_SCRATCH(3);
    if (scsiDev.cdb[3] & 0x01)
    {
        if (!toolboxImagePath(target, scsiDev.cdb[4], path, MAX_FILE_PATH * 2 + 2))
        {
            toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            return;
        }
    }
    else if (!toolboxReadParam(path, MAX_FILE_PATH, scsiDev.cdb[8]))
    {
        return;
    }

    if (toolboxWriteBlocked(NULL))
        return;

    if (path[0])
    {
        FsFile f = SD.open(path, O_RDONLY);
        bool exists = f.isOpen();
        f.close();
        if (!exists || strlen(path) >= MAX_FILE_PATH || strstr(path, "..") || strchr(path, '\n'))
        {
            logmsg("Toolbox: boot image '", path, "' not usable");
            toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
            return;
        }
    }

    if (!toolboxWriteBootEntry(target, path))
    {
        toolboxCheckCondition(MEDIUM_ERROR, WRITE_ERROR_AUTO_REALLOCATION_FAILED);
        return;
    }
    if (path[0])
        logmsg("Toolbox: ID ", target, " will start with ", path, " after the next reboot");
    else
        logmsg("Toolbox: boot image for ID ", target, " cleared");
}

// METADATA 0x12: CDB[2] = target, CDB[8] = allocation length.
// Returns the path, empty if no boot image is set.
static void onGetBootImage()
{
    int target = toolboxAnyTargetFromCdb();
    if (target < 0)
        return;
    char *path = TOOLBOX_SCRATCH(3);
    toolboxReadBootEntry(target, path, MAX_FILE_PATH + 1);
    toolboxReturnString(path, scsiDev.cdb[8]);
}

// ---- Delete / rename in the working directory (METADATA 0x16 / 0x17) ----

// A plain file name: no folders, no hidden files
static bool toolboxPlainName(const char *name)
{
    return name[0] != '\0' && name[0] != '.' && !strchr(name, '/') && !strchr(name, '\\');
}

static void toolboxPathInWorkingDir(const char *name, char *path, size_t pathlen)
{
    char dir[MAX_FILE_PATH + 1];   // short-lived, no nested buffers
    getToolBoxSharedDir(dir);
    size_t dirlen = strlen(dir);
    bool slash = dirlen > 0 && dir[dirlen - 1] == '/';
    snprintf(path, pathlen, "%s%s%s", dir, slash ? "" : "/", name);
}

// METADATA 0x16: DATA OUT = file name, CDB[8] = its length
static void onDeleteFile()
{
    char *name = TOOLBOX_SCRATCH(5);
    char *path = TOOLBOX_SCRATCH(3);
    if (!toolboxReadParam(name, MAX_FILE_PATH + 1, scsiDev.cdb[8]))
        return;
    if (!toolboxPlainName(name))
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    if (toolboxWriteBlocked(name))
        return;

    toolboxPathInWorkingDir(name, path, MAX_FILE_PATH * 2 + 2);
    FsFile f = SD.open(path, O_RDONLY);
    bool isFile = f.isOpen() && !f.isDir();
    f.close();
    if (!isFile || !SD.remove(path))
    {
        logmsg("Toolbox: could not delete ", path);
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    logmsg("Toolbox: deleted ", path);
}

// METADATA 0x17: DATA OUT = "old\0new\0", CDB[8] = total length
static void onRenameFile()
{
    char *names = TOOLBOX_SCRATCH(5);
    char *oldpath = TOOLBOX_SCRATCH(3);
    char *newpath = TOOLBOX_SCRATCH(4);
    uint8_t len = scsiDev.cdb[8];
    if (!toolboxReadParam(names, MAX_FILE_PATH * 2 + 2, len))
        return;

    const char *oldname = names;
    size_t oldlen = strlen(oldname);
    const char *newname = (oldlen + 1 < len) ? names + oldlen + 1 : "";
    if (!toolboxPlainName(oldname) || !toolboxPlainName(newname))
    {
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    if (toolboxWriteBlocked(oldname) || toolboxWriteBlocked(newname))
        return;

    toolboxPathInWorkingDir(oldname, oldpath, MAX_FILE_PATH * 2 + 2);
    toolboxPathInWorkingDir(newname, newpath, MAX_FILE_PATH * 2 + 2);
    if (!SD.exists(oldpath) || SD.exists(newpath) || !SD.rename(oldpath, newpath))
    {
        logmsg("Toolbox: could not rename ", oldpath, " to ", newpath);
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    logmsg("Toolbox: renamed ", oldpath, " to ", newpath);
}

// METADATA 0x10: reboot after this command completes. The main loop sees
// g_rebooting, waits for transfers to finish, closes the images, saves the
// log, syncs the card and resets the MCU (see spin_for_reboot()).
static void onReboot()
{
    if (gFile.isOpen())
    {
        gFile.sync();
        gFile.close();
    }
    logmsg("Toolbox: reboot requested by the host");
    g_rebooting = true;
}

// METADATA 0x18: what this firmware is, as "key=value" lines, NUL-terminated
// and truncated to the allocation length in CDB[7-8]:
//   version=2026.12.03-devel
//   built=2026-12-07T12:00:00
//   commit=<40 hex digits>[-dirty]
//   ref=<branch or tag>
//   board=<the board name firmware .bin files must start with>
//   platform=<PLATFORM_NAME>
static void onGetFirmwareInfo()
{
    uint32_t alloc_len = ((uint32_t)scsiDev.cdb[7] << 8) | scsiDev.cdb[8];
    char *text = (char*)scsiDev.data;
    int len = snprintf(text, 512,
        "version=%s\nbuilt=%s\ncommit=%s\nref=%s\nboard=%s\nplatform=%s\n",
        g_log_short_firmwareversion, g_log_build_timestamp, g_log_firmware_commit,
        g_log_firmware_ref, FIRMWARE_NAME_PREFIX, g_platform_name);
    if (len < 0)
        len = 0;
    if (len > 511)
        len = 511;
    uint32_t total = (uint32_t)len + 1;
    if (alloc_len < total)
        total = alloc_len;
    if (total == 0)
    {
        scsiDev.phase = STATUS;
        return;
    }
    scsiDev.dataLen = total;
    scsiDev.phase = DATA_IN;
}

// Handle 0xD9 metadata command with subcommands
// CDB[1] = subcommand
// CDB[8] = allocation or parameter list length, meaning depends on subcommand
static void onMetadataCommand()
{
    uint8_t subcommand = scsiDev.cdb[1];
    uint8_t alloc_len = scsiDev.cdb[8];

    switch (subcommand)
    {
        case TOOLBOX_SUBCMD_LIST_DEVICES:
        case TOOLBOX_SUBCMD_GET_CAPABILITIES:
            // Treat 0 as 8 for backward compatibility with older clients
            if (alloc_len == 0)
            {
                alloc_len = 8;
            }
            // Max response is 8 bytes
            if (alloc_len > 8)
            {
                dbgmsg("TOOLBOX_METADATA: allocation length ", alloc_len, " exceeds maximum 8");
                toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                return;
            }
            if (subcommand == TOOLBOX_SUBCMD_LIST_DEVICES)
            {
                dbgmsg("TOOLBOX_METADATA: LIST_DEVICES");
                onListDevices();
            }
            else
            {
                dbgmsg("TOOLBOX_METADATA: GET_CAPABILITIES");
                onGetCapabilities();
            }
            // Truncate to requested allocation length
            if (scsiDev.dataLen > alloc_len)
                scsiDev.dataLen = alloc_len;
            break;

        case TOOLBOX_SUBCMD_SET_WORKING_DIR:
        case TOOLBOX_SUBCMD_GET_WORKING_DIR:
            if (!toolboxOption("EnableToolboxWorkingDir"))
            {
                dbgmsg("TOOLBOX_METADATA: working directory disabled, set EnableToolboxWorkingDir = 1");
                toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                return;
            }
            if (subcommand == TOOLBOX_SUBCMD_SET_WORKING_DIR)
                onSetWorkingDir();
            else
                onGetWorkingDir();
            break;

        case TOOLBOX_SUBCMD_GET_FIRMWARE_INFO:
            dbgmsg("TOOLBOX_METADATA: GET_FIRMWARE_INFO");
            onGetFirmwareInfo();
            break;

        case TOOLBOX_SUBCMD_REBOOT:
            if (!toolboxOption("EnableToolboxReboot"))
            {
                dbgmsg("TOOLBOX_METADATA: reboot disabled, set EnableToolboxReboot = 1");
                toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                return;
            }
            onReboot();
            break;

        case TOOLBOX_SUBCMD_SET_BOOT_IMAGE:
        case TOOLBOX_SUBCMD_GET_BOOT_IMAGE:
            if (!toolboxBootImageEnabled())
            {
                dbgmsg("TOOLBOX_METADATA: boot image disabled, set EnableToolboxBootImage = 1");
                toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                return;
            }
            if (subcommand == TOOLBOX_SUBCMD_SET_BOOT_IMAGE)
                onSetBootImage();
            else
                onGetBootImage();
            break;

        case TOOLBOX_SUBCMD_DELETE_FILE:
        case TOOLBOX_SUBCMD_RENAME_FILE:
            if (!toolboxOption("EnableToolboxFileOps"))
            {
                dbgmsg("TOOLBOX_METADATA: file operations disabled, set EnableToolboxFileOps = 1");
                toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                return;
            }
            if (subcommand == TOOLBOX_SUBCMD_DELETE_FILE)
                onDeleteFile();
            else
                onRenameFile();
            break;

        case TOOLBOX_SUBCMD_COUNT_IMAGES:
        case TOOLBOX_SUBCMD_LIST_IMAGES:
        case TOOLBOX_SUBCMD_SET_IMAGE:
        {
            int target = toolboxTargetFromCdb();
            if (target < 0)
                return;
            if (subcommand == TOOLBOX_SUBCMD_COUNT_IMAGES)
                onCountImages(target);
            else if (subcommand == TOOLBOX_SUBCMD_LIST_IMAGES)
                onListImages(target);
            else
                onSetImage(target);
            break;
        }

        default:
            dbgmsg("TOOLBOX_METADATA: Unknown subcommand ", subcommand);
            toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            break;
    }
}

static void onSetNextCD(const char * img_dir)
{
    char name[MAX_FILE_PATH] = {0};
    char full_path[MAX_FILE_PATH * 2] = {0};
    uint8_t file_index = scsiDev.cdb[1];
    image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
    FsFile next_cd = get_file_from_index(file_index, img_dir, true);
    next_cd.getName(name, sizeof(name));
    next_cd.close();
    snprintf(full_path, (MAX_FILE_PATH * 2), "%s/%s", img_dir, name);
    switchNextImage(img, full_path);
}

void onGetFile10(char * dir_name) {
    uint8_t index = scsiDev.cdb[1];

    uint32_t offset = ((uint32_t)scsiDev.cdb[2] << 24)
                    | ((uint32_t)scsiDev.cdb[3] << 16)
                    | ((uint32_t)scsiDev.cdb[4] << 8)
                    | scsiDev.cdb[5];

    // CDB byte 6: number of 4K blocks to transfer (0 = 1 for backward compatibility)
    uint8_t block_count = scsiDev.cdb[6];
    if (block_count == 0) block_count = 1;

    if (offset == 0) // first time, open the file.
    {
        // Safety: ensure gFile is closed from any previous operation
        if (gFile.isOpen()) {
            gFile.close();
        }
        gFile = get_file_from_index(index, dir_name);
        if (!gFile.isOpen() || gFile.isDirectory() || !gFile.isReadable())
        {
            gFile.close();
            toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            return;
        }
    }
    else if (!gFile.isOpen() || gFile.isWritable())
    {
        // No download in progress: the host must start at offset 0
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return;
    }

    // 64-bit arithmetic: the offset is in 4 KiB units, so files over 4 GiB
    // are reachable without changing the command format.
    uint64_t file_total = gFile.size();
    uint64_t byte_offset = (uint64_t)offset * 4096;
    uint32_t bytes_requested = (uint32_t)block_count * 4096;

    // Cap to remaining file size
    if (byte_offset + bytes_requested > file_total) {
        bytes_requested = (byte_offset < file_total) ? (uint32_t)(file_total - byte_offset) : 0;
    }

    // Cap to buffer size
    if (bytes_requested > sizeof(scsiDev.data)) {
        bytes_requested = sizeof(scsiDev.data);
    }

    memset(scsiDev.data, 0, bytes_requested);
    gFile.seekSet(byte_offset);
    int bytes_read = gFile.read(scsiDev.data, bytes_requested);
    if (bytes_read < 0)
    {
        gFile.close();
        toolboxCheckCondition(MEDIUM_ERROR, UNRECOVERED_READ_ERROR);
        return;
    }
    if(byte_offset + bytes_read >= file_total) // transfer done, close.
    {
        gFile.close();
    }
    scsiDev.dataLen = bytes_read;
    scsiDev.phase = DATA_IN;
}

/*
  Prepares a file for receiving. The file name is null terminated in the scsi data.
*/
static void onSendFilePrep(char * dir_name)
{
    char file_name[32+1];

    scsiEnterPhase(DATA_OUT);
    scsiRead(static_cast<uint8_t *>(static_cast<void *>(file_name)), 32+1, NULL);
    file_name[32] = '\0';

    dbgmsg("TOOLBOX OPEN FILE FOR WRITE: '", file_name, "'");
    if (gFile.isOpen())
    {
        gFile.close();
    }
    if (toolboxWriteBlocked(file_name))
    {
        return;
    }
    // The folder may not exist yet (ToolBoxSharedDir is created on first
    // listing). If chdir() failed and was ignored, the file was created in
    // whatever folder was current, usually the card root.
    if (!SD.chdir(dir_name) && !(SD.mkdir(dir_name) && SD.chdir(dir_name)))
    {
        logmsg("Toolbox: cannot open or create folder ", dir_name, " for ", file_name);
        SD.chdir("/");
        toolboxCheckCondition(ILLEGAL_REQUEST, INVALID_FIELD_IN_PARAMETER_LIST);
        return;
    }
    gFile.open(file_name, O_WRONLY | O_CREAT | O_TRUNC);
    SD.chdir("/");
    if(gFile.isOpen() && gFile.isWritable())
    {
        gFile.sync();
        // do i need to manually set phase to status here?
        return;
    } else {
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        //SCSI_ASC_INVALID_FIELD_IN_CDB
        scsiDev.phase = STATUS;
    }
}

static void onSendFileEnd(void)
{
    // The last data and the directory entry reach the card here: a failure
    // means the file is incomplete or missing, so the host must not go on
    // (e.g. restart to install a firmware file that is not there).
    bool ok = gFile.isOpen() && gFile.sync() && !gFile.getWriteError();
    gFile.close();
    if (!ok)
    {
        logmsg("Toolbox: finishing the uploaded file failed, sdErrorCode: ", (int)SD.sdErrorCode());
        toolboxCheckCondition(MEDIUM_ERROR, WRITE_ERROR_AUTO_REALLOCATION_FAILED);
        return;
    }
    scsiDev.phase = STATUS;
}

static void onSendFile10(void)
{
    if(!gFile.isOpen() || !gFile.isWritable())
    {
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        //SCSI_ASC_INVALID_FIELD_IN_CDB
        scsiDev.phase = STATUS;
        return;
    }

    // CDB[6] = block count for new block-based encoding (0 = use legacy CDB[1-2])
    uint8_t block_count = scsiDev.cdb[6];
    uint16_t bytes_sent;
    if (block_count > 0)
    {
        // New block-based encoding: transfer size = CDB[6] × 512 bytes
        bytes_sent = (uint16_t)block_count * 512;
    }
    else
    {
        // Legacy encoding: Number of bytes sent this request, 1..65535
        bytes_sent = ((uint16_t)scsiDev.cdb[1] << 8) | scsiDev.cdb[2];
    }
    // 512 byte offset of where to put these bytes.
    uint32_t offset     = ((uint32_t)scsiDev.cdb[3] << 16) | ((uint32_t)scsiDev.cdb[4] << 8) | scsiDev.cdb[5];

    // Do not allow buffer overrun
    if (bytes_sent > sizeof(scsiDev.data))
    {
        dbgmsg("TOOLBOX SEND FILE 10 ILLEGAL DATA SIZE");
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }

    scsiEnterPhase(DATA_OUT);
    scsiRead(scsiDev.data, bytes_sent, NULL);
    gFile.seekCur(offset * 512);
    gFile.write(scsiDev.data, bytes_sent);
    if(gFile.getWriteError())
    {
        gFile.clearWriteError();
        gFile.close();
        scsiDev.status = CHECK_CONDITION;
        scsiDev.target->sense.code = ILLEGAL_REQUEST;
        scsiDev.phase = STATUS;
        return;
    }
    //scsiDev.phase = STATUS;
}
static void onToggleDebug()
{
    if(scsiDev.cdb[1] == 0) // 0 == Set Debug, 1 == Get Debug State
    {
        g_log_debug = scsiDev.cdb[2];
        logmsg("Set debug logs to: ", g_log_debug);
        scsiDev.phase = STATUS;
    }
    else
    {
        logmsg("Debug currently set to: ", g_log_debug);
        scsiDev.data[0] = g_log_debug ? 0x1 : 0x0;
        scsiDev.dataLen = 1;
        scsiDev.phase = DATA_IN;
    }
}

extern "C" int scsiToolboxCommand()
{
    int commandHandled = 1;
    image_config_t &img = *(image_config_t*)scsiDev.target->cfg;
    uint8_t command = scsiDev.cdb[0];

    if (unlikely(command == TOOLBOX_COUNT_FILES))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("TOOLBOX_COUNT_FILES");
        getToolBoxSharedDir(img_dir);
        doCountFiles(img_dir);
    }
    else if (unlikely(command == TOOLBOX_LIST_FILES))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("TOOLBOX_LIST_FILES");
        getToolBoxSharedDir(img_dir);
        onListFiles(img_dir);
    }
    else if (unlikely(command == TOOLBOX_GET_FILE))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("TOOLBOX_GET_FILE");
        getToolBoxSharedDir(img_dir);
        onGetFile10(img_dir);
    }
    else if (unlikely(command == TOOLBOX_SEND_FILE_PREP))
    {
        char img_dir[MAX_FILE_PATH];
        dbgmsg("TOOLBOX_SEND_FILE_PREP");
        getToolBoxSharedDir(img_dir);
        onSendFilePrep(img_dir);
    }
    else if (unlikely(command == TOOLBOX_SEND_FILE_10))
    {
        dbgmsg("TOOLBOX_SEND_FILE_10");
        onSendFile10();
    }
    else if (unlikely(command == TOOLBOX_SEND_FILE_END))
    {
        dbgmsg("TOOLBOX_SEND_FILE_END");
        onSendFileEnd();
    }
    else if(unlikely(command == TOOLBOX_TOGGLE_DEBUG))
    {
        dbgmsg("TOOLBOX_TOGGLE_DEBUG");
        onToggleDebug();
    }
    else if(unlikely(command == TOOLBOX_LIST_CDS))
    {
        char img_dir[4];
        dbgmsg("TOOLBOX_LIST_CDS");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.scsiId & S2S_CFG_TARGET_ID_BITS));
        onListFiles(img_dir, true);
    }
    else if(unlikely(command == TOOLBOX_SET_NEXT_CD))
    {
        char img_dir[4];
        dbgmsg("TOOLBOX_SET_NEXT_CD");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.scsiId & S2S_CFG_TARGET_ID_BITS));
        onSetNextCD(img_dir);
    }
    else if(unlikely(command == TOOLBOX_METADATA))
    {
        dbgmsg("TOOLBOX_METADATA");
        onMetadataCommand();
    }
    else if (unlikely(command == TOOLBOX_COUNT_CDS))
    {
        char img_dir[4];
        dbgmsg("TOOLBOX_COUNT_CDS");
        snprintf(img_dir, sizeof(img_dir), CD_IMG_DIR, scsiEncodeID(img.scsiId & S2S_CFG_TARGET_ID_BITS));
        doCountFiles(img_dir, true);
    }
    else
    {
        commandHandled = 0;
    }

    return commandHandled;
}
