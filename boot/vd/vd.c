// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * f2fsvd.sys: driver entry, the bus device and finding the VHDX (see vd.h).
 */
#include "vd.h"

struct vd_global g_vd;

/* the headers only declare this (no INITGUID: ntddstor.h's GUIDs would be defined twice) */
static const GUID disk_iface = { 0x53f56307, 0xb6bf, 0x11d0, { 0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b } };

/* ---- logging: debugger and, when EMS is on, the serial console ---- */

typedef enum { HeadlessCmdPutString = 3 } HEADLESS_CMD;
NTKERNELAPI NTSTATUS HeadlessDispatch(HEADLESS_CMD cmd, PVOID in, SIZE_T in_len, PVOID out, PSIZE_T out_len);

void vd_log(const char *fmt, ...)
{
    char line[256];
    va_list ap;

    va_start(ap, fmt);
    RtlStringCbVPrintfA(line, sizeof(line), fmt, ap);
    va_end(ap);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "%s", line);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL)
        HeadlessDispatch(HeadlessCmdPutString, line, strlen(line) + 1, NULL, NULL);
}

NTSTATUS vd_complete(PIRP irp, NTSTATUS status, ULONG_PTR info)
{
    irp->IoStatus.Status = status;
    irp->IoStatus.Information = info;
    IoCompleteRequest(irp, IO_NO_INCREMENT);
    return status;
}

/* ---- the f2fs partition as f2fs_ops ---- */

static int part_read(void *ctx, f2fs_u64 offset, void *buf, f2fs_u32 len)
{
    struct vd_disk *disk = ctx;
    if (offset > disk->part_bytes || len > disk->part_bytes - offset)
        return F2FS_EIO;
    return NT_SUCCESS(f2fs_device_read(disk->target, disk->part_start + offset, buf, len)) ? F2FS_OK : F2FS_EIO;
}

static void *vd_alloc(void *ctx, f2fs_u32 size)
{
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, size, VD_TAG);
}

static void vd_free(void *ctx, void *ptr)
{
    ExFreePoolWithTag(ptr, VD_TAG);
}

/* ---- finding the VHDX ---- */

/* Is dev (a disk) our own virtual disk? */
static BOOLEAN is_ours(PDEVICE_OBJECT dev)
{
    PDEVICE_OBJECT base = IoGetDeviceAttachmentBaseRef(dev);
    BOOLEAN ours = base->DriverObject == g_vd.driver;
    ObDereferenceObject(base);
    return ours;
}

