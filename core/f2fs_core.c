// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Read-only f2fs core, see f2fs_core.h.
 * Mount / checkpoint / NAT / node path structure follows GRUB 2.04 f2fs.c; details are corrected
 * against Linux 6.6 fs/f2fs.
 */
#include "f2fs_core.h"

#define cpy(d, s, n) __builtin_memcpy((d), (s), (n))
#define zero(d, n) __builtin_memset((d), 0, (n))
#define cmp(a, b, n) __builtin_memcmp((a), (b), (n))

#define OFFSETOF(t, m) ((f2fs_u32)__builtin_offsetof(t, m))

static void *vol_alloc(struct f2fs_volume *vol, f2fs_u32 size)
{
    return vol->ops.alloc(vol->ops.ctx, size);
}

static void vol_free(struct f2fs_volume *vol, void *p)
{
    if (p)
        vol->ops.free(vol->ops.ctx, p);
}

/* f2fs crc32: crc32_le polynomial, seeded with F2FS_SUPER_MAGIC, no final inversion */
static f2fs_u32 f2fs_crc32(f2fs_u32 crc, const void *buf, f2fs_u32 len)
{
    const f2fs_u8 *p = (const f2fs_u8 *)buf;
    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0);
    }
    return crc;
}

static int test_bit_msb(f2fs_u32 nr, const f2fs_u8 *p)
{
    return (p[nr >> 3] >> (7 - (nr & 7))) & 1;
}

static int test_bit_le(f2fs_u32 nr, const f2fs_u8 *p)
{
    return (p[nr >> 3] >> (nr & 7)) & 1;
}

static int read_blocks(struct f2fs_volume *vol, f2fs_u32 blk, f2fs_u32 count, void *buf)
{
    if ((f2fs_u64)blk + count > vol->block_count)
        return F2FS_ECORRUPT;
    return vol->ops.read(vol->ops.ctx, (f2fs_u64)blk << F2FS_BLKSIZE_BITS, buf, count << F2FS_BLKSIZE_BITS);
}

/* Whether a data/node block address lies in the main area */
static int valid_main_addr(const struct f2fs_volume *vol, f2fs_u32 addr)
{
    return addr >= vol->main_blkaddr && addr < vol->block_count;
}

/* ---------- superblock ---------- */

static int check_sb(const struct f2fs_super_block *sb)
{
    if (sb->magic != F2FS_SUPER_MAGIC)
        return F2FS_ENOTF2FS;
    if (sb->log_blocksize != F2FS_BLKSIZE_BITS || sb->log_sectorsize < 9 || sb->log_sectorsize > 12 ||
        sb->log_sectors_per_block + sb->log_sectorsize != F2FS_BLKSIZE_BITS || sb->log_blocks_per_seg != 9)
        return F2FS_EUNSUPP;
    if (!sb->segs_per_sec || !sb->segment_count_nat || (sb->segment_count_nat & 1) || !sb->root_ino)
        return F2FS_ECORRUPT;
    if (!(sb->cp_blkaddr < sb->sit_blkaddr && sb->sit_blkaddr < sb->nat_blkaddr &&
          sb->nat_blkaddr < sb->ssa_blkaddr && sb->ssa_blkaddr < sb->main_blkaddr &&
          sb->main_blkaddr < sb->block_count))
        return F2FS_ECORRUPT;
    if (sb->cp_payload >= (1u << sb->log_blocks_per_seg))
        return F2FS_ECORRUPT;
    if (sb->feature & F2FS_FEATURE_SB_CHKSUM) {
        if (sb->checksum_offset != OFFSETOF(struct f2fs_super_block, crc))
            return F2FS_ECORRUPT;
        if (f2fs_crc32(F2FS_SUPER_MAGIC, sb, sb->checksum_offset) != sb->crc)
            return F2FS_ECORRUPT;
    }
    if (sb->feature & (F2FS_FEATURE_BLKZONED | F2FS_FEATURE_DEVICE_ALIAS))
        return F2FS_EUNSUPP;
    if (sb->devs[0].path[0])       /* multi-device volume */
        return F2FS_EUNSUPP;
    return F2FS_OK;
}

int f2fs_probe(const void *block)
{
    const struct f2fs_super_block *sb =
        (const struct f2fs_super_block *)((const f2fs_u8 *)block + F2FS_SUPER_OFFSET);
    return sb->magic == F2FS_SUPER_MAGIC;
}

/* ---------- checkpoint ---------- */

