// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Driver entry: creates the file system device (registered with the I/O manager so that it is offered
 * every new disk volume) and the control device used by f2fsctl.exe.
 * P0 skeleton: mount requests are declined (STATUS_UNRECOGNIZED_VOLUME) after logging what was seen.
 */
#include "f2fs_drv.h"

struct f2fs_global g_f2fs;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_UNLOAD f2fs_unload;
static DRIVER_DISPATCH f2fs_dispatch;

static NTSTATUS complete(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

static NTSTATUS ctl_device_control(PIRP irp, PIO_STACK_LOCATION sp)
{
    ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
    void *buf = irp->AssociatedIrp.SystemBuffer;

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_F2FS_READ_LOG:
        return complete(irp, STATUS_SUCCESS, f2fs_log_drain((char *)buf, out_len));
    case IOCTL_F2FS_GET_INFO: {
        struct f2fs_ctl_info *info = (struct f2fs_ctl_info *)buf;
        if (out_len < sizeof(*info))
            return complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(info, sizeof(*info));
        info->version = WINF2FS_VERSION;
        info->mounted_volumes = (unsigned int)g_f2fs.mounted_volumes;
        info->log_dropped = f2fs_log_dropped();
        RtlStringCbCopyA(info->build, sizeof(info->build), __DATE__ " " __TIME__);
        return complete(irp, STATUS_SUCCESS, sizeof(*info));
    }
    case IOCTL_F2FS_PREPARE_UNLOAD:
        if (g_f2fs.mounted_volumes)
            return complete(irp, STATUS_DEVICE_BUSY, 0);
        if (g_f2fs.fs_registered) {
            F2LOG("before unregister: fs refs %ld attached %p, ctl refs %ld attached %p",
                  g_f2fs.fs_device->ReferenceCount, g_f2fs.fs_device->AttachedDevice,
                  g_f2fs.ctl_device->ReferenceCount, g_f2fs.ctl_device->AttachedDevice);
            IoUnregisterFileSystem(g_f2fs.fs_device);
            g_f2fs.fs_registered = FALSE;
            F2LOG("after unregister: fs refs %ld attached %p", g_f2fs.fs_device->ReferenceCount,
                  g_f2fs.fs_device->AttachedDevice);
        }
        return complete(irp, STATUS_SUCCESS, 0);
    default:
        return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* IRP_MJ_FILE_SYSTEM_CONTROL on the file system device: mount requests */
static NTSTATUS fs_file_system_control(PIRP irp, PIO_STACK_LOCATION sp)
{
    if (sp->MinorFunction == IRP_MN_MOUNT_VOLUME) {
        PDEVICE_OBJECT target = sp->Parameters.MountVolume.DeviceObject;
        PVPB vpb = sp->Parameters.MountVolume.Vpb;
        F2LOG("mount request: device %p vpb %p (P0: declined)", target, vpb);
        return complete(irp, STATUS_UNRECOGNIZED_VOLUME, 0);
    }
    return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static NTSTATUS f2fs_dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    if (dev == g_f2fs.ctl_device) {
        switch (sp->MajorFunction) {
        case IRP_MJ_CREATE:
        case IRP_MJ_CLEANUP:
        case IRP_MJ_CLOSE:
            return complete(irp, STATUS_SUCCESS, 0);
        case IRP_MJ_DEVICE_CONTROL:
            return ctl_device_control(irp, sp);
        default:
            return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        }
    }
    if (dev == g_f2fs.fs_device) {
        switch (sp->MajorFunction) {
        case IRP_MJ_CREATE:
        case IRP_MJ_CLEANUP:
        case IRP_MJ_CLOSE:
            return complete(irp, STATUS_SUCCESS, 0);
        case IRP_MJ_FILE_SYSTEM_CONTROL:
            return fs_file_system_control(irp, sp);
        default:
            return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
        }
    }
    return complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
}

static void f2fs_unload(PDRIVER_OBJECT driver)
{
    UNICODE_STRING link = RTL_CONSTANT_STRING(F2FS_CTL_SYMLINK_NAME);

    F2LOG("unload");
    if (g_f2fs.fs_device) {
        if (g_f2fs.fs_registered)
            IoUnregisterFileSystem(g_f2fs.fs_device);
        IoDeleteDevice(g_f2fs.fs_device);
    }
    IoDeleteSymbolicLink(&link);
    if (g_f2fs.ctl_device)
        IoDeleteDevice(g_f2fs.ctl_device);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    UNICODE_STRING fs_name = RTL_CONSTANT_STRING(L"\\F2fs");
    UNICODE_STRING ctl_name = RTL_CONSTANT_STRING(F2FS_CTL_DEVICE_NAME);
    UNICODE_STRING link = RTL_CONSTANT_STRING(F2FS_CTL_SYMLINK_NAME);
    NTSTATUS status;

    UNREFERENCED_PARAMETER(registry);
    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    f2fs_log_init();
    g_f2fs.driver = driver;

    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = f2fs_dispatch;
    driver->DriverUnload = f2fs_unload;

    status = IoCreateDevice(driver, 0, &ctl_name, FILE_DEVICE_UNKNOWN, FILE_DEVICE_SECURE_OPEN, FALSE,
                            &g_f2fs.ctl_device);
    if (!NT_SUCCESS(status))
        return status;
    status = IoCreateSymbolicLink(&link, &ctl_name);
    if (!NT_SUCCESS(status))
        goto fail;

    status = IoCreateDevice(driver, 0, &fs_name, FILE_DEVICE_DISK_FILE_SYSTEM, 0, FALSE, &g_f2fs.fs_device);
    if (!NT_SUCCESS(status))
        goto fail;
    IoRegisterFileSystem(g_f2fs.fs_device);
    g_f2fs.fs_registered = TRUE;

    F2LOG("loaded, version %u, built " __DATE__ " " __TIME__, WINF2FS_VERSION);
    return STATUS_SUCCESS;

fail:
    f2fs_unload(driver);
    return status;
}
