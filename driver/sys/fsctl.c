// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_FILE_SYSTEM_CONTROL (mount, verify, user FSCTLs), dismount, PnP and volume teardown.
 *
 * Dismount: the VCB is marked dismounted (new creates fail) and the real device gets a fresh VPB, so the
 * next access mounts the volume again while file objects of the old mount keep the old VPB. Cached
 * data is written back (writable volumes) and purged so the cache manager lets go of its file objects.
 * The VCB, its device object and the swapped-out VPB are freed when the last file object of the old
 * mount is closed.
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

/* A DWORD under the service key (0 when missing); read at every mount so settings change without a reload */
ULONG f2fs_read_dword(PCWSTR name)
{
    ULONG value = 0, def = 0;
    RTL_QUERY_REGISTRY_TABLE table[2];

    if (!g_f2fs.registry_path.Buffer)
        return 0;
    RtlZeroMemory(table, sizeof(table));
    table[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    table[0].Name = (PWSTR)name;
    table[0].EntryContext = &value;
    table[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_DWORD;
    table[0].DefaultData = &def;
    table[0].DefaultLength = sizeof(def);
    if (!NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_f2fs.registry_path.Buffer, table, NULL, NULL)))
        return 0;
    return value;
}

/* InPlaceWrite: enum f2fs_write_policy */
static ULONG read_write_policy(void)
{
    ULONG value = f2fs_read_dword(L"InPlaceWrite");
    return value <= F2FS_WRITE_ANY ? value : F2FS_WRITE_NONE;
}

/*
 * Writes need a cleanly unmounted volume: after an unclean shutdown Linux rolls fsync'ed data forward
 * from node blocks newer than the checkpoint, which this driver neither sees nor may race with.
 */
static ULONG volume_write_policy(const struct f2fs_volume *vol)
{
    ULONG policy = read_write_policy();
    const ULONG bad = CP_ERROR_FLAG | CP_FSCK_FLAG | CP_DISABLED_FLAG | CP_DISABLED_QUICK_FLAG | CP_RESIZEFS_FLAG;

    if (policy == F2FS_WRITE_NONE)
        return policy;
    if (!(vol->ckpt_flags & CP_UMOUNT_FLAG) || (vol->ckpt_flags & bad)) {
        F2LOG("InPlaceWrite=%lu ignored: checkpoint flags %#x (needs a clean unmount)", policy, vol->ckpt_flags);
        return F2FS_WRITE_NONE;
    }
    return policy;
}

/*
 * Tell the system about a volume event (FSRTL_VOLUME_MOUNT, DISMOUNT, LOCK...), as NTFS and FAT do.
 * Explorer caches what it learned about a drive (label, file system) and refreshes on these events
 * only, so without them a volume it first saw unmounted stays blank there. The event needs a file
 * object on the volume: a handle-less stream file object, closed again right away (FsContext NULL).
 */
static void notify_volume_event(F2FS_VCB *vcb, ULONG event)
{
    PFILE_OBJECT fo;

    /* the stream file object takes its VPB reference on the device's current VPB: it must be ours */
    if (vcb->real_device->Vpb != vcb->vpb)
        return;
    __try {
        fo = IoCreateStreamFileObjectLite(NULL, vcb->real_device);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        fo = NULL;
    }
    if (!fo)
        return;
    FsRtlNotifyVolumeEvent(fo, event);
    ObDereferenceObject(fo);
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
    vcb->write_policy = volume_write_policy(&vcb->vol);
    g_f2fs.trace = f2fs_read_dword(L"Trace") != 0;           /* log every create (debugging) */
    vcb->vpb = vpb;
    vpb->DeviceObject = vdo;
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&g_f2fs.vcbs_lock, TRUE);
    InsertTailList(&g_f2fs.vcbs, &vcb->global_link);
    ExReleaseResourceLite(&g_f2fs.vcbs_lock);
    KeLeaveCriticalRegion();
    vdo->Flags &= ~DO_DEVICE_INITIALIZING;
    InterlockedIncrement(&g_f2fs.mounted_volumes);
    notify_volume_event(vcb, FSRTL_VOLUME_MOUNT);
    F2LOG("mounted %p: %llu blocks, features %#x, cp_ver %llu, cp flags %#x, write policy %lu, label \"%.*ws\"",
          vdo, (unsigned long long)vcb->vol.block_count, vcb->vol.features, (unsigned long long)vcb->vol.cp_ver,
          vcb->vol.ckpt_flags, vcb->write_policy, (int)(vpb->VolumeLabelLength / sizeof(WCHAR)), vpb->VolumeLabel);
    return STATUS_SUCCESS;
}