static int cp_block_valid(const f2fs_u8 *blk, f2fs_u64 *ver)
{
    const struct f2fs_checkpoint *cp = (const struct f2fs_checkpoint *)blk;
    f2fs_u32 ofs = cp->checksum_offset, crc, stored;

    if (ofs < CP_MIN_CHKSUM_OFFSET || ofs > CP_CHKSUM_OFFSET || (ofs & 3))
        return 0;
    crc = f2fs_crc32(F2FS_SUPER_MAGIC, blk, ofs);
    if (ofs < CP_CHKSUM_OFFSET)
        crc = f2fs_crc32(crc, blk + ofs + 4, F2FS_BLKSIZE - ofs - 4);
    cpy(&stored, blk + ofs, 4);
    if (crc != stored)
        return 0;
    *ver = cp->checkpoint_ver;
    return 1;
}

/* Validate one cp pack (first and last cp blocks carry the same version); the first block ends up in head */
static int validate_pack(struct f2fs_volume *vol, f2fs_u32 addr, f2fs_u8 *head, f2fs_u8 *tmp, f2fs_u64 *ver)
{
    f2fs_u64 v1, v2;
    f2fs_u32 total;

    if (read_blocks(vol, addr, 1, head) || !cp_block_valid(head, &v1))
        return 0;
    total = ((const struct f2fs_checkpoint *)head)->cp_pack_total_block_count;
    if (total < 2 || total > vol->blocks_per_seg)
        return 0;
    if (read_blocks(vol, addr + total - 1, 1, tmp) || !cp_block_valid(tmp, &v2) || v1 != v2)
        return 0;
    *ver = v1;
    return 1;
}

static int load_checkpoint(struct f2fs_volume *vol, const struct f2fs_super_block *sb)
{
    f2fs_u8 *a = vol_alloc(vol, F2FS_BLKSIZE), *b = vol_alloc(vol, F2FS_BLKSIZE), *t = vol_alloc(vol, F2FS_BLKSIZE);
    f2fs_u64 va = 0, vb = 0;
    int ok_a, ok_b, ret = F2FS_ENOMEM;
    f2fs_u32 payload = sb->cp_payload, nat_half_blocks;
    const struct f2fs_checkpoint *cp;

    if (!a || !b || !t)
        goto out;
    ok_a = validate_pack(vol, vol->cp_blkaddr, a, t, &va);
    ok_b = validate_pack(vol, vol->cp_blkaddr + vol->blocks_per_seg, b, t, &vb);
    if (!ok_a && !ok_b) {
        ret = F2FS_ECORRUPT;
        goto out;
    }
    if (ok_a && (!ok_b || va >= vb)) {
        vol->cp_pack_addr = vol->cp_blkaddr;
        vol->cp_ver = va;
    } else {
        f2fs_u8 *swap = a;   /* pack b is the valid one: swap so a holds it; both are freed at out */
        a = b;
        b = swap;
        vol->cp_pack_addr = vol->cp_blkaddr + vol->blocks_per_seg;
        vol->cp_ver = vb;
    }

    /* cp_payload blocks follow the cp block; the kernel joins them into one contiguous buffer */
    vol->cp = vol_alloc(vol, (1 + payload) * F2FS_BLKSIZE);
    if (!vol->cp)
        goto out;
    cpy(vol->cp, a, F2FS_BLKSIZE);
    if (payload && read_blocks(vol, vol->cp_pack_addr + 1, payload, vol->cp + F2FS_BLKSIZE)) {
        ret = F2FS_EIO;
        goto out;
    }
    cp = (const struct f2fs_checkpoint *)vol->cp;
    vol->ckpt_flags = cp->ckpt_flags;
    vol->user_block_count = cp->user_block_count;
    vol->valid_block_count = cp->valid_block_count;

    /* NAT version bitmap location (kernel __bitmap_ptr) */
    {
        f2fs_u32 off;
        if (vol->ckpt_flags & CP_LARGE_NAT_BITMAP_FLAG)
            off = CP_MIN_CHKSUM_OFFSET + 4;
        else if (payload)
            off = CP_MIN_CHKSUM_OFFSET;
        else
            off = CP_MIN_CHKSUM_OFFSET + cp->sit_ver_bitmap_bytesize;
        vol->nat_bitmap = vol->cp + off;
        vol->nat_bitmap_bytes = cp->nat_ver_bitmap_bytesize;
        nat_half_blocks = (sb->segment_count_nat >> 1) << sb->log_blocks_per_seg;
        if ((f2fs_u64)off + vol->nat_bitmap_bytes > (f2fs_u64)(1 + payload) * F2FS_BLKSIZE ||
            (f2fs_u64)vol->nat_bitmap_bytes * 8 < nat_half_blocks) {
            ret = F2FS_ECORRUPT;
            goto out;
        }
    }

    /* NAT journal in the summary of the hot data curseg */
    {
        f2fs_u32 total = cp->cp_pack_total_block_count, blk, jofs;
        if (vol->ckpt_flags & CP_COMPACT_SUM_FLAG) {
            blk = vol->cp_pack_addr + cp->cp_pack_start_sum;
            jofs = 0;
        } else {
            f2fs_u32 base = (vol->ckpt_flags & CP_UMOUNT_FLAG) ? NR_CURSEG_TYPE : NR_CURSEG_DATA_TYPE;
            blk = vol->cp_pack_addr + total - (base + 1) + CURSEG_HOT_DATA;
            jofs = SUM_ENTRY_SIZE;
        }
        if (blk <= vol->cp_pack_addr || blk >= vol->cp_pack_addr + total - 1) {
            ret = F2FS_ECORRUPT;
            goto out;
        }
        if (read_blocks(vol, blk, 1, t)) {
            ret = F2FS_EIO;
            goto out;
        }
        cpy(&vol->nat_journal, t + jofs, sizeof(vol->nat_journal));
        if (vol->nat_journal.n_nats > NAT_JOURNAL_ENTRIES) {
            ret = F2FS_ECORRUPT;
            goto out;
        }
    }
    ret = F2FS_OK;
out:
    vol_free(vol, a);
    vol_free(vol, b);
    vol_free(vol, t);
    return ret;
}

