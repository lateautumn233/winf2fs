// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_CREATE, IRP_MJ_CLEANUP, IRP_MJ_CLOSE on a mounted volume.
 * Nothing is ever created, overwritten or deleted: those fail with STATUS_MEDIA_WRITE_PROTECTED. Write
 * access is granted only on files that accept in-place writes (f2fs_fcb_writable, see write.c); the
 * operations themselves then decide (data writes in place, no size or metadata changes). Symlinks and other special inodes are reparse points
 * (IO_REPARSE_TAG_LX_*): opening one without FILE_OPEN_REPARSE_POINT returns STATUS_REPARSE.
 */
#include "f2fs_drv.h"

#define WRITE_ACCESS (FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | DELETE | \
                      WRITE_DAC | WRITE_OWNER | FILE_DELETE_CHILD)

/*
 * Grant what was asked (write rights were refused already unless the file is writable);
 * MAXIMUM_ALLOWED becomes read + execute, plus write on writable files
 */
static ACCESS_MASK grant_access(PACCESS_STATE state, ACCESS_MASK desired, BOOLEAN writable)
{
    if (desired & MAXIMUM_ALLOWED)
        desired = (desired & ~(MAXIMUM_ALLOWED | WRITE_ACCESS)) | FILE_GENERIC_READ | FILE_GENERIC_EXECUTE |
                  (writable ? FILE_GENERIC_WRITE : 0);
    state->PreviouslyGrantedAccess |= desired;
    state->RemainingDesiredAccess = 0;
    return state->PreviouslyGrantedAccess;
}

