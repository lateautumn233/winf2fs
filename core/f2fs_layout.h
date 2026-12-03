/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * f2fs on-disk format (only what this project uses).
 * Fields match Linux 6.6 include/linux/f2fs_fs.h; 4 KiB blocks and little-endian hosts only.
 * No libc headers: shared by the host build (gcc) and the Windows kernel build (clang-cl).
 */
#ifndef WINF2FS_LAYOUT_H
#define WINF2FS_LAYOUT_H

#if defined(_MSC_VER)
typedef unsigned char f2fs_u8;
typedef unsigned short f2fs_u16;
typedef unsigned int f2fs_u32;
typedef unsigned long long f2fs_u64;
#define F2FS_STATIC_ASSERT(e, m) static_assert(e, m)
#else
#include <stdint.h>
typedef uint8_t f2fs_u8;
typedef uint16_t f2fs_u16;
typedef uint32_t f2fs_u32;
typedef uint64_t f2fs_u64;
#define F2FS_STATIC_ASSERT(e, m) _Static_assert(e, m)
#endif

#define F2FS_SUPER_MAGIC        0xF2F52010u
#define F2FS_SUPER_OFFSET       1024u
#define F2FS_BLKSIZE            4096u
#define F2FS_BLKSIZE_BITS       12u

#define F2FS_NULL_ADDR          0x00000000u
#define F2FS_NEW_ADDR           0xFFFFFFFFu
#define F2FS_COMPRESS_ADDR      0xFFFFFFFEu

/* superblock feature bits */
#define F2FS_FEATURE_ENCRYPT                0x00000001u
#define F2FS_FEATURE_BLKZONED               0x00000002u
#define F2FS_FEATURE_ATOMIC_WRITE           0x00000004u
#define F2FS_FEATURE_EXTRA_ATTR             0x00000008u
#define F2FS_FEATURE_PRJQUOTA               0x00000010u
#define F2FS_FEATURE_INODE_CHKSUM           0x00000020u
#define F2FS_FEATURE_FLEXIBLE_INLINE_XATTR  0x00000040u
#define F2FS_FEATURE_QUOTA_INO              0x00000080u
#define F2FS_FEATURE_INODE_CRTIME           0x00000100u
#define F2FS_FEATURE_LOST_FOUND             0x00000200u
#define F2FS_FEATURE_VERITY                 0x00000400u
#define F2FS_FEATURE_SB_CHKSUM              0x00000800u
#define F2FS_FEATURE_CASEFOLD               0x00001000u
#define F2FS_FEATURE_COMPRESSION            0x00002000u
#define F2FS_FEATURE_RO                     0x00004000u
#define F2FS_FEATURE_DEVICE_ALIAS           0x00008000u

/* checkpoint flag */
#define CP_LARGE_NAT_BITMAP_FLAG 0x00000400u
#define CP_ERROR_FLAG            0x00000008u
#define CP_COMPACT_SUM_FLAG      0x00000004u
#define CP_UMOUNT_FLAG           0x00000001u
#define CP_FSCK_FLAG             0x00000010u
#define CP_DISABLED_FLAG         0x00001000u
#define CP_DISABLED_QUICK_FLAG   0x00002000u
#define CP_RESIZEFS_FLAG         0x00004000u
#define CP_CHKSUM_OFFSET         (F2FS_BLKSIZE - 4u)

/* inode i_inline bits */
#define F2FS_INLINE_XATTR        0x01u
#define F2FS_INLINE_DATA         0x02u
#define F2FS_INLINE_DENTRY       0x04u
#define F2FS_DATA_EXIST          0x08u
#define F2FS_EXTRA_ATTR          0x20u
#define F2FS_PIN_FILE            0x40u

/* inode i_flags bits */
#define F2FS_COMPR_FL            0x00000004u
#define F2FS_IMMUTABLE_FL        0x00000010u
#define F2FS_ENCRYPT_FL          0x00000800u   /* fscrypt FS_ENCRYPT_FL */
#define F2FS_CASEFOLD_FL         0x40000000u

/* inode i_advise bits */
#define FADVISE_ENCRYPT_BIT      0x04u
#define FADVISE_VERITY_BIT       0x40u

/* dentry file_type */
#define F2FS_FT_UNKNOWN  0
#define F2FS_FT_REG_FILE 1
#define F2FS_FT_DIR      2
#define F2FS_FT_CHRDEV   3
#define F2FS_FT_BLKDEV   4
#define F2FS_FT_FIFO     5
#define F2FS_FT_SOCK     6
#define F2FS_FT_SYMLINK  7

/* i_mode type bits (POSIX) */
#define F2FS_S_IFMT   0170000u
#define F2FS_S_IFREG  0100000u
#define F2FS_S_IFDIR  0040000u
#define F2FS_S_IFLNK  0120000u

