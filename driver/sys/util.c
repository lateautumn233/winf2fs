// SPDX-License-Identifier: GPL-3.0-or-later
/* Small helpers: pool, status mapping, synchronous device I/O, user buffers, time. */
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

static NTSTATUS device_read_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    UNREFERENCED_PARAMETER(dev);
    UNREFERENCED_PARAMETER(irp);
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

/*
 * Read from the device below. Called from paging I/O at APC_LEVEL too, so the IRP must not depend on
 * the I/O manager's APC-based completion (IoBuildSynchronousFsdRequest would hang there): an
 * asynchronous IRP is completed by our routine, which signals the event, and freed here.
 */
NTSTATUS f2fs_device_read(PDEVICE_OBJECT dev, ULONGLONG offset, void *buf, ULONG len)
{
    KEVENT event;
    LARGE_INTEGER off;
    PIRP irp;
    NTSTATUS status;
    ULONG_PTR got;

    off.QuadPart = (LONGLONG)offset;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildAsynchronousFsdRequest(IRP_MJ_READ, dev, buf, len, &off, NULL);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    IoSetCompletionRoutine(irp, device_read_done, &event, TRUE, TRUE, TRUE);
    if (IoCallDriver(dev, irp) == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    got = irp->IoStatus.Information;
    while (irp->MdlAddress) {
        PMDL mdl = irp->MdlAddress;
        irp->MdlAddress = mdl->Next;
        if (mdl->MdlFlags & MDL_PAGES_LOCKED)
            MmUnlockPages(mdl);
        IoFreeMdl(mdl);
    }
    IoFreeIrp(irp);
    if (NT_SUCCESS(status) && got != len)
        status = STATUS_END_OF_FILE;
    return status;
}

/*
 * Read (IRP_MJ_READ) or write (IRP_MJ_WRITE) len bytes at offset from/to the pages of an existing MDL,
 * starting mdl_off bytes into it.
 * The lower device gets a partial MDL of the caller's MDL: the pages are already locked and must not
 * be probed again. Probing paging-read pages for write access marks them dirty, and the modified page
 * writer later bugchecks (0x1A/0x8840) on dirty pages of a read-only image section.
 */
NTSTATUS f2fs_device_rw_mdl(PDEVICE_OBJECT dev, UCHAR major, ULONGLONG offset, PMDL mdl, ULONG mdl_off, ULONG len)
{
    KEVENT event;
    PIRP irp;
    PMDL part;
    PIO_STACK_LOCATION sp;
    NTSTATUS status;
    char *va = (char *)MmGetMdlVirtualAddress(mdl) + mdl_off;

    part = IoAllocateMdl(va, len, FALSE, FALSE, NULL);
    if (!part)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoBuildPartialMdl(mdl, part, va, len);
    irp = IoAllocateIrp(dev->StackSize, FALSE);
    if (!irp) {
        IoFreeMdl(part);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    irp->MdlAddress = part;
    irp->Flags = (major == IRP_MJ_WRITE ? IRP_WRITE_OPERATION : IRP_READ_OPERATION) | IRP_NOCACHE;
    irp->Tail.Overlay.Thread = PsGetCurrentThread();
    sp = IoGetNextIrpStackLocation(irp);
    sp->MajorFunction = major;
    sp->Flags = SL_OVERRIDE_VERIFY_VOLUME;
    /* Parameters.Write has the same layout as Parameters.Read */
    sp->Parameters.Read.Length = len;
    sp->Parameters.Read.ByteOffset.QuadPart = (LONGLONG)offset;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(irp, device_read_done, &event, TRUE, TRUE, TRUE);
    if (IoCallDriver(dev, irp) == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    if (NT_SUCCESS(status) && irp->IoStatus.Information != len)
        status = STATUS_END_OF_FILE;
    irp->MdlAddress = NULL;
    IoFreeIrp(irp);
    MmPrepareMdlForReuse(part);      /* drops a system mapping the lower driver may have made */
    IoFreeMdl(part);
    return status;
}

/* Flush the device's write cache (FUA is not used for data writes) */
NTSTATUS f2fs_device_flush(PDEVICE_OBJECT dev)
{
    KEVENT event;
    PIRP irp;
    NTSTATUS status;

    irp = IoAllocateIrp(dev->StackSize, FALSE);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    irp->Tail.Overlay.Thread = PsGetCurrentThread();
    IoGetNextIrpStackLocation(irp)->MajorFunction = IRP_MJ_FLUSH_BUFFERS;
    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoSetCompletionRoutine(irp, device_read_done, &event, TRUE, TRUE, TRUE);
    if (IoCallDriver(dev, irp) == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    status = irp->IoStatus.Status;
    IoFreeIrp(irp);
    return status;
}

NTSTATUS f2fs_device_ioctl(PDEVICE_OBJECT dev, ULONG code, void *in, ULONG in_len, void *out, ULONG out_len)
{
    KEVENT event;
    IO_STATUS_BLOCK iosb;
    PIRP irp;
    NTSTATUS status;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    irp = IoBuildDeviceIoControlRequest(code, dev, in, in_len, out, out_len, FALSE, &event, &iosb);
    if (!irp)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoGetNextIrpStackLocation(irp)->Flags |= SL_OVERRIDE_VERIFY_VOLUME;
    status = IoCallDriver(dev, irp);
    if (status == STATUS_PENDING) {
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
        status = iosb.Status;
    }
    return status;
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
