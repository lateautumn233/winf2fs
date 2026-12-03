// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_FILE_SYSTEM_CONTROL (mount, verify, user FSCTLs), dismount, PnP and volume teardown.
 *
 * Dismount: the VCB is marked dismounted (new creates fail) and the real device gets a fresh VPB, so the
 * next access mounts the volume again while file objects of the old mount keep the old VPB. The I/O
 * manager frees the old VPB when its last reference goes; the VCB and its device object are deleted
 * when the last file object of the old mount is closed.
 */
#include "f2fs_drv.h"

#define VCB_TORN_DOWN_BIT 0x80000000u

static int core_read(void *ctx, f2fs_u64 off, void *buf, f2fs_u32 len)
{
    F2FS_VCB *vcb = (F2FS_VCB *)ctx;
    NTSTATUS status = f2fs_device_read(vcb->target, off, buf, len);
    if (!NT_SUCCESS(status)) {
        F2LOG("read %llu+%u failed %#x", (unsigned long long)off, len, status);
        return F2FS_EIO;
    }
    return F2FS_OK;
}

static void *core_alloc(void *ctx, f2fs_u32 size)
{
    UNREFERENCED_PARAMETER(ctx);
    return f2fs_alloc(size);
}

static void core_free(void *ctx, void *p)
{
    UNREFERENCED_PARAMETER(ctx);
    f2fs_free(p);
}

static const char *core_err_name(int err)
{
    switch (err) {
    case F2FS_EIO: return "EIO";
    case F2FS_ECORRUPT: return "ECORRUPT";
    case F2FS_ENOMEM: return "ENOMEM";
    case F2FS_EUNSUPP: return "EUNSUPP";
    case F2FS_ENOTF2FS: return "ENOTF2FS";
    default: return "error";
    }
}

