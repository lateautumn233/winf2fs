// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_READ, Fast I/O and cache manager callbacks.
 * Cached reads go through the cache manager (CcCopyRead / CcMdlRead); non-cached and paging reads are
 * served from the core library straight into the caller's MDL. Data is never dirty (read-only volume),
 * so no paging resource ordering issues arise between reads.
 */
#include "f2fs_drv.h"

/*
 * Read [off, off + want) of a file into buf, which maps mdl (buf == system address of the MDL start).
 * Whole blocks go from the device straight into the MDL's pages (one request per contiguous extent);
 * holes are zeroed; partial blocks and inline data go through the core library into a bounce buffer.
 */
static NTSTATUS read_extents(F2FS_VCB *vcb, F2FS_FCB *fcb, LONGLONG off, ULONG want, PMDL mdl, UCHAR *buf)
{
    ULONG pos = 0;
    UCHAR *bounce = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    while (pos < want) {
        ULONGLONG at = (ULONGLONG)off + pos;
        ULONG in_blk = (ULONG)(at % F2FS_BLKSIZE);
        ULONG left = want - pos;

        if (f2fs_is_inline(&fcb->ii) || in_blk || left < F2FS_BLKSIZE || !mdl) {
            ULONG chunk = min(left, F2FS_BLKSIZE - in_blk);
            f2fs_u32 done = 0;
            int err;
            if (!bounce && !(bounce = f2fs_alloc(F2FS_BLKSIZE)))
                return STATUS_INSUFFICIENT_RESOURCES;
            err = f2fs_read(&vcb->vol, &fcb->ii, at, bounce, chunk, &done);
            if (err) {
                F2LOG("ino %u read %llu+%lu failed: %d", fcb->ii.ino, at, chunk, err);
                status = f2fs_status(err);
                break;
            }
            RtlCopyMemory(buf + pos, bounce, done);
            RtlZeroMemory(buf + pos + done, chunk - done);
            pos += chunk;
        } else {
            f2fs_u32 addr = 0, run = 0;
            ULONG blocks = left / F2FS_BLKSIZE, bytes;
            int err = f2fs_fcb_bmap(vcb, fcb, at / F2FS_BLKSIZE, &addr, &run);
            if (err) {
                F2LOG("ino %u bmap %llu failed: %d", fcb->ii.ino, at / F2FS_BLKSIZE, err);
                status = f2fs_status(err);
                break;
            }
            if (run < blocks)
                blocks = run;
            bytes = blocks * F2FS_BLKSIZE;
            if (!addr) {
                RtlZeroMemory(buf + pos, bytes);
            } else {
                status = f2fs_device_rw_mdl(vcb->target, IRP_MJ_READ, (ULONGLONG)addr * F2FS_BLKSIZE, mdl, pos, bytes);
                if (!NT_SUCCESS(status)) {
                    F2LOG("ino %u device read of block %u+%lu failed %#x", fcb->ii.ino, addr, blocks, status);
                    break;
                }
            }
            pos += bytes;
        }
    }
    if (bounce)
        f2fs_free(bounce);
    return status;
}

static NTSTATUS forward_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(ctx);
    if (irp->PendingReturned)
        IoMarkIrpPending(irp);
    /* our stack location holds the resolved file offset (f2fs_forward_noncached) */
    if (NT_SUCCESS(irp->IoStatus.Status) && !(irp->Flags & IRP_PAGING_IO) && IoIsOperationSynchronous(irp))
        sp->FileObject->CurrentByteOffset.QuadPart =
            sp->Parameters.Read.ByteOffset.QuadPart + (LONGLONG)irp->IoStatus.Information;
    return STATUS_CONTINUE_COMPLETION;
}

/*
 * Send a non-cached or paging request that lies in one allocated extent straight down to the device, the
 * offset translated, and let it complete there. The other path copies block runs with a synchronous
 * request each, so a caller with many requests in flight (vhdmp under a VHDX on this volume) got one
 * device request per thread that happened to carry an IRP. The range must be sector aligned, end inside
 * the file's data (whole len transferred) and already have an MDL. Returns FALSE when it does not qualify
 * and the IRP is untouched; TRUE when the IRP went down (*status is IoCallDriver's).
 */
