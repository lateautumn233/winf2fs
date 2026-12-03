// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * A VHDX file on an f2fs volume, read as a disk (see bootdisk.h).
 *
 * VHDX layout (MS-VHDX): file identifier at 0, two headers at 64 KiB and 128 KiB (the valid one with the
 * higher sequence number wins), region table at 192 KiB (BAT and metadata regions), metadata table with
 * file parameters (block size, has-parent), virtual disk size and logical sector size. The BAT interleaves
 * one sector bitmap entry after every chunk_ratio payload entries. All checksums are CRC-32C.
 */
#include <stddef.h>

#include "bootdisk.h"

#define KIB 1024u
#define MIB (1024u * 1024u)

#define BAT_NOT_PRESENT 0
#define BAT_UNDEFINED 1
#define BAT_ZERO 2
#define BAT_UNMAPPED 3
#define BAT_FULLY_PRESENT 6
#define BAT_PARTIALLY_PRESENT 7

static const f2fs_u8 GUID_BAT[16] = {
    0x66, 0x77, 0xC2, 0x2D, 0x23, 0xF6, 0x00, 0x42, 0x9D, 0x64, 0x11, 0x5E, 0x9B, 0xFD, 0x4A, 0x08 };
static const f2fs_u8 GUID_METADATA[16] = {
    0x06, 0xA2, 0x7C, 0x8B, 0x90, 0x47, 0x9A, 0x4B, 0xB8, 0xFE, 0x57, 0x5F, 0x05, 0x0F, 0x88, 0x6E };
static const f2fs_u8 GUID_FILE_PARAMETERS[16] = {
    0x37, 0x67, 0xA1, 0xCA, 0x36, 0xFA, 0x43, 0x4D, 0xB3, 0xB6, 0x33, 0xF0, 0xAA, 0x44, 0xE7, 0x6B };
static const f2fs_u8 GUID_DISK_SIZE[16] = {
    0x24, 0x42, 0xA5, 0x2F, 0x1B, 0xCD, 0x76, 0x48, 0xB2, 0x11, 0x5D, 0xBE, 0xD8, 0x3B, 0xF4, 0xB8 };
static const f2fs_u8 GUID_LOGICAL_SECTOR[16] = {
    0x1D, 0xBF, 0x41, 0x81, 0x6F, 0xA9, 0x09, 0x47, 0xBA, 0x47, 0xF2, 0x33, 0xA8, 0xFA, 0xAB, 0x5F };

/* known items this reader does not need */
static const f2fs_u8 GUID_PHYSICAL_SECTOR[16] = {
    0xC7, 0x48, 0xA3, 0xCD, 0x5D, 0x44, 0x71, 0x44, 0x9C, 0xC9, 0xE9, 0x88, 0x52, 0x51, 0xC5, 0x56 };
static const f2fs_u8 GUID_PAGE83[16] = {
    0xAB, 0x12, 0xCA, 0xBE, 0xE6, 0xB2, 0x23, 0x45, 0x93, 0xEF, 0xC3, 0x09, 0xE0, 0x00, 0xC7, 0x46 };

static f2fs_u32 le32(const f2fs_u8 *p)
{
    return (f2fs_u32)p[0] | (f2fs_u32)p[1] << 8 | (f2fs_u32)p[2] << 16 | (f2fs_u32)p[3] << 24;
}

static f2fs_u64 le64(const f2fs_u8 *p)
{
    return (f2fs_u64)le32(p) | (f2fs_u64)le32(p + 4) << 32;
}

static int same(const f2fs_u8 *a, const f2fs_u8 *b, f2fs_u32 n)
{
    while (n--)
        if (*a++ != *b++)
            return 0;
    return 1;
}

static void zero(void *p, f2fs_u64 n)
{
    f2fs_u8 *b = p;
    while (n--)
        *b++ = 0;
}

static void copy(void *dst, const void *src, f2fs_u32 n)
{
    f2fs_u8 *d = dst;
    const f2fs_u8 *s = src;
    while (n--)
        *d++ = *s++;
}

/* CRC-32C of buf with the 4-byte checksum field at skip treated as zero */
static f2fs_u32 crc32c(const f2fs_u8 *buf, f2fs_u32 len, f2fs_u32 skip)
{
    f2fs_u32 crc = 0xFFFFFFFFu;
    for (f2fs_u32 i = 0; i < len; i++) {
        crc ^= (i >= skip && i < skip + 4) ? 0 : buf[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0x82F63B78u & (0u - (crc & 1)));
    }
    return ~crc;
}