static NTSTATUS mount_volume(PIRP irp, PIO_STACK_LOCATION sp)
{
    PDEVICE_OBJECT target = sp->Parameters.MountVolume.DeviceObject;
    PVPB vpb = sp->Parameters.MountVolume.Vpb;
    DISK_GEOMETRY geo;
    GET_LENGTH_INFORMATION li;
    PDEVICE_OBJECT vdo = NULL;
    F2FS_VCB *vcb;
    f2fs_u8 *probe;
    ULONG sector = 512;
    struct f2fs_ops ops;
    NTSTATUS status;
    int err;

    UNREFERENCED_PARAMETER(irp);
    if (NT_SUCCESS(f2fs_device_ioctl(target, IOCTL_DISK_GET_DRIVE_GEOMETRY, NULL, 0, &geo, sizeof(geo))))
        sector = geo.BytesPerSector;
    status = f2fs_device_ioctl(target, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &li, sizeof(li));
    if (!NT_SUCCESS(status) || sector < 512 || sector > F2FS_BLKSIZE || li.Length.QuadPart < 2 * F2FS_BLKSIZE)
        return STATUS_UNRECOGNIZED_VOLUME;

    probe = f2fs_alloc(2 * F2FS_BLKSIZE);
    if (!probe)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = f2fs_device_read(target, 0, probe, 2 * F2FS_BLKSIZE);
    if (!NT_SUCCESS(status) || !(f2fs_probe(probe) || f2fs_probe(probe + F2FS_BLKSIZE))) {
        f2fs_free(probe);
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    f2fs_free(probe);

    status = IoCreateDevice(g_f2fs.driver, sizeof(F2FS_VCB), NULL, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &vdo);
    if (!NT_SUCCESS(status))
        return status;
    vcb = (F2FS_VCB *)vdo->DeviceExtension;
    RtlZeroMemory(vcb, sizeof(*vcb));
    vcb->node_type = F2FS_NODE_VCB;
    vcb->volume_device = vdo;
    vcb->target = target;
    vcb->real_device = vpb->RealDevice;
    vcb->sector_size = sector;
    vcb->device_bytes = (ULONGLONG)li.Length.QuadPart;
    ExInitializeFastMutex(&vcb->fcb_lock);
    InitializeListHead(&vcb->fcbs);
    InitializeListHead(&vcb->notify_list);
    FsRtlNotifyInitializeSync(&vcb->notify_sync);
    vdo->StackSize = (CCHAR)(target->StackSize + 1);
    vdo->SectorSize = (USHORT)sector;
    vdo->AlignmentRequirement = target->AlignmentRequirement;
    vdo->Flags |= DO_DIRECT_IO;

    ops.ctx = vcb;
    ops.read = core_read;
    ops.alloc = core_alloc;
    ops.free = core_free;
    err = f2fs_mount(&vcb->vol, &ops, vcb->device_bytes);
    if (err) {
        F2LOG("f2fs superblock found but mount failed: %s (%d)", core_err_name(err), err);
        FsRtlNotifyUninitializeSync(&vcb->notify_sync);
        IoDeleteDevice(vdo);
        return STATUS_UNRECOGNIZED_VOLUME;
    }
    f2fs_fcb_init_volume(vcb);
    status = f2fs_fcb_get(vcb, vcb->vol.root_ino, &vcb->root);
    if (NT_SUCCESS(status) && !f2fs_is_dir(&vcb->root->ii)) {
        f2fs_fcb_release(vcb, vcb->root);
        status = STATUS_FILE_CORRUPT_ERROR;
    }
    if (!NT_SUCCESS(status)) {
        F2LOG("root inode %u unusable: %#x", vcb->vol.root_ino, status);
        f2fs_fcb_free_volume(vcb);
        f2fs_unmount(&vcb->vol);
        FsRtlNotifyUninitializeSync(&vcb->notify_sync);
        IoDeleteDevice(vdo);
        return STATUS_UNRECOGNIZED_VOLUME;
    }

    RtlCopyMemory(&vcb->serial, vcb->vol.uuid, sizeof(vcb->serial));
    vpb->SerialNumber = vcb->serial;
    {
        USHORT n = 0;
        while (n < MAXIMUM_VOLUME_LABEL_LENGTH / sizeof(WCHAR) && vcb->vol.volume_name[n])
            n++;
        RtlCopyMemory(vpb->VolumeLabel, vcb->vol.volume_name, n * sizeof(WCHAR));
        vpb->VolumeLabelLength = n * sizeof(WCHAR);
    }
    vcb->vpb = vpb;
    vpb->DeviceObject = vdo;
    vdo->Flags &= ~DO_DEVICE_INITIALIZING;
    InterlockedIncrement(&g_f2fs.mounted_volumes);
    F2LOG("mounted %p: %llu blocks, features %#x, cp_ver %llu, label \"%.*ws\"", vdo,
          (unsigned long long)vcb->vol.block_count, vcb->vol.features, (unsigned long long)vcb->vol.cp_ver,
          (int)(vpb->VolumeLabelLength / sizeof(WCHAR)), vpb->VolumeLabel);
    return STATUS_SUCCESS;
}

/* Give the real device a fresh VPB so that the next access mounts again; mark the VCB dismounted */
/*
 * Drop the cache and image sections of every open stream. The cache manager and memory manager keep
 * file objects referenced as long as a section exists; purging lets them close so a dismounted VCB can
 * be deleted. open_files is held up meanwhile: the closes this triggers must not tear the VCB down
 * under us.
 */
static void purge_cached_streams(F2FS_VCB *vcb)
{
    F2FS_FCB **list;
    ULONG n = 0, cap = 0;

    InterlockedIncrement(&vcb->open_files);
    ExAcquireFastMutex(&vcb->fcb_lock);
    for (PLIST_ENTRY e = vcb->fcbs.Flink; e != &vcb->fcbs; e = e->Flink)
        cap++;
    list = cap ? f2fs_alloc(cap * sizeof(*list)) : NULL;
    if (list) {
        for (PLIST_ENTRY e = vcb->fcbs.Flink; e != &vcb->fcbs; e = e->Flink) {
            F2FS_FCB *f = CONTAINING_RECORD(e, F2FS_FCB, link);
            InterlockedIncrement(&f->refs);
            list[n++] = f;
        }
    }
    ExReleaseFastMutex(&vcb->fcb_lock);
    for (ULONG i = 0; i < n; i++) {
        if (list[i]->section.ImageSectionObject)
            MmFlushImageSection(&list[i]->section, MmFlushForWrite);
        if (list[i]->section.DataSectionObject)
            CcPurgeCacheSection(&list[i]->section, NULL, 0, FALSE);
        f2fs_fcb_release(vcb, list[i]);
    }
    if (list)
        f2fs_free(list);
    InterlockedDecrement(&vcb->open_files);
}

static void dismount(F2FS_VCB *vcb)
{
    PVPB spare;
    KIRQL irql;

    if (vcb->flags & VCB_DISMOUNTED)
        return;
    vcb->flags |= VCB_DISMOUNTED;
    FsRtlNotifyCleanupAll(vcb->notify_sync, &vcb->notify_list);
    purge_cached_streams(vcb);

    spare = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VPB), 'bpVF');
    IoAcquireVpbSpinLock(&irql);
    if (spare && vcb->real_device->Vpb == vcb->vpb) {
        spare->Type = IO_TYPE_VPB;
        spare->Size = sizeof(VPB);
        spare->RealDevice = vcb->real_device;
        spare->Flags = vcb->vpb->Flags & VPB_REMOVE_PENDING;
        vcb->real_device->Vpb = spare;
        spare = NULL;
        vcb->flags |= VCB_VPB_SWAPPED;
    }
    vcb->vpb->Flags &= ~VPB_LOCKED;
    IoReleaseVpbSpinLock(irql);
    if (spare)
        ExFreePoolWithTag(spare, 'bpVF');
    F2LOG("dismounted %p (%ld file objects still open)", vcb->volume_device, vcb->open_files);
}

