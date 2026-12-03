// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * IRP_MJ_DIRECTORY_CONTROL: IRP_MN_QUERY_DIRECTORY and IRP_MN_NOTIFY_CHANGE_DIRECTORY.
 * Enumeration order: ".", ".." (not in the root, like NTFS shows none there), then the f2fs entries in
 * on-disk order. The resume cursor lives in the CCB.
 */
#include "f2fs_drv.h"

/* layout of one directory information class */
struct dir_class {
    ULONG base;          /* offset of FileName */
    ULONG name_len_ofs;  /* offset of FileNameLength */
    BOOLEAN has_times;   /* FILE_DIRECTORY_INFORMATION prefix (times, sizes, attributes) */
    LONG ea_ofs;         /* EaSize (reparse tag for reparse points), -1 if absent */
    LONG id_ofs;         /* FileId (LARGE_INTEGER), -1 if absent */
    LONG id128_ofs;      /* FileId (FILE_ID_128), -1 if absent */
    LONG reparse_ofs;    /* ReparsePointTag, -1 if absent */
};

static BOOLEAN class_layout(FILE_INFORMATION_CLASS c, struct dir_class *d)
{
    d->has_times = TRUE;
    d->ea_ofs = d->id_ofs = d->id128_ofs = d->reparse_ofs = -1;
    switch (c) {
    case FileDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_DIRECTORY_INFORMATION, FileNameLength);
        return TRUE;
    case FileFullDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_FULL_DIR_INFORMATION, EaSize);
        return TRUE;
    case FileIdFullDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, EaSize);
        d->id_ofs = FIELD_OFFSET(FILE_ID_FULL_DIR_INFORMATION, FileId);
        return TRUE;
    case FileBothDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_BOTH_DIR_INFORMATION, EaSize);
        return TRUE;
    case FileIdBothDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, EaSize);
        d->id_ofs = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFORMATION, FileId);
        return TRUE;
    case FileIdExtdDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, EaSize);
        d->reparse_ofs = FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, ReparsePointTag);
        d->id128_ofs = FIELD_OFFSET(FILE_ID_EXTD_DIR_INFORMATION, FileId);
        return TRUE;
    case FileIdExtdBothDirectoryInformation:
        d->base = FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileNameLength);
        d->ea_ofs = FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, EaSize);
        d->reparse_ofs = FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, ReparsePointTag);
        d->id128_ofs = FIELD_OFFSET(FILE_ID_EXTD_BOTH_DIR_INFORMATION, FileId);
        return TRUE;
    case FileNamesInformation:
        d->base = FIELD_OFFSET(FILE_NAMES_INFORMATION, FileName);
        d->name_len_ofs = FIELD_OFFSET(FILE_NAMES_INFORMATION, FileNameLength);
        d->has_times = FALSE;
        return TRUE;
    default:
        return FALSE;
    }
}

struct fill_ctx {
    F2FS_VCB *vcb;
    F2FS_CCB *ccb;
    struct dir_class layout;
    BOOLEAN single;
    UCHAR *buf;
    ULONG cap;
    ULONG used;           /* bytes written */
    ULONG last;           /* offset of the last entry (to chain NextEntryOffset) */
    ULONG count;
    NTSTATUS status;      /* STATUS_BUFFER_OVERFLOW when the first entry was truncated */
    WCHAR name[F2FS_MAX_NAME_WCHARS];
};

static BOOLEAN name_matches(F2FS_CCB *ccb, PCUNICODE_STRING name)
{
    if (ccb->pattern_all)
        return TRUE;
    if (ccb->pattern_wild)
        return FsRtlIsNameInExpression(&ccb->pattern, (PUNICODE_STRING)name, TRUE, NULL);
    return RtlEqualUnicodeString(&ccb->pattern, name, TRUE);
}

/*
 * Append one entry. ii may be NULL for FileNamesInformation. Returns FALSE when it does not fit (nothing
 * written, unless it is the first entry, which is written truncated with STATUS_BUFFER_OVERFLOW).
 */