const char *bootdisk_strerror(int err)
{
    switch (err) {
    case F2FS_OK: return "ok";
    case F2FS_EIO: return "device read failed";
    case F2FS_ECORRUPT: return "corrupt f2fs data";
    case F2FS_ENOENT: return "file not found";
    case F2FS_ENOMEM: return "out of memory";
    case F2FS_EUNSUPP: return "encrypted or compressed file";
    case F2FS_EINVAL: return "invalid argument";
    case F2FS_ENOTDIR: return "not a directory";
    case F2FS_ENOTF2FS: return "no f2fs superblock";
    case BOOTDISK_EVHDX: return "not a supported VHDX";
    case BOOTDISK_ELOG: return "VHDX log not replayed (attach it once in Windows or Hyper-V)";
    case BOOTDISK_EPARENT: return "differencing VHDX";
    default: return "error";
    }
}

/* ---- the file on f2fs ---- */

static int lookup_path(struct bootdisk *bd, const char *path, struct f2fs_inode_info *ii)
{
    struct f2fs_volume *vol = &bd->vol;
    f2fs_u32 ino = vol->root_ino;
    int err;

    for (;;) {
        const char *name, *end;
        f2fs_u8 type;
        struct f2fs_inode_info dir;

        while (*path == '/')
            path++;
        if (!*path)
            break;
        name = path;
        for (end = name; *end && *end != '/'; end++)
            ;
        path = end;
        err = f2fs_inode_get(vol, ino, &dir);
        if (err)
            return err;
        if (!f2fs_is_dir(&dir)) {
            f2fs_inode_put(vol, &dir);
            return F2FS_ENOTDIR;
        }
        err = f2fs_lookup(vol, &dir, (const f2fs_u8 *)name, (f2fs_u32)(end - name), &ino, &type);
        f2fs_inode_put(vol, &dir);
        if (err)
            return err;
    }
    return f2fs_inode_get(vol, ino, ii);
}

static int add_extent(struct bootdisk *bd, f2fs_u32 *cap, f2fs_u64 fblk, f2fs_u32 pblk, f2fs_u32 count)
{
    struct bootdisk_extent *last = bd->ext_count ? &bd->ext[bd->ext_count - 1] : NULL;

    if (last && last->fblk + last->count == fblk &&
        ((!last->pblk && !pblk) || (last->pblk && pblk && last->pblk + last->count == pblk))) {
        last->count += count;
        return F2FS_OK;
    }
    if (bd->ext_count == *cap) {
        f2fs_u32 ncap = *cap ? *cap * 2 : 64;
        struct bootdisk_extent *n = bd->vol.ops.alloc(bd->vol.ops.ctx, ncap * (f2fs_u32)sizeof(*n));
        if (!n)
            return F2FS_ENOMEM;
        if (bd->ext) {
            copy(n, bd->ext, bd->ext_count * (f2fs_u32)sizeof(*n));
            bd->vol.ops.free(bd->vol.ops.ctx, bd->ext);
        }
        bd->ext = n;
        *cap = ncap;
    }
    bd->ext[bd->ext_count].fblk = fblk;
    bd->ext[bd->ext_count].pblk = pblk;
    bd->ext[bd->ext_count].count = count;
    bd->ext_count++;
    return F2FS_OK;
}

static int build_extents(struct bootdisk *bd, const struct f2fs_inode_info *ii)
{
    f2fs_u64 blocks = (ii->size + F2FS_BLKSIZE - 1) / F2FS_BLKSIZE, fblk = 0;
    f2fs_u32 cap = 0;

    while (fblk < blocks) {
        f2fs_u32 addr = 0, run = 0;
        int err = f2fs_bmap(&bd->vol, ii, fblk, &addr, &run);
        if (err)
            return err;
        if (run > blocks - fblk)
            run = (f2fs_u32)(blocks - fblk);
        err = add_extent(bd, &cap, fblk, addr, run);
        if (err)
            return err;
        fblk += run;
    }
    return F2FS_OK;
}

