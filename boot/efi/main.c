// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * f2fsboot.efi: boot a VHDX that lives on an f2fs partition (docs/vhdx-boot-plan.md).
 *
 * 1. Find a partition with an f2fs superblock that holds the VHDX (default /vhd/pe.vhdx; the load options
 *    of the boot entry may name another path).
 * 2. Open it with bootdisk.c and install a read-only BlockIo device whose content is the VHDX's virtual disk,
 *    with a device path of its own (a vendor hardware node).
 * 3. Connect it: the firmware's partition and FAT drivers expose the partitions inside the VHDX.
 * 4. Load the Windows boot manager from the ESP inside the VHDX and start it. bootmgr and winload read the
 *    virtual disk like any disk until ExitBootServices; from then on f2fsvd.sys takes over in the kernel.
 */
#include <Uefi.h>
#include <Protocol/BlockIo.h>
#include <Protocol/DevicePath.h>
#include <Protocol/DiskIo.h>
#include <Protocol/LoadedImage.h>
#include <Protocol/SimpleFileSystem.h>
#include <Guid/FileInfo.h>

#include "bootdisk.h"

static EFI_GUID BlockIoGuid = EFI_BLOCK_IO_PROTOCOL_GUID;
static EFI_GUID DiskIoGuid = EFI_DISK_IO_PROTOCOL_GUID;
static EFI_GUID DevicePathGuid = EFI_DEVICE_PATH_PROTOCOL_GUID;
static EFI_GUID LoadedImageGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_GUID SimpleFsGuid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;
/* vendor node of the virtual disk's device path */
static EFI_GUID VdiskGuid = { 0x6b6c2f2a, 0x1f2e, 0x4a5d, { 0x9e, 0x3f, 0x66, 0x32, 0x66, 0x73, 0x76, 0x64 } };

#define DEFAULT_PATH "/vhd/pe.vhdx"

static EFI_SYSTEM_TABLE *ST;
static EFI_BOOT_SERVICES *BS;

/* ---- console ---- */

static void out(const char *s)
{
    CHAR16 buf[128];
    UINTN n = 0;

    while (*s) {
        if (*s == '\n')
            buf[n++] = L'\r';
        buf[n++] = (CHAR16)(unsigned char)*s++;
        if (n >= 126 || !*s) {
            buf[n] = 0;
            ST->ConOut->OutputString(ST->ConOut, buf);
            n = 0;
        }
    }
}

static void out_num(UINT64 v, unsigned base)
{
    char buf[24];
    int i = 23;

    buf[i] = 0;
    do {
        buf[--i] = "0123456789abcdef"[v % base];
        v /= base;
    } while (v);
    out(buf + i);
}

/* printf subset: %s %u %llu %x %llx %r (EFI_STATUS) */
static void say(const char *fmt, ...)
{
    __builtin_va_list ap;
    char lit[2] = { 0, 0 };

    __builtin_va_start(ap, fmt);
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            lit[0] = *fmt;
            out(lit);
            continue;
        }
        fmt++;
        int ll = 0;
        while (*fmt == 'l') {
            ll++;
            fmt++;
        }
        switch (*fmt) {
        case 's': out(__builtin_va_arg(ap, const char *)); break;
        case 'u': out_num(ll ? __builtin_va_arg(ap, UINT64) : __builtin_va_arg(ap, unsigned), 10); break;
        case 'x': out_num(ll ? __builtin_va_arg(ap, UINT64) : __builtin_va_arg(ap, unsigned), 16); break;
        case 'r': out("0x"); out_num(__builtin_va_arg(ap, EFI_STATUS), 16); break;
        default: lit[0] = *fmt; out(lit); break;
        }
    }
    __builtin_va_end(ap);
}

static void stall_and_say(const char *msg, EFI_STATUS st)
{
    say("f2fsboot: %s (%r)\n", msg, st);
    BS->Stall(10 * 1000 * 1000);
}

/* ---- the f2fs partition as f2fs_ops ---- */

struct part {
    EFI_DISK_IO_PROTOCOL *dio;
    UINT32 media_id;
};

