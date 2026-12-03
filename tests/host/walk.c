// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Host test of the core library: walk one f2fs partition of an image with core/ and print one
 * tab-separated line per object:
 *   path(hex) type size nlink mtime_ns content(sha256|EUNSUPP|-) symlink-target(hex|-)
 * run.py compares the output with the manifest the Linux kernel produced.
 * Usage: f2fs_host_test IMAGE PARTITION_OFFSET PARTITION_SIZE   (bytes)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "f2fs_core.h"
#include "sha256.h"

struct dev {
    int fd;
    off_t base;
    uint64_t size;
};

static int dev_read(void *ctx, uint64_t off, void *buf, uint32_t len)
{
    struct dev *d = ctx;
    if (off % 4096 || len % 4096 || off + len > d->size)
        return F2FS_EIO;
    ssize_t n = pread(d->fd, buf, len, d->base + (off_t)off);
    return n == (ssize_t)len ? F2FS_OK : F2FS_EIO;
}

static void *dev_alloc(void *ctx, uint32_t size) { return malloc(size); }
static void dev_free(void *ctx, void *p) { free(p); }

static struct f2fs_volume vol;
static int failures;

static void print_hex(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        printf("%02x", p[i]);
}

static const char *type_name(const struct f2fs_inode_info *ii)
{
    switch (ii->mode & F2FS_S_IFMT) {
    case F2FS_S_IFREG: return "file";
    case F2FS_S_IFDIR: return "dir";
    case F2FS_S_IFLNK: return "symlink";
    case 0010000: return "fifo";
    case 0020000: return "chardev";
    default: return "other";
    }
}

/* Hash the whole file in 1 MiB reads, then compare an unaligned read with an aligned one */
static int hash_file(const struct f2fs_inode_info *ii, char out[65])
{
    struct sha256 h;
    uint8_t *buf = malloc(1 << 20);
    uint64_t off = 0;
    int ret = F2FS_OK;

    sha256_init(&h);
    while (off < ii->size) {
        uint32_t done;
        ret = f2fs_read(&vol, ii, off, buf, 1 << 20, &done);
        if (ret)
            break;
        if (!done) {
            ret = F2FS_EIO;
            break;
        }
        sha256_update(&h, buf, done);
        off += done;
    }
    if (!ret && ii->size > 1) {
        /* unaligned small read vs. block-aligned read of the same range */
        uint64_t o = ii->size / 3 + 1;
        uint32_t n = ii->size - o < 5000 ? (uint32_t)(ii->size - o) : 5000, d1, d2;
        uint8_t *a = malloc(n), *b = malloc(n + 8192);
        uint64_t ao = o & ~4095ull;
        if (!f2fs_read(&vol, ii, o, a, n, &d1) && !f2fs_read(&vol, ii, ao, b, n + 8192, &d2)) {
            if (d1 != n || memcmp(a, b + (o - ao), n)) {
                fprintf(stderr, "ino %u: unaligned read differs from aligned read\n", ii->ino);
                failures++;
            }
        }
        free(a);
        free(b);
    }
    free(buf);
    if (!ret)
        sha256_hex(&h, out);
    return ret;
}

struct child {
    char *name;
    uint32_t len;
    uint32_t ino;
    uint8_t type;
};

struct list {
    struct child *v;
    size_t n, cap;
};

static int collect(void *arg, const uint8_t *name, uint32_t len, uint32_t ino, uint8_t type, uint64_t pos_next)
{
    struct list *l = arg;
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = realloc(l->v, l->cap * sizeof(*l->v));
    }
    l->v[l->n].name = malloc(len + 1);
    memcpy(l->v[l->n].name, name, len);
    l->v[l->n].name[len] = 0;
    l->v[l->n].len = len;
    l->v[l->n].ino = ino;
    l->v[l->n].type = type;
    l->n++;
    return 0;
}

/* Batched readdir: stop after 3 entries and resume from pos_next, to test the cursor */
struct batch {
    struct list *l;
    int left;
    uint64_t next;
};

static int collect_batch(void *arg, const uint8_t *name, uint32_t len, uint32_t ino, uint8_t type, uint64_t pos_next)
{
    struct batch *b = arg;
    collect(b->l, name, len, ino, type, pos_next);
    b->next = pos_next;
    return --b->left == 0;
}

