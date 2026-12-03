// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_QUERY_INFORMATION / SET_INFORMATION / QUERY_VOLUME_INFORMATION / LOCK_CONTROL and the LX
 * reparse points that represent symlinks and special inodes (same format as WSL on NTFS:
 * IO_REPARSE_TAG_LX_SYMLINK with a version 2 header followed by the UTF-8 target).
 */
#include "f2fs_drv.h"

#define LX_SYMLINK_VERSION 2

/* ---------- reparse points ---------- */

static NTSTATUS reparse_payload(F2FS_FCB *fcb, UCHAR **data, ULONG *len)
{
    *data = NULL;
    *len = 0;
    if (fcb->reparse_tag != IO_REPARSE_TAG_LX_SYMLINK)
        return STATUS_SUCCESS;                      /* fifo/char/block/socket: no data */
    if (fcb->ii.size > 4096)
        return STATUS_IO_REPARSE_DATA_INVALID;
    {
        ULONG n = sizeof(ULONG) + (ULONG)fcb->ii.size;
        UCHAR *p = f2fs_alloc(n);
        f2fs_u32 done = 0;
        int err;
        if (!p)
            return STATUS_INSUFFICIENT_RESOURCES;
        *(ULONG *)p = LX_SYMLINK_VERSION;
        err = f2fs_read(&fcb->vcb->vol, &fcb->ii, 0, p + sizeof(ULONG), (f2fs_u32)fcb->ii.size, &done);
        if (err || done != fcb->ii.size) {
            f2fs_free(p);
            return err ? f2fs_status(err) : STATUS_FILE_CORRUPT_ERROR;
        }
        *data = p;
        *len = n;
    }
    return STATUS_SUCCESS;
}

NTSTATUS f2fs_get_reparse_point(F2FS_FCB *fcb, void *out, ULONG out_len, ULONG_PTR *written)
{
    const ULONG header = FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer);
    REPARSE_DATA_BUFFER *rp = (REPARSE_DATA_BUFFER *)out;
    UCHAR *data;
    ULONG len;
    NTSTATUS status;

    *written = 0;
    if (!fcb->reparse_tag)
        return STATUS_NOT_A_REPARSE_POINT;
    if (out_len < header)
        return STATUS_BUFFER_TOO_SMALL;
    status = reparse_payload(fcb, &data, &len);
    if (!NT_SUCCESS(status))
        return status;
    rp->ReparseTag = fcb->reparse_tag;
    rp->ReparseDataLength = (USHORT)len;
    rp->Reserved = 0;
    if (out_len < header + len) {
        RtlCopyMemory(rp->GenericReparseBuffer.DataBuffer, data, out_len - header);
        *written = out_len;
        status = STATUS_BUFFER_OVERFLOW;
    } else {
        RtlCopyMemory(rp->GenericReparseBuffer.DataBuffer, data, len);
        *written = header + len;
    }
    f2fs_free(data);
    return status;
}