static int part_read(void *ctx, f2fs_u64 offset, void *buf, f2fs_u32 len)
{
    struct part *p = ctx;
    return p->dio->ReadDisk(p->dio, p->media_id, offset, len, buf) == EFI_SUCCESS ? F2FS_OK : F2FS_EIO;
}

static void *efi_alloc(void *ctx, f2fs_u32 size)
{
    void *p = NULL;
    return BS->AllocatePool(EfiBootServicesData, size, &p) == EFI_SUCCESS ? p : NULL;
}

static void efi_free(void *ctx, void *ptr)
{
    BS->FreePool(ptr);
}

/* ---- device paths ---- */

static UINTN dp_size(EFI_DEVICE_PATH_PROTOCOL *dp)        /* without the end node */
{
    UINTN n = 0;
    while (!(dp->Type == END_DEVICE_PATH_TYPE && dp->SubType == END_ENTIRE_DEVICE_PATH_SUBTYPE)) {
        UINTN len = dp->Length[0] | (UINTN)dp->Length[1] << 8;
        n += len;
        dp = (EFI_DEVICE_PATH_PROTOCOL *)((UINT8 *)dp + len);
    }
    return n;
}

static void set_end(EFI_DEVICE_PATH_PROTOCOL *dp)
{
    dp->Type = END_DEVICE_PATH_TYPE;
    dp->SubType = END_ENTIRE_DEVICE_PATH_SUBTYPE;
    dp->Length[0] = sizeof(*dp);
    dp->Length[1] = 0;
}

/* parent + a file path node for name */
static EFI_DEVICE_PATH_PROTOCOL *file_path(EFI_DEVICE_PATH_PROTOCOL *parent, const CHAR16 *name)
{
    UINTN plen = dp_size(parent), nlen = 0, node;
    UINT8 *p;
    EFI_DEVICE_PATH_PROTOCOL *n;

    while (name[nlen])
        nlen++;
    node = sizeof(EFI_DEVICE_PATH_PROTOCOL) + (nlen + 1) * sizeof(CHAR16);
    p = efi_alloc(NULL, (f2fs_u32)(plen + node + sizeof(EFI_DEVICE_PATH_PROTOCOL)));
    if (!p)
        return NULL;
    __builtin_memcpy(p, parent, plen);
    n = (EFI_DEVICE_PATH_PROTOCOL *)(p + plen);
    n->Type = MEDIA_DEVICE_PATH;
    n->SubType = MEDIA_FILEPATH_DP;
    n->Length[0] = (UINT8)node;
    n->Length[1] = (UINT8)(node >> 8);
    __builtin_memcpy(n + 1, name, (nlen + 1) * sizeof(CHAR16));
    set_end((EFI_DEVICE_PATH_PROTOCOL *)(p + plen + node));
    return (EFI_DEVICE_PATH_PROTOCOL *)p;
}

/* ---- the virtual disk ---- */

struct vdisk {
    EFI_BLOCK_IO_PROTOCOL bio;
    EFI_BLOCK_IO_MEDIA media;
    struct bootdisk bd;
    struct {
        VENDOR_DEVICE_PATH vendor;
        EFI_DEVICE_PATH_PROTOCOL end;
    } path;
};

static struct vdisk *vdisk_of(EFI_BLOCK_IO_PROTOCOL *bio)
{
    return (struct vdisk *)((UINT8 *)bio - __builtin_offsetof(struct vdisk, bio));
}

static EFI_STATUS EFIAPI vd_reset(EFI_BLOCK_IO_PROTOCOL *This, BOOLEAN Extended)
{
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI vd_read(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN BufferSize,
                                 VOID *Buffer)
{
    struct vdisk *vd = vdisk_of(This);
    UINT32 bs = vd->media.BlockSize;

    if (MediaId != vd->media.MediaId)
        return EFI_MEDIA_CHANGED;
    if (!Buffer)
        return EFI_INVALID_PARAMETER;
    if (!BufferSize)
        return EFI_SUCCESS;
    if (BufferSize % bs)
        return EFI_BAD_BUFFER_SIZE;
    if (Lba > vd->media.LastBlock || BufferSize / bs > vd->media.LastBlock - Lba + 1)
        return EFI_INVALID_PARAMETER;
    return bootdisk_read(&vd->bd, Lba * bs, Buffer, BufferSize) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}

static EFI_STATUS EFIAPI vd_write(EFI_BLOCK_IO_PROTOCOL *This, UINT32 MediaId, EFI_LBA Lba, UINTN BufferSize,
                                  VOID *Buffer)
{
    return EFI_WRITE_PROTECTED;
}

static EFI_STATUS EFIAPI vd_flush(EFI_BLOCK_IO_PROTOCOL *This)
{
    return EFI_SUCCESS;
}

/* Open path on the first f2fs partition that has it */
static EFI_STATUS open_vhdx(struct vdisk *vd, const char *path)
{
    EFI_HANDLE *handles = NULL;
    UINTN count = 0;
    EFI_STATUS st;
    int found_f2fs = 0;
    void *block = efi_alloc(NULL, F2FS_BLKSIZE);

    if (!block)
        return EFI_OUT_OF_RESOURCES;
    st = BS->LocateHandleBuffer(ByProtocol, &BlockIoGuid, NULL, &count, &handles);
    if (st)
        return st;
    for (UINTN i = 0; i < count; i++) {
        EFI_BLOCK_IO_PROTOCOL *bio;
        struct part *p = efi_alloc(NULL, sizeof(*p));
        struct f2fs_ops ops = { p, part_read, efi_alloc, efi_free };
        UINT64 bytes;
        int err;

        if (!p || BS->HandleProtocol(handles[i], &BlockIoGuid, (void **)&bio) ||
            !bio->Media->LogicalPartition || !bio->Media->MediaPresent ||
            BS->HandleProtocol(handles[i], &DiskIoGuid, (void **)&p->dio))
            continue;
        p->media_id = bio->Media->MediaId;
        bytes = (bio->Media->LastBlock + 1) * bio->Media->BlockSize;
        if (bytes < F2FS_BLKSIZE || part_read(p, 0, block, F2FS_BLKSIZE) || !f2fs_probe(block))
            continue;
        found_f2fs = 1;
        err = bootdisk_open(&vd->bd, &ops, bytes, path);
        say("f2fs partition (%llu MiB): %s: %s\n", bytes >> 20, path, bootdisk_strerror(err));
        if (!err) {
            BS->FreePool(handles);
            return EFI_SUCCESS;
        }
    }
    BS->FreePool(handles);
    if (!found_f2fs)
        say("f2fsboot: no f2fs partition found\n");
    return EFI_NOT_FOUND;
}

static EFI_STATUS install_vdisk(struct vdisk *vd, EFI_HANDLE *handle)
{
    vd->media.MediaId = 1;
    vd->media.MediaPresent = TRUE;
    vd->media.ReadOnly = TRUE;
    vd->media.BlockSize = vd->bd.sector_size;
    vd->media.LastBlock = vd->bd.disk_size / vd->bd.sector_size - 1;
    vd->media.LogicalBlocksPerPhysicalBlock = 1;
    vd->bio.Revision = EFI_BLOCK_IO_PROTOCOL_REVISION3;
    vd->bio.Media = &vd->media;
    vd->bio.Reset = vd_reset;
    vd->bio.ReadBlocks = vd_read;
    vd->bio.WriteBlocks = vd_write;
    vd->bio.FlushBlocks = vd_flush;
    vd->path.vendor.Header.Type = HARDWARE_DEVICE_PATH;
    vd->path.vendor.Header.SubType = HW_VENDOR_DP;
    vd->path.vendor.Header.Length[0] = sizeof(VENDOR_DEVICE_PATH);
    vd->path.vendor.Header.Length[1] = 0;
    vd->path.vendor.Guid = VdiskGuid;
    set_end(&vd->path.end);
    *handle = NULL;
    return BS->InstallMultipleProtocolInterfaces(handle, &BlockIoGuid, &vd->bio, &DevicePathGuid, &vd->path, NULL);
}

static int has_file(EFI_HANDLE fs_handle, CHAR16 *name)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs;
    EFI_FILE_PROTOCOL *root, *f;

    if (BS->HandleProtocol(fs_handle, &SimpleFsGuid, (void **)&fs) || fs->OpenVolume(fs, &root))
        return 0;
    if (root->Open(root, &f, name, EFI_FILE_MODE_READ, 0)) {
        root->Close(root);
        return 0;
    }
    f->Close(f);
    root->Close(root);
    return 1;
}