/* Give the real device a fresh VPB so that the next access mounts again; mark the VCB dismounted */
/*
 * Write back (writable volumes) and optionally drop the cache and image sections of every open stream.
 * The cache manager and memory manager keep file objects referenced as long as a section exists;
 * purging lets them close so a dismounted VCB can be deleted. open_files is held up meanwhile: the
 * closes this triggers must not tear the VCB down under us.
 */
void f2fs_vcb_flush(F2FS_VCB *vcb, BOOLEAN purge)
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
        if (vcb->write_policy != F2FS_WRITE_NONE && list[i]->section.DataSectionObject) {
            IO_STATUS_BLOCK iosb;
            CcFlushCache(&list[i]->section, NULL, 0, &iosb);
            if (!NT_SUCCESS(iosb.Status))
                F2LOG("ino %u: flush failed %#x", list[i]->ii.ino, iosb.Status);
        }
        if (purge) {
            if (list[i]->section.ImageSectionObject)
                MmFlushImageSection(&list[i]->section, MmFlushForWrite);
            if (list[i]->section.DataSectionObject)
                CcPurgeCacheSection(&list[i]->section, NULL, 0, FALSE);
        }
        f2fs_fcb_release(vcb, list[i]);
    }
    if (list)
        f2fs_free(list);
    InterlockedDecrement(&vcb->open_files);
}

/* IRP_MJ_SHUTDOWN: write back every writable volume */
void f2fs_shutdown_flush(void)
{
    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(&g_f2fs.vcbs_lock, TRUE);
    for (PLIST_ENTRY e = g_f2fs.vcbs.Flink; e != &g_f2fs.vcbs; e = e->Flink) {
        F2FS_VCB *vcb = CONTAINING_RECORD(e, F2FS_VCB, global_link);
        if (vcb->write_policy == F2FS_WRITE_NONE || (vcb->flags & VCB_DISMOUNTED))
            continue;
        f2fs_vcb_flush(vcb, FALSE);
        f2fs_device_flush(vcb->target);
        F2LOG("volume %p flushed for shutdown", vcb->volume_device);
    }
    ExReleaseResourceLite(&g_f2fs.vcbs_lock);
    KeLeaveCriticalRegion();
}

static void dismount(F2FS_VCB *vcb, BOOLEAN notify)
{
    PVPB spare;
    KIRQL irql;

    if (vcb->flags & VCB_DISMOUNTED)
        return;
    if (notify)
        notify_volume_event(vcb, FSRTL_VOLUME_DISMOUNT);
    vcb->flags |= VCB_DISMOUNTED;
    FsRtlNotifyCleanupAll(vcb->notify_sync, &vcb->notify_list);
    f2fs_vcb_flush(vcb, TRUE);
    if (vcb->write_policy != F2FS_WRITE_NONE)
        f2fs_device_flush(vcb->target);

    /*
     * Like FastFat: with no file object left on the VPB it is simply marked unmounted in place. Otherwise
     * the old file objects still route through it, so the real device gets a spare VPB of ours for the
     * next mount; teardown swaps the original back when it can (our allocation must not outlive us).
     */
    spare = f2fs_vpb_alloc_spare(vcb->real_device);
    IoAcquireVpbSpinLock(&irql);
    if (vcb->real_device->Vpb == vcb->vpb && vcb->vpb->ReferenceCount == 0) {
        vcb->vpb->Flags &= ~(VPB_MOUNTED | VPB_LOCKED);
        vcb->vpb->DeviceObject = NULL;
        vcb->flags |= VCB_VPB_RELEASED;
    } else if (spare && vcb->real_device->Vpb == vcb->vpb) {
        spare->Flags = vcb->vpb->Flags & VPB_REMOVE_PENDING;
        vcb->real_device->Vpb = spare;
        vcb->spare_vpb = spare;
        spare = NULL;
        vcb->flags |= VCB_VPB_SWAPPED;
    }
    vcb->vpb->Flags &= ~VPB_LOCKED;
    IoReleaseVpbSpinLock(irql);
    if (spare)
        f2fs_vpb_free(spare, NULL);
    F2LOG("dismounted %p (%ld file objects still open, VPB %s)", vcb->volume_device, vcb->open_files,
          (vcb->flags & VCB_VPB_SWAPPED) ? "swapped" : (vcb->flags & VCB_VPB_RELEASED) ? "released" : "kept");
}

