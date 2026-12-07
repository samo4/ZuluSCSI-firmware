/** 
 * Copyright (C) 2023 Eric Helgeson
 * 
 * This file is part of BlueSCSI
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

#pragma once

#define MAX_MAC_PATH 32
#define MAX_FILE_LISTING_FILES 100
#define ENTRY_SIZE 40

#define CD_IMG_DIR "CD%c"

// Wire-format notes for client writers (these differ from, or are missing
// in, the BlueSCSI wiki and are kept as they are for compatibility):
// - LIST_FILES / LIST_CDS entry byte 1 is 0x00 for a directory and 0x01 for
//   a regular file.
// - SEND_FILE_10 CDB[3-5] is applied with seekCur(), i.e. relative to the
//   current write position. Clients writing sequentially must send 0.
// - GET_FILE CDB[2-5] counts 4 KiB blocks; files over 4 GiB are supported.

#define TOOLBOX_LIST_FILES     0xD0
#define TOOLBOX_GET_FILE       0xD1
#define TOOLBOX_COUNT_FILES    0xD2
#define TOOLBOX_SEND_FILE_PREP 0xD3
#define TOOLBOX_SEND_FILE_10   0xD4
#define TOOLBOX_SEND_FILE_END  0xD5
#define TOOLBOX_TOGGLE_DEBUG   0xD6
#define TOOLBOX_LIST_CDS       0xD7
#define TOOLBOX_SET_NEXT_CD    0xD8
#define TOOLBOX_METADATA       0xD9
#define TOOLBOX_LIST_DEVICES   0xD9  // Legacy alias for METADATA
#define TOOLBOX_COUNT_CDS      0xDA
#define OPEN_RETRO_SCSI_TOO_MANY_FILES 0x0001

// 0xD9 Metadata subcommands (CDB[1])
#define TOOLBOX_SUBCMD_LIST_DEVICES     0x00
#define TOOLBOX_SUBCMD_GET_CAPABILITIES 0x01
#define TOOLBOX_SUBCMD_SET_WORKING_DIR  0x02  // BlueSCSI compatible, needs EnableToolboxWorkingDir
#define TOOLBOX_SUBCMD_GET_WORKING_DIR  0x03  // BlueSCSI compatible, needs EnableToolboxWorkingDir
#define TOOLBOX_SUBCMD_REBOOT           0x10  // needs EnableToolboxReboot
#define TOOLBOX_SUBCMD_SET_BOOT_IMAGE   0x11  // CDB[2] = ID; needs EnableToolboxBootImage
#define TOOLBOX_SUBCMD_GET_BOOT_IMAGE   0x12  // CDB[2] = ID; needs EnableToolboxBootImage
#define TOOLBOX_SUBCMD_COUNT_IMAGES     0x13  // CDB[2] = ID (0xFF = this target)
#define TOOLBOX_SUBCMD_LIST_IMAGES      0x14  // CDB[2] = ID, CDB[7-8] = allocation length
#define TOOLBOX_SUBCMD_DELETE_FILE      0x16  // in the working dir; needs EnableToolboxFileOps
#define TOOLBOX_SUBCMD_RENAME_FILE      0x17  // in the working dir; needs EnableToolboxFileOps
#define TOOLBOX_SUBCMD_SET_IMAGE        0x15  // CDB[2] = ID, CDB[3] = index; removable media only
#define TOOLBOX_SUBCMD_GET_FIRMWARE_INFO 0x18 // CDB[7-8] = allocation length; always available

// Capability flags for TOOLBOX_SUBCMD_GET_CAPABILITIES
#define TOOLBOX_CAP_LARGE_TRANSFERS     0x01  // Supports transfers larger than 512 bytes
#define TOOLBOX_CAP_LARGE_SEND       0x02  // Supports 32KB send file chunks
#define TOOLBOX_CAP_SET_WORKING_DIR     0x04  // METADATA 0x02 / 0x03
#define TOOLBOX_CAP_REBOOT              0x08  // METADATA 0x10
#define TOOLBOX_CAP_BOOT_IMAGE          0x10  // METADATA 0x11 / 0x12
#define TOOLBOX_CAP_IMAGES              0x20  // METADATA 0x13 - 0x15
#define TOOLBOX_CAP_FILE_OPS            0x40  // METADATA 0x16 / 0x17
#define TOOLBOX_CAP_FIRMWARE_INFO       0x80  // METADATA 0x18

// File holding the boot image chosen per SCSI ID with SET_BOOT_IMAGE
#define TOOLBOX_BOOT_FILE "zuluboot.txt"

#ifdef __cplusplus
#include <stddef.h>
// If EnableToolboxBootImage is set and zuluboot.txt names an existing image
// for this target, copies its path to buf and returns true.
bool toolboxBootImageOverride(int target_idx, char *buf, size_t buflen);
#endif

// Current Toolbox API version
#define TOOLBOX_API_VERSION             0