// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Driver entry and IRP routing. Three kinds of device objects receive IRPs:
 *   - the control device (\Device\F2fsCtl): log and unload IOCTLs for f2fsctl.exe;
 *   - the file system device (\F2fs): registered with the I/O manager, receives mount requests;
 *   - one volume device per mounted volume (VCB in its extension): everything else.
 */
#include "f2fs_drv.h"

struct f2fs_global g_f2fs;

DRIVER_INITIALIZE DriverEntry;
static DRIVER_UNLOAD f2fs_unload;
static DRIVER_DISPATCH f2fs_dispatch;

static NTSTATUS ctl_device_control(PIRP irp, PIO_STACK_LOCATION sp)
{
    ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
    void *buf = irp->AssociatedIrp.SystemBuffer;

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_F2FS_READ_LOG:
        return f2fs_complete(irp, STATUS_SUCCESS, f2fs_log_drain((char *)buf, out_len));
    case IOCTL_F2FS_GET_INFO: {
        struct f2fs_ctl_info *info = (struct f2fs_ctl_info *)buf;
        if (out_len < sizeof(*info))
            return f2fs_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(info, sizeof(*info));
        info->version = WINF2FS_VERSION;
        info->mounted_volumes = (unsigned int)g_f2fs.mounted_volumes;
        info->log_dropped = f2fs_log_dropped();
        RtlStringCbCopyA(info->build, sizeof(info->build), __DATE__ " " __TIME__);
        return f2fs_complete(irp, STATUS_SUCCESS, sizeof(*info));
    }
    case IOCTL_F2FS_PREPARE_UNLOAD:
        if (g_f2fs.mounted_volumes)
            return f2fs_complete(irp, STATUS_DEVICE_BUSY, 0);
        if (g_f2fs.fs_registered) {
            IoUnregisterFileSystem(g_f2fs.fs_device);
            g_f2fs.fs_registered = FALSE;
            F2LOG("file system unregistered");
        }
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

static NTSTATUS ctl_dispatch(PIRP irp, PIO_STACK_LOCATION sp)
{
    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_DEVICE_CONTROL:
        return ctl_device_control(irp, sp);
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

static NTSTATUS fs_device_dispatch(PDEVICE_OBJECT dev, PIRP irp, PIO_STACK_LOCATION sp)
{
    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        return f2fs_complete(irp, STATUS_SUCCESS, FILE_OPENED);
    case IRP_MJ_CLEANUP:
    case IRP_MJ_CLOSE:
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        return f2fs_fs_control(dev, irp);
    case IRP_MJ_SHUTDOWN:
        /* registered with IoRegisterShutdownNotification: write back writable volumes */
        f2fs_shutdown_flush();
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* Requests on a mounted volume. Handlers complete the IRP; close and PnP may delete the VCB. */
static NTSTATUS volume_dispatch(PDEVICE_OBJECT dev, PIRP irp, PIO_STACK_LOCATION sp)
{
    F2FS_VCB *vcb = (F2FS_VCB *)dev->DeviceExtension;

    switch (sp->MajorFunction) {
    case IRP_MJ_CREATE:
        return f2fs_create(vcb, irp);
    case IRP_MJ_CLEANUP:
        return f2fs_cleanup(vcb, irp);
    case IRP_MJ_CLOSE:
        return f2fs_close(vcb, irp);
    case IRP_MJ_READ:
        return f2fs_irp_read(vcb, irp);
    case IRP_MJ_WRITE:
        return f2fs_irp_write(vcb, irp);
    case IRP_MJ_QUERY_INFORMATION:
        return f2fs_query_information(vcb, irp);
    case IRP_MJ_SET_INFORMATION:
        return f2fs_set_information(vcb, irp);
    case IRP_MJ_QUERY_VOLUME_INFORMATION:
        return f2fs_query_volume_information(vcb, irp);
    case IRP_MJ_SET_VOLUME_INFORMATION:
        return f2fs_complete(irp, STATUS_MEDIA_WRITE_PROTECTED, 0);
    case IRP_MJ_DIRECTORY_CONTROL:
        return f2fs_directory_control(vcb, irp);
    case IRP_MJ_FILE_SYSTEM_CONTROL:
        return f2fs_fs_control(dev, irp);
    case IRP_MJ_LOCK_CONTROL:
        return f2fs_lock_control(vcb, irp);
    case IRP_MJ_DEVICE_CONTROL:
        /* storage IOCTLs on a volume handle belong to the device below */
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(vcb->target, irp);
    case IRP_MJ_PNP:
        return f2fs_pnp(vcb, irp);
    case IRP_MJ_FLUSH_BUFFERS:
        return f2fs_flush_buffers(vcb, irp);
    case IRP_MJ_SHUTDOWN:
        return f2fs_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_QUERY_EA:
    case IRP_MJ_SET_EA:
        return f2fs_complete(irp, STATUS_EAS_NOT_SUPPORTED, 0);
    default:
        return f2fs_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

static NTSTATUS f2fs_dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    BOOLEAN top = FALSE;
    NTSTATUS status;

    if (dev == g_f2fs.ctl_device)
        return ctl_dispatch(irp, sp);

    FsRtlEnterFileSystem();
    if (!IoGetTopLevelIrp()) {
        IoSetTopLevelIrp(irp);
        top = TRUE;
    }
    if (dev == g_f2fs.fs_device)
        status = fs_device_dispatch(dev, irp, sp);
    else
        status = volume_dispatch(dev, irp, sp);
    if (top)
        IoSetTopLevelIrp(NULL);
    FsRtlExitFileSystem();
    return status;
}

static void f2fs_unload(PDRIVER_OBJECT driver)
{
    UNICODE_STRING link = RTL_CONSTANT_STRING(F2FS_CTL_SYMLINK_NAME);

    UNREFERENCED_PARAMETER(driver);
    F2LOG("unload");
    if (g_f2fs.fs_device) {
        if (g_f2fs.shutdown_registered)
            IoUnregisterShutdownNotification(g_f2fs.fs_device);
        if (g_f2fs.fs_registered)
            IoUnregisterFileSystem(g_f2fs.fs_device);
        IoDeleteDevice(g_f2fs.fs_device);
    }
    IoDeleteSymbolicLink(&link);
    if (g_f2fs.ctl_device)
        IoDeleteDevice(g_f2fs.ctl_device);
    ExDeleteResourceLite(&g_f2fs.vcbs_lock);
    if (g_f2fs.registry_path.Buffer)
        ExFreePoolWithTag(g_f2fs.registry_path.Buffer, F2FS_POOL_TAG);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry)
{
    UNICODE_STRING fs_name = RTL_CONSTANT_STRING(L"\\F2fs");
    UNICODE_STRING ctl_name = RTL_CONSTANT_STRING(F2FS_CTL_DEVICE_NAME);
    UNICODE_STRING link = RTL_CONSTANT_STRING(F2FS_CTL_SYMLINK_NAME);
    NTSTATUS status;

    ExInitializeDriverRuntime(DrvRtPoolNxOptIn);
    f2fs_log_init();
    g_f2fs.driver = driver;
    ExInitializeResourceLite(&g_f2fs.vcbs_lock);
    InitializeListHead(&g_f2fs.vcbs);
    /* keep the service key (NUL-terminated) for the per-mount InPlaceWrite lookup */
    g_f2fs.registry_path.Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, registry->Length + sizeof(WCHAR),
                                                  F2FS_POOL_TAG);
    if (g_f2fs.registry_path.Buffer) {
        g_f2fs.registry_path.MaximumLength = registry->Length + sizeof(WCHAR);
        RtlCopyUnicodeString(&g_f2fs.registry_path, registry);
        g_f2fs.registry_path.Buffer[registry->Length / sizeof(WCHAR)] = 0;
    }

    for (ULONG i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = f2fs_dispatch;
    f2fs_fast_io_init();
    driver->FastIoDispatch = &g_f2fs.fast_io;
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
    status = IoRegisterShutdownNotification(g_f2fs.fs_device);
    if (!NT_SUCCESS(status))
        goto fail;
    g_f2fs.shutdown_registered = TRUE;
    IoRegisterFileSystem(g_f2fs.fs_device);
    g_f2fs.fs_registered = TRUE;

    F2LOG("loaded, version %u, built " __DATE__ " " __TIME__, WINF2FS_VERSION);
    return STATUS_SUCCESS;

fail:
    f2fs_unload(driver);
    return status;
}