/*
 * Delete a dismounted VCB once no file object references it. The caller must not touch the VCB
 * afterwards (it is the device extension).
 */
void f2fs_vcb_try_teardown(F2FS_VCB *vcb)
{
    F2FS_FCB *root;

    if (!(vcb->flags & VCB_DISMOUNTED) || vcb->open_files)
        return;
    if (InterlockedOr((volatile LONG *)&vcb->flags, (LONG)VCB_TORN_DOWN_BIT) & (LONG)VCB_TORN_DOWN_BIT)
        return;
    KeEnterCriticalRegion();
    ExAcquireResourceExclusiveLite(&g_f2fs.vcbs_lock, TRUE);
    RemoveEntryList(&vcb->global_link);
    ExReleaseResourceLite(&g_f2fs.vcbs_lock);
    KeLeaveCriticalRegion();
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
    /* the device object (and with it the VCB) may be freed by IoDeleteDevice: nothing reads vcb after it */
    if (vcb->flags & VCB_VPB_SWAPPED) {
        KIRQL irql;
        PVPB spare = vcb->spare_vpb, old = vcb->vpb;     /* the VCB goes with its device object */
        PDEVICE_OBJECT real = vcb->real_device;
        BOOLEAN back = FALSE, locked = f2fs_vpb_try_lock_device(real);      /* no mount in progress */
        IoAcquireVpbSpinLock(&irql);
        if (locked && real->Vpb == spare && !(spare->Flags & VPB_MOUNTED) && spare->ReferenceCount == 0) {
            /* nobody mounted the spare: give the real device its VPB back */
            vcb->vpb->Flags = spare->Flags & VPB_REMOVE_PENDING;
            vcb->vpb->DeviceObject = NULL;
            real->Vpb = vcb->vpb;
            back = TRUE;
        }
        IoReleaseVpbSpinLock(irql);
        if (locked)
            f2fs_vpb_unlock_device(real);
        IoDeleteDevice(vcb->volume_device);
        if (back)
            f2fs_vpb_free(spare, old);
        else
            f2fs_vpb_park(old, spare);            /* the spare is (being) mounted: keep the original */
    } else {
        IoDeleteDevice(vcb->volume_device);
    }
    f2fs_unload_continue();          /* an unload waiting for the last volume */
}