/* Look at one disk: GPT partitions with an f2fs superblock that hold the VHDX. Fills disk on success. */
static NTSTATUS probe_disk(struct vd_disk *disk, PDEVICE_OBJECT dev)
{
    struct f2fs_ops ops = { disk, part_read, vd_alloc, vd_free };
    DISK_GEOMETRY_EX geo;
    UCHAR *buf = NULL;
    ULONG sector;
    ULONGLONG entries_lba;
    ULONG count, esize;
    NTSTATUS status;

    status = f2fs_device_ioctl(dev, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, NULL, 0, &geo, sizeof(geo));
    if (!NT_SUCCESS(status))
        return status;
    sector = geo.Geometry.BytesPerSector;
    VDLOG("  %llu MiB, %lu-byte sectors", geo.DiskSize.QuadPart >> 20, sector);
    if (sector < 512 || sector > F2FS_BLKSIZE)
        return STATUS_NOT_SUPPORTED;
    buf = ExAllocatePool2(POOL_FLAG_NON_PAGED, F2FS_BLKSIZE, VD_TAG);
    if (!buf)
        return STATUS_INSUFFICIENT_RESOURCES;
    status = f2fs_device_read(dev, sector, buf, sector);                  /* GPT header at LBA 1 */
    if (!NT_SUCCESS(status) || RtlCompareMemory(buf, "EFI PART", 8) != 8) {
        status = STATUS_UNRECOGNIZED_VOLUME;
        goto out;
    }
    entries_lba = *(ULONGLONG UNALIGNED *)(buf + 72);
    count = *(ULONG UNALIGNED *)(buf + 80);
    esize = *(ULONG UNALIGNED *)(buf + 84);
    if (esize < 128 || esize > sector || count > 1024) {
        status = STATUS_UNRECOGNIZED_VOLUME;
        goto out;
    }
    disk->target = dev;
    status = STATUS_NOT_FOUND;
    for (ULONG i = 0; i < count; i++) {
        ULONG per = sector / esize;
        ULONGLONG first, last;
        int err;

        if (i % per == 0 && !NT_SUCCESS(f2fs_device_read(dev, (entries_lba + i / per) * sector, buf, sector)))
            break;
        first = *(ULONGLONG UNALIGNED *)(buf + (i % per) * esize + 32);
        last = *(ULONGLONG UNALIGNED *)(buf + (i % per) * esize + 40);
        if (!first || last < first)
            continue;
        disk->part_start = first * sector;
        disk->part_bytes = (last - first + 1) * sector;
        {
            UCHAR *sb = ExAllocatePool2(POOL_FLAG_NON_PAGED, F2FS_BLKSIZE, VD_TAG);
            BOOLEAN is_f2fs;
            if (!sb) {
                status = STATUS_INSUFFICIENT_RESOURCES;
                break;
            }
            is_f2fs = part_read(disk, 0, sb, F2FS_BLKSIZE) == F2FS_OK && f2fs_probe(sb);
            ExFreePoolWithTag(sb, VD_TAG);
            if (!is_f2fs)
                continue;
        }
        err = bootdisk_open(&disk->bd, &ops, disk->part_bytes, g_vd.vhdx_path);
        VDLOG("f2fs partition %lu (%llu MiB): %s: %s", i + 1, disk->part_bytes >> 20, g_vd.vhdx_path,
              bootdisk_strerror(err));
        if (!err) {
            status = STATUS_SUCCESS;
            break;
        }
    }
out:
    if (!NT_SUCCESS(status)) {
        disk->target = NULL;
    }
    ExFreePoolWithTag(buf, VD_TAG);
    return status;
}

/*
 * The top of the device stack behind a disk interface link, referenced. Opened for FILE_READ_ATTRIBUTES only:
 * such an open of a device does not mount a file system on it (this runs while the boot drivers are still
 * being initialized). I/O goes to the stack without a file object, like partmgr's own.
 */
static NTSTATUS open_disk(PUNICODE_STRING link, PDEVICE_OBJECT *out)
{
    PFILE_OBJECT file;
    PDEVICE_OBJECT dev;
    NTSTATUS status = IoGetDeviceObjectPointer(link, FILE_READ_ATTRIBUTES, &file, &dev);

    if (!NT_SUCCESS(status))
        return status;
    ObReferenceObject(dev);
    ObDereferenceObject(file);
    *out = dev;
    return STATUS_SUCCESS;
}

/* Try one disk interface; on success the child disk is reported to the PnP manager. Poll thread only. */
static void try_disk(PUNICODE_STRING link)
{
    PDEVICE_OBJECT dev;
    struct vd_disk *disk = NULL;
    NTSTATUS status;

    status = open_disk(link, &dev);
    if (!NT_SUCCESS(status)) {
        VDLOG("open %wZ: %#x", link, status);
        return;
    }
    if (is_ours(dev)) {
        ObDereferenceObject(dev);
        return;
    }
    status = vd_disk_create(&disk);
    if (NT_SUCCESS(status))
        status = probe_disk(disk, dev);
    if (!NT_SUCCESS(status)) {
        VDLOG("no VHDX on it: %#x", status);
        if (disk)
            IoDeleteDevice(disk->self);
        ObDereferenceObject(dev);
        return;
    }
    status = vd_disk_start_worker(disk);
    if (!NT_SUCCESS(status)) {
        VDLOG("worker thread: %#x", status);
        return;
    }
    VDLOG("VHDX: %llu MiB virtual disk, %lu-byte sectors, %lu extents", disk->bd.disk_size >> 20,
          disk->bd.sector_size, disk->bd.ext.count);
    g_vd.disk = disk;
    disk->self->Flags &= ~DO_DEVICE_INITIALIZING;
    IoInvalidateDeviceRelations(g_vd.bus->pdo, BusRelations);
}

