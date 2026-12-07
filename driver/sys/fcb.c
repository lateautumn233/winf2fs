// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * FCB table (one FCB per inode per volume, shared by hard links) and CCB allocation.
 * An FCB lives while file objects reference it: +1 per create, -1 per IRP_MJ_CLOSE. The VCB holds one
 * extra reference on the root FCB until teardown.
 */
#include "f2fs_drv.h"

ULONG f2fs_inode_attributes(const struct f2fs_inode_info *ii, ULONG *reparse_tag)
{
    ULONG tag = 0, attrs = 0;

    switch (ii->mode & F2FS_S_IFMT) {
    case F2FS_S_IFDIR:
        attrs = FILE_ATTRIBUTE_DIRECTORY;
        break;
    case F2FS_S_IFREG:
        attrs = 0;
        break;
    case F2FS_S_IFLNK:
        tag = IO_REPARSE_TAG_LX_SYMLINK;
        break;
    case 0010000:
        tag = IO_REPARSE_TAG_LX_FIFO;
        break;
    case 0020000:
        tag = IO_REPARSE_TAG_LX_CHR;
        break;
    case 0060000:
        tag = IO_REPARSE_TAG_LX_BLK;
        break;
    default:
        tag = IO_REPARSE_TAG_AF_UNIX;
        break;
    }
    attrs = tag ? FILE_ATTRIBUTE_REPARSE_POINT : attrs;
    if ((ii->mode & F2FS_S_IFMT) == F2FS_S_IFDIR)
        attrs = FILE_ATTRIBUTE_DIRECTORY;
    if (f2fs_inode_readable(ii) != F2FS_OK)
        attrs |= (ii->flags & F2FS_COMPR_FL) ? FILE_ATTRIBUTE_COMPRESSED : FILE_ATTRIBUTE_ENCRYPTED;
    if (reparse_tag)
        *reparse_tag = tag;
    return attrs;
}

static void fcb_init_header(F2FS_FCB *fcb, LONGLONG size)
{
    LONGLONG alloc = (size + F2FS_BLKSIZE - 1) & ~(LONGLONG)(F2FS_BLKSIZE - 1);

    ExInitializeFastMutex(&fcb->header_mutex);
    ExInitializeFastMutex(&fcb->ext_mutex);
    FsRtlSetupAdvancedHeader(&fcb->header, &fcb->header_mutex);
    ExInitializeResourceLite(&fcb->main_resource);
    ExInitializeResourceLite(&fcb->paging_resource);
    fcb->header.NodeTypeCode = (CSHORT)F2FS_NODE_FCB;
    fcb->header.NodeByteSize = sizeof(*fcb);
    fcb->header.Resource = &fcb->main_resource;
    fcb->header.PagingIoResource = &fcb->paging_resource;
    fcb->header.IsFastIoPossible = FastIoIsQuestionable;    /* byte-range locks: ask fast_io_check */
    fcb->header.AllocationSize.QuadPart = alloc;
    fcb->header.FileSize.QuadPart = size;
    fcb->header.ValidDataLength.QuadPart = size;
    FsRtlInitializeFileLock(&fcb->lock, NULL, NULL);
}

static void fcb_destroy(F2FS_VCB *vcb, F2FS_FCB *fcb)
{
    FsRtlTeardownPerStreamContexts(&fcb->header);
    FsRtlUninitializeFileLock(&fcb->lock);
    ExDeleteResourceLite(&fcb->main_resource);
    ExDeleteResourceLite(&fcb->paging_resource);
    f2fs_extents_free(&vcb->vol, &fcb->ext);
    if (fcb->ii.node)
        f2fs_inode_put(&vcb->vol, &fcb->ii);
    f2fs_free(fcb);
}

/*
 * Extents past which a file keeps using f2fs_bmap (16 bytes each: 1 MiB of map). A pinned or freshly
 * written file has a handful; a badly fragmented one is not worth the memory.
 */
#define FCB_MAX_EXTENTS 65536

/*
 * Block lookup for non-cached and paging I/O. f2fs_bmap walks the node path from the inode every time:
 * past the direct addresses that is a NAT read and a node read per level, so a 4 KiB read of a VHDX
 * (two levels deep beyond about 4 GB) cost five device round trips. Files larger than what the inode maps
 * directly get their whole map built on first use and searched in memory afterwards.
 * The map stays valid for the FCB's life: this driver never moves or allocates blocks (in-place writes
 * only overwrite allocated ones, see check_allocated in write.c).
 */