static const struct bootdisk_extent *find_extent(const struct bootdisk *bd, f2fs_u64 fblk)
{
    f2fs_u32 lo = 0, hi = bd->ext_count;

    while (lo < hi) {
        f2fs_u32 mid = lo + (hi - lo) / 2;
        const struct bootdisk_extent *e = &bd->ext[mid];
        if (fblk < e->fblk)
            hi = mid;
        else if (fblk >= e->fblk + e->count)
            lo = mid + 1;
        else
            return e;
    }
    return NULL;
}

int bootdisk_read_file(struct bootdisk *bd, f2fs_u64 offset, void *buf, f2fs_u32 len)
{
    f2fs_u8 *out = buf;

    if (offset > bd->file_size || len > bd->file_size - offset)
        return F2FS_EINVAL;
    while (len) {
        f2fs_u64 fblk = offset / F2FS_BLKSIZE;
        f2fs_u32 in = (f2fs_u32)(offset % F2FS_BLKSIZE), n;
        const struct bootdisk_extent *e = find_extent(bd, fblk);
        f2fs_u64 left_in_ext, phys;
        int err;

        if (!e)
            return F2FS_ECORRUPT;
        left_in_ext = (e->fblk + e->count - fblk) * F2FS_BLKSIZE - in;
        n = len < left_in_ext ? len : (f2fs_u32)left_in_ext;
        if (!e->pblk) {
            zero(out, n);
        } else {
            phys = ((f2fs_u64)e->pblk + (fblk - e->fblk)) * F2FS_BLKSIZE;
            if (in == 0 && n >= F2FS_BLKSIZE) {
                n &= ~(F2FS_BLKSIZE - 1);                 /* whole blocks straight into the caller's buffer */
                err = bd->vol.ops.read(bd->vol.ops.ctx, phys, out, n);
            } else {
                if (n > F2FS_BLKSIZE - in)
                    n = F2FS_BLKSIZE - in;
                err = bd->vol.ops.read(bd->vol.ops.ctx, phys, bd->bounce, F2FS_BLKSIZE);
                if (!err)
                    copy(out, bd->bounce + in, n);
            }
            if (err)
                return err;
        }
        out += n;
        offset += n;
        len -= n;
    }
    return F2FS_OK;
}

/* ---- VHDX ---- */

static void *alloc_read(struct bootdisk *bd, f2fs_u64 offset, f2fs_u32 len, int *err)
{
    f2fs_u8 *p = bd->vol.ops.alloc(bd->vol.ops.ctx, len);

    if (!p) {
        *err = F2FS_ENOMEM;
        return NULL;
    }
    *err = bootdisk_read_file(bd, offset, p, len);
    if (*err) {
        bd->vol.ops.free(bd->vol.ops.ctx, p);
        return NULL;
    }
    return p;
}

static int read_header(struct bootdisk *bd, f2fs_u8 *hdr)
{
    f2fs_u64 best_seq = 0;
    int found = 0, err;
    f2fs_u8 *h = bd->bounce;

    for (int i = 0; i < 2; i++) {
        err = bootdisk_read_file(bd, (f2fs_u64)(64 + 64 * i) * KIB, h, 4 * KIB);
        if (err)
            return err;
        if (le32(h) != 0x64616568u || crc32c(h, 4 * KIB, 4) != le32(h + 4))     /* "head" */
            continue;
        if (!found || le64(h + 8) > best_seq) {
            best_seq = le64(h + 8);
            copy(hdr, h, 80);
            found = 1;
        }
    }
    return found ? F2FS_OK : BOOTDISK_EVHDX;
}

