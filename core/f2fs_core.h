/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Portable read-only f2fs core, shared by the host tests and the Windows kernel driver; no libc.
 * Structure follows GRUB 2.04 grub-core/fs/f2fs.c (GPL-3.0+, Jaegeuk Kim), completed against Linux 6.6:
 * extra_attr, flexible inline xattr, cp_payload / large NAT bitmap, freed entries in the NAT journal, ...
 *
 * Threading: a mounted f2fs_volume is read-only and may be used concurrently; every call allocates its
 * own scratch blocks.
 */
#ifndef WINF2FS_CORE_H
#define WINF2FS_CORE_H

#include "f2fs_layout.h"

enum {
    F2FS_OK = 0,
    F2FS_EIO = -1,        /* the device read failed */
    F2FS_ECORRUPT = -2,   /* inconsistent on-disk data */
    F2FS_ENOENT = -3,
    F2FS_ENOMEM = -4,
    F2FS_EUNSUPP = -5,    /* encrypted / compressed / unsupported layout */
    F2FS_EINVAL = -6,
    F2FS_ENOTDIR = -7,
    F2FS_ENOTF2FS = -8,   /* no f2fs superblock */
};

struct f2fs_ops {
    void *ctx;
    /* Read len bytes; offset and len are multiples of 4096. Returns 0, or F2FS_EIO. */
    int (*read)(void *ctx, f2fs_u64 offset, void *buf, f2fs_u32 len);
    void *(*alloc)(void *ctx, f2fs_u32 size);
    void (*free)(void *ctx, void *ptr);
};

struct f2fs_volume {
    struct f2fs_ops ops;
    f2fs_u32 features;
    f2fs_u32 root_ino;
    f2fs_u32 blocks_per_seg;
    f2fs_u32 cp_blkaddr;
    f2fs_u32 nat_blkaddr;
    f2fs_u32 main_blkaddr;
    f2fs_u64 block_count;        /* blocks in the volume (superblock) */
    f2fs_u32 max_nid;
    f2fs_u64 cp_ver;
    f2fs_u32 ckpt_flags;
    f2fs_u64 user_block_count;
    f2fs_u64 valid_block_count;
    f2fs_u32 cp_pack_addr;       /* first block of the valid checkpoint pack */
    f2fs_u8 *cp;                 /* cp block followed by the cp_payload blocks, contiguous */
    const f2fs_u8 *nat_bitmap;
    f2fs_u32 nat_bitmap_bytes;
    struct f2fs_journal nat_journal;
    f2fs_u8 uuid[16];
    f2fs_u16 volume_name[512];
    f2fs_u16 s_encoding;
};

struct f2fs_inode_info {
    f2fs_u32 ino;
    f2fs_u16 mode;
    f2fs_u8 inline_flags;
    f2fs_u8 advise;
    f2fs_u32 flags;
    f2fs_u32 links;
    f2fs_u64 size;
    f2fs_u64 blocks;              /* i_blocks, 512-byte units */
    f2fs_u64 atime, ctime, mtime, crtime;     /* seconds */
    f2fs_u32 atime_nsec, ctime_nsec, mtime_nsec, crtime_nsec;
    f2fs_u32 extra_isize;         /* in 4-byte words */
    f2fs_u32 inline_xattr_addrs;
    f2fs_u32 addrs_per_inode;     /* data address slots usable in the inode */
    f2fs_u32 max_inline;          /* bytes of the inline area */
    struct f2fs_node *node;       /* the inode block (allocated by f2fs_inode_get, freed by f2fs_inode_put) */
};

/* readdir callback: return non-zero to stop. pos_next is the position of the next entry (resume cursor). */
typedef int (*f2fs_dirent_cb)(void *arg, const f2fs_u8 *name, f2fs_u32 name_len, f2fs_u32 ino,
                              f2fs_u8 type, f2fs_u64 pos_next);

/* Whether a 4 KiB volume block 0 (or 1, the backup) holds an f2fs superblock */
int f2fs_probe(const void *block);