/* ---------- mount ---------- */

int f2fs_mount(struct f2fs_volume *vol, const struct f2fs_ops *ops, f2fs_u64 device_bytes)
{
    f2fs_u8 *blk;
    const struct f2fs_super_block *sb = 0;
    int ret = F2FS_ENOTF2FS, r;

    zero(vol, sizeof(*vol));
    vol->ops = *ops;
    vol->block_count = 2;      /* only lets the two superblock blocks through read_blocks */
    blk = vol_alloc(vol, F2FS_BLKSIZE);
    if (!blk)
        return F2FS_ENOMEM;

    for (f2fs_u32 i = 0; i < 2; i++) {
        if (read_blocks(vol, i, 1, blk)) {
            ret = F2FS_EIO;
            continue;
        }
        r = check_sb((const struct f2fs_super_block *)(blk + F2FS_SUPER_OFFSET));
        if (r == F2FS_OK) {
            sb = (const struct f2fs_super_block *)(blk + F2FS_SUPER_OFFSET);
            break;
        }
        if (ret == F2FS_ENOTF2FS || r == F2FS_EUNSUPP)
            ret = r;
    }
    if (!sb)
        goto fail;

    vol->features = sb->feature;
    vol->root_ino = sb->root_ino;
    vol->blocks_per_seg = 1u << sb->log_blocks_per_seg;
    vol->cp_blkaddr = sb->cp_blkaddr;
    vol->nat_blkaddr = sb->nat_blkaddr;
    vol->main_blkaddr = sb->main_blkaddr;
    vol->block_count = sb->block_count;
    vol->max_nid = NAT_ENTRY_PER_BLOCK * ((sb->segment_count_nat >> 1) << sb->log_blocks_per_seg);
    vol->s_encoding = sb->s_encoding;
    cpy(vol->uuid, sb->uuid, sizeof(vol->uuid));
    cpy(vol->volume_name, sb->volume_name, sizeof(vol->volume_name));
    if (device_bytes && vol->block_count > (device_bytes >> F2FS_BLKSIZE_BITS)) {
        ret = F2FS_ECORRUPT;
        goto fail;
    }

    ret = load_checkpoint(vol, sb);
    if (ret)
        goto fail;
    vol_free(vol, blk);
    return F2FS_OK;

fail:
    vol_free(vol, blk);
    f2fs_unmount(vol);
    return ret;
}

void f2fs_unmount(struct f2fs_volume *vol)
{
    if (vol->cp)
        vol_free(vol, vol->cp);
    vol->cp = 0;
    vol->nat_bitmap = 0;
}

/* ---------- NAT / node ---------- */