static int parse_metadata(struct bootdisk *bd, f2fs_u64 offset, f2fs_u32 length)
{
    int err;
    f2fs_u8 *md = alloc_read(bd, offset, length, &err);
    f2fs_u32 count, flags = 0;
    int have_params = 0, have_size = 0, have_sector = 0, unknown_required = 0;

    if (!md)
        return err;
    err = BOOTDISK_EVHDX;
    if (!same(md, (const f2fs_u8 *)"metadata", 8))
        goto out;
    count = md[10] | (f2fs_u32)md[11] << 8;
    if (32 + (f2fs_u64)count * 32 > length)
        goto out;
    for (f2fs_u32 i = 0; i < count; i++) {
        const f2fs_u8 *e = md + 32 + i * 32;
        f2fs_u32 off = le32(e + 16), len = le32(e + 20), eflags = le32(e + 24);
        const f2fs_u8 *item = md + off;

        if ((f2fs_u64)off + len > length)
            goto out;
        if (same(e, GUID_FILE_PARAMETERS, 16) && len >= 8) {
            bd->block_size = le32(item);
            flags = le32(item + 4);
            have_params = 1;
        } else if (same(e, GUID_DISK_SIZE, 16) && len >= 8) {
            bd->disk_size = le64(item);
            have_size = 1;
        } else if (same(e, GUID_LOGICAL_SECTOR, 16) && len >= 4) {
            bd->sector_size = le32(item);
            have_sector = 1;
        } else if (same(e, GUID_PHYSICAL_SECTOR, 16) || same(e, GUID_PAGE83, 16)) {
            /* not needed for reading */
        } else if ((eflags & 4) && !(eflags & 1)) {
            unknown_required++;       /* a required system item we do not know (e.g. the parent locator) */
        }
    }
    if (have_params && (flags & 2)) {
        err = BOOTDISK_EPARENT;
        goto out;
    }
    if (!have_params || !have_size || !have_sector || unknown_required)
        goto out;
    if (bd->block_size < MIB || bd->block_size > 256 * MIB || (bd->block_size & (bd->block_size - 1)) ||
        (bd->sector_size != 512 && bd->sector_size != 4096) || !bd->disk_size || bd->disk_size % bd->sector_size)
        goto out;
    bd->chunk_ratio = (f2fs_u32)(((f2fs_u64)1 << 23) * bd->sector_size / bd->block_size);
    err = F2FS_OK;
out:
    bd->vol.ops.free(bd->vol.ops.ctx, md);
    return err;
}

static int parse_vhdx(struct bootdisk *bd)
{
    f2fs_u8 hdr[80];
    f2fs_u8 *rt;
    f2fs_u64 bat_off = 0, md_off = 0, payload_blocks, needed;
    f2fs_u32 bat_len = 0, md_len = 0, count;
    int err;

    if (bd->file_size < 1 * MIB)
        return BOOTDISK_EVHDX;
    err = bootdisk_read_file(bd, 0, bd->bounce, 8);
    if (err)
        return err;
    if (!same(bd->bounce, (const f2fs_u8 *)"vhdxfile", 8))
        return BOOTDISK_EVHDX;
    err = read_header(bd, hdr);
    if (err)
        return err;
    for (int i = 0; i < 16; i++)
        if (hdr[48 + i])
            return BOOTDISK_ELOG;                                  /* LogGuid set: log not replayed */
    if ((hdr[66] | hdr[67] << 8) != 1)
        return BOOTDISK_EVHDX;

    rt = alloc_read(bd, 192 * KIB, 64 * KIB, &err);
    if (!rt)
        return err;
    err = BOOTDISK_EVHDX;
    if (le32(rt) != 0x69676572u || crc32c(rt, 64 * KIB, 4) != le32(rt + 4))     /* "regi" */
        goto out;
    count = le32(rt + 8);
    if (count > 2047)
        goto out;
    for (f2fs_u32 i = 0; i < count; i++) {
        const f2fs_u8 *e = rt + 16 + i * 32;
        if (same(e, GUID_BAT, 16)) {
            bat_off = le64(e + 16);
            bat_len = le32(e + 24);
        } else if (same(e, GUID_METADATA, 16)) {
            md_off = le64(e + 16);
            md_len = le32(e + 24);
        } else if (le32(e + 28) & 1) {
            goto out;                                              /* unknown required region */
        }
    }
    if (!bat_len || !md_len)
        goto out;
    err = parse_metadata(bd, md_off, md_len);
    if (err)
        goto out;
    payload_blocks = (bd->disk_size + bd->block_size - 1) / bd->block_size;
    needed = payload_blocks + (payload_blocks - 1) / bd->chunk_ratio;
    if (needed * 8 > bat_len) {
        err = BOOTDISK_EVHDX;
        goto out;
    }
    bd->bat_entries = (f2fs_u32)needed;
    bd->bat = alloc_read(bd, bat_off, (f2fs_u32)needed * 8, &err);
out:
    bd->vol.ops.free(bd->vol.ops.ctx, rt);
    return err;
}