NTSTATUS f2fs_build_reparse_buffer(F2FS_FCB *fcb, PREPARSE_DATA_BUFFER *out)
{
    const ULONG header = FIELD_OFFSET(REPARSE_DATA_BUFFER, GenericReparseBuffer.DataBuffer);
    REPARSE_DATA_BUFFER *rp;
    UCHAR *data;
    ULONG len;
    NTSTATUS status = reparse_payload(fcb, &data, &len);

    if (!NT_SUCCESS(status))
        return status;
    /* freed by the I/O manager */
    rp = ExAllocatePool2(POOL_FLAG_NON_PAGED, header + len, F2FS_POOL_TAG);
    if (!rp) {
        f2fs_free(data);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    rp->ReparseTag = fcb->reparse_tag;
    rp->ReparseDataLength = (USHORT)len;
    rp->Reserved = 0;
    if (len)
        RtlCopyMemory(rp->GenericReparseBuffer.DataBuffer, data, len);
    f2fs_free(data);
    *out = rp;
    return STATUS_SUCCESS;
}

/* ---------- file information ---------- */

static void fill_basic(F2FS_FCB *fcb, FILE_BASIC_INFORMATION *b)
{
    const struct f2fs_inode_info *ii = &fcb->ii;
    b->CreationTime.QuadPart = f2fs_nt_time(ii->crtime, ii->crtime_nsec);
    b->LastAccessTime.QuadPart = f2fs_nt_time(ii->atime, ii->atime_nsec);
    b->LastWriteTime.QuadPart = f2fs_nt_time(ii->mtime, ii->mtime_nsec);
    b->ChangeTime.QuadPart = f2fs_nt_time(ii->ctime, ii->ctime_nsec);
    b->FileAttributes = fcb->attributes ? fcb->attributes : FILE_ATTRIBUTE_NORMAL;
}

static void fill_standard(F2FS_FCB *fcb, FILE_STANDARD_INFORMATION *s)
{
    BOOLEAN dir = f2fs_is_dir(&fcb->ii);
    s->AllocationSize.QuadPart = dir ? 0 : (LONGLONG)fcb->ii.blocks * 512;
    s->EndOfFile = fcb->header.FileSize;
    s->NumberOfLinks = dir ? 1 : fcb->ii.links;
    s->DeletePending = FALSE;
    s->Directory = dir;
}

/* FILE_NAME_INFORMATION into a buffer of len bytes; returns bytes written */
static ULONG fill_name(F2FS_CCB *ccb, FILE_NAME_INFORMATION *n, ULONG len, NTSTATUS *status)
{
    ULONG room = len - FIELD_OFFSET(FILE_NAME_INFORMATION, FileName);
    ULONG copy = ccb->path.Length;

    n->FileNameLength = ccb->path.Length;
    if (copy > room) {
        copy = room;
        *status = STATUS_BUFFER_OVERFLOW;
    }
    RtlCopyMemory(n->FileName, ccb->path.Buffer, copy);
    return FIELD_OFFSET(FILE_NAME_INFORMATION, FileName) + copy;
}

NTSTATUS f2fs_query_information(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    F2FS_CCB *ccb = (F2FS_CCB *)fo->FsContext2;
    ULONG len = sp->Parameters.QueryFile.Length;
    UCHAR *buf = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

#define NEED(sz) do { if (len < (sz)) return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0); } while (0)

    if (f2fs_is_volume_fcb(fcb)) {
        /* volume opens: only what format/chkdsk-style tools ask for */
        switch (sp->Parameters.QueryFile.FileInformationClass) {
        case FileStandardInformation: {
            FILE_STANDARD_INFORMATION *s = (FILE_STANDARD_INFORMATION *)buf;
            NEED(sizeof(*s));
            RtlZeroMemory(s, sizeof(*s));
            s->EndOfFile.QuadPart = s->AllocationSize.QuadPart = (LONGLONG)vcb->device_bytes;
            s->NumberOfLinks = 1;
            return f2fs_complete(irp, STATUS_SUCCESS, sizeof(*s));
        }
        case FilePositionInformation:
            NEED(sizeof(FILE_POSITION_INFORMATION));
            ((FILE_POSITION_INFORMATION *)buf)->CurrentByteOffset = fo->CurrentByteOffset;
            return f2fs_complete(irp, STATUS_SUCCESS, sizeof(FILE_POSITION_INFORMATION));
        default:
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        }
    }

    switch (sp->Parameters.QueryFile.FileInformationClass) {
    case FileBasicInformation:
        NEED(sizeof(FILE_BASIC_INFORMATION));
        fill_basic(fcb, (FILE_BASIC_INFORMATION *)buf);
        info = sizeof(FILE_BASIC_INFORMATION);
        break;
    case FileStandardInformation:
        NEED(sizeof(FILE_STANDARD_INFORMATION));
        fill_standard(fcb, (FILE_STANDARD_INFORMATION *)buf);
        info = sizeof(FILE_STANDARD_INFORMATION);
        break;
    case FileStandardLinkInformation: {
        FILE_STANDARD_LINK_INFORMATION *l = (FILE_STANDARD_LINK_INFORMATION *)buf;
        NEED(sizeof(*l));
        l->NumberOfAccessibleLinks = l->TotalNumberOfLinks = fcb->ii.links ? fcb->ii.links : 1;
        l->DeletePending = FALSE;
        l->Directory = f2fs_is_dir(&fcb->ii) ? TRUE : FALSE;
        info = sizeof(*l);
        break;
    }
    case FileInternalInformation:
        NEED(sizeof(FILE_INTERNAL_INFORMATION));
        ((FILE_INTERNAL_INFORMATION *)buf)->IndexNumber.QuadPart = fcb->ii.ino;
        info = sizeof(FILE_INTERNAL_INFORMATION);
        break;
    case FileEaInformation:
        NEED(sizeof(FILE_EA_INFORMATION));
        ((FILE_EA_INFORMATION *)buf)->EaSize = 0;
        info = sizeof(FILE_EA_INFORMATION);
        break;
    case FilePositionInformation:
        NEED(sizeof(FILE_POSITION_INFORMATION));
        ((FILE_POSITION_INFORMATION *)buf)->CurrentByteOffset = fo->CurrentByteOffset;
        info = sizeof(FILE_POSITION_INFORMATION);
        break;
    case FileNameInformation:
    case FileNormalizedNameInformation:
        NEED(FIELD_OFFSET(FILE_NAME_INFORMATION, FileName));
        info = fill_name(ccb, (FILE_NAME_INFORMATION *)buf, len, &status);
        break;
    case FileAllInformation: {
        FILE_ALL_INFORMATION *a = (FILE_ALL_INFORMATION *)buf;
        NEED(FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation.FileName));
        RtlZeroMemory(a, FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation));
        fill_basic(fcb, &a->BasicInformation);
        fill_standard(fcb, &a->StandardInformation);
        a->InternalInformation.IndexNumber.QuadPart = fcb->ii.ino;
        a->PositionInformation.CurrentByteOffset = fo->CurrentByteOffset;
        /* Access, Mode and Alignment are filled in by the I/O manager */
        info = FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation) +
               fill_name(ccb, &a->NameInformation, len - FIELD_OFFSET(FILE_ALL_INFORMATION, NameInformation), &status);
        break;
    }
    case FileNetworkOpenInformation: {
        FILE_NETWORK_OPEN_INFORMATION *n = (FILE_NETWORK_OPEN_INFORMATION *)buf;
        FILE_BASIC_INFORMATION b;
        FILE_STANDARD_INFORMATION s;
        NEED(sizeof(*n));
        fill_basic(fcb, &b);
        fill_standard(fcb, &s);
        n->CreationTime = b.CreationTime;
        n->LastAccessTime = b.LastAccessTime;
        n->LastWriteTime = b.LastWriteTime;
        n->ChangeTime = b.ChangeTime;
        n->AllocationSize = s.AllocationSize;
        n->EndOfFile = s.EndOfFile;
        n->FileAttributes = b.FileAttributes;
        info = sizeof(*n);
        break;
    }
    case FileAttributeTagInformation: {
        FILE_ATTRIBUTE_TAG_INFORMATION *t = (FILE_ATTRIBUTE_TAG_INFORMATION *)buf;
        NEED(sizeof(*t));
        t->FileAttributes = fcb->attributes ? fcb->attributes : FILE_ATTRIBUTE_NORMAL;
        t->ReparseTag = fcb->reparse_tag;
        info = sizeof(*t);
        break;
    }
    case FileStreamInformation: {
        static const WCHAR data_name[] = L"::$DATA";
        FILE_STREAM_INFORMATION *s = (FILE_STREAM_INFORMATION *)buf;
        ULONG name_len = sizeof(data_name) - sizeof(WCHAR);
        if (f2fs_is_dir(&fcb->ii) || !f2fs_is_reg(&fcb->ii)) {
            info = 0;
            break;
        }
        NEED(FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + name_len);
        s->NextEntryOffset = 0;
        s->StreamNameLength = name_len;
        s->StreamSize = fcb->header.FileSize;
        s->StreamAllocationSize.QuadPart = (LONGLONG)fcb->ii.blocks * 512;
        RtlCopyMemory(s->StreamName, data_name, name_len);
        info = FIELD_OFFSET(FILE_STREAM_INFORMATION, StreamName) + name_len;
        break;
    }
    case FileIdInformation: {
        FILE_ID_INFORMATION *id = (FILE_ID_INFORMATION *)buf;
        NEED(sizeof(*id));
        RtlZeroMemory(id, sizeof(*id));
        id->VolumeSerialNumber = vcb->serial;
        RtlCopyMemory(&id->FileId, &fcb->ii.ino, sizeof(fcb->ii.ino));
        info = sizeof(*id);
        break;
    }
    case FileCaseSensitiveInformation:
        NEED(sizeof(FILE_CASE_SENSITIVE_INFORMATION));
        ((FILE_CASE_SENSITIVE_INFORMATION *)buf)->Flags = 0;
        info = sizeof(FILE_CASE_SENSITIVE_INFORMATION);
        break;
    default:
        F2LOG("unsupported query information class %d", (int)sp->Parameters.QueryFile.FileInformationClass);
        status = STATUS_INVALID_PARAMETER;
        break;
    }