static BOOLEAN emit(struct fill_ctx *c, PCUNICODE_STRING name, const struct f2fs_inode_info *ii, f2fs_u32 ino)
{
    ULONG start = (c->used + 7) & ~7u;
    ULONG need = c->layout.base + name->Length;
    ULONG name_bytes = name->Length;
    UCHAR *e;

    if (start + need > c->cap) {
        if (c->count || start + c->layout.base > c->cap)
            return FALSE;
        name_bytes = c->cap - start - c->layout.base;
        need = c->cap - start;
        c->status = STATUS_BUFFER_OVERFLOW;
    }
    e = c->buf + start;
    RtlZeroMemory(e, c->layout.base);
    if (c->count)
        *(ULONG *)(c->buf + c->last) = start - c->last;     /* previous NextEntryOffset */

    if (c->layout.has_times && ii) {
        FILE_DIRECTORY_INFORMATION *d = (FILE_DIRECTORY_INFORMATION *)e;
        ULONG tag = 0;
        ULONG attrs = f2fs_inode_attributes(ii, &tag);
        d->FileIndex = 0;
        d->CreationTime.QuadPart = f2fs_nt_time(ii->crtime, ii->crtime_nsec);
        d->LastAccessTime.QuadPart = f2fs_nt_time(ii->atime, ii->atime_nsec);
        d->LastWriteTime.QuadPart = f2fs_nt_time(ii->mtime, ii->mtime_nsec);
        d->ChangeTime.QuadPart = f2fs_nt_time(ii->ctime, ii->ctime_nsec);
        if (!f2fs_is_dir(ii)) {
            d->EndOfFile.QuadPart = (LONGLONG)ii->size;
            d->AllocationSize.QuadPart = (LONGLONG)ii->blocks * 512;
        }
        d->FileAttributes = attrs ? attrs : FILE_ATTRIBUTE_NORMAL;
        if (c->layout.ea_ofs >= 0)
            *(ULONG *)(e + c->layout.ea_ofs) = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) ? tag : 0;
        if (c->layout.reparse_ofs >= 0)
            *(ULONG *)(e + c->layout.reparse_ofs) = tag;
    }
    if (c->layout.id_ofs >= 0)
        ((LARGE_INTEGER *)(e + c->layout.id_ofs))->QuadPart = ino;
    if (c->layout.id128_ofs >= 0)
        RtlCopyMemory(e + c->layout.id128_ofs, &ino, sizeof(ino));
    *(ULONG *)(e + c->layout.name_len_ofs) = name->Length;
    RtlCopyMemory(e + c->layout.base, name->Buffer, name_bytes);

    c->last = start;
    c->used = start + c->layout.base + name_bytes;
    c->count++;
    return TRUE;
}

static int entry_cb(void *arg, const f2fs_u8 *raw, f2fs_u32 len, f2fs_u32 ino, f2fs_u8 type, f2fs_u64 pos_next)
{
    struct fill_ctx *c = (struct fill_ctx *)arg;
    struct f2fs_inode_info ii;
    UNICODE_STRING name;
    ULONG n;
    BOOLEAN ok;
    int err = F2FS_OK;

    UNREFERENCED_PARAMETER(type);
    if (!NT_SUCCESS(f2fs_name_to_nt(raw, len, c->name, F2FS_MAX_NAME_WCHARS, &n))) {
        c->ccb->dir_pos = pos_next;
        return 0;
    }
    name.Buffer = c->name;
    name.Length = name.MaximumLength = (USHORT)(n * sizeof(WCHAR));
    if (!name_matches(c->ccb, &name)) {
        c->ccb->dir_pos = pos_next;
        return 0;
    }
    if (c->layout.has_times) {
        err = f2fs_inode_get(&c->vcb->vol, ino, &ii);
        if (err) {
            F2LOG("inode %u of \"%wZ\" unreadable: %d", ino, &name, err);
            c->ccb->dir_pos = pos_next;      /* skip it rather than failing the whole listing */
            return 0;
        }
    }
    ok = emit(c, &name, c->layout.has_times ? &ii : NULL, ino);
    if (c->layout.has_times)
        f2fs_inode_put(&c->vcb->vol, &ii);
    if (!ok)
        return 1;
    c->ccb->dir_pos = pos_next;
    return c->single || c->status != STATUS_SUCCESS;
}

static NTSTATUS set_pattern(F2FS_CCB *ccb, PUNICODE_STRING pattern)
{
    f2fs_free(ccb->pattern.Buffer);
    RtlZeroMemory(&ccb->pattern, sizeof(ccb->pattern));
    ccb->pattern_set = TRUE;
    ccb->pattern_all = !pattern || !pattern->Length ||
                       (pattern->Length == sizeof(WCHAR) && pattern->Buffer[0] == L'*');
    ccb->pattern_wild = FALSE;
    if (ccb->pattern_all)
        return STATUS_SUCCESS;
    ccb->pattern.Buffer = f2fs_alloc(pattern->Length);
    if (!ccb->pattern.Buffer)
        return STATUS_INSUFFICIENT_RESOURCES;
    ccb->pattern.MaximumLength = pattern->Length;
    ccb->pattern_wild = FsRtlDoesNameContainWildCards(pattern);
    if (ccb->pattern_wild)
        return RtlUpcaseUnicodeString(&ccb->pattern, pattern, FALSE);
    RtlCopyUnicodeString(&ccb->pattern, pattern);
    return STATUS_SUCCESS;
}