static int nat_lookup(struct f2fs_volume *vol, f2fs_u32 nid, f2fs_u32 *blkaddr)
{
    const struct f2fs_journal *j = &vol->nat_journal;
    f2fs_u32 block_off, block_addr;
    f2fs_u8 *buf;
    struct f2fs_nat_entry ne;
    int ret;

    if (nid < 3 || nid >= vol->max_nid)
        return F2FS_ECORRUPT;
    /* the journal is newer than the NAT blocks; an entry with block_addr 0 means "freed" */
    for (f2fs_u32 i = 0; i < j->n_nats; i++) {
        if (j->nat[i].nid == nid) {
            *blkaddr = j->nat[i].ne.block_addr;
            return F2FS_OK;
        }
    }

    block_off = nid / NAT_ENTRY_PER_BLOCK;
    block_addr = vol->nat_blkaddr + (block_off << 1) - (block_off & (vol->blocks_per_seg - 1));
    if (test_bit_msb(block_off, vol->nat_bitmap))
        block_addr += vol->blocks_per_seg;

    buf = vol_alloc(vol, F2FS_BLKSIZE);
    if (!buf)
        return F2FS_ENOMEM;
    ret = read_blocks(vol, block_addr, 1, buf);
    if (!ret) {
        cpy(&ne, buf + (nid % NAT_ENTRY_PER_BLOCK) * sizeof(ne), sizeof(ne));
        *blkaddr = ne.block_addr;
    }
    vol_free(vol, buf);
    return ret;
}

/* Read the node block of nid and check its footer; when ino is non-zero footer.ino must match too */
static int read_node(struct f2fs_volume *vol, f2fs_u32 nid, f2fs_u32 ino, struct f2fs_node *node)
{
    f2fs_u32 addr;
    int ret = nat_lookup(vol, nid, &addr);

    if (ret)
        return ret;
    if (addr == F2FS_NULL_ADDR)
        return F2FS_ENOENT;
    if (!valid_main_addr(vol, addr))
        return F2FS_ECORRUPT;
    ret = read_blocks(vol, addr, 1, node);
    if (ret)
        return ret;
    if (node->footer.nid != nid || (ino && node->footer.ino != ino))
        return F2FS_ECORRUPT;
    return F2FS_OK;
}

/* ---------- inode ---------- */

int f2fs_inode_get(struct f2fs_volume *vol, f2fs_u32 ino, struct f2fs_inode_info *ii)
{
    struct f2fs_node *node = vol_alloc(vol, F2FS_BLKSIZE);
    const struct f2fs_inode *ri;
    int ret;

    zero(ii, sizeof(*ii));
    if (!node)
        return F2FS_ENOMEM;
    ret = read_node(vol, ino, ino, node);
    if (ret)
        goto fail;
    ri = &node->u.i;

    ii->ino = ino;
    ii->node = node;
    ii->mode = ri->i_mode;
    ii->inline_flags = ri->i_inline;
    ii->advise = ri->i_advise;
    ii->flags = ri->i_flags;
    ii->links = ri->i_links;
    ii->size = ri->i_size;
    ii->blocks = ri->i_blocks;
    ii->atime = ri->i_atime;
    ii->ctime = ri->i_ctime;
    ii->mtime = ri->i_mtime;
    ii->atime_nsec = ri->i_atime_nsec;
    ii->ctime_nsec = ri->i_ctime_nsec;
    ii->mtime_nsec = ri->i_mtime_nsec;
    ii->crtime = ri->i_ctime;
    ii->crtime_nsec = ri->i_ctime_nsec;

    if (ri->i_inline & F2FS_EXTRA_ATTR) {
        struct f2fs_inode_extra ex;
        cpy(&ex, ri->i_addr, sizeof(ex));
        if (!(vol->features & F2FS_FEATURE_EXTRA_ATTR) || ex.i_extra_isize < 4 ||
            ex.i_extra_isize > sizeof(ex) || (ex.i_extra_isize & 3)) {
            ret = F2FS_ECORRUPT;
            goto fail;
        }
        ii->extra_isize = ex.i_extra_isize / 4;
        if ((vol->features & F2FS_FEATURE_INODE_CRTIME) &&
            ex.i_extra_isize >= OFFSETOF(struct f2fs_inode_extra, i_crtime_nsec) + 4) {
            ii->crtime = ex.i_crtime;
            ii->crtime_nsec = ex.i_crtime_nsec;
        }
        if (vol->features & F2FS_FEATURE_FLEXIBLE_INLINE_XATTR)
            ii->inline_xattr_addrs = ex.i_inline_xattr_size;
    }
    /* without flexible_inline_xattr, inline xattr / inline dentry inodes reserve the default 50 slots */
    if (!(vol->features & F2FS_FEATURE_FLEXIBLE_INLINE_XATTR) &&
        (ri->i_inline & (F2FS_INLINE_XATTR | F2FS_INLINE_DENTRY)))
        ii->inline_xattr_addrs = DEFAULT_INLINE_XATTR_ADDRS;

    if (ii->extra_isize + ii->inline_xattr_addrs + DEF_INLINE_RESERVED_SIZE >= DEF_ADDRS_PER_INODE) {
        ret = F2FS_ECORRUPT;
        goto fail;
    }
    ii->addrs_per_inode = DEF_ADDRS_PER_INODE - ii->extra_isize - ii->inline_xattr_addrs;
    ii->max_inline = 4 * (ii->addrs_per_inode - DEF_INLINE_RESERVED_SIZE);
    if ((ri->i_inline & F2FS_INLINE_DATA) && ii->size > ii->max_inline) {
        ret = F2FS_ECORRUPT;
        goto fail;
    }
    return F2FS_OK;

fail:
    vol_free(vol, node);
    ii->node = 0;
    return ret;
}