int f2fs_mount(struct f2fs_volume *vol, const struct f2fs_ops *ops, f2fs_u64 device_bytes);
void f2fs_unmount(struct f2fs_volume *vol);

int f2fs_inode_get(struct f2fs_volume *vol, f2fs_u32 ino, struct f2fs_inode_info *ii);
void f2fs_inode_put(struct f2fs_volume *vol, struct f2fs_inode_info *ii);

static inline int f2fs_is_dir(const struct f2fs_inode_info *ii) { return (ii->mode & F2FS_S_IFMT) == F2FS_S_IFDIR; }
static inline int f2fs_is_reg(const struct f2fs_inode_info *ii) { return (ii->mode & F2FS_S_IFMT) == F2FS_S_IFREG; }
static inline int f2fs_is_symlink(const struct f2fs_inode_info *ii) { return (ii->mode & F2FS_S_IFMT) == F2FS_S_IFLNK; }
static inline int f2fs_is_inline(const struct f2fs_inode_info *ii)
{
    return (ii->inline_flags & (F2FS_INLINE_DATA | F2FS_INLINE_DENTRY)) != 0;
}

/* Whether the content can be read: encrypted and compressed inodes give F2FS_EUNSUPP */
int f2fs_inode_readable(const struct f2fs_inode_info *ii);

/*
 * File block -> physical block. *addr = 0 means a hole (NULL_ADDR/NEW_ADDR, reads as zeros).
 * *run (may be NULL) is the number of blocks from fblk on with the same kind of mapping: physically
 * contiguous, or consecutive holes; at least 1. Inline inodes give F2FS_EINVAL.
 */
int f2fs_bmap(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u64 fblk,
              f2fs_u32 *addr, f2fs_u32 *run);

/*
 * A file's whole block map, built once and then searched in memory. f2fs_bmap reads the node path on every
 * call (NAT block + node block per level: four device reads two levels down, i.e. past about 4 GB); with the
 * map a lookup costs no I/O. Holes have pblk 0. Valid while the file's block addresses do not change.
 */
struct f2fs_map_extent {
    f2fs_u64 fblk;               /* first file block */
    f2fs_u32 pblk;               /* first volume block (0: hole) */
    f2fs_u32 count;
};

struct f2fs_extents {
    struct f2fs_map_extent *ext;     /* sorted by fblk, adjacent runs merged */
    f2fs_u32 count;
};

/* Build the map of the blocks under i_size; max_extents 0 = no limit, else F2FS_EUNSUPP past it */
int f2fs_extents_build(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u32 max_extents,
                       struct f2fs_extents *map);
void f2fs_extents_free(struct f2fs_volume *vol, struct f2fs_extents *map);
/* The extent holding fblk, or NULL past the end of the map */
const struct f2fs_map_extent *f2fs_extents_find(const struct f2fs_extents *map, f2fs_u64 fblk);
/* Same results as f2fs_bmap, from the map (F2FS_ECORRUPT past its end) */
int f2fs_extents_bmap(const struct f2fs_extents *map, f2fs_u64 fblk, f2fs_u32 *addr, f2fs_u32 *run);

/* Read file content (clipped to i_size); *done is the number of bytes read */
int f2fs_read(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u64 offset,
              void *buf, f2fs_u32 len, f2fs_u32 *done);

/*
 * Enumerate directory entries (without . and ..) starting at *pos (0 = start). *pos is not updated:
 * to resume, pass back the pos_next the callback was given.
 */
int f2fs_readdir(struct f2fs_volume *vol, const struct f2fs_inode_info *dir, f2fs_u64 *pos,
                 f2fs_dirent_cb cb, void *arg);

/* Find a name by exact byte comparison */
int f2fs_lookup(struct f2fs_volume *vol, const struct f2fs_inode_info *dir, const f2fs_u8 *name,
                f2fs_u32 name_len, f2fs_u32 *ino, f2fs_u8 *type);

#endif
