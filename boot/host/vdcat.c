// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Host test of bootdisk.c: read the virtual disk of a VHDX stored on an f2fs volume inside a disk image,
 * the way f2fsboot.efi does, and write it out raw (compare with qemu-img convert -O raw).
 *
 *   vdcat IMAGE /path/in/f2fs.vhdx [OUT.raw [--map]]
 *
 * --map reads through bootdisk_map() + pread at the mapped volume offsets (the kernel driver's data path)
 * instead of bootdisk_read(): both must give the same bytes.
 * IMAGE is a GPT disk image (the first partition holding an f2fs superblock is used) or a bare f2fs volume.
 * Without OUT only the layout is printed.
 */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bootdisk.h"

struct part {
    int fd;
    uint64_t start, bytes;
};

static int part_read(void *ctx, f2fs_u64 offset, void *buf, f2fs_u32 len)
{
    struct part *p = ctx;
    if (offset + len > p->bytes)
        return F2FS_EIO;
    return pread(p->fd, buf, len, (off_t)(p->start + offset)) == (ssize_t)len ? F2FS_OK : F2FS_EIO;
}

static void *host_alloc(void *ctx, f2fs_u32 size) { return malloc(size); }
static void host_free(void *ctx, void *ptr) { free(ptr); }

/* First GPT partition with an f2fs superblock, or the whole image */
static int find_f2fs(int fd, uint64_t image_bytes, struct part *p)
{
    static uint8_t blk[4096], hdr[512];
    uint8_t *entries;
    uint64_t entries_lba;
    uint32_t count, esize;

    p->fd = fd;
    if (pread(fd, blk, 4096, 0) == 4096 && f2fs_probe(blk)) {
        p->start = 0;
        p->bytes = image_bytes;
        return 0;
    }
    if (pread(fd, hdr, 512, 512) != 512 || memcmp(hdr, "EFI PART", 8))
        return -1;
    memcpy(&entries_lba, hdr + 72, 8);
    memcpy(&count, hdr + 80, 4);
    memcpy(&esize, hdr + 84, 4);
    entries = malloc((size_t)count * esize);
    if (!entries || pread(fd, entries, (size_t)count * esize, (off_t)entries_lba * 512) != (ssize_t)(count * esize))
        return -1;
    for (uint32_t i = 0; i < count; i++) {
        uint64_t first, last;
        memcpy(&first, entries + i * esize + 32, 8);
        memcpy(&last, entries + i * esize + 40, 8);
        if (!first)
            continue;
        if (pread(fd, blk, 4096, (off_t)first * 512) == 4096 && f2fs_probe(blk)) {
            p->start = first * 512;
            p->bytes = (last - first + 1) * 512;
            free(entries);
            fprintf(stderr, "f2fs: partition %u at %llu MiB\n", i + 1, (unsigned long long)(p->start >> 20));
            return 0;
        }
    }
    free(entries);
    return -1;
}

int main(int argc, char **argv)
{
    struct part p;
    struct stat st;
    struct f2fs_ops ops = { .ctx = &p, .read = part_read, .alloc = host_alloc, .free = host_free };
    static struct bootdisk bd;
    const uint32_t chunk = 4 << 20;
    uint8_t *buf;
    int fd, out, err;

    int use_map = argc == 5 && !strcmp(argv[4], "--map");

    if (argc < 3 || argc > 5 || (argc == 5 && !use_map)) {
        fprintf(stderr, "usage: %s IMAGE /path/in/f2fs.vhdx [OUT.raw [--map]]\n", argv[0]);
        return 2;
    }
    fd = open(argv[1], O_RDONLY);
    if (fd < 0 || fstat(fd, &st) || find_f2fs(fd, (uint64_t)st.st_size, &p)) {
        fprintf(stderr, "%s: no f2fs volume found\n", argv[1]);
        return 1;
    }
    err = bootdisk_open(&bd, &ops, p.bytes, argv[2]);
    if (err) {
        fprintf(stderr, "%s: %s (%d)\n", argv[2], bootdisk_strerror(err), err);
        return 1;
    }
    fprintf(stderr, "file %llu bytes in %u extents; disk %llu bytes, block %u, sector %u, chunk ratio %u\n",
            (unsigned long long)bd.file_size, bd.ext.count, (unsigned long long)bd.disk_size, bd.block_size,
            bd.sector_size, bd.chunk_ratio);
    for (uint32_t i = 0; i < bd.ext.count && i < 8; i++)
        fprintf(stderr, "  extent %u: file block %llu -> %u, %u blocks\n", i, (unsigned long long)bd.ext.ext[i].fblk,
                bd.ext.ext[i].pblk, bd.ext.ext[i].count);
    if (argc >= 4) {
        out = open(argv[3], O_WRONLY | O_CREAT | O_TRUNC, 0644);
        buf = malloc(chunk);
        if (out < 0 || !buf)
            return 1;
        for (uint64_t off = 0; off < bd.disk_size; off += chunk) {
            uint64_t n = bd.disk_size - off < chunk ? bd.disk_size - off : chunk;
            if (use_map) {
                for (uint64_t done = 0; done < n;) {
                    f2fs_u64 dev, run;
                    err = bootdisk_map(&bd, off + done, n - done, &dev, &run);
                    if (err)
                        break;
                    if (dev == BOOTDISK_HOLE)
                        memset(buf + done, 0, run);
                    else if (pread(fd, buf + done, run, (off_t)(p.start + dev)) != (ssize_t)run)
                        err = F2FS_EIO;
                    if (err)
                        break;
                    done += run;
                }
            } else {
                err = bootdisk_read(&bd, off, buf, n);
            }
            if (err) {
                fprintf(stderr, "read at %llu: %s\n", (unsigned long long)off, bootdisk_strerror(err));
                return 1;
            }
            if (write(out, buf, n) != (ssize_t)n)
                return 1;
        }
        close(out);
        free(buf);
    }
    bootdisk_close(&bd);
    return 0;
}