int bootdisk_read(struct bootdisk *bd, f2fs_u64 offset, void *buf, f2fs_u64 len)
{
    f2fs_u8 *out = buf;

    if ((offset | len) % bd->sector_size || offset > bd->disk_size || len > bd->disk_size - offset)
        return F2FS_EINVAL;
    while (len) {
        f2fs_u64 block = offset / bd->block_size;
        f2fs_u32 in = (f2fs_u32)(offset % bd->block_size);
        f2fs_u32 n = bd->block_size - in;
        f2fs_u64 entry = le64((const f2fs_u8 *)&bd->bat[block + block / bd->chunk_ratio]);
        int err;

        if (n > len)
            n = (f2fs_u32)len;
        switch (entry & 7) {
        case BAT_FULLY_PRESENT:
        case BAT_PARTIALLY_PRESENT:
            err = bootdisk_read_file(bd, (entry >> 20) * MIB + in, out, n);
            if (err)
                return err;
            break;
        default:
            zero(out, n);                  /* not present, zero, unmapped, undefined */
            break;
        }
        out += n;
        offset += n;
        len -= n;
    }
    return F2FS_OK;
}

int bootdisk_map(const struct bootdisk *bd, f2fs_u64 offset, f2fs_u64 len, f2fs_u64 *dev_off, f2fs_u64 *run)
{
    f2fs_u64 block, entry, file_off, n, fblk, left;
    f2fs_u32 in;
    const struct bootdisk_extent *e;

    if (!len || (offset | len) % bd->sector_size || offset > bd->disk_size || len > bd->disk_size - offset)
        return F2FS_EINVAL;
    block = offset / bd->block_size;
    in = (f2fs_u32)(offset % bd->block_size);
    n = bd->block_size - in;
    if (n > len)
        n = len;
    entry = le64((const f2fs_u8 *)&bd->bat[block + block / bd->chunk_ratio]);
    if ((entry & 7) != BAT_FULLY_PRESENT && (entry & 7) != BAT_PARTIALLY_PRESENT) {
        *dev_off = BOOTDISK_HOLE;
        *run = n;
        return F2FS_OK;
    }
    file_off = (entry >> 20) * MIB + in;
    if (file_off > bd->file_size || n > bd->file_size - file_off)
        return F2FS_ECORRUPT;
    fblk = file_off / F2FS_BLKSIZE;
    e = find_extent(bd, fblk);
    if (!e)
        return F2FS_ECORRUPT;
    left = (e->fblk + e->count - fblk) * F2FS_BLKSIZE - file_off % F2FS_BLKSIZE;
    *run = n < left ? n : left;
    *dev_off = e->pblk ? ((f2fs_u64)e->pblk + (fblk - e->fblk)) * F2FS_BLKSIZE + file_off % F2FS_BLKSIZE
                       : BOOTDISK_HOLE;
    return F2FS_OK;
}

/* ---- open / close ---- */

int bootdisk_open(struct bootdisk *bd, const struct f2fs_ops *ops, f2fs_u64 device_bytes, const char *path)
{
    struct f2fs_inode_info ii;
    int err;

    zero(bd, sizeof(*bd));
    err = f2fs_mount(&bd->vol, ops, device_bytes);
    if (err)
        return err;
    bd->bounce = ops->alloc(ops->ctx, F2FS_BLKSIZE);
    if (!bd->bounce) {
        err = F2FS_ENOMEM;
        goto fail;
    }
    err = lookup_path(bd, path, &ii);
    if (err)
        goto fail;
    if (!f2fs_is_reg(&ii) || f2fs_is_inline(&ii))
        err = F2FS_EINVAL;
    else
        err = f2fs_inode_readable(&ii);
    if (!err) {
        bd->file_size = ii.size;
        err = build_extents(bd, &ii);
    }
    f2fs_inode_put(&bd->vol, &ii);
    if (!err)
        err = parse_vhdx(bd);
    if (!err)
        return F2FS_OK;
fail:
    bootdisk_close(bd);
    return err;
}

void bootdisk_close(struct bootdisk *bd)
{
    const struct f2fs_ops *ops = &bd->vol.ops;

    if (!ops->free)
        return;
    if (bd->bat)
        ops->free(ops->ctx, bd->bat);
    if (bd->ext)
        ops->free(ops->ctx, bd->ext);
    if (bd->bounce)
        ops->free(ops->ctx, bd->bounce);
    bd->bat = NULL;
    bd->ext = NULL;
    bd->bounce = NULL;
    f2fs_unmount(&bd->vol);
}
