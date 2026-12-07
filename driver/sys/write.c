// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_WRITE and IRP_MJ_FLUSH_BUFFERS: in-place overwrite of already allocated blocks.
 *
 * This is the only kind of write the driver does, meant for a preallocated (pinned) VHDX: a write must
 * lie inside i_size and every block it touches must have a real address. Nothing else on disk changes
 * (no inode, node, NAT, SIT or checkpoint update; the mtime stays). f2fs itself rewrites data in place
 * this way (IPU), so the volume stays consistent for Linux. Whether a volume accepts writes at all is
 * decided at mount time (InPlaceWrite policy and a clean checkpoint, see fsctl.c).
 */
#include "f2fs_drv.h"

BOOLEAN f2fs_fcb_writable(const F2FS_VCB *vcb, const F2FS_FCB *fcb)
{
    const struct f2fs_inode_info *ii = &fcb->ii;

    if (vcb->write_policy == F2FS_WRITE_NONE || f2fs_is_volume_fcb(fcb))
        return FALSE;
    if (!f2fs_is_reg(ii) || f2fs_is_inline(ii) || f2fs_inode_readable(ii) != F2FS_OK)
        return FALSE;
    if (ii->advise & FADVISE_VERITY_BIT)
        return FALSE;
    if (vcb->write_policy == F2FS_WRITE_PINNED && !(ii->inline_flags & F2FS_PIN_FILE))
        return FALSE;
    return TRUE;
}

/* Every block of [off, off + len) must be mapped to a real address (no hole, no NEW_ADDR) */
static NTSTATUS check_allocated(F2FS_VCB *vcb, F2FS_FCB *fcb, ULONGLONG off, ULONG len)
{
    ULONGLONG blk = off / F2FS_BLKSIZE, last = (off + len - 1) / F2FS_BLKSIZE;

    while (blk <= last) {
        f2fs_u32 addr = 0, run = 0;
        int err = f2fs_fcb_bmap(vcb, fcb, blk, &addr, &run);
        if (err)
            return f2fs_status(err);
        if (!addr) {
            F2LOG("ino %u: write to unallocated block %llu refused", fcb->ii.ino, blk);
            return STATUS_MEDIA_WRITE_PROTECTED;
        }
        blk += run;
    }
    return STATUS_SUCCESS;
}

/* Write [off, off + len) from mdl (sector aligned) to the blocks the file already owns */
static NTSTATUS write_extents(F2FS_VCB *vcb, F2FS_FCB *fcb, ULONGLONG off, ULONG len, PMDL mdl)
{
    ULONG pos = 0;

    while (pos < len) {
        ULONGLONG at = off + pos;
        ULONG in_blk = (ULONG)(at % F2FS_BLKSIZE), bytes;
        f2fs_u32 addr = 0, run = 0;
        NTSTATUS status;
        int err = f2fs_fcb_bmap(vcb, fcb, at / F2FS_BLKSIZE, &addr, &run);

        if (err)
            return f2fs_status(err);
        if (!addr)
            return STATUS_MEDIA_WRITE_PROTECTED;     /* checked before; the mapping cannot change */
        bytes = (ULONG)min((ULONGLONG)len - pos, (ULONGLONG)run * F2FS_BLKSIZE - in_blk);
        status = f2fs_device_rw_mdl(vcb->target, IRP_MJ_WRITE, (ULONGLONG)addr * F2FS_BLKSIZE + in_blk, mdl,
                                    pos, bytes);
        if (!NT_SUCCESS(status)) {
            F2LOG("ino %u device write of block %u+%lu bytes failed %#x", fcb->ii.ino, addr, bytes, status);
            return status;
        }
        pos += bytes;
    }
    return STATUS_SUCCESS;
}

/* *forwarded: the IRP went down to the device and must not be completed here (the result is its status) */
static NTSTATUS write_noncached(F2FS_VCB *vcb, F2FS_FCB *fcb, PIRP irp, ULONGLONG off, ULONG len, BOOLEAN paging,
                                BOOLEAN *forwarded)
{
    NTSTATUS status;

    if (!paging && ((off | len) & (vcb->sector_size - 1)))
        return STATUS_INVALID_PARAMETER;
    if (!paging && fcb->section.DataSectionObject) {
        /* keep the cache coherent with what goes to disk underneath it */
        LARGE_INTEGER where;
        IO_STATUS_BLOCK iosb;
        where.QuadPart = (LONGLONG)off;
        CcFlushCache(&fcb->section, &where, len, &iosb);
        CcPurgeCacheSection(&fcb->section, &where, len, FALSE);
    }
    if (f2fs_forward_noncached(vcb, fcb, irp, off, len, &status)) {
        *forwarded = TRUE;
        return status;
    }
    f2fs_map_user_buffer(irp, len, IoReadAccess, &status);      /* makes sure irp->MdlAddress exists */
    if (!NT_SUCCESS(status))
        return status;
    return write_extents(vcb, fcb, off, len, irp->MdlAddress);
}