static NTSTATUS query_directory(F2FS_VCB *vcb, PIRP irp, PIO_STACK_LOCATION sp)
{
    PFILE_OBJECT fo = sp->FileObject;
    F2FS_FCB *fcb = (F2FS_FCB *)fo->FsContext;
    F2FS_CCB *ccb = (F2FS_CCB *)fo->FsContext2;
    PUNICODE_STRING pattern = sp->Parameters.QueryDirectory.FileName;
    BOOLEAN restart = (sp->Flags & SL_RESTART_SCAN) != 0;
    BOOLEAN first_call = !ccb->pattern_set;
    struct fill_ctx *c;
    NTSTATUS status;
    int err;

    if (f2fs_is_volume_fcb(fcb) || !f2fs_is_dir(&fcb->ii))
        return STATUS_INVALID_PARAMETER;
    if (f2fs_inode_readable(&fcb->ii) != F2FS_OK)
        return STATUS_ACCESS_DENIED;

    c = f2fs_alloc(sizeof(*c));
    if (!c)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(c, FIELD_OFFSET(struct fill_ctx, name));
    if (!class_layout(sp->Parameters.QueryDirectory.FileInformationClass, &c->layout)) {
        f2fs_free(c);
        return STATUS_INVALID_INFO_CLASS;
    }
    c->buf = f2fs_map_user_buffer(irp, sp->Parameters.QueryDirectory.Length, IoWriteAccess, &status);
    if (!NT_SUCCESS(status)) {
        f2fs_free(c);
        return status;
    }
    c->vcb = vcb;
    c->ccb = ccb;
    c->cap = sp->Parameters.QueryDirectory.Length;
    c->single = (sp->Flags & SL_RETURN_SINGLE_ENTRY) != 0;
    c->status = STATUS_SUCCESS;

    ExAcquireResourceExclusiveLite(&fcb->main_resource, TRUE);
    if (first_call || (restart && pattern)) {
        status = set_pattern(ccb, pattern);
        if (!NT_SUCCESS(status))
            goto out;
    }
    if (first_call || restart) {
        ccb->dir_phase = (fcb == vcb->root) ? 2 : 0;
        ccb->dir_pos = 0;
    }

    /* "." and ".." */
    while (ccb->dir_phase < 2) {
        static const WCHAR dots[] = L"..";
        UNICODE_STRING name = { (USHORT)((ccb->dir_phase + 1) * sizeof(WCHAR)), 0, (PWCH)dots };
        name.MaximumLength = name.Length;
        if (name_matches(ccb, &name)) {
            if (!emit(c, &name, &fcb->ii, fcb->ii.ino))
                break;
        }
        ccb->dir_phase++;
        if (c->count && (c->single || c->status != STATUS_SUCCESS))
            break;
    }
    if (ccb->dir_phase == 2 && !(c->count && (c->single || c->status != STATUS_SUCCESS)) && c->used < c->cap) {
        f2fs_u64 pos = ccb->dir_pos;
        err = f2fs_readdir(&vcb->vol, &fcb->ii, &pos, entry_cb, c);
        if (err && !c->count) {
            status = f2fs_status(err);
            goto out;
        }
    }

    if (c->count)
        status = c->status;
    else if (first_call || restart)
        status = STATUS_NO_SUCH_FILE;
    else
        status = STATUS_NO_MORE_FILES;
out:
    ExReleaseResourceLite(&fcb->main_resource);
    irp->IoStatus.Information = NT_SUCCESS(status) || status == STATUS_BUFFER_OVERFLOW ? c->used : 0;
    f2fs_free(c);
    return status;
}

NTSTATUS f2fs_directory_control(F2FS_VCB *vcb, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    F2FS_FCB *fcb = (F2FS_FCB *)sp->FileObject->FsContext;
    F2FS_CCB *ccb = (F2FS_CCB *)sp->FileObject->FsContext2;
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_QUERY_DIRECTORY:
        irp->IoStatus.Information = 0;
        status = query_directory(vcb, irp, sp);
        return f2fs_complete(irp, status, irp->IoStatus.Information);
    case IRP_MN_NOTIFY_CHANGE_DIRECTORY:
        if (f2fs_is_volume_fcb(fcb) || !f2fs_is_dir(&fcb->ii))
            return f2fs_complete(irp, STATUS_INVALID_PARAMETER, 0);
        /* read-only volume: nothing ever changes; the IRP stays queued until cleanup or dismount */
        FsRtlNotifyFullChangeDirectory(vcb->notify_sync, &vcb->notify_list, ccb, (PSTRING)&ccb->path,
                                       (sp->Flags & SL_WATCH_TREE) != 0, FALSE,
                                       sp->Parameters.NotifyDirectory.CompletionFilter, irp, NULL, NULL);
        return STATUS_PENDING;
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}