#define DEF_ADDRS_PER_INODE      923u
#define DEF_NIDS_PER_INODE       5u
#define ADDRS_PER_BLOCK          1018u
#define NIDS_PER_BLOCK           1018u
#define DEFAULT_INLINE_XATTR_ADDRS 50u
#define DEF_INLINE_RESERVED_SIZE 1u
#define F2FS_NAME_LEN            255u
#define F2FS_SLOT_LEN            8u
#define SIZE_OF_DIR_ENTRY        11u
#define NR_DENTRY_IN_BLOCK       214u
#define SIZE_OF_DENTRY_BITMAP    27u
#define SIZE_OF_DENTRY_RESERVED  3u

#define ENTRIES_IN_SUM           512u
#define SUMMARY_SIZE             7u
#define SUM_FOOTER_SIZE          5u
#define SUM_ENTRY_SIZE           (SUMMARY_SIZE * ENTRIES_IN_SUM)
#define SUM_JOURNAL_SIZE         (F2FS_BLKSIZE - SUM_FOOTER_SIZE - SUM_ENTRY_SIZE)
#define NR_CURSEG_DATA_TYPE      3u
#define NR_CURSEG_NODE_TYPE      3u
#define NR_CURSEG_TYPE           (NR_CURSEG_DATA_TYPE + NR_CURSEG_NODE_TYPE)
#define CURSEG_HOT_DATA          0u

#pragma pack(push, 1)

struct f2fs_device {
    f2fs_u8 path[64];
    f2fs_u32 total_segments;
};

struct f2fs_super_block {
    f2fs_u32 magic;
    f2fs_u16 major_ver;
    f2fs_u16 minor_ver;
    f2fs_u32 log_sectorsize;
    f2fs_u32 log_sectors_per_block;
    f2fs_u32 log_blocksize;
    f2fs_u32 log_blocks_per_seg;
    f2fs_u32 segs_per_sec;
    f2fs_u32 secs_per_zone;
    f2fs_u32 checksum_offset;
    f2fs_u64 block_count;
    f2fs_u32 section_count;
    f2fs_u32 segment_count;
    f2fs_u32 segment_count_ckpt;
    f2fs_u32 segment_count_sit;
    f2fs_u32 segment_count_nat;
    f2fs_u32 segment_count_ssa;
    f2fs_u32 segment_count_main;
    f2fs_u32 segment0_blkaddr;
    f2fs_u32 cp_blkaddr;
    f2fs_u32 sit_blkaddr;
    f2fs_u32 nat_blkaddr;
    f2fs_u32 ssa_blkaddr;
    f2fs_u32 main_blkaddr;
    f2fs_u32 root_ino;
    f2fs_u32 node_ino;
    f2fs_u32 meta_ino;
    f2fs_u8 uuid[16];
    f2fs_u16 volume_name[512];
    f2fs_u32 extension_count;
    f2fs_u8 extension_list[64][8];
    f2fs_u32 cp_payload;
    f2fs_u8 version[256];
    f2fs_u8 init_version[256];
    f2fs_u32 feature;
    f2fs_u8 encryption_level;
    f2fs_u8 encrypt_pw_salt[16];
    struct f2fs_device devs[8];
    f2fs_u32 qf_ino[3];
    f2fs_u8 hot_ext_count;
    f2fs_u16 s_encoding;
    f2fs_u16 s_encoding_flags;
    f2fs_u8 s_stop_reason[32];
    f2fs_u8 s_errors[16];
    f2fs_u8 reserved[258];
    f2fs_u32 crc;
};

struct f2fs_checkpoint {
    f2fs_u64 checkpoint_ver;
    f2fs_u64 user_block_count;
    f2fs_u64 valid_block_count;
    f2fs_u32 rsvd_segment_count;
    f2fs_u32 overprov_segment_count;
    f2fs_u32 free_segment_count;
    f2fs_u32 cur_node_segno[8];
    f2fs_u16 cur_node_blkoff[8];
    f2fs_u32 cur_data_segno[8];
    f2fs_u16 cur_data_blkoff[8];
    f2fs_u32 ckpt_flags;
    f2fs_u32 cp_pack_total_block_count;
    f2fs_u32 cp_pack_start_sum;
    f2fs_u32 valid_node_count;
    f2fs_u32 valid_inode_count;
    f2fs_u32 next_free_nid;
    f2fs_u32 sit_ver_bitmap_bytesize;
    f2fs_u32 nat_ver_bitmap_bytesize;
    f2fs_u32 checksum_offset;
    f2fs_u64 elapsed_time;
    f2fs_u8 alloc_type[16];
    /* sit_nat_version_bitmap[] starts here */
};
#define CP_MIN_CHKSUM_OFFSET ((f2fs_u32)sizeof(struct f2fs_checkpoint))