void f2fs_inode_put(struct f2fs_volume *vol, struct f2fs_inode_info *ii)
{
    vol_free(vol, ii->node);
    ii->node = 0;
}

int f2fs_inode_readable(const struct f2fs_inode_info *ii)
{
    if ((ii->flags & F2FS_ENCRYPT_FL) || (ii->advise & FADVISE_ENCRYPT_BIT))
        return F2FS_EUNSUPP;
    /* on a directory the flag only means "compress new files"; the entries themselves are plain */
    if ((ii->flags & F2FS_COMPR_FL) && (ii->mode & F2FS_S_IFMT) == F2FS_S_IFREG)
        return F2FS_EUNSUPP;
    return F2FS_OK;
}

static const f2fs_u8 *inline_addr(const struct f2fs_inode_info *ii)
{
    return (const f2fs_u8 *)&ii->node->u.i.i_addr[ii->extra_isize + DEF_INLINE_RESERVED_SIZE];
}

/* ---------- block mapping ---------- */

/*
 * File block -> node path (Linux get_node_path, no compression). Returns the level 0..3; for level > 0,
 * offset[0] is the i_nid index and offset[1..level] the indexes inside each node on the way down.
 */
static int node_path(const struct f2fs_inode_info *ii, f2fs_u64 block, f2fs_u32 offset[4])
{
    const f2fs_u64 direct = ADDRS_PER_BLOCK, dptrs = NIDS_PER_BLOCK;
    const f2fs_u64 indirect = direct * dptrs, dindirect = indirect * dptrs;

    if (block < ii->addrs_per_inode) {
        offset[0] = (f2fs_u32)block;
        return 0;
    }
    block -= ii->addrs_per_inode;
    if (block < direct) {
        offset[0] = 0; offset[1] = (f2fs_u32)block;
        return 1;
    }
    block -= direct;
    if (block < direct) {
        offset[0] = 1; offset[1] = (f2fs_u32)block;
        return 1;
    }
    block -= direct;
    if (block < indirect) {
        offset[0] = 2; offset[1] = (f2fs_u32)(block / direct); offset[2] = (f2fs_u32)(block % direct);
        return 2;
    }
    block -= indirect;
    if (block < indirect) {
        offset[0] = 3; offset[1] = (f2fs_u32)(block / direct); offset[2] = (f2fs_u32)(block % direct);
        return 2;
    }
    block -= indirect;
    if (block < dindirect) {
        offset[0] = 4; offset[1] = (f2fs_u32)(block / indirect);
        offset[2] = (f2fs_u32)((block / direct) % dptrs); offset[3] = (f2fs_u32)(block % direct);
        return 3;
    }
    return -1;
}

/*
 * A missing node (nid 0) at depth `depth` (1..level) means its whole subtree is a hole: the number of
 * blocks from the current one to the end of that subtree.
 */
static f2fs_u32 hole_span(const f2fs_u32 offset[4], int level, int depth)
{
    f2fs_u64 span = 1, pos = 0;
    for (int k = level; k >= depth; k--) {
        pos += (f2fs_u64)offset[k] * span;
        span *= ADDRS_PER_BLOCK;
    }
    span -= pos;
    return span > 0x7FFFFFFFu ? 0x7FFFFFFFu : (f2fs_u32)span;
}

static f2fs_u32 hole_or_addr(f2fs_u32 a)
{
    return a == F2FS_NEW_ADDR ? F2FS_NULL_ADDR : a;
}

/* Mapping and run length from arr[idx] within an address array of n slots */
static int map_in_array(const struct f2fs_volume *vol, const f2fs_u32 *arr, f2fs_u32 idx, f2fs_u32 n,
                        f2fs_u32 *addr, f2fs_u32 *run)
{
    f2fs_u32 a = arr[idx], r = 1;

    if (a == F2FS_COMPRESS_ADDR)
        return F2FS_EUNSUPP;
    a = hole_or_addr(a);
    if (a != F2FS_NULL_ADDR && !valid_main_addr(vol, a))
        return F2FS_ECORRUPT;
    if (run) {
        while (idx + r < n) {
            f2fs_u32 next = hole_or_addr(arr[idx + r]);
            if (a == F2FS_NULL_ADDR ? next != F2FS_NULL_ADDR : next != a + r || !valid_main_addr(vol, next))
                break;
            r++;
        }
        *run = r;
    }
    *addr = a;
    return F2FS_OK;
}