/* A file system inside the virtual disk holding a boot manager: its file device path */
static EFI_DEVICE_PATH_PROTOCOL *find_bootmgr(struct vdisk *vd)
{
    static CHAR16 *names[] = { L"\\EFI\\Microsoft\\Boot\\bootmgfw.efi", L"\\EFI\\BOOT\\BOOTAA64.EFI" };
    EFI_HANDLE *handles = NULL;
    UINTN count = 0, prefix = dp_size((EFI_DEVICE_PATH_PROTOCOL *)&vd->path);
    EFI_DEVICE_PATH_PROTOCOL *result = NULL;

    if (BS->LocateHandleBuffer(ByProtocol, &SimpleFsGuid, NULL, &count, &handles))
        return NULL;
    for (UINTN i = 0; i < count && !result; i++) {
        EFI_DEVICE_PATH_PROTOCOL *dp;
        if (BS->HandleProtocol(handles[i], &DevicePathGuid, (void **)&dp) || dp_size(dp) <= prefix ||
            __builtin_memcmp(dp, &vd->path, prefix))
            continue;
        for (UINTN k = 0; k < sizeof(names) / sizeof(names[0]) && !result; k++)
            if (has_file(handles[i], names[k])) {
                result = file_path(dp, names[k]);
                say("boot manager: partition %u of the VHDX, ", (unsigned)i);
                for (CHAR16 *c = names[k]; *c; c++) {
                    char ch[2] = { (char)*c, 0 };
                    out(ch);
                }
                out("\n");
            }
    }
    BS->FreePool(handles);
    return result;
}

/* The load options (UTF-16, from the boot entry) as an ASCII path, or the default */
static const char *vhdx_path(EFI_HANDLE image)
{
    EFI_LOADED_IMAGE_PROTOCOL *li;
    static char path[256];
    CHAR16 *opt;
    UINTN n, k = 0;

    if (BS->HandleProtocol(image, &LoadedImageGuid, (void **)&li) || !li->LoadOptions || li->LoadOptionsSize < 4)
        return DEFAULT_PATH;
    opt = li->LoadOptions;
    n = li->LoadOptionsSize / sizeof(CHAR16);
    for (UINTN i = 0; i < n && opt[i] && k + 1 < sizeof(path); i++)
        path[k++] = opt[i] == L'\\' ? '/' : (char)opt[i];
    path[k] = 0;
    return path[0] == '/' ? path : DEFAULT_PATH;      /* firmware boot entries pass other data here */
}

EFI_STATUS EFIAPI efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *systab)
{
    struct vdisk *vd;
    EFI_HANDLE vhandle, boot;
    EFI_DEVICE_PATH_PROTOCOL *bootmgr;
    EFI_STATUS st;
    const char *path;

    ST = systab;
    BS = systab->BootServices;
    say("f2fsboot: VHDX on f2fs\n");
    path = vhdx_path(image);
    vd = efi_alloc(NULL, sizeof(*vd));
    if (!vd)
        return EFI_OUT_OF_RESOURCES;
    __builtin_memset(vd, 0, sizeof(*vd));
    st = open_vhdx(vd, path);
    if (st) {
        stall_and_say("cannot open the VHDX", st);
        return st;
    }
    say("VHDX: %llu MiB virtual disk, %u-byte sectors, %u extents on f2fs\n", vd->bd.disk_size >> 20,
        vd->bd.sector_size, vd->bd.ext.count);
    st = install_vdisk(vd, &vhandle);
    if (st) {
        stall_and_say("cannot install the virtual disk", st);
        return st;
    }
    BS->ConnectController(vhandle, NULL, NULL, TRUE);
    bootmgr = find_bootmgr(vd);
    if (!bootmgr) {
        stall_and_say("no boot manager in the VHDX", EFI_NOT_FOUND);
        return EFI_NOT_FOUND;
    }
    st = BS->LoadImage(FALSE, image, bootmgr, NULL, 0, &boot);
    if (st) {
        stall_and_say("LoadImage of the boot manager failed", st);
        return st;
    }
    st = BS->StartImage(boot, NULL, NULL);
    stall_and_say("the boot manager returned", st);
    return st;
}