/* Checksum of a device interface list, to probe again only when it changed */
static ULONG list_sum(PCWSTR l)
{
    ULONG sum = 0;
    for (; *l || l[1]; l++)
        sum = sum * 31 + *l;
    return sum;
}

/*
 * Look for the VHDX until it is found. Polled rather than driven by interface arrival notifications: those
 * are not delivered while the boot drivers are being initialized, which is exactly when the boot disk must
 * show up (WinVBlock polls for the same reason).
 */
static VOID poll_thread(PVOID ctx)
{
    LARGE_INTEGER delay;
    ULONG last = 0, rounds = 0;

    delay.QuadPart = -100 * 10000LL;                  /* 100 ms */
    while (!g_vd.disk) {
        PWSTR links = NULL;

        if (NT_SUCCESS(IoGetDeviceInterfaces(&disk_iface, NULL, 0, &links)) && links) {
            ULONG sum = *links ? list_sum(links) : 0;
            if (sum != last) {
                last = sum;
                for (PWSTR l = links; *l && !g_vd.disk; l += wcslen(l) + 1) {
                    UNICODE_STRING link;
                    RtlInitUnicodeString(&link, l);
                    VDLOG("disk %wZ", &link);
                    try_disk(&link);
                }
            }
            ExFreePool(links);
        }
        if (++rounds % 100 == 0 && !g_vd.disk)
            VDLOG("still no VHDX after %lu s", rounds / 10);
        if (!g_vd.disk)
            KeDelayExecutionThread(KernelMode, FALSE, &delay);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* ---- the bus FDO ---- */

static NTSTATUS forward_sync_done(PDEVICE_OBJECT dev, PIRP irp, PVOID ctx)
{
    KeSetEvent((PKEVENT)ctx, IO_NO_INCREMENT, FALSE);
    return STATUS_MORE_PROCESSING_REQUIRED;
}

static NTSTATUS forward_sync(struct vd_bus *bus, PIRP irp)
{
    KEVENT event;

    KeInitializeEvent(&event, NotificationEvent, FALSE);
    IoCopyCurrentIrpStackLocationToNext(irp);
    IoSetCompletionRoutine(irp, forward_sync_done, &event, TRUE, TRUE, TRUE);
    if (IoCallDriver(bus->lower, irp) == STATUS_PENDING)
        KeWaitForSingleObject(&event, Executive, KernelMode, FALSE, NULL);
    return irp->IoStatus.Status;
}

static NTSTATUS bus_pnp(struct vd_bus *bus, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);
    NTSTATUS status;

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        status = forward_sync(bus, irp);
        if (status == STATUS_NOT_SUPPORTED || NT_SUCCESS(status))
            status = STATUS_SUCCESS;                  /* a detected root device has nothing below to start */
        return vd_complete(irp, status, 0);
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (sp->Parameters.QueryDeviceRelations.Type == BusRelations) {
            PDEVICE_RELATIONS old = (PDEVICE_RELATIONS)irp->IoStatus.Information, rel;
            ULONG n = old ? old->Count : 0, extra = g_vd.disk ? 1 : 0;
            rel = ExAllocatePool2(POOL_FLAG_PAGED, FIELD_OFFSET(DEVICE_RELATIONS, Objects) +
                                  (n + extra + 1) * sizeof(PDEVICE_OBJECT), VD_TAG);
            if (!rel)
                return vd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
            rel->Count = 0;
            for (ULONG i = 0; i < n; i++)
                rel->Objects[rel->Count++] = old->Objects[i];
            if (extra) {
                ObReferenceObject(g_vd.disk->self);
                rel->Objects[rel->Count++] = g_vd.disk->self;
            }
            if (old)
                ExFreePool(old);
            irp->IoStatus.Information = (ULONG_PTR)rel;
            irp->IoStatus.Status = STATUS_SUCCESS;
        }
        break;
    case IRP_MN_QUERY_REMOVE_DEVICE:
    case IRP_MN_QUERY_STOP_DEVICE:
        return vd_complete(irp, STATUS_UNSUCCESSFUL, 0);     /* it carries the boot disk */
    case IRP_MN_QUERY_PNP_DEVICE_STATE:
        irp->IoStatus.Information |= PNP_DEVICE_NOT_DISABLEABLE;
        irp->IoStatus.Status = STATUS_SUCCESS;
        break;
    default:
        break;
    }
    IoSkipCurrentIrpStackLocation(irp);
    return IoCallDriver(bus->lower, irp);
}

