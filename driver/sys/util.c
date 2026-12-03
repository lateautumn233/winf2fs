// SPDX-License-Identifier: GPL-3.0-or-later
/* Small helpers: pool, status mapping, user buffers, time (device I/O is in driver/common/devio.c). */
#include "f2fs_drv.h"

void *f2fs_alloc(SIZE_T size)
{
    /* non-paged: buffers are used on paging I/O paths (APC level) and handed to lower drivers */
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, F2FS_POOL_TAG);
}

void f2fs_free(void *p)
{
    if (p)
        ExFreePoolWithTag(p, F2FS_POOL_TAG);
}

NTSTATUS f2fs_status(int core_err)
{
    switch (core_err) {
    case F2FS_OK: return STATUS_SUCCESS;
    case F2FS_EIO: return STATUS_UNEXPECTED_IO_ERROR;
    case F2FS_ECORRUPT: return STATUS_FILE_CORRUPT_ERROR;
    case F2FS_ENOENT: return STATUS_OBJECT_NAME_NOT_FOUND;
    case F2FS_ENOMEM: return STATUS_INSUFFICIENT_RESOURCES;
    case F2FS_EUNSUPP: return STATUS_ACCESS_DENIED;
    case F2FS_ENOTDIR: return STATUS_NOT_A_DIRECTORY;
    case F2FS_ENOTF2FS: return STATUS_UNRECOGNIZED_VOLUME;
    default: return STATUS_INVALID_PARAMETER;
    }
}

/*
 * System address of the IRP's data buffer: the MDL when there is one, the user buffer as is for kernel
 * callers, otherwise the user buffer locked through a new MDL (freed by the I/O manager with the IRP).
 */
void *f2fs_map_user_buffer(PIRP irp, ULONG len, LOCK_OPERATION op, NTSTATUS *status)
{
    *status = STATUS_SUCCESS;
    if (!len)
        return NULL;
    if (!irp->MdlAddress) {
        /* kernel callers get an MDL too: device I/O goes to partial MDLs of irp->MdlAddress */
        PMDL mdl = IoAllocateMdl(irp->UserBuffer, len, FALSE, FALSE, irp);
        if (!mdl) {
            *status = STATUS_INSUFFICIENT_RESOURCES;
            return NULL;
        }
        __try {
            MmProbeAndLockPages(mdl, irp->RequestorMode, op);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            *status = GetExceptionCode();
            IoFreeMdl(mdl);
            irp->MdlAddress = NULL;
            return NULL;
        }
    }
    {
        void *p = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
        if (!p)
            *status = STATUS_INSUFFICIENT_RESOURCES;
        return p;
    }
}

NTSTATUS f2fs_complete(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_DISK_INCREMENT);
    return status;
}

/* Unix seconds + nanoseconds -> NT time (100 ns since 1601) */
LONGLONG f2fs_nt_time(f2fs_u64 sec, f2fs_u32 nsec)
{
    return (LONGLONG)sec * 10000000LL + nsec / 100 + 116444736000000000LL;
}