BOOLEAN f2fs_forward_noncached(F2FS_VCB *vcb, F2FS_FCB *fcb, PIRP irp, ULONGLONG off, ULONG len, NTSTATUS *status)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp), next;
    ULONG in_blk = (ULONG)(off % F2FS_BLKSIZE);
    f2fs_u32 addr = 0, run = 0;

    if (!irp->MdlAddress || !len || ((off | len) & (vcb->sector_size - 1)) || f2fs_is_inline(&fcb->ii))
        return FALSE;
    if (f2fs_fcb_bmap(vcb, fcb, off / F2FS_BLKSIZE, &addr, &run) != F2FS_OK || !addr ||
        (ULONGLONG)run * F2FS_BLKSIZE - in_blk < len)
        return FALSE;
    sp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)off;      /* for forward_done (Write has the same layout) */
    IoCopyCurrentIrpStackLocationToNext(irp);
    next = IoGetNextIrpStackLocation(irp);
    next->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)addr * F2FS_BLKSIZE + in_blk;
    next->Parameters.Read.Length = len;
    next->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    if (sp->MajorFunction == IRP_MJ_WRITE)
        next->Flags |= SL_FORCE_DIRECT_WRITE;   /* see f2fs_device_rw_mdl_ex */
    f2fs_io_account(sp->MajorFunction == IRP_MJ_WRITE ? F2FS_IO_WRITE_FORWARDED : F2FS_IO_READ_FORWARDED, len);
    IoSetCompletionRoutine(irp, forward_done, NULL, TRUE, TRUE, TRUE);
    *status = IoCallDriver(vcb->target, irp);
    return TRUE;
}

static NTSTATUS read_noncached(F2FS_VCB *vcb, F2FS_FCB *fcb, PIRP irp, LONGLONG off, ULONG len, BOOLEAN paging,
                               ULONG_PTR *info)
{
    LONGLONG size = fcb->header.FileSize.QuadPart;
    ULONG want = (off + len > size) ? (ULONG)(size - off) : len;
    NTSTATUS status;
    UCHAR *buf;

    buf = f2fs_map_user_buffer(irp, len, IoWriteAccess, &status);
    if (!NT_SUCCESS(status))
        return status;
    status = read_extents(vcb, fcb, off, want, irp->MdlAddress, buf);
    if (!NT_SUCCESS(status))
        return status;
    if (want < len)
        RtlZeroMemory(buf + want, len - want);     /* past EOF (paging I/O reads whole pages) */
    *info = paging ? len : want;
    return STATUS_SUCCESS;
}

static NTSTATUS read_cached(F2FS_FCB *fcb, PFILE_OBJECT fo, PIRP irp, PIO_STACK_LOCATION sp, LONGLONG off,
                            ULONG len, ULONG_PTR *info)
{
    LARGE_INTEGER where;
    NTSTATUS status = STATUS_SUCCESS;

    where.QuadPart = off;
    if (off + len > fcb->header.FileSize.QuadPart)
        len = (ULONG)(fcb->header.FileSize.QuadPart - off);

    ExAcquireResourceSharedLite(&fcb->main_resource, TRUE);
    __try {
        if (!fo->PrivateCacheMap) {
            CcInitializeCacheMap(fo, (PCC_FILE_SIZES)&fcb->header.AllocationSize, FALSE, &g_f2fs.cc_callbacks, fcb);
            CcSetReadAheadGranularity(fo, 64 * 1024);
        }
        if (sp->MinorFunction & IRP_MN_MDL) {
            CcMdlRead(fo, &where, len, &irp->MdlAddress, &irp->IoStatus);
            status = irp->IoStatus.Status;
            *info = irp->IoStatus.Information;
        } else {
            void *buf = f2fs_map_user_buffer(irp, len, IoWriteAccess, &status);
            if (NT_SUCCESS(status)) {
                IO_STATUS_BLOCK iosb;
                CcCopyRead(fo, &where, len, TRUE, buf, &iosb);
                status = iosb.Status;
                *info = iosb.Information;
            }
        }
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        status = GetExceptionCode();
        *info = 0;
    }
    ExReleaseResourceLite(&fcb->main_resource);
    return status;
}

