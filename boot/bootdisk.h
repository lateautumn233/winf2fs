// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A VHDX file on an f2fs volume, read as a disk: the portable part of f2fsboot.
 *
 * bootdisk_open() mounts the f2fs volume (core/), looks the file up, builds its extent list once (a pinned
 * file has only a few) and parses the VHDX (headers, region table, metadata, BAT). bootdisk_read() then
 * reads virtual disk sectors: virtual offset -> BAT -> file offset -> extent -> volume offset -> ops.read.
 * Read-only; fixed and dynamic VHDX (unallocated blocks read as zeros), no differencing disks, no log replay.
 */
#ifndef WINF2FS_BOOTDISK_H
#define WINF2FS_BOOTDISK_H

#include "f2fs_core.h"

enum {
    BOOTDISK_EVHDX = -100,       /* not a VHDX, or a VHDX feature this reader does not handle */
    BOOTDISK_ELOG = -101,        /* the VHDX has a log to replay (not closed cleanly) */
    BOOTDISK_EPARENT = -102,     /* differencing disk */
};

struct bootdisk_extent {
    f2fs_u64 fblk;               /* first file block */
    f2fs_u32 pblk;               /* first volume block (0: hole) */
    f2fs_u32 count;
};

struct bootdisk {
    struct f2fs_volume vol;
    f2fs_u64 file_size;
    struct bootdisk_extent *ext;
    f2fs_u32 ext_count;
    f2fs_u8 *bounce;             /* one f2fs block */
    /* VHDX */
    f2fs_u64 disk_size;          /* virtual disk bytes */
    f2fs_u32 block_size;         /* payload block bytes */
    f2fs_u32 sector_size;        /* logical sector bytes */
    f2fs_u32 chunk_ratio;        /* payload BAT entries per sector bitmap entry */
    f2fs_u64 *bat;
    f2fs_u32 bat_entries;
};

/* Mount the volume behind ops and open path ("/dir/file.vhdx"); returns 0 or an F2FS_ / BOOTDISK_ error */
int bootdisk_open(struct bootdisk *bd, const struct f2fs_ops *ops, f2fs_u64 device_bytes, const char *path);
void bootdisk_close(struct bootdisk *bd);

/* Read len bytes of the virtual disk at offset (both multiples of sector_size) */
int bootdisk_read(struct bootdisk *bd, f2fs_u64 offset, void *buf, f2fs_u64 len);

#define BOOTDISK_HOLE ((f2fs_u64)-1)

/*
 * Map the virtual disk range [offset, offset + len) (sector aligned) onto the f2fs volume: *dev_off is the
 * byte offset in the volume of its first *run bytes (0 < *run <= len), which are contiguous there, or
 * BOOTDISK_HOLE when they are not allocated (they read as zeros and cannot be written in place).
 * For I/O straight into the caller's pages (the kernel disk driver uses it with partial MDLs).
 */
int bootdisk_map(const struct bootdisk *bd, f2fs_u64 offset, f2fs_u64 len, f2fs_u64 *dev_off, f2fs_u64 *run);

/* Read len bytes of the file itself at any offset (clipped to nothing: the range must lie in the file) */
int bootdisk_read_file(struct bootdisk *bd, f2fs_u64 offset, void *buf, f2fs_u32 len);

const char *bootdisk_strerror(int err);

#endif