int f2fs_bmap(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u64 fblk,
              f2fs_u32 *addr, f2fs_u32 *run)
{
    f2fs_u32 offset[4], nid;
    struct f2fs_node *node;
    int level, ret;

    if (f2fs_is_inline(ii))
        return F2FS_EINVAL;
    if (ii->flags & F2FS_COMPR_FL)
        return F2FS_EUNSUPP;
    level = node_path(ii, fblk, offset);
    if (level < 0)
        return F2FS_EINVAL;
    if (level == 0)
        return map_in_array(vol, &ii->node->u.i.i_addr[ii->extra_isize], offset[0], ii->addrs_per_inode, addr, run);

    nid = ii->node->u.i.i_nid[offset[0]];
    if (!nid) {
        *addr = F2FS_NULL_ADDR;
        if (run)
            *run = hole_span(offset, level, 1);
        return F2FS_OK;
    }
    node = vol_alloc(vol, F2FS_BLKSIZE);
    if (!node)
        return F2FS_ENOMEM;
    for (int i = 1; ; i++) {
        ret = read_node(vol, nid, ii->ino, node);
        if (ret == F2FS_ENOENT)
            ret = F2FS_ECORRUPT;
        if (ret)
            break;
        if (i == level) {
            ret = map_in_array(vol, node->u.addr, offset[i], ADDRS_PER_BLOCK, addr, run);
            break;
        }
        nid = node->u.nid[offset[i]];
        if (!nid) {
            *addr = F2FS_NULL_ADDR;
            if (run)
                *run = hole_span(offset, level, i + 1);
            ret = F2FS_OK;
            break;
        }
    }
    vol_free(vol, node);
    return ret;
}

/* ---------- extent map ---------- */

static int extents_add(struct f2fs_volume *vol, struct f2fs_extents *map, f2fs_u32 *cap, f2fs_u32 max_extents,
                       f2fs_u64 fblk, f2fs_u32 pblk, f2fs_u32 count)
{
    struct f2fs_map_extent *last = map->count ? &map->ext[map->count - 1] : 0;

    if (last && last->fblk + last->count == fblk &&
        ((!last->pblk && !pblk) || (last->pblk && pblk && last->pblk + last->count == pblk))) {
        last->count += count;
        return F2FS_OK;
    }
    if (max_extents && map->count == max_extents)
        return F2FS_EUNSUPP;
    if (map->count == *cap) {
        f2fs_u32 ncap = *cap ? *cap * 2 : 64;
        struct f2fs_map_extent *n;
        if (max_extents && ncap > max_extents)
            ncap = max_extents;
        n = vol_alloc(vol, ncap * (f2fs_u32)sizeof(*n));
        if (!n)
            return F2FS_ENOMEM;
        if (map->ext) {
            cpy(n, map->ext, map->count * sizeof(*n));
            vol_free(vol, map->ext);
        }
        map->ext = n;
        *cap = ncap;
    }
    map->ext[map->count].fblk = fblk;
    map->ext[map->count].pblk = pblk;
    map->ext[map->count].count = count;
    map->count++;
    return F2FS_OK;
}

int f2fs_extents_build(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u32 max_extents,
                       struct f2fs_extents *map)
{
    f2fs_u64 blocks = (ii->size + F2FS_BLKSIZE - 1) / F2FS_BLKSIZE, fblk = 0;
    f2fs_u32 cap = 0;
    int err = F2FS_OK;

    map->ext = 0;
    map->count = 0;
    while (fblk < blocks) {
        f2fs_u32 addr = 0, run = 0;
        err = f2fs_bmap(vol, ii, fblk, &addr, &run);
        if (err)
            break;
        if (run > blocks - fblk)
            run = (f2fs_u32)(blocks - fblk);
        err = extents_add(vol, map, &cap, max_extents, fblk, addr, run);
        if (err)
            break;
        fblk += run;
    }
    if (err)
        f2fs_extents_free(vol, map);
    return err;
}

void f2fs_extents_free(struct f2fs_volume *vol, struct f2fs_extents *map)
{
    vol_free(vol, map->ext);
    map->ext = 0;
    map->count = 0;
}