static NTSTATUS bus_dispatch(struct vd_bus *bus, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MajorFunction) {
    case IRP_MJ_PNP:
        return bus_pnp(bus, irp);
    case IRP_MJ_POWER:
        PoStartNextPowerIrp(irp);
        IoSkipCurrentIrpStackLocation(irp);
        return PoCallDriver(bus->lower, irp);
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
        return vd_complete(irp, STATUS_SUCCESS, 0);
    default:
        IoSkipCurrentIrpStackLocation(irp);
        return IoCallDriver(bus->lower, irp);
    }
}

static NTSTATUS dispatch(PDEVICE_OBJECT dev, PIRP irp)
{
    enum vd_kind kind = *(enum vd_kind *)dev->DeviceExtension;

    if (kind == VD_BUS)
        return bus_dispatch(dev->DeviceExtension, irp);
    return vd_disk_dispatch(dev->DeviceExtension, irp);
}

/* ---- driver entry ---- */

static void read_config(void)
{
    UNICODE_STRING value = { 0 };
    RTL_QUERY_REGISTRY_TABLE table[2];
    WCHAR buf[256];
    ANSI_STRING ansi;

    RtlStringCbCopyA(g_vd.vhdx_path, sizeof(g_vd.vhdx_path), VD_DEFAULT_PATH);
    g_vd.workers = VD_DEFAULT_WORKERS;
    {
        ULONG workers = 0;
        RTL_QUERY_REGISTRY_TABLE t[2];
        RtlZeroMemory(t, sizeof(t));
        t[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
        t[0].Name = L"WorkerThreads";
        t[0].EntryContext = &workers;
        t[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
        if (NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_vd.registry_path.Buffer, t, NULL, NULL)) &&
            workers)
            g_vd.workers = min(workers, VD_MAX_WORKERS);
    }
    value.Buffer = buf;
    value.MaximumLength = sizeof(buf);
    RtlZeroMemory(table, sizeof(table));
    table[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    table[0].Name = L"VhdxPath";
    table[0].EntryContext = &value;
    table[0].DefaultType = (REG_SZ << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    if (NT_SUCCESS(RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_vd.registry_path.Buffer, table, NULL, NULL)) &&
        value.Length) {
        ansi.Buffer = g_vd.vhdx_path;
        ansi.MaximumLength = sizeof(g_vd.vhdx_path) - 1;
        if (NT_SUCCESS(RtlUnicodeStringToAnsiString(&ansi, &value, FALSE))) {
            g_vd.vhdx_path[ansi.Length] = 0;
            for (char *c = g_vd.vhdx_path; *c; c++)
                if (*c == '\\')
                    *c = '/';
        }
    }
}

/* The bus FDO on the root-enumerated device, then a thread looking for the VHDX */
static NTSTATUS add_device(PDRIVER_OBJECT driver, PDEVICE_OBJECT pdo)
{
    PDEVICE_OBJECT fdo;
    struct vd_bus *bus;
    HANDLE thread;
    NTSTATUS status;

    if (g_vd.bus)
        return STATUS_DEVICE_ALREADY_ATTACHED;          /* one bus is enough */
    status = IoCreateDevice(driver, sizeof(struct vd_bus), NULL, FILE_DEVICE_BUS_EXTENDER, FILE_DEVICE_SECURE_OPEN,
                            FALSE, &fdo);
    if (!NT_SUCCESS(status))
        return status;
    bus = fdo->DeviceExtension;
    RtlZeroMemory(bus, sizeof(*bus));
    bus->kind = VD_BUS;
    bus->self = fdo;
    bus->pdo = pdo;
    bus->lower = IoAttachDeviceToDeviceStack(fdo, pdo);
    if (!bus->lower) {
        IoDeleteDevice(fdo);
        return STATUS_NO_SUCH_DEVICE;
    }
    fdo->Flags &= ~DO_DEVICE_INITIALIZING;
    g_vd.bus = bus;
    VDLOG("bus attached");

    status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, poll_thread, NULL);
    if (!NT_SUCCESS(status)) {
        VDLOG("poll thread: %#x", status);
        return STATUS_SUCCESS;                        /* keep the bus; nothing more to do */
    }
    ZwClose(thread);
    return STATUS_SUCCESS;
}