int f2fs_fcb_bmap(F2FS_VCB *vcb, F2FS_FCB *fcb, f2fs_u64 fblk, f2fs_u32 *addr, f2fs_u32 *run)
{
    LONG state = InterlockedCompareExchange(&fcb->ext_state, 0, 0);

    if (state == FCB_EXT_NONE && !f2fs_is_inline(&fcb->ii) &&
        fcb->ii.size > (f2fs_u64)fcb->ii.addrs_per_inode * F2FS_BLKSIZE) {
        ExAcquireFastMutex(&fcb->ext_mutex);
        state = fcb->ext_state;
        if (state == FCB_EXT_NONE) {
            int err = f2fs_extents_build(&vcb->vol, &fcb->ii, FCB_MAX_EXTENTS, &fcb->ext);
            F2LOG("ino %u: block map %s, %lu extents", fcb->ii.ino, err ? "not built" : "built",
                  err ? 0 : fcb->ext.count);
            state = err ? FCB_EXT_FAILED : FCB_EXT_READY;
            InterlockedExchange(&fcb->ext_state, state);
        }
        ExReleaseFastMutex(&fcb->ext_mutex);
    }
    if (state == FCB_EXT_READY)
        return f2fs_extents_bmap(&fcb->ext, fblk, addr, run);
    return f2fs_bmap(&vcb->vol, &fcb->ii, fblk, addr, run);
}

NTSTATUS f2fs_fcb_get(F2FS_VCB *vcb, f2fs_u32 ino, F2FS_FCB **out)
{
    F2FS_FCB *fcb, *found = NULL;
    int err;

    /* fast path: already open */
    ExAcquireFastMutex(&vcb->fcb_lock);
    for (PLIST_ENTRY e = vcb->fcbs.Flink; e != &vcb->fcbs; e = e->Flink) {
        F2FS_FCB *f = CONTAINING_RECORD(e, F2FS_FCB, link);
        if (f->ii.ino == ino) {
            InterlockedIncrement(&f->refs);
            found = f;
            break;
        }
    }
    ExReleaseFastMutex(&vcb->fcb_lock);
    if (found) {
        *out = found;
        return STATUS_SUCCESS;
    }

    /* read the inode outside the lock, then insert unless another thread won the race */
    fcb = f2fs_alloc(sizeof(*fcb));
    if (!fcb)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(fcb, sizeof(*fcb));
    err = f2fs_inode_get(&vcb->vol, ino, &fcb->ii);
    if (err) {
        f2fs_free(fcb);
        return f2fs_status(err);
    }
    fcb->vcb = vcb;
    fcb->refs = 1;
    fcb->attributes = f2fs_inode_attributes(&fcb->ii, &fcb->reparse_tag);
    /* only regular files have a data stream; links and special inodes are empty reparse points */
    fcb_init_header(fcb, f2fs_is_reg(&fcb->ii) ? (LONGLONG)fcb->ii.size : 0);

    ExAcquireFastMutex(&vcb->fcb_lock);
    for (PLIST_ENTRY e = vcb->fcbs.Flink; e != &vcb->fcbs; e = e->Flink) {
        F2FS_FCB *f = CONTAINING_RECORD(e, F2FS_FCB, link);
        if (f->ii.ino == ino) {
            InterlockedIncrement(&f->refs);
            found = f;
            break;
        }
    }
    if (!found)
        InsertTailList(&vcb->fcbs, &fcb->link);
    ExReleaseFastMutex(&vcb->fcb_lock);
    if (found) {
        fcb_destroy(vcb, fcb);
        fcb = found;
    }
    *out = fcb;
    return STATUS_SUCCESS;
}

void f2fs_fcb_release(F2FS_VCB *vcb, F2FS_FCB *fcb)
{
    BOOLEAN last;

    if (f2fs_is_volume_fcb(fcb))
        return;
    ExAcquireFastMutex(&vcb->fcb_lock);
    last = InterlockedDecrement(&fcb->refs) == 0;
    if (last)
        RemoveEntryList(&fcb->link);
    ExReleaseFastMutex(&vcb->fcb_lock);
    if (last)
        fcb_destroy(vcb, fcb);
}

void f2fs_fcb_init_volume(F2FS_VCB *vcb)
{
    F2FS_FCB *fcb = &vcb->volume_fcb;

    RtlZeroMemory(fcb, sizeof(*fcb));
    fcb->vcb = vcb;
    fcb->flags = FCB_VOLUME;
    fcb_init_header(fcb, (LONGLONG)vcb->device_bytes);
    fcb->header.IsFastIoPossible = FastIoIsNotPossible;
}

void f2fs_fcb_free_volume(F2FS_VCB *vcb)
{
    F2FS_FCB *fcb = &vcb->volume_fcb;

    FsRtlTeardownPerStreamContexts(&fcb->header);
    FsRtlUninitializeFileLock(&fcb->lock);
    ExDeleteResourceLite(&fcb->main_resource);
    ExDeleteResourceLite(&fcb->paging_resource);
}

F2FS_CCB *f2fs_ccb_alloc(PCUNICODE_STRING path)
{
    F2FS_CCB *ccb = f2fs_alloc(sizeof(*ccb) + path->Length);

    if (!ccb)
        return NULL;
    RtlZeroMemory(ccb, sizeof(*ccb));
    ccb->node_type = F2FS_NODE_CCB;
    ccb->path.Buffer = (PWCH)(ccb + 1);
    ccb->path.Length = ccb->path.MaximumLength = path->Length;
    RtlCopyMemory(ccb->path.Buffer, path->Buffer, path->Length);
    return ccb;
}

void f2fs_ccb_free(F2FS_CCB *ccb)
{
    if (!ccb)
        return;
    f2fs_free(ccb->pattern.Buffer);
    f2fs_free(ccb);
}