const struct f2fs_map_extent *f2fs_extents_find(const struct f2fs_extents *map, f2fs_u64 fblk)
{
    f2fs_u32 lo = 0, hi = map->count;

    while (lo < hi) {
        f2fs_u32 mid = lo + (hi - lo) / 2;
        const struct f2fs_map_extent *e = &map->ext[mid];
        if (fblk < e->fblk)
            hi = mid;
        else if (fblk >= e->fblk + e->count)
            lo = mid + 1;
        else
            return e;
    }
    return 0;
}

int f2fs_extents_bmap(const struct f2fs_extents *map, f2fs_u64 fblk, f2fs_u32 *addr, f2fs_u32 *run)
{
    const struct f2fs_map_extent *e = f2fs_extents_find(map, fblk);
    f2fs_u64 left;

    if (!e)
        return F2FS_ECORRUPT;
    left = e->fblk + e->count - fblk;
    *addr = e->pblk ? e->pblk + (f2fs_u32)(fblk - e->fblk) : 0;
    if (run)
        *run = left > 0xFFFFFFFFu ? 0xFFFFFFFFu : (f2fs_u32)left;
    return F2FS_OK;
}

/* ---------- read ---------- */

int f2fs_read(struct f2fs_volume *vol, const struct f2fs_inode_info *ii, f2fs_u64 offset,
              void *buf, f2fs_u32 len, f2fs_u32 *done)
{
    f2fs_u8 *out = (f2fs_u8 *)buf, *bounce = 0;
    f2fs_u32 total = 0;
    int ret;

    *done = 0;
    ret = f2fs_inode_readable(ii);
    if (ret)
        return ret;
    if (offset >= ii->size)
        return F2FS_OK;
    if (len > ii->size - offset)
        len = (f2fs_u32)(ii->size - offset);

    if (ii->inline_flags & F2FS_INLINE_DATA) {
        cpy(out, inline_addr(ii) + offset, len);
        *done = len;
        return F2FS_OK;
    }

    while (total < len) {
        f2fs_u64 pos = offset + total;
        f2fs_u64 fblk = pos >> F2FS_BLKSIZE_BITS;
        f2fs_u32 inblk = (f2fs_u32)(pos & (F2FS_BLKSIZE - 1));
        f2fs_u32 addr, run, n;

        ret = f2fs_bmap(vol, ii, fblk, &addr, &run);
        if (ret)
            break;
        /* bytes covered by this mapping, starting at pos */
        {
            f2fs_u64 span = ((f2fs_u64)run << F2FS_BLKSIZE_BITS) - inblk;
            n = (span < (f2fs_u64)(len - total)) ? (f2fs_u32)span : len - total;
        }
        if (addr == F2FS_NULL_ADDR) {
            zero(out + total, n);
        } else if (inblk == 0 && n >= F2FS_BLKSIZE) {
            f2fs_u32 nblk = n >> F2FS_BLKSIZE_BITS;
            ret = read_blocks(vol, addr, nblk, out + total);
            if (ret)
                break;
            n = nblk << F2FS_BLKSIZE_BITS;
        } else {
            if (!bounce && !(bounce = vol_alloc(vol, F2FS_BLKSIZE))) {
                ret = F2FS_ENOMEM;
                break;
            }
            ret = read_blocks(vol, addr, 1, bounce);
            if (ret)
                break;
            if (n > F2FS_BLKSIZE - inblk)
                n = F2FS_BLKSIZE - inblk;
            cpy(out + total, bounce + inblk, n);
        }
        total += n;
    }
    vol_free(vol, bounce);
    *done = total;
    return ret;
}

/* ---------- directories ---------- */

struct dentry_view {
    const f2fs_u8 *bitmap;
    const struct f2fs_dir_entry *dentry;
    const f2fs_u8 (*filename)[F2FS_SLOT_LEN];
    f2fs_u32 max;
};

/* Enumerate one dentry area from slot on; returns 1 when the callback asked to stop or on error (*err) */
static int iterate_dentries(const struct dentry_view *d, f2fs_u32 slot, f2fs_u64 pos_base,
                            f2fs_dirent_cb cb, void *arg, int *err)
{
    while (slot < d->max) {
        struct f2fs_dir_entry de;
        f2fs_u32 slots;

        if (!test_bit_le(slot, d->bitmap)) {
            slot++;
            continue;
        }
        cpy(&de, &d->dentry[slot], sizeof(de));
        if (de.name_len == 0 || de.name_len > F2FS_NAME_LEN) {
            *err = F2FS_ECORRUPT;
            return 1;
        }
        slots = (de.name_len + F2FS_SLOT_LEN - 1) / F2FS_SLOT_LEN;
        if (slot + slots > d->max) {
            *err = F2FS_ECORRUPT;
            return 1;
        }
        /* "." and ".." are synthesized by the caller */
        if (!((de.name_len == 1 && d->filename[slot][0] == '.') ||
              (de.name_len == 2 && d->filename[slot][0] == '.' && d->filename[slot][1] == '.'))) {
            if (cb(arg, d->filename[slot], de.name_len, de.ino, de.file_type, pos_base + slot + slots))
                return 1;
        }
        slot += slots;
    }
    return 0;
}