/* FSCTL_QUERY_FILE_REGIONS: all of a file is valid data (no valid data length below the file size) */
static NTSTATUS query_file_regions(F2FS_FCB *fcb, PIRP irp, PIO_STACK_LOCATION sp)
{
    void *buf = irp->AssociatedIrp.SystemBuffer;
    ULONG in_len = sp->Parameters.FileSystemControl.InputBufferLength;
    ULONG out_len = sp->Parameters.FileSystemControl.OutputBufferLength;
    const ULONG valid = FILE_REGION_USAGE_VALID_CACHED_DATA | FILE_REGION_USAGE_VALID_NONCACHED_DATA;
    LONGLONG size, start = 0, end;
    ULONG usage = valid;
    FILE_REGION_OUTPUT *out = (FILE_REGION_OUTPUT *)buf;

    if (!fcb || f2fs_is_volume_fcb(fcb) || f2fs_is_dir(&fcb->ii))
        return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
    size = fcb->header.FileSize.QuadPart;
    end = size;
    if (in_len) {
        FILE_REGION_INPUT *in = (FILE_REGION_INPUT *)buf;
        if (in_len < sizeof(*in) || in->FileOffset < 0 || in->Length < 0)
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        start = min(in->FileOffset, size);
        end = in->Length > size - start ? size : start + in->Length;
        usage = in->DesiredUsage & valid;
        if (!usage || (in->DesiredUsage & ~valid & ~FILE_REGION_USAGE_QUERY_ALIGNMENT))
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
    }
    if (out_len < FIELD_OFFSET(FILE_REGION_OUTPUT, Region))
        return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
    RtlZeroMemory(out, FIELD_OFFSET(FILE_REGION_OUTPUT, Region));
    out->TotalRegionEntryCount = end > start ? 1 : 0;
    if (!out->TotalRegionEntryCount)
        return f2fs_complete(irp, STATUS_SUCCESS, FIELD_OFFSET(FILE_REGION_OUTPUT, Region));
    if (out_len < sizeof(*out))
        return f2fs_complete(irp, STATUS_BUFFER_OVERFLOW, FIELD_OFFSET(FILE_REGION_OUTPUT, Region));
    out->RegionEntryCount = 1;
    out->Region[0].FileOffset = start;
    out->Region[0].Length = end - start;
    out->Region[0].Usage = usage;
    out->Region[0].Reserved = 0;
    return f2fs_complete(irp, STATUS_SUCCESS, sizeof(*out));
}

/*
 * Dismount every mounted volume (unload preparation). VCBs are pinned through open_files while the list
 * lock is held and dismounted after it is released: purging may close file objects, and the last close
 * tears the VCB down, which takes the list lock exclusively.
 */
void f2fs_dismount_all(void)
{
    F2FS_VCB *list[64];
    ULONG n = 0;

    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(&g_f2fs.vcbs_lock, TRUE);
    for (PLIST_ENTRY e = g_f2fs.vcbs.Flink; e != &g_f2fs.vcbs && n < ARRAYSIZE(list); e = e->Flink) {
        F2FS_VCB *vcb = CONTAINING_RECORD(e, F2FS_VCB, global_link);
        if (!(vcb->flags & VCB_DISMOUNTED)) {
            InterlockedIncrement(&vcb->open_files);
            list[n++] = vcb;
        }
    }
    ExReleaseResourceLite(&g_f2fs.vcbs_lock);
    KeLeaveCriticalRegion();
    for (ULONG i = 0; i < n; i++) {
        dismount(list[i], TRUE);
        InterlockedDecrement(&list[i]->open_files);
        f2fs_vcb_try_teardown(list[i]);           /* may delete it */
    }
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
        notify_volume_event(vcb, FSRTL_VOLUME_LOCK);
        if ((vcb->flags & VCB_LOCKED) || vcb->open_handles > 1) {
            notify_volume_event(vcb, FSRTL_VOLUME_LOCK_FAILED);
            return f2fs_complete(irp, STATUS_ACCESS_DENIED, 0);
        }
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
        notify_volume_event(vcb, FSRTL_VOLUME_UNLOCK);
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_DISMOUNT_VOLUME:
        dismount(vcb, TRUE);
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
    case FSCTL_MARK_HANDLE:
        /* vhdmp marks its handle (e.g. MARK_HANDLE_PROTECT_CLUSTERS): blocks never move here anyway */
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case FSCTL_QUERY_FILE_REGIONS:
        return query_file_regions(fcb, irp, sp);
    case FSCTL_IS_FILE_ON_CSV_VOLUME:          /* not a cluster volume */
    case FSCTL_FILE_LEVEL_TRIM:                /* trimming would free blocks: never */
    case FSCTL_OFFLOAD_WRITE:                  /* no ODX; vhdmp falls back to plain writes */
    case FSCTL_VIRTUAL_STORAGE_QUERY_PROPERTY:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    default:
        F2LOG("unsupported FSCTL %#lx", sp->Parameters.FileSystemControl.FsControlCode);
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
        dismount(vcb, FALSE);         /* the device is going away: no volume events */
        break;
    default:
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    status = IoCallDriver(target, irp);
    f2fs_vcb_try_teardown(vcb);
    return status;
}