static NTSTATUS open_volume(F2FS_VCB *vcb, PIRP irp, PIO_STACK_LOCATION sp, ACCESS_MASK desired)
{
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = &vcb->volume_fcb;
    UNICODE_STRING empty = { 0, 0, NULL };
    F2FS_CCB *ccb;
    ACCESS_MASK granted;
    NTSTATUS status;

    if (desired & (FILE_WRITE_DATA | FILE_APPEND_DATA))
        return STATUS_MEDIA_WRITE_PROTECTED;
    granted = grant_access(sp->Parameters.Create.SecurityContext->AccessState, desired, FALSE);
    if (fcb->handles == 0) {
        IoSetShareAccess(granted, sp->Parameters.Create.ShareAccess, fo, &fcb->share);
    } else {
        status = IoCheckShareAccess(granted, sp->Parameters.Create.ShareAccess, fo, &fcb->share, TRUE);
        if (!NT_SUCCESS(status))
            return status;
    }
    ccb = f2fs_ccb_alloc(&empty);
    if (!ccb) {
        IoRemoveShareAccess(fo, &fcb->share);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    fo->FsContext = fcb;
    fo->FsContext2 = ccb;
    fo->SectionObjectPointer = &fcb->section;
    fo->Vpb = vcb->vpb;
    fo->Flags |= FO_NO_INTERMEDIATE_BUFFERING;
    InterlockedIncrement(&fcb->handles);
    InterlockedIncrement(&vcb->open_handles);
    InterlockedIncrement(&vcb->open_files);
    irp->IoStatus.Information = FILE_OPENED;
    return STATUS_SUCCESS;
}

/* Build the absolute path of the open from the related file object and the file name */
static NTSTATUS build_path(PFILE_OBJECT fo, UNICODE_STRING *out)
{
    PFILE_OBJECT rel = fo->RelatedFileObject;
    UNICODE_STRING name = fo->FileName;
    const UNICODE_STRING *base = NULL;
    ULONG len;
    PWCHAR p;

    if (rel) {
        F2FS_CCB *rccb = (F2FS_CCB *)rel->FsContext2;
        F2FS_FCB *rfcb = (F2FS_FCB *)rel->FsContext;
        if (!rccb || !rfcb)
            return STATUS_INVALID_PARAMETER;
        if (f2fs_is_volume_fcb(rfcb))
            base = NULL;                         /* relative to the volume: treat as absolute */
        else if (!f2fs_is_dir(&rfcb->ii))
            return STATUS_OBJECT_PATH_NOT_FOUND;
        else
            base = &rccb->path;
        if (name.Length && name.Buffer[0] == L'\\')
            return STATUS_OBJECT_NAME_INVALID;
    } else if (!name.Length || name.Buffer[0] != L'\\') {
        return STATUS_OBJECT_NAME_INVALID;
    }

    len = (base ? base->Length : 0) + sizeof(WCHAR) + name.Length;
    if (len > 0xFFF0)
        return STATUS_OBJECT_NAME_INVALID;
    p = f2fs_alloc(len);
    if (!p)
        return STATUS_INSUFFICIENT_RESOURCES;
    out->Buffer = p;
    out->Length = 0;
    out->MaximumLength = (USHORT)len;
    if (base && base->Length > sizeof(WCHAR))      /* base "\" (root) adds nothing */
        RtlAppendUnicodeStringToString(out, base);
    if (base || (rel && name.Length)) {
        if (name.Length)
            RtlAppendUnicodeToString(out, L"\\");
    }
    RtlAppendUnicodeStringToString(out, &name);
    if (!out->Length)
        RtlAppendUnicodeToString(out, L"\\");
    return STATUS_SUCCESS;
}

/*
 * Walk path from the root. On success *fcb holds a reference to the final inode. Intermediate
 * components must be directories (symlinks are not followed).
 */
static NTSTATUS walk_path(F2FS_VCB *vcb, PCUNICODE_STRING path, BOOLEAN case_sensitive, F2FS_FCB **out)
{
    F2FS_FCB *cur = vcb->root;
    USHORT i = 0, n = path->Length / sizeof(WCHAR);
    NTSTATUS status;

    InterlockedIncrement(&cur->refs);
    while (i < n) {
        UNICODE_STRING comp;
        USHORT start;
        f2fs_u32 ino;
        F2FS_FCB *next;

        while (i < n && path->Buffer[i] == L'\\')
            i++;
        if (i == n)
            break;
        start = i;
        while (i < n && path->Buffer[i] != L'\\')
            i++;
        comp.Buffer = path->Buffer + start;
        comp.Length = comp.MaximumLength = (USHORT)((i - start) * sizeof(WCHAR));

        if (!f2fs_is_dir(&cur->ii)) {
            status = STATUS_OBJECT_PATH_NOT_FOUND;
            goto fail;
        }
        status = f2fs_lookup_nt(vcb, &cur->ii, &comp, case_sensitive, &ino);
        if (status == STATUS_OBJECT_NAME_NOT_FOUND) {
            /* a missing intermediate component is a path error */
            BOOLEAN last = TRUE;
            for (USHORT k = i; k < n; k++)
                if (path->Buffer[k] != L'\\')
                    last = FALSE;
            if (!last)
                status = STATUS_OBJECT_PATH_NOT_FOUND;
        }
        if (!NT_SUCCESS(status))
            goto fail;
        status = f2fs_fcb_get(vcb, ino, &next);
        if (!NT_SUCCESS(status))
            goto fail;
        f2fs_fcb_release(vcb, cur);
        cur = next;
    }
    *out = cur;
    return STATUS_SUCCESS;
fail:
    f2fs_fcb_release(vcb, cur);
    return status;
}

/* Strip a "::$DATA" (or ":$DATA") stream suffix; any other stream does not exist */
static NTSTATUS strip_stream(UNICODE_STRING *path)
{
    USHORT n = path->Length / sizeof(WCHAR);
    for (USHORT i = 0; i < n; i++) {
        if (path->Buffer[i] == L':') {
            UNICODE_STRING suffix, data1 = RTL_CONSTANT_STRING(L"::$DATA"), data2 = RTL_CONSTANT_STRING(L":$DATA");
            suffix.Buffer = path->Buffer + i;
            suffix.Length = suffix.MaximumLength = (USHORT)((n - i) * sizeof(WCHAR));
            if (!RtlEqualUnicodeString(&suffix, &data1, TRUE) && !RtlEqualUnicodeString(&suffix, &data2, TRUE))
                return STATUS_OBJECT_NAME_NOT_FOUND;
            path->Length = (USHORT)(i * sizeof(WCHAR));
            return STATUS_SUCCESS;
        }
    }
    return STATUS_SUCCESS;
}

NTSTATUS f2fs_create(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    ULONG options = sp->Parameters.Create.Options;
    ULONG disposition = options >> 24;
    ACCESS_MASK desired = sp->Parameters.Create.SecurityContext->DesiredAccess;
    BOOLEAN case_sensitive = (sp->Flags & SL_CASE_SENSITIVE) != 0;
    BOOLEAN trailing_slash, writable;
    UNICODE_STRING path = { 0, 0, NULL };
    F2FS_FCB *fcb = NULL;
    F2FS_CCB *ccb = NULL;
    ACCESS_MASK granted;
    NTSTATUS status;

    irp->IoStatus.Information = 0;
    if (vcb->flags & VCB_DISMOUNTED)
        return f2fs_complete(irp, STATUS_VOLUME_DISMOUNTED, 0);
    if ((vcb->flags & VCB_LOCKED))
        return f2fs_complete(irp, STATUS_ACCESS_DENIED, 0);

    /* volume (DASD) open: no name, or empty name relative to a volume open */
    if (!fo->FileName.Length && (!fo->RelatedFileObject ||
                                 f2fs_is_volume_fcb((F2FS_FCB *)fo->RelatedFileObject->FsContext))) {
        status = open_volume(vcb, irp, sp, desired);
        return f2fs_complete(irp, status, irp->IoStatus.Information);
    }
    if (options & FILE_OPEN_BY_FILE_ID)
        return f2fs_complete(irp, STATUS_NOT_IMPLEMENTED, 0);

    status = build_path(fo, &path);
    if (!NT_SUCCESS(status))
        return f2fs_complete(irp, status, 0);
    status = strip_stream(&path);
    if (!NT_SUCCESS(status))
        goto out;
    trailing_slash = path.Length > sizeof(WCHAR) && path.Buffer[path.Length / sizeof(WCHAR) - 1] == L'\\';
    if (trailing_slash)
        path.Length -= sizeof(WCHAR);

    status = walk_path(vcb, &path, case_sensitive, &fcb);
    if (status == STATUS_OBJECT_NAME_NOT_FOUND &&
        (disposition == FILE_CREATE || disposition == FILE_OPEN_IF || disposition == FILE_OVERWRITE_IF ||
         disposition == FILE_SUPERSEDE))
        status = STATUS_MEDIA_WRITE_PROTECTED;
    if (!NT_SUCCESS(status))
        goto out;

    if (disposition == FILE_CREATE) {
        status = STATUS_OBJECT_NAME_COLLISION;
        goto out;
    }
    writable = f2fs_fcb_writable(vcb, fcb);
    if (disposition == FILE_OVERWRITE || disposition == FILE_OVERWRITE_IF || disposition == FILE_SUPERSEDE ||
        ((desired & WRITE_ACCESS) && !writable) || (options & FILE_DELETE_ON_CLOSE)) {
        status = STATUS_MEDIA_WRITE_PROTECTED;
        goto out;
    }
    if (f2fs_is_dir(&fcb->ii)) {
        if (options & FILE_NON_DIRECTORY_FILE) {
            status = STATUS_FILE_IS_A_DIRECTORY;
            goto out;
        }
    } else {
        if ((options & FILE_DIRECTORY_FILE) || trailing_slash) {
            status = STATUS_NOT_A_DIRECTORY;
            goto out;
        }
    }

    /* special inodes: hand the reparse point to the I/O manager unless the caller wants the link itself */
    if (fcb->reparse_tag && !(options & FILE_OPEN_REPARSE_POINT)) {
        PREPARSE_DATA_BUFFER rp;
        status = f2fs_build_reparse_buffer(fcb, &rp);
        if (NT_SUCCESS(status)) {
            irp->Tail.Overlay.AuxiliaryBuffer = (PCHAR)rp;
            irp->IoStatus.Information = fcb->reparse_tag;
            status = STATUS_REPARSE;
        }
        goto out;
    }

    granted = grant_access(sp->Parameters.Create.SecurityContext->AccessState, desired, writable);
    if (fcb->handles == 0) {
        IoSetShareAccess(granted, sp->Parameters.Create.ShareAccess, fo, &fcb->share);
    } else {
        status = IoCheckShareAccess(granted, sp->Parameters.Create.ShareAccess, fo, &fcb->share, TRUE);
        if (!NT_SUCCESS(status))
            goto out;
    }

    ccb = f2fs_ccb_alloc(&path);
    if (!ccb) {
        IoRemoveShareAccess(fo, &fcb->share);
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    fo->FsContext = fcb;
    fo->FsContext2 = ccb;
    fo->SectionObjectPointer = &fcb->section;
    fo->Vpb = vcb->vpb;
    if (!(options & FILE_NO_INTERMEDIATE_BUFFERING) && !f2fs_is_dir(&fcb->ii))
        fo->Flags |= FO_CACHE_SUPPORTED;
    if (options & FILE_WRITE_THROUGH)
        fo->Flags |= FO_WRITE_THROUGH;
    InterlockedIncrement(&fcb->handles);
    InterlockedIncrement(&vcb->open_handles);
    InterlockedIncrement(&vcb->open_files);
    fcb = NULL;                      /* the reference now belongs to the file object */
    irp->IoStatus.Information = FILE_OPENED;
    status = STATUS_SUCCESS;

out:
    if (fcb)
        f2fs_fcb_release(vcb, fcb);
    f2fs_free(path.Buffer);
    if (g_f2fs.trace || (status != STATUS_SUCCESS && status != STATUS_REPARSE &&
                         status != STATUS_OBJECT_NAME_NOT_FOUND && status != STATUS_OBJECT_PATH_NOT_FOUND))
        F2LOG("create \"%wZ\" disposition %lu access %#lx share %#x options %#lx -> %#x", &fo->FileName,
              disposition, desired, sp->Parameters.Create.ShareAccess, options & 0xFFFFFF, status);
    return f2fs_complete(irp, status, irp->IoStatus.Information);
}

NTSTATUS f2fs_cleanup(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    F2FS_CCB *ccb = (F2FS_CCB *)fo->FsContext2;

    if (!fcb || !ccb)
        return f2fs_complete(irp, STATUS_SUCCESS, 0);

    if (f2fs_is_volume_fcb(fcb)) {
        if ((vcb->flags & VCB_LOCKED) && vcb->locked_by == fo) {
            KIRQL irql;
            vcb->flags &= ~VCB_LOCKED;
            vcb->locked_by = NULL;
            IoAcquireVpbSpinLock(&irql);
            vcb->vpb->Flags &= ~VPB_LOCKED;
            IoReleaseVpbSpinLock(irql);
        }
    } else {
        FsRtlNotifyCleanup(vcb->notify_sync, &vcb->notify_list, ccb);
        FsRtlFastUnlockAll(&fcb->lock, fo, IoGetRequestorProcess(irp), NULL);
        CcUninitializeCacheMap(fo, NULL, NULL);
    }
    IoRemoveShareAccess(fo, &fcb->share);
    InterlockedDecrement(&fcb->handles);
    InterlockedDecrement(&vcb->open_handles);
    fo->Flags |= FO_CLEANUP_COMPLETE;
    return f2fs_complete(irp, STATUS_SUCCESS, 0);
}

NTSTATUS f2fs_close(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    F2FS_CCB *ccb = (F2FS_CCB *)fo->FsContext2;

    if (fcb) {
        f2fs_ccb_free(ccb);
        fo->FsContext2 = NULL;
        f2fs_fcb_release(vcb, fcb);
        InterlockedDecrement(&vcb->open_files);
    }
    f2fs_complete(irp, STATUS_SUCCESS, 0);
    f2fs_vcb_try_teardown(vcb);       /* may delete the VCB: nothing may touch it afterwards */
    return STATUS_SUCCESS;
}