static void walk(uint32_t ino, const char *path)
{
    struct f2fs_inode_info ii;
    int ret = f2fs_inode_get(&vol, ino, &ii);

    if (ret) {
        fprintf(stderr, "%s: reading inode %u failed: %d\n", path, ino, ret);
        failures++;
        return;
    }
    print_hex((const uint8_t *)path, strlen(path));
    printf("\t%s\t%llu\t%u\t%llu\t", type_name(&ii), (unsigned long long)ii.size, ii.links,
           (unsigned long long)(ii.mtime * 1000000000ull + ii.mtime_nsec));

    if (f2fs_is_reg(&ii)) {
        char hex[65];
        ret = hash_file(&ii, hex);
        printf("%s\t-\n", ret == F2FS_EUNSUPP ? "EUNSUPP" : ret ? "ERROR" : hex);
        if (ret && ret != F2FS_EUNSUPP) {
            fprintf(stderr, "%s: read failed: %d\n", path, ret);
            failures++;
        }
    } else if (f2fs_is_symlink(&ii)) {
        uint8_t *t = malloc(ii.size + 1);
        uint32_t done = 0;
        ret = f2fs_read(&vol, &ii, 0, t, (uint32_t)ii.size, &done);
        printf("-\t");
        if (ret || done != ii.size) {
            printf("ERROR\n");
            failures++;
        } else {
            print_hex(t, done);
            printf("\n");
        }
        free(t);
    } else {
        printf("-\t-\n");
    }

    if (f2fs_is_dir(&ii)) {
        struct list all = { 0 }, batched = { 0 };
        uint64_t pos = 0;
        ret = f2fs_readdir(&vol, &ii, &pos, collect, &all);
        if (ret) {
            fprintf(stderr, "%s: readdir failed: %d\n", path, ret);
            failures++;
        }
        for (;;) {
            struct batch b = { &batched, 3, pos };
            size_t before = batched.n;
            if (f2fs_readdir(&vol, &ii, &pos, collect_batch, &b))
                break;
            if (batched.n == before)
                break;
            pos = b.next;
            if (b.left)
                break;
        }
        if (batched.n != all.n) {
            fprintf(stderr, "%s: batched readdir gave %zu entries, single pass %zu\n", path, batched.n, all.n);
            failures++;
        }
        for (size_t i = 0; i < all.n; i++) {
            uint32_t fino;
            uint8_t ftype;
            if (f2fs_lookup(&vol, &ii, (uint8_t *)all.v[i].name, all.v[i].len, &fino, &ftype) || fino != all.v[i].ino) {
                fprintf(stderr, "%s/%s: lookup mismatch\n", path, all.v[i].name);
                failures++;
            }
            char *child = malloc(strlen(path) + all.v[i].len + 2);
            sprintf(child, "%s%s%s", path, *path ? "/" : "", all.v[i].name);
            walk(all.v[i].ino, child);
            free(child);
        }
        for (size_t i = 0; i < all.n; i++)
            free(all.v[i].name);
        for (size_t i = 0; i < batched.n; i++)
            free(batched.v[i].name);
        free(all.v);
        free(batched.v);
    }
    f2fs_inode_put(&vol, &ii);
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "usage: %s IMAGE PARTITION_OFFSET PARTITION_SIZE\n", argv[0]);
        return 2;
    }
    struct dev d = { open(argv[1], O_RDONLY), strtoll(argv[2], 0, 0), strtoull(argv[3], 0, 0) };
    if (d.fd < 0) {
        perror(argv[1]);
        return 2;
    }
    struct f2fs_ops ops = { &d, dev_read, dev_alloc, dev_free };
    int ret = f2fs_mount(&vol, &ops, d.size);
    if (ret) {
        fprintf(stderr, "mount failed: %d\n", ret);
        return 1;
    }
    fprintf(stderr, "features=%#x cp_ver=%llu flags=%#x root=%u\n", vol.features,
            (unsigned long long)vol.cp_ver, vol.ckpt_flags, vol.root_ino);
    walk(vol.root_ino, "");
    f2fs_unmount(&vol);
    return failures ? 1 : 0;
}