NTSTATUS DriverEntry(PDRIVER_OBJECT driver, PUNICODE_STRING registry_path)
{
    PDEVICE_OBJECT pdo = NULL;
    ULONG detected = 0, one = 1;
    RTL_QUERY_REGISTRY_TABLE table[2];
    NTSTATUS status;

    g_vd.driver = driver;
    g_vd.registry_path.Buffer = ExAllocatePool2(POOL_FLAG_NON_PAGED, registry_path->Length + sizeof(WCHAR), VD_TAG);
    if (!g_vd.registry_path.Buffer)
        return STATUS_INSUFFICIENT_RESOURCES;
    g_vd.registry_path.MaximumLength = registry_path->Length + sizeof(WCHAR);
    RtlCopyUnicodeString(&g_vd.registry_path, registry_path);
    g_vd.registry_path.Buffer[g_vd.registry_path.Length / sizeof(WCHAR)] = 0;
    read_config();
    VDLOG("loaded, looking for %s on f2fs (built " __DATE__ " " __TIME__ ")", g_vd.vhdx_path);

    for (int i = 0; i <= IRP_MJ_MAXIMUM_FUNCTION; i++)
        driver->MajorFunction[i] = dispatch;
    driver->DriverExtension->AddDevice = add_device;

    /*
     * The root device is reported once and then persists (Root\LEGACY_..., our service): on later boots the PnP
     * manager enumerates it and calls add_device. A volatile registry (WinPE) simply reports it every boot.
     */
    RtlZeroMemory(table, sizeof(table));
    table[0].Flags = RTL_QUERY_REGISTRY_DIRECT | RTL_QUERY_REGISTRY_TYPECHECK;
    table[0].Name = L"Detected";
    table[0].EntryContext = &detected;
    table[0].DefaultType = (REG_DWORD << RTL_QUERY_REGISTRY_TYPECHECK_SHIFT) | REG_NONE;
    RtlQueryRegistryValues(RTL_REGISTRY_ABSOLUTE, g_vd.registry_path.Buffer, table, NULL, NULL);
    if (detected)
        return STATUS_SUCCESS;
    status = IoReportDetectedDevice(driver, InterfaceTypeUndefined, (ULONG)-1, (ULONG)-1, NULL, NULL, FALSE, &pdo);
    if (!NT_SUCCESS(status)) {
        VDLOG("IoReportDetectedDevice: %#x", status);
        return status;
    }
    status = add_device(driver, pdo);
    if (!NT_SUCCESS(status))
        return status;
    RtlWriteRegistryValue(RTL_REGISTRY_ABSOLUTE, g_vd.registry_path.Buffer, L"Detected", REG_DWORD, &one, sizeof(one));
    return STATUS_SUCCESS;
}