#undef NEED
    return f2fs_complete(irp, status, info);
}

/*
 * Set information. Only the file position really changes. On files open for in-place writes, requests
 * that would leave the file as it is succeed without touching the disk (timestamps are not stored,
 * sizes must stay); everything else is write-protected.
 */
NTSTATUS f2fs_set_information(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    FILE_INFORMATION_CLASS cls = sp->Parameters.SetFile.FileInformationClass;
    void *buf = irp->AssociatedIrp.SystemBuffer;
    ULONG len = sp->Parameters.SetFile.Length;
    NTSTATUS status = STATUS_MEDIA_WRITE_PROTECTED;

    if (cls == FilePositionInformation) {
        FILE_POSITION_INFORMATION *p = (FILE_POSITION_INFORMATION *)buf;
        if (len < sizeof(*p))
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        fo->CurrentByteOffset = p->CurrentByteOffset;
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    }
    if (!f2fs_fcb_writable(vcb, fcb)) {
        F2LOG("ino %u: set information class %d refused", fcb->ii.ino, (int)cls);
        return f2fs_complete(irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    }
    switch (cls) {
    case FileBasicInformation:
        /* timestamps and attributes are not written; accept so that copy tools and vhdmp go on */
        status = len < sizeof(FILE_BASIC_INFORMATION) ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
        break;
    case FileEndOfFileInformation:
        if (len < sizeof(FILE_END_OF_FILE_INFORMATION))
            status = STATUS_INVALID_PARAMETER;
        else
            status = ((FILE_END_OF_FILE_INFORMATION *)buf)->EndOfFile.QuadPart == fcb->header.FileSize.QuadPart
                         ? STATUS_SUCCESS : STATUS_DISK_FULL;
        break;
    case FileAllocationInformation:
        if (len < sizeof(FILE_ALLOCATION_INFORMATION))
            status = STATUS_INVALID_PARAMETER;
        else
            status = ((FILE_ALLOCATION_INFORMATION *)buf)->AllocationSize.QuadPart <=
                     fcb->header.AllocationSize.QuadPart ? STATUS_SUCCESS : STATUS_DISK_FULL;
        break;
    case FileValidDataLengthInformation:
        if (len < sizeof(FILE_VALID_DATA_LENGTH_INFORMATION))
            status = STATUS_INVALID_PARAMETER;
        else
            status = ((FILE_VALID_DATA_LENGTH_INFORMATION *)buf)->ValidDataLength.QuadPart <=
                     fcb->header.FileSize.QuadPart ? STATUS_SUCCESS : STATUS_DISK_FULL;
        break;
    default:
        break;
    }
    if (!NT_SUCCESS(status) || g_f2fs.trace)
        F2LOG("ino %u: set information class %d (%lld) -> %#x", fcb->ii.ino, (int)cls,
              len >= sizeof(LONGLONG) && cls != FileBasicInformation ? *(LONGLONG *)buf : 0LL, status);
    return f2fs_complete(irp, status, 0);
}

/* ---------- volume information ---------- */

NTSTATUS f2fs_query_volume_information(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    ULONG len = sp->Parameters.QueryVolume.Length;
    UCHAR *buf = irp->AssociatedIrp.SystemBuffer;
    ULONG spau = F2FS_BLKSIZE / vcb->sector_size;
    ULONGLONG total = vcb->vol.user_block_count;
    ULONGLONG used = vcb->vol.valid_block_count;
    ULONGLONG avail = total > used ? total - used : 0;
    NTSTATUS status = STATUS_SUCCESS;
    ULONG_PTR info = 0;

    switch (sp->Parameters.QueryVolume.FsInformationClass) {
    case FileFsVolumeInformation: {
        FILE_FS_VOLUME_INFORMATION *v = (FILE_FS_VOLUME_INFORMATION *)buf;
        ULONG fixed = FIELD_OFFSET(FILE_FS_VOLUME_INFORMATION, VolumeLabel), label = vcb->vpb->VolumeLabelLength;
        if (len < fixed)
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(v, fixed);
        v->VolumeSerialNumber = vcb->serial;
        v->VolumeLabelLength = label;
        if (fixed + label > len) {
            label = len - fixed;
            status = STATUS_BUFFER_OVERFLOW;
        }
        RtlCopyMemory(v->VolumeLabel, vcb->vpb->VolumeLabel, label);
        info = fixed + label;
        break;
    }
    case FileFsSizeInformation: {
        FILE_FS_SIZE_INFORMATION *s = (FILE_FS_SIZE_INFORMATION *)buf;
        if (len < sizeof(*s))
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        s->TotalAllocationUnits.QuadPart = (LONGLONG)total;
        s->AvailableAllocationUnits.QuadPart = (LONGLONG)avail;
        s->SectorsPerAllocationUnit = spau;
        s->BytesPerSector = vcb->sector_size;
        info = sizeof(*s);
        break;
    }
    case FileFsFullSizeInformation: {
        FILE_FS_FULL_SIZE_INFORMATION *s = (FILE_FS_FULL_SIZE_INFORMATION *)buf;
        if (len < sizeof(*s))
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        s->TotalAllocationUnits.QuadPart = (LONGLONG)total;
        s->CallerAvailableAllocationUnits.QuadPart = (LONGLONG)avail;
        s->ActualAvailableAllocationUnits.QuadPart = (LONGLONG)avail;
        s->SectorsPerAllocationUnit = spau;
        s->BytesPerSector = vcb->sector_size;
        info = sizeof(*s);
        break;
    }
    case FileFsDeviceInformation: {
        FILE_FS_DEVICE_INFORMATION *d = (FILE_FS_DEVICE_INFORMATION *)buf;
        if (len < sizeof(*d))
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        d->DeviceType = FILE_DEVICE_DISK;
        d->Characteristics = vcb->real_device->Characteristics | FILE_READ_ONLY_DEVICE;
        info = sizeof(*d);
        break;
    }
    case FileFsAttributeInformation: {
        static const WCHAR fs_name[] = L"F2FS";
        FILE_FS_ATTRIBUTE_INFORMATION *a = (FILE_FS_ATTRIBUTE_INFORMATION *)buf;
        ULONG fixed = FIELD_OFFSET(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
        ULONG name = sizeof(fs_name) - sizeof(WCHAR);
        if (len < fixed)
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        a->FileSystemAttributes = FILE_CASE_SENSITIVE_SEARCH | FILE_CASE_PRESERVED_NAMES | FILE_UNICODE_ON_DISK |
                                  FILE_SUPPORTS_REPARSE_POINTS | FILE_SUPPORTS_HARD_LINKS;
        if (vcb->write_policy == F2FS_WRITE_NONE)
            a->FileSystemAttributes |= FILE_READ_ONLY_VOLUME;
        a->MaximumComponentNameLength = F2FS_NAME_LEN;
        a->FileSystemNameLength = name;
        if (fixed + name > len) {
            name = len - fixed;
            status = STATUS_BUFFER_OVERFLOW;
        }
        RtlCopyMemory(a->FileSystemName, fs_name, name);
        info = fixed + name;
        break;
    }
    case FileFsSectorSizeInformation: {
        FILE_FS_SECTOR_SIZE_INFORMATION *s = (FILE_FS_SECTOR_SIZE_INFORMATION *)buf;
        if (len < sizeof(*s))
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(s, sizeof(*s));
        s->LogicalBytesPerSector = vcb->sector_size;
        s->PhysicalBytesPerSectorForAtomicity = vcb->sector_size;
        s->PhysicalBytesPerSectorForPerformance = vcb->sector_size;
        s->FileSystemEffectivePhysicalBytesPerSectorForAtomicity = vcb->sector_size;
        s->Flags = SSINFO_FLAGS_ALIGNED_DEVICE | SSINFO_FLAGS_PARTITION_ALIGNED_ON_DEVICE;
        info = sizeof(*s);
        break;
    }
    default:
        status = STATUS_INVALID_PARAMETER;
        break;
    }
    return f2fs_complete(irp, status, info);
}

NTSTATUS f2fs_lock_control(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    F2FS_FCB *fcb = (F2FS_FCB *)sp->FileObject->FsContext;

    UNREFERENCED_PARAMETER(vcb);
    if (f2fs_is_volume_fcb(fcb) || !f2fs_is_reg(&fcb->ii))
        return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
    return FsRtlProcessFileLock(&fcb->lock, irp, NULL);   /* completes the IRP */
}