/*
 * Delete a dismounted VCB once no file object references it. The caller must not touch the VCB
 * afterwards (it is the device extension).
 */
void f2fs_vcb_try_teardown(F2FS_VCB *vcb)
{
    F2FS_FCB *root;
    PVPB vpb;

    if (!(vcb->flags & VCB_DISMOUNTED) || vcb->open_files)
        return;
    if (InterlockedOr((volatile LONG *)&vcb->flags, (LONG)VCB_TORN_DOWN_BIT) & (LONG)VCB_TORN_DOWN_BIT)
        return;
    root = vcb->root;
    vcb->root = NULL;
    if (root)
        f2fs_fcb_release(vcb, root);
    if (!IsListEmpty(&vcb->fcbs))
        F2LOG("teardown with FCBs still listed");
    FsRtlNotifyUninitializeSync(&vcb->notify_sync);
    f2fs_fcb_free_volume(vcb);
    f2fs_unmount(&vcb->vol);
    InterlockedDecrement(&g_f2fs.mounted_volumes);
    F2LOG("volume %p deleted", vcb->volume_device);
    /* a VPB swapped off the real device belongs to us now (FastFat frees it the same way) */
    vpb = (vcb->flags & VCB_VPB_SWAPPED) ? vcb->vpb : NULL;
    IoDeleteDevice(vcb->volume_device);
    if (vpb)
        ExFreePool(vpb);
}

static NTSTATUS user_fs_request(F2FS_VCB *vcb, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = fo ? (F2FS_FCB *)fo->FsContext : NULL;
    ULONG code = sp->Parameters.FileSystemControl.FsControlCode;
    KIRQL irql;

    switch (code) {
    case FSCTL_LOCK_VOLUME:
        if (!fcb || !f2fs_is_volume_fcb(fcb))
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        if ((vcb->flags & VCB_LOCKED) || vcb->open_handles > 1)
            return f2fs_complete(irp, STATUS_ACCESS_DENIED, 0);
        vcb->flags |= VCB_LOCKED;
        vcb->locked_by = fo;
        IoAcquireVpbSpinLock(&irql);
        vcb->vpb->Flags |= VPB_LOCKED;
        IoReleaseVpbSpinLock(irql);
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_UNLOCK_VOLUME:
        if (!(vcb->flags & VCB_LOCKED) || vcb->locked_by != fo)
            return f2fs_complete(irp, STATUS_NOT_LOCKED, 0);
        vcb->flags &= ~VCB_LOCKED;
        vcb->locked_by = NULL;
        IoAcquireVpbSpinLock(&irql);
        vcb->vpb->Flags &= ~VPB_LOCKED;
        IoReleaseVpbSpinLock(irql);
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_DISMOUNT_VOLUME:
        dismount(vcb);
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_IS_VOLUME_MOUNTED:
        return f2fs_complete(irp, (vcb->flags & VCB_DISMOUNTED) ? STATUS_VOLUME_DISMOUNTED : STATUS_SUCCESS, 0);
    case FSCTL_IS_PATHNAME_VALID:
    case FSCTL_ALLOW_EXTENDED_DASD_IO:
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_GET_REPARSE_POINT: {
        ULONG_PTR written = 0;
        NTSTATUS status;
        if (!fcb || f2fs_is_volume_fcb(fcb))
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        status = f2fs_get_reparse_point(fcb, irp->AssociatedIrp.SystemBuffer,
                                        sp->Parameters.FileSystemControl.OutputBufferLength, &written);
        return f2fs_complete(irp, status, written);
    }
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

NTSTATUS f2fs_fs_control(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MinorFunction) {
    case IRP_MN_MOUNT_VOLUME:
        if (dev != g_f2fs.fs_device)
            return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        return f2fs_complete(irp, mount_volume(irp, sp), 0);
    case IRP_MN_VERIFY_VOLUME: {
        PVPB vpb = sp->Parameters.VerifyVolume.Vpb;
        /* fixed media only for now: nothing can have changed underneath */
        vpb->RealDevice->Flags &= ~DO_VERIFY_VOLUME;
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    }
    case IRP_MN_USER_FS_REQUEST:
    case IRP_MN_KERNEL_CALL:
        if (dev == g_f2fs.fs_device)
            return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        return user_fs_request((F2FS_VCB *)dev->DeviceExtension, irp, sp);
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

NTSTATUS f2fs_pnp(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PDEVICE_OBJECT target = vcb->target;
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_QUERY_REMOVE_DEVICE:
        if (vcb->open_handles > 0) {
            F2LOG("query remove vetoed: %ld open handles", vcb->open_handles);
            return f2fs_complete(irp, STATUS_ACCESS_DENIED, 0);
        }
        break;
    case IRP_MN_REMOVE_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
        dismount(vcb);
        break;
    default:
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    status = IoCallDriver(target, irp);
    f2fs_vcb_try_teardown(vcb);
    return status;
}
