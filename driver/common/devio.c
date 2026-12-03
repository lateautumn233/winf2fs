// SPDX-License-Identifier: GPL-3.0-or-later
/* Synchronous I/O to a lower device, shared by f2fs.sys and f2fsvd.sys (see devio.h). */
#include "devio.h"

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
    return f2fs_device_rw_mdl_ex(dev, major, offset, mdl, mdl_off, len, 0);
}

/* Same, with extra stack location flags (SL_WRITE_THROUGH for a write that must reach the medium) */
NTSTATUS f2fs_device_rw_mdl_ex(PDEVICE_OBJECT dev, UCHAR major, ULONGLONG offset, PMDL mdl, ULONG mdl_off, ULONG len,
                               UCHAR sl_flags)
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
    sp->Flags = SL_OVERRIDE_VERIFY_VOLUME | sl_flags;
    /*
     * A write to a disk range under a mounted file system is refused (STATUS_ACCESS_DENIED) without this:
     * f2fsvd.sys writes the VHDX through the disk while f2fs.sys may have the partition mounted.
     */
    if (major == IRP_MJ_WRITE)
        sp->Flags |= SL_FORCE_DIRECT_WRITE;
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