static NTSTATUS write_cached(F2FS_FCB *fcb, PFILE_OBJECT fo, PIRP irp, PIO_STACK_LOCATION sp, ULONGLONG off,
                             ULONG len, BOOLEAN write_through)
{
    LARGE_INTEGER where;
    NTSTATUS status = STATUS_SUCCESS;

    where.QuadPart = (LONGLONG)off;
    ExAcquireResourceSharedLite(&fcb->main_resource, TRUE);
    __try {
        if (!fo->PrivateCacheMap) {
            CcInitializeCacheMap(fo, (PCC_FILE_SIZES)&fcb->header.AllocationSize, FALSE, &g_f2fs.cc_callbacks, fcb);
            CcSetReadAheadGranularity(fo, 64 * 1024);
        }
        if (sp->MinorFunction & IRP_MN_MDL) {
            CcPrepareMdlWrite(fo, &where, len, &irp->MdlAddress, &irp->IoStatus);
            status = irp->IoStatus.Status;
        } else {
            void *buf = f2fs_map_user_buffer(irp, len, IoReadAccess, &status);
            if (NT_SUCCESS(status)) {
                CcCopyWrite(fo, &where, len, TRUE, buf);
                if (write_through) {
                    IO_STATUS_BLOCK iosb;
                    CcFlushCache(fo->SectionObjectPointer, &where, len, &iosb);
                    status = iosb.Status;
                }
            }
        }
    } __except (FsRtlIsNtstatusExpected(GetExceptionCode()) ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        status = GetExceptionCode();
    }
    ExReleaseResourceLite(&fcb->main_resource);
    return status;
}

NTSTATUS f2fs_irp_write(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    ULONG len = sp->Parameters.Write.Length;
    LARGE_INTEGER off = sp->Parameters.Write.ByteOffset;
    BOOLEAN paging = (irp->Flags & IRP_PAGING_IO) != 0;
    BOOLEAN nocache = (irp->Flags & IRP_NOCACHE) != 0;
    BOOLEAN sync = IoIsOperationSynchronous(irp);
    BOOLEAN write_through = (fo->Flags & FO_WRITE_THROUGH) || (sp->Flags & SL_WRITE_THROUGH);
    LONGLONG size = fcb->header.FileSize.QuadPart;
    NTSTATUS status;

    if (sp->MinorFunction & IRP_MN_COMPLETE) {
        CcMdlWriteComplete(fo, &off, irp->MdlAddress);
        irp->MdlAddress = NULL;
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    }
    if (!f2fs_fcb_writable(vcb, fcb) || (vcb->flags & VCB_DISMOUNTED))
        return f2fs_complete(irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    if (!len)
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    if (off.LowPart == FILE_WRITE_TO_END_OF_FILE && off.HighPart == -1)
        return f2fs_complete(irp, STATUS_DISK_FULL, 0);          /* appending would grow the file */
    if (off.LowPart == FILE_USE_FILE_POINTER_POSITION && off.HighPart == -1)
        off = fo->CurrentByteOffset;
    if (off.QuadPart < 0)
        return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);

    if (paging) {
        /* the last page may reach past i_size; the block behind it is the file's own */
        LONGLONG limit = (size + F2FS_BLKSIZE - 1) & ~(LONGLONG)(F2FS_BLKSIZE - 1);
        if (off.QuadPart >= limit)
            return f2fs_complete(irp, STATUS_SUCCESS, 0);
        if (off.QuadPart + len > limit)
            len = (ULONG)(limit - off.QuadPart);
    } else {
        if (off.QuadPart + len > size)
            return f2fs_complete(irp, STATUS_DISK_FULL, 0);      /* the file size never changes */
        if (!FsRtlCheckLockForWriteAccess(&fcb->lock, irp))
            return f2fs_complete(irp, STATUS_FILE_LOCK_CONFLICT, 0);
    }

    /* refuse before anything is cached: a dirty page over a hole could never be written back */
    f2fs_io_account(paging ? F2FS_IO_WRITE_PAGING : nocache ? F2FS_IO_WRITE_NOCACHE : F2FS_IO_WRITE_CACHED, len);
    status = check_allocated(vcb, fcb, (ULONGLONG)off.QuadPart, len);
    if (NT_SUCCESS(status)) {
        if (nocache || paging) {
            BOOLEAN forwarded = FALSE;
            status = write_noncached(vcb, fcb, irp, (ULONGLONG)off.QuadPart, len, paging, &forwarded);
            if (forwarded)
                return status;
        } else {
            status = write_cached(fcb, fo, irp, sp, (ULONGLONG)off.QuadPart, len, write_through);
        }
    }
    if (NT_SUCCESS(status) && (sp->MinorFunction & IRP_MN_MDL))
        return f2fs_complete(irp, status, irp->IoStatus.Information);
    if (NT_SUCCESS(status) && sync && !paging)
        fo->CurrentByteOffset.QuadPart = off.QuadPart + len;
    return f2fs_complete(irp, status, NT_SUCCESS(status) ? len : 0);
}

NTSTATUS f2fs_flush_buffers(F2FS_VCB *vcb, PIRP irp)
{
    PFILE_OBJECT fo = IoGetCurrentIrpStackLocation(irp)->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    NTSTATUS status = STATUS_SUCCESS;

    if (vcb->write_policy == F2FS_WRITE_NONE)
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    if (f2fs_is_volume_fcb(fcb)) {
        f2fs_vcb_flush(vcb, FALSE);
    } else if (fcb->section.DataSectionObject) {
        IO_STATUS_BLOCK iosb;
        CcFlushCache(&fcb->section, NULL, 0, &iosb);
        status = iosb.Status;
    }
    if (NT_SUCCESS(status))
        status = f2fs_device_flush(vcb->target);
    if (status == STATUS_INVALID_DEVICE_REQUEST)
        status = STATUS_SUCCESS;          /* a device without a write cache */
    return f2fs_complete(irp, status, 0);
}