#define DIR_POS_SHIFT 8   /* pos = block index << 8 | slot */

int f2fs_readdir(struct f2fs_volume *vol, const struct f2fs_inode_info *dir, f2fs_u64 *pos,
                 f2fs_dirent_cb cb, void *arg)
{
    struct dentry_view d;
    int err = F2FS_OK, ret;

    if (!f2fs_is_dir(dir))
        return F2FS_ENOTDIR;
    if ((dir->flags & F2FS_ENCRYPT_FL) || (dir->advise & FADVISE_ENCRYPT_BIT))
        return F2FS_EUNSUPP;

    if (dir->inline_flags & F2FS_INLINE_DENTRY) {
        f2fs_u32 max = dir->max_inline;
        f2fs_u32 nr = max * 8 / ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * 8 + 1);
        f2fs_u32 bitmap_size = (nr + 7) / 8;
        f2fs_u32 reserved = max - ((SIZE_OF_DIR_ENTRY + F2FS_SLOT_LEN) * nr + bitmap_size);
        const f2fs_u8 *base = inline_addr(dir);

        d.bitmap = base;
        d.dentry = (const struct f2fs_dir_entry *)(base + bitmap_size + reserved);
        d.filename = (const f2fs_u8 (*)[F2FS_SLOT_LEN])(base + bitmap_size + reserved + SIZE_OF_DIR_ENTRY * nr);
        d.max = nr;
        if (*pos >> DIR_POS_SHIFT)
            return F2FS_OK;
        iterate_dentries(&d, (f2fs_u32)*pos, 0, cb, arg, &err);
        return err;
    }

    {
        f2fs_u64 nblocks = (dir->size + F2FS_BLKSIZE - 1) >> F2FS_BLKSIZE_BITS;
        f2fs_u64 blk = *pos >> DIR_POS_SHIFT;
        f2fs_u32 slot = (f2fs_u32)(*pos & ((1u << DIR_POS_SHIFT) - 1));
        struct f2fs_dentry_block *db = vol_alloc(vol, F2FS_BLKSIZE);

        if (!db)
            return F2FS_ENOMEM;
        while (blk < nblocks) {
            f2fs_u32 addr, run;
            ret = f2fs_bmap(vol, dir, blk, &addr, &run);
            if (ret) {
                err = ret;
                break;
            }
            if (addr == F2FS_NULL_ADDR) {     /* unallocated hash bucket */
                blk += run;
                slot = 0;
                continue;
            }
            ret = read_blocks(vol, addr, 1, db);
            if (ret) {
                err = ret;
                break;
            }
            d.bitmap = db->dentry_bitmap;
            d.dentry = db->dentry;
            d.filename = (const f2fs_u8 (*)[F2FS_SLOT_LEN])db->filename;
            d.max = NR_DENTRY_IN_BLOCK;
            if (iterate_dentries(&d, slot, blk << DIR_POS_SHIFT, cb, arg, &err))
                break;
            blk++;
            slot = 0;
        }
        vol_free(vol, db);
    }
    return err;
}

struct lookup_ctx {
    const f2fs_u8 *name;
    f2fs_u32 len;
    f2fs_u32 ino;
    f2fs_u8 type;
    int found;
};

static int lookup_cb(void *arg, const f2fs_u8 *name, f2fs_u32 len, f2fs_u32 ino, f2fs_u8 type, f2fs_u64 pos_next)
{
    struct lookup_ctx *c = (struct lookup_ctx *)arg;
    (void)pos_next;
    if (len != c->len || cmp(name, c->name, len))
        return 0;
    c->ino = ino;
    c->type = type;
    c->found = 1;
    return 1;
}

int f2fs_lookup(struct f2fs_volume *vol, const struct f2fs_inode_info *dir, const f2fs_u8 *name,
                f2fs_u32 name_len, f2fs_u32 *ino, f2fs_u8 *type)
{
    struct lookup_ctx c = { name, name_len, 0, 0, 0 };
    f2fs_u64 pos = 0;
    int ret = f2fs_readdir(vol, dir, &pos, lookup_cb, &c);

    if (ret)
        return ret;
    if (!c.found)
        return F2FS_ENOENT;
    *ino = c.ino;
    *type = c.type;
    return F2FS_OK;
}