NTSTATUS f2fs_irp_read(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    ULONG len = sp->Parameters.Read.Length;
    LARGE_INTEGER off = sp->Parameters.Read.ByteOffset;
    BOOLEAN paging = (irp->Flags & IRP_PAGING_IO) != 0;
    BOOLEAN nocache = (irp->Flags & IRP_NOCACHE) != 0;
    BOOLEAN sync = IoIsOperationSynchronous(irp);
    ULONG_PTR info = 0;
    NTSTATUS status;

    if (sp->MinorFunction & IRP_MN_COMPLETE) {
        CcMdlReadComplete(fo, irp->MdlAddress);
        irp->MdlAddress = NULL;
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    }
    if (f2fs_is_volume_fcb(fcb)) {
        /* volume reads go straight to the device: same offsets */
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(vcb->target, irp);
    }
    if (f2fs_is_dir(&fcb->ii))
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    if (!len)
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    if (off.LowPart == FILE_USE_FILE_POINTER_POSITION && off.HighPart == -1)
        off = fo->CurrentByteOffset;
    if (f2fs_inode_readable(&fcb->ii) != F2FS_OK)
        return f2fs_complete(irp, STATUS_ACCESS_DENIED, 0);
    if (!paging && !FsRtlCheckLockForReadAccess(&fcb->lock, irp))
        return f2fs_complete(irp, STATUS_FILE_LOCK_CONFLICT, 0);
    if (off.QuadPart >= fcb->header.FileSize.QuadPart)
        return f2fs_complete(irp, STATUS_END_OF_FILE, 0);

    f2fs_io_account(paging ? F2FS_IO_READ_PAGING : nocache ? F2FS_IO_READ_NOCACHE : F2FS_IO_READ_CACHED, len);
    if ((nocache || paging) && off.QuadPart + len <= fcb->header.FileSize.QuadPart &&
        f2fs_forward_noncached(vcb, fcb, irp, (ULONGLONG)off.QuadPart, len, &status))
        return status;
    if (nocache || paging)
        status = read_noncached(vcb, fcb, irp, off.QuadPart, len, paging, &info);
    else
        status = read_cached(fcb, fo, irp, sp, off.QuadPart, len, &info);

    if (NT_SUCCESS(status) && sync && !paging)
        fo->CurrentByteOffset.QuadPart = off.QuadPart + info;
    return f2fs_complete(irp, status, info);
}

/* ---------- Fast I/O ---------- */

static BOOLEAN fast_io_check(PFILE_OBJECT fo, PLARGE_INTEGER off, ULONG len, BOOLEAN wait, ULONG key,
                             BOOLEAN check_for_read, PIO_STATUS_BLOCK iosb, PDEVICE_OBJECT dev)
{
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    LARGE_INTEGER l;

    UNREFERENCED_PARAMETER(wait);
    UNREFERENCED_PARAMETER(iosb);
    UNREFERENCED_PARAMETER(dev);
    if (!check_for_read || !fcb || f2fs_is_volume_fcb(fcb))
        return FALSE;
    l.QuadPart = len;
    return FsRtlFastCheckLockForRead(&fcb->lock, off, &l, key, fo, PsGetCurrentProcess());
}

static BOOLEAN acquire_for_lazy_write(PVOID ctx, BOOLEAN wait)
{
    F2FS_FCB *fcb = (F2FS_FCB *)ctx;
    if (!ExAcquireResourceSharedLite(&fcb->paging_resource, wait))
        return FALSE;
    IoSetTopLevelIrp((PIRP)FSRTL_CACHE_TOP_LEVEL_IRP);
    return TRUE;
}