struct f2fs_extent {
    f2fs_u32 fofs;
    f2fs_u32 blk;
    f2fs_u32 len;
};

struct f2fs_inode {
    f2fs_u16 i_mode;
    f2fs_u8 i_advise;
    f2fs_u8 i_inline;
    f2fs_u32 i_uid;
    f2fs_u32 i_gid;
    f2fs_u32 i_links;
    f2fs_u64 i_size;
    f2fs_u64 i_blocks;
    f2fs_u64 i_atime;
    f2fs_u64 i_ctime;
    f2fs_u64 i_mtime;
    f2fs_u32 i_atime_nsec;
    f2fs_u32 i_ctime_nsec;
    f2fs_u32 i_mtime_nsec;
    f2fs_u32 i_generation;
    f2fs_u32 i_current_depth;    /* low 16 bits are i_gc_failures for regular files */
    f2fs_u32 i_xattr_nid;
    f2fs_u32 i_flags;
    f2fs_u32 i_pino;
    f2fs_u32 i_namelen;
    f2fs_u8 i_name[255];
    f2fs_u8 i_dir_level;
    struct f2fs_extent i_ext;
    f2fs_u32 i_addr[923];        /* with extra_attr the first i_extra_isize bytes hold f2fs_inode_extra */
    f2fs_u32 i_nid[5];
};

/* extra attributes at the start of i_addr (valid with F2FS_EXTRA_ATTR) */
struct f2fs_inode_extra {
    f2fs_u16 i_extra_isize;
    f2fs_u16 i_inline_xattr_size;
    f2fs_u32 i_projid;
    f2fs_u32 i_inode_checksum;
    f2fs_u64 i_crtime;
    f2fs_u32 i_crtime_nsec;
    f2fs_u64 i_compr_blocks;
    f2fs_u8 i_compress_algorithm;
    f2fs_u8 i_log_cluster_size;
    f2fs_u16 i_compress_flag;
};

struct f2fs_node_footer {
    f2fs_u32 nid;
    f2fs_u32 ino;
    f2fs_u32 flag;
    f2fs_u64 cp_ver;
    f2fs_u32 next_blkaddr;
};

struct f2fs_node {
    union {
        struct f2fs_inode i;
        f2fs_u32 addr[ADDRS_PER_BLOCK];   /* direct node */
        f2fs_u32 nid[NIDS_PER_BLOCK];     /* indirect node */
    } u;
    struct f2fs_node_footer footer;
};

struct f2fs_nat_entry {
    f2fs_u8 version;
    f2fs_u32 ino;
    f2fs_u32 block_addr;
};
#define NAT_ENTRY_PER_BLOCK (F2FS_BLKSIZE / (f2fs_u32)sizeof(struct f2fs_nat_entry))

struct f2fs_nat_journal_entry {
    f2fs_u32 nid;
    struct f2fs_nat_entry ne;
};
#define NAT_JOURNAL_ENTRIES ((SUM_JOURNAL_SIZE - 2u) / (f2fs_u32)sizeof(struct f2fs_nat_journal_entry))

struct f2fs_journal {
    f2fs_u16 n_nats;
    struct f2fs_nat_journal_entry nat[NAT_JOURNAL_ENTRIES];
    f2fs_u8 reserved[(SUM_JOURNAL_SIZE - 2u) % sizeof(struct f2fs_nat_journal_entry)];
};

struct f2fs_dir_entry {
    f2fs_u32 hash_code;
    f2fs_u32 ino;
    f2fs_u16 name_len;
    f2fs_u8 file_type;
};

struct f2fs_dentry_block {
    f2fs_u8 dentry_bitmap[SIZE_OF_DENTRY_BITMAP];
    f2fs_u8 reserved[SIZE_OF_DENTRY_RESERVED];
    struct f2fs_dir_entry dentry[NR_DENTRY_IN_BLOCK];
    f2fs_u8 filename[NR_DENTRY_IN_BLOCK][F2FS_SLOT_LEN];
};

#pragma pack(pop)

F2FS_STATIC_ASSERT(sizeof(struct f2fs_super_block) == 3072, "superblock size");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_checkpoint) == 192, "checkpoint header size");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_inode) == 4072, "inode size");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_node) == F2FS_BLKSIZE, "node size");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_journal) == SUM_JOURNAL_SIZE, "journal size");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_dentry_block) == F2FS_BLKSIZE, "dentry block size");
F2FS_STATIC_ASSERT(NAT_ENTRY_PER_BLOCK == 455, "nat entries per block");
F2FS_STATIC_ASSERT(sizeof(struct f2fs_inode_extra) == 36, "inode extra size");

#endif