static void release_from_lazy_write(PVOID ctx)
{
    F2FS_FCB *fcb = (F2FS_FCB *)ctx;
    IoSetTopLevelIrp(NULL);
    ExReleaseResourceLite(&fcb->paging_resource);
}

/*
 * Read-ahead takes no FCB resource. A reader holding main_resource shared inside CcCopyRead may wait for
 * a page the read-ahead worker is bringing in; if the worker also had to queue for main_resource behind
 * an exclusive waiter, all three would deadlock. Nothing on a read-only volume changes file sizes or
 * data, so there is nothing to serialize against.
 */
static BOOLEAN acquire_for_read_ahead(PVOID ctx, BOOLEAN wait)
{
    UNREFERENCED_PARAMETER(ctx);
    UNREFERENCED_PARAMETER(wait);
    IoSetTopLevelIrp((PIRP)FSRTL_CACHE_TOP_LEVEL_IRP);
    return TRUE;
}

static void release_from_read_ahead(PVOID ctx)
{
    UNREFERENCED_PARAMETER(ctx);
    IoSetTopLevelIrp(NULL);
}

/*
 * Section creation, cache flushes and modified-page writes would by default acquire header.Resource
 * (main_resource) exclusive: a mapping opened by another process (an antivirus scan, for example) then
 * blocks behind every cached reader and, through read-ahead, can deadlock with them. Take only the
 * paging resource shared; the file can never change.
 */
static void acquire_for_section(PFILE_OBJECT fo)
{
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    KeEnterCriticalRegion();
    ExAcquireResourceSharedLite(&fcb->paging_resource, TRUE);
}

static void release_for_section(PFILE_OBJECT fo)
{
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    ExReleaseResourceLite(&fcb->paging_resource);
    KeLeaveCriticalRegion();
}

static NTSTATUS acquire_for_cc_flush(PFILE_OBJECT fo, PDEVICE_OBJECT dev)
{
    UNREFERENCED_PARAMETER(dev);
    acquire_for_section(fo);
    return STATUS_SUCCESS;
}

static NTSTATUS release_for_cc_flush(PFILE_OBJECT fo, PDEVICE_OBJECT dev)
{
    UNREFERENCED_PARAMETER(dev);
    release_for_section(fo);
    return STATUS_SUCCESS;
}

static NTSTATUS acquire_for_mod_write(PFILE_OBJECT fo, PLARGE_INTEGER end, struct _ERESOURCE **res,
                                      PDEVICE_OBJECT dev)
{
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;

    UNREFERENCED_PARAMETER(end);
    UNREFERENCED_PARAMETER(dev);
    if (!ExAcquireResourceSharedLite(&fcb->paging_resource, FALSE))
        return STATUS_CANT_WAIT;
    *res = &fcb->paging_resource;
    return STATUS_SUCCESS;
}

void f2fs_fast_io_init(void)
{
    FAST_IO_DISPATCH *f = &g_f2fs.fast_io;
    CACHE_MANAGER_CALLBACKS *c = &g_f2fs.cc_callbacks;

    RtlZeroMemory(f, sizeof(*f));
    f->SizeOfFastIoDispatch = sizeof(*f);
    f->FastIoCheckIfPossible = fast_io_check;
    f->FastIoRead = FsRtlCopyRead;
    f->MdlRead = FsRtlMdlReadDev;
    f->MdlReadComplete = FsRtlMdlReadCompleteDev;
    f->AcquireFileForNtCreateSection = acquire_for_section;
    f->ReleaseFileForNtCreateSection = release_for_section;
    f->AcquireForCcFlush = acquire_for_cc_flush;
    f->ReleaseForCcFlush = release_for_cc_flush;
    f->AcquireForModWrite = acquire_for_mod_write;

    c->AcquireForLazyWrite = acquire_for_lazy_write;
    c->ReleaseFromLazyWrite = release_from_lazy_write;
    c->AcquireForReadAhead = acquire_for_read_ahead;
    c->ReleaseFromReadAhead = release_from_read_ahead;
}
