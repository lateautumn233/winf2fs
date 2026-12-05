// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * f2fsvd.sys: the child PDO, a SCSI-like disk for the inbox disk.sys (see vd.h).
 *
 * disk.sys / classpnp talk to it the way they talk to a SCSI port driver's PDO: storage property queries
 * (it reports a plain SCSI_REQUEST_BLOCK adapter) and IRP_MJ_SCSI with SRBs. EXECUTE_SCSI SRBs are queued
 * to a worker thread; reads and writes are mapped through the VHDX BAT and the f2fs extents and issued to
 * the physical disk with partial MDLs of the request's MDL (paging I/O must not be copied or re-probed).
 */
#include "vd.h"

#define VENDOR "F2FSVD  "
#define PRODUCT "VHDX ON F2FS    "
#define REVISION "1.0 "
#define SERIAL "F2FSVD0001"
#define MAX_TRANSFER (1024 * 1024)

/* bus type GUID of the child PDO */
static const GUID BusTypeGuid = { 0x6b6c2f2a, 0x1f2e, 0x4a5d, { 0x9e, 0x3f, 0x66, 0x32, 0x66, 0x73, 0x76, 0x64 } };

/* ---- helpers ---- */

static ULONG be32(const UCHAR *p) { return (ULONG)p[0] << 24 | (ULONG)p[1] << 16 | (ULONG)p[2] << 8 | p[3]; }
static ULONG be16(const UCHAR *p) { return (ULONG)p[0] << 8 | p[1]; }
static ULONGLONG be64(const UCHAR *p) { return (ULONGLONG)be32(p) << 32 | be32(p + 4); }
static void put_be32(UCHAR *p, ULONG v) { p[0] = (UCHAR)(v >> 24); p[1] = (UCHAR)(v >> 16); p[2] = (UCHAR)(v >> 8); p[3] = (UCHAR)v; }
static void put_be64(UCHAR *p, ULONGLONG v) { put_be32(p, (ULONG)(v >> 32)); put_be32(p + 4, (ULONG)v); }

static PWCHAR multi_sz(const WCHAR *src, SIZE_T bytes)
{
    PWCHAR p = ExAllocatePool2(POOL_FLAG_PAGED, bytes, VD_TAG);
    if (p)
        RtlCopyMemory(p, src, bytes);
    return p;
}

/* System address of the SRB's data buffer */
static UCHAR *srb_buffer(PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    UCHAR *sys;

    if (!irp->MdlAddress)
        return srb->DataBuffer;
    sys = MmGetSystemAddressForMdlSafe(irp->MdlAddress, NormalPagePriority | MdlMappingNoExecute);
    if (!sys)
        return NULL;
    return sys + ((UCHAR *)srb->DataBuffer - (UCHAR *)MmGetMdlVirtualAddress(irp->MdlAddress));
}

static NTSTATUS srb_done(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR srb_status, NTSTATUS status)
{
    srb->SrbStatus = srb_status;
    if (srb_status == SRB_STATUS_SUCCESS)
        srb->ScsiStatus = SCSISTAT_GOOD;
    return vd_complete(irp, status, NT_SUCCESS(status) ? srb->DataTransferLength : 0);
}

/* sense key << 8 | ASC of the last CHECK CONDITION (worker threads race on it; good enough for a report) */
static volatile USHORT last_sense;

/* CHECK CONDITION with fixed-format sense data */
static NTSTATUS srb_sense(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR key, UCHAR asc, UCHAR ascq)
{
    UCHAR status = SRB_STATUS_ERROR;

    last_sense = (USHORT)(key << 8 | asc);       /* reported with the io counters, see count_srb */
    srb->ScsiStatus = SCSISTAT_CHECK_CONDITION;
    srb->DataTransferLength = 0;
    if (srb->SenseInfoBuffer && srb->SenseInfoBufferLength >= FIELD_OFFSET(SENSE_DATA, AdditionalSenseCodeQualifier) + 1 &&
        !(srb->SrbFlags & SRB_FLAGS_DISABLE_AUTOSENSE)) {
        SENSE_DATA sense;
        ULONG n = min(srb->SenseInfoBufferLength, (ULONG)sizeof(sense));
        RtlZeroMemory(&sense, sizeof(sense));
        sense.ErrorCode = SCSI_SENSE_ERRORCODE_FIXED_CURRENT;
        sense.SenseKey = key;
        sense.AdditionalSenseLength = sizeof(sense) - RTL_SIZEOF_THROUGH_FIELD(SENSE_DATA, AdditionalSenseLength);
        sense.AdditionalSenseCode = asc;
        sense.AdditionalSenseCodeQualifier = ascq;
        RtlCopyMemory(srb->SenseInfoBuffer, &sense, n);
        srb->SenseInfoBufferLength = (UCHAR)n;
        status |= SRB_STATUS_AUTOSENSE_VALID;
    }
    return srb_done(irp, srb, status, STATUS_IO_DEVICE_ERROR);
}

static NTSTATUS srb_illegal(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR asc)
{
    return srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, asc, 0);
}

/* ILLEGAL REQUEST for something this disk does not implement (a VPD or mode page, a service action,
   a command): the class drivers probe for these and take the answer as "absent". The IRP fails as
   the protocol wants; the worker counts it as unsupported, not as an error. */
static NTSTATUS srb_unsupported(PIRP irp, PSCSI_REQUEST_BLOCK srb, UCHAR asc)
{
    srb_sense(irp, srb, SCSI_SENSE_ILLEGAL_REQUEST, asc, 0);
    return STATUS_NOT_SUPPORTED;
}

/* Data-in command: zero the buffer, let fill() write up to cap bytes, report the whole transfer */
static NTSTATUS srb_data_in(PIRP irp, PSCSI_REQUEST_BLOCK srb, const UCHAR *data, ULONG len, ULONG alloc)
{
    UCHAR *buf = srb_buffer(irp, srb);
    ULONG n = min(min(len, alloc), srb->DataTransferLength);

    if (!buf)
        return srb_done(irp, srb, SRB_STATUS_ERROR, STATUS_INSUFFICIENT_RESOURCES);
    RtlZeroMemory(buf, srb->DataTransferLength);
    RtlCopyMemory(buf, data, n);
    return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
}

/* ---- SCSI commands ---- */

static NTSTATUS scsi_inquiry(struct vd_disk *disk, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONG alloc = be16(cdb + 3);
    UCHAR d[64];

    RtlZeroMemory(d, sizeof(d));
    if (!(cdb[1] & 1)) {
        if (cdb[2])
            return srb_unsupported(irp, srb, SCSI_ADSENSE_INVALID_CDB);
        d[0] = DIRECT_ACCESS_DEVICE;
        d[2] = 5;                                   /* SPC-3 */
        d[3] = 2;                                   /* response data format */
        d[4] = 36 - 5;
        RtlCopyMemory(d + 8, VENDOR, 8);
        RtlCopyMemory(d + 16, PRODUCT, 16);
        RtlCopyMemory(d + 32, REVISION, 4);
        return srb_data_in(irp, srb, d, 36, alloc);
    }
    d[1] = cdb[2];
    switch (cdb[2]) {
    case 0x00:                                      /* supported pages */
        d[3] = 3;
        d[4] = 0x00;
        d[5] = 0x80;
        d[6] = 0x83;
        return srb_data_in(irp, srb, d, 7, alloc);
    case 0x80:                                      /* unit serial number */
        d[3] = sizeof(SERIAL) - 1;
        RtlCopyMemory(d + 4, SERIAL, sizeof(SERIAL) - 1);
        return srb_data_in(irp, srb, d, 4 + sizeof(SERIAL) - 1, alloc);
    case 0x83: {                                    /* device identification: one T10 vendor ID descriptor */
        ULONG n = 8 + sizeof(SERIAL) - 1;
        d[4] = 2;                                   /* ASCII */
        d[5] = 1;                                   /* T10 vendor ID, associated with the LU */
        d[7] = (UCHAR)n;
        RtlCopyMemory(d + 8, VENDOR, 8);
        RtlCopyMemory(d + 16, SERIAL, sizeof(SERIAL) - 1);
        d[3] = (UCHAR)(4 + n);
        return srb_data_in(irp, srb, d, 8 + n, alloc);
    }
    default:
        return srb_unsupported(irp, srb, SCSI_ADSENSE_INVALID_CDB);
    }
}

static NTSTATUS scsi_mode_sense(struct vd_disk *disk, PIRP irp, PSCSI_REQUEST_BLOCK srb, BOOLEAN ten)
{
    const UCHAR *cdb = srb->Cdb;
    UCHAR page = cdb[2] & 0x3F, d[64];
    ULONG hdr = ten ? 8 : 4, n = hdr, alloc = ten ? be16(cdb + 7) : cdb[4];

    RtlZeroMemory(d, sizeof(d));
    if (page == MODE_PAGE_CACHING || page == MODE_SENSE_RETURN_ALL) {
        UCHAR *p = d + hdr;
        p[0] = MODE_PAGE_CACHING;
        p[1] = 0x12;
        p[2] = 0x04;              /* WCE: writes may sit in the physical disk's cache, so ask for flushes */
        n += 20;
    } else if (page != 0) {
        return srb_unsupported(irp, srb, SCSI_ADSENSE_INVALID_CDB);
    }
    if (ten) {
        d[0] = (UCHAR)((n - 2) >> 8);
        d[1] = (UCHAR)(n - 2);
    } else {
        d[0] = (UCHAR)(n - 1);
    }
    return srb_data_in(irp, srb, d, n, alloc);
}

static NTSTATUS scsi_rw(struct vd_disk *disk, PIRP irp, PSCSI_REQUEST_BLOCK srb, BOOLEAN write)
{
    const UCHAR *cdb = srb->Cdb;
    ULONG bs = disk->bd.sector_size;
    ULONGLONG lba, blocks, offset, len, done = 0, last = disk->bd.disk_size / bs;
    ULONG mdl_off;
    UCHAR sl;

    switch (cdb[0]) {
    case SCSIOP_READ6:
    case SCSIOP_WRITE6:
        lba = (ULONGLONG)(cdb[1] & 0x1F) << 16 | (ULONGLONG)cdb[2] << 8 | cdb[3];
        blocks = cdb[4] ? cdb[4] : 256;
        break;
    case SCSIOP_READ:
    case SCSIOP_WRITE:
        lba = be32(cdb + 2);
        blocks = be16(cdb + 7);
        break;
    case SCSIOP_READ12:
    case SCSIOP_WRITE12:
        lba = be32(cdb + 2);
        blocks = be32(cdb + 6);
        break;
    default:
        lba = be64(cdb + 2);
        blocks = be32(cdb + 10);
        break;
    }
    if (lba > last || blocks > last - lba)
        return srb_illegal(irp, srb, SCSI_ADSENSE_ILLEGAL_BLOCK);
    len = blocks * bs;
    if (!len)
        return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
    if (len > srb->DataTransferLength || !irp->MdlAddress)
        return srb_illegal(irp, srb, SCSI_ADSENSE_INVALID_CDB);
    offset = lba * bs;
    /* FUA (WRITE 10/12/16 byte 1 bit 3): the data must be on the medium when the command completes */
    sl = write && cdb[0] != SCSIOP_WRITE6 && (cdb[1] & 0x08) ? SL_WRITE_THROUGH : 0;
    mdl_off = (ULONG)((UCHAR *)srb->DataBuffer - (UCHAR *)MmGetMdlVirtualAddress(irp->MdlAddress));
    while (done < len) {
        f2fs_u64 dev, run;
        NTSTATUS status;

        if (bootdisk_map(&disk->bd, offset + done, len - done, &dev, &run))
            return srb_sense(irp, srb, SCSI_SENSE_MEDIUM_ERROR, SCSI_ADSENSE_NO_SENSE, 0);
        if (dev == BOOTDISK_HOLE) {
            UCHAR *buf;
            if (write) {
                VDLOG("write to unallocated VHDX block at %llu refused", offset + done);
                return srb_sense(irp, srb, SCSI_SENSE_DATA_PROTECT, SCSI_ADSENSE_WRITE_PROTECT, 0);
            }
            buf = srb_buffer(irp, srb);
            if (!buf)
                return srb_done(irp, srb, SRB_STATUS_ERROR, STATUS_INSUFFICIENT_RESOURCES);
            RtlZeroMemory(buf + done, (SIZE_T)run);
        } else {
            status = f2fs_device_rw_mdl_ex(disk->target, write ? IRP_MJ_WRITE : IRP_MJ_READ, disk->part_start + dev,
                                           irp->MdlAddress, mdl_off + (ULONG)done, (ULONG)run, sl);
            if (!NT_SUCCESS(status)) {
                VDLOG("%s at %llu (+%llu) failed %#x", write ? "write" : "read", offset + done, run, status);
                return srb_sense(irp, srb, SCSI_SENSE_MEDIUM_ERROR, write ? SCSI_ADSENSE_NO_SENSE : 0x11, 0);
            }
        }
        done += run;
    }
    srb->DataTransferLength = (ULONG)len;
    return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
}

static NTSTATUS scsi_flush(struct vd_disk *disk, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    NTSTATUS status = f2fs_device_flush(disk->target);

    srb->DataTransferLength = 0;
    if (!NT_SUCCESS(status) && status != STATUS_INVALID_DEVICE_REQUEST && status != STATUS_NOT_SUPPORTED) {
        VDLOG("flush failed %#x", status);
        return srb_sense(irp, srb, SCSI_SENSE_MEDIUM_ERROR, SCSI_ADSENSE_NO_SENSE, 0);
    }
    return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
}

static NTSTATUS execute_scsi(struct vd_disk *disk, PIRP irp, PSCSI_REQUEST_BLOCK srb)
{
    const UCHAR *cdb = srb->Cdb;
    ULONGLONG last = disk->bd.disk_size / disk->bd.sector_size - 1;
    UCHAR d[32];

    if (srb->Lun || srb->TargetId || srb->PathId)
        return srb_done(irp, srb, SRB_STATUS_NO_DEVICE, STATUS_NO_SUCH_DEVICE);
    RtlZeroMemory(d, sizeof(d));
    switch (cdb[0]) {
    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
    case SCSIOP_VERIFY:
    case SCSIOP_VERIFY16:
    case SCSIOP_RESERVE_UNIT:
    case SCSIOP_RELEASE_UNIT:
    case SCSIOP_MODE_SELECT:
    case SCSIOP_MODE_SELECT10:
        srb->DataTransferLength = 0;
        return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
    case SCSIOP_INQUIRY:
        return scsi_inquiry(disk, irp, srb);
    case SCSIOP_READ_CAPACITY:
        put_be32(d, last > 0xFFFFFFFF ? 0xFFFFFFFF : (ULONG)last);
        put_be32(d + 4, disk->bd.sector_size);
        return srb_data_in(irp, srb, d, 8, 8);
    case SCSIOP_SERVICE_ACTION_IN16:
        if ((cdb[1] & 0x1F) != SERVICE_ACTION_READ_CAPACITY16)
            return srb_unsupported(irp, srb, SCSI_ADSENSE_INVALID_CDB);
        put_be64(d, last);
        put_be32(d + 8, disk->bd.sector_size);
        return srb_data_in(irp, srb, d, 32, be32(cdb + 10));
    case SCSIOP_MODE_SENSE:
        return scsi_mode_sense(disk, irp, srb, FALSE);
    case SCSIOP_MODE_SENSE10:
        return scsi_mode_sense(disk, irp, srb, TRUE);
    case SCSIOP_REPORT_LUNS:
        put_be32(d, 8);                              /* one LUN, number 0 */
        return srb_data_in(irp, srb, d, 16, be32(cdb + 6));
    case SCSIOP_READ6:
    case SCSIOP_READ:
    case SCSIOP_READ12:
    case SCSIOP_READ16:
        return scsi_rw(disk, irp, srb, FALSE);
    case SCSIOP_WRITE6:
    case SCSIOP_WRITE:
    case SCSIOP_WRITE12:
    case SCSIOP_WRITE16:
        return scsi_rw(disk, irp, srb, TRUE);
    case SCSIOP_SYNCHRONIZE_CACHE:
    case SCSIOP_SYNCHRONIZE_CACHE16:
        return scsi_flush(disk, irp, srb);
    default:
        VDLOG("unsupported CDB %02x %02x %02x", cdb[0], cdb[1], cdb[2]);
        return srb_unsupported(irp, srb, SCSI_ADSENSE_ILLEGAL_COMMAND);
    }
}

/* ---- worker thread ---- */

/* SRB counters, logged at most every 2 s while there is traffic */
static struct {
    KSPIN_LOCK lock;              /* zero-initialized = released */
    ULONG reads, writes, other, errors, unsupported;
    ULONGLONG read_bytes, write_bytes;
    LARGE_INTEGER last;
    /* the last failed SRB, printed with every counter line: a line logged on its own when it fails
       can be lost (HeadlessDispatch drops output while SAC or another thread holds the terminal) */
    UCHAR err_cdb[10], err_function;
    ULONG err_len;
    NTSTATUS err_status;
    USHORT err_sense;
} stats;

static void count_srb(UCHAR function, const UCHAR *cdb, ULONG len, NTSTATUS status)
{
    UCHAR op = cdb[0];
    LARGE_INTEGER now;
    ULONG reads, writes, other, errors, unsupported, elen;
    UCHAR ecdb[10], efunction;
    NTSTATUS estatus;
    USHORT esense;
    ULONGLONG rb, wb;
    BOOLEAN log = FALSE;
    KIRQL irql;

    KeQuerySystemTimePrecise(&now);
    KeAcquireSpinLock(&stats.lock, &irql);
    if (op == SCSIOP_READ6 || op == SCSIOP_READ || op == SCSIOP_READ12 || op == SCSIOP_READ16) {
        stats.reads++;
        stats.read_bytes += len;
    } else if (op == SCSIOP_WRITE6 || op == SCSIOP_WRITE || op == SCSIOP_WRITE12 || op == SCSIOP_WRITE16) {
        stats.writes++;
        stats.write_bytes += len;
    } else {
        stats.other++;
    }
    if (status == STATUS_NOT_SUPPORTED) {     /* srb_unsupported: a probe answered "absent" */
        stats.unsupported++;
    } else if (!NT_SUCCESS(status)) {
        stats.errors++;
        RtlCopyMemory(stats.err_cdb, cdb, sizeof(stats.err_cdb));
        stats.err_function = function;
        stats.err_len = len;
        stats.err_status = status;
        stats.err_sense = last_sense;
    }
    if (now.QuadPart - stats.last.QuadPart >= 2 * 10000000LL) {
        stats.last = now;
        log = TRUE;
    }
    reads = stats.reads, writes = stats.writes, other = stats.other, errors = stats.errors;
    unsupported = stats.unsupported;
    rb = stats.read_bytes, wb = stats.write_bytes;
    RtlCopyMemory(ecdb, stats.err_cdb, sizeof(ecdb));
    efunction = stats.err_function, elen = stats.err_len, estatus = stats.err_status, esense = stats.err_sense;
    KeReleaseSpinLock(&stats.lock, irql);
    if (log)                                     /* vd_log wants PASSIVE_LEVEL: outside the lock */
        VDLOG("io: %lu reads %llu KiB, %lu writes %llu KiB, %lu other (%lu unsupported), %lu errors", reads,
              rb >> 10, writes, wb >> 10, other, unsupported, errors);
    if (log && errors)
        VDLOG("io: last error %#lx (sense %03x) SRB function %u len %lu CDB %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x",
              estatus, esense, efunction, elen, ecdb[0], ecdb[1], ecdb[2], ecdb[3], ecdb[4], ecdb[5], ecdb[6], ecdb[7],
              ecdb[8], ecdb[9]);
}

static VOID worker(PVOID ctx)
{
    struct vd_disk *disk = ctx;

    for (;;) {
        PLIST_ENTRY e;
        PIRP irp;
        PSCSI_REQUEST_BLOCK srb;
        KIRQL irql;

        KeWaitForSingleObject(&disk->pending, Executive, KernelMode, FALSE, NULL);
        KeAcquireSpinLock(&disk->lock, &irql);
        e = IsListEmpty(&disk->queue) ? NULL : RemoveHeadList(&disk->queue);
        KeReleaseSpinLock(&disk->lock, irql);
        if (!e)
            continue;                                /* cannot happen: one count per queued IRP */
        irp = CONTAINING_RECORD(e, IRP, Tail.Overlay.ListEntry);
        srb = IoGetCurrentIrpStackLocation(irp)->Parameters.Scsi.Srb;
        {
            /* read before completion: the class driver may free the SRB in its completion routine */
            BOOLEAN exec = srb->Function == SRB_FUNCTION_EXECUTE_SCSI;
            UCHAR function = srb->Function, cdb[10] = { SCSIOP_SYNCHRONIZE_CACHE };
            ULONG len = srb->DataTransferLength;
            NTSTATUS status;
            if (exec)
                RtlCopyMemory(cdb, srb->Cdb, sizeof(cdb));
            status = exec ? execute_scsi(disk, irp, srb) : scsi_flush(disk, irp, srb);
            count_srb(function, cdb, len, status);
        }
    }
}

/* The worker threads; at least one must start */
NTSTATUS vd_disk_start_worker(struct vd_disk *disk)
{
    ULONG started = 0;
    NTSTATUS status = STATUS_SUCCESS;

    for (ULONG i = 0; i < g_vd.workers; i++) {
        HANDLE thread;
        status = PsCreateSystemThread(&thread, THREAD_ALL_ACCESS, NULL, NULL, NULL, worker, disk);
        if (!NT_SUCCESS(status))
            break;
        ZwClose(thread);
        started++;
    }
    VDLOG("%lu worker threads", started);
    return started ? STATUS_SUCCESS : status;
}

static NTSTATUS queue_srb(struct vd_disk *disk, PIRP irp)
{
    KIRQL irql;

    IoMarkIrpPending(irp);
    KeAcquireSpinLock(&disk->lock, &irql);
    InsertTailList(&disk->queue, &irp->Tail.Overlay.ListEntry);
    KeReleaseSpinLock(&disk->lock, irql);
    KeReleaseSemaphore(&disk->pending, IO_NO_INCREMENT, 1, FALSE);
    return STATUS_PENDING;
}

static NTSTATUS disk_scsi(struct vd_disk *disk, PIRP irp)
{
    PSCSI_REQUEST_BLOCK srb = IoGetCurrentIrpStackLocation(irp)->Parameters.Scsi.Srb;

    switch (srb->Function) {
    case SRB_FUNCTION_EXECUTE_SCSI:
    case SRB_FUNCTION_FLUSH:
    case SRB_FUNCTION_SHUTDOWN:
        return queue_srb(disk, irp);
    case SRB_FUNCTION_CLAIM_DEVICE:
        srb->DataBuffer = disk->self;
        return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
    case SRB_FUNCTION_RELEASE_DEVICE:
    case SRB_FUNCTION_RELEASE_QUEUE:
    case SRB_FUNCTION_FLUSH_QUEUE:
    case SRB_FUNCTION_LOCK_QUEUE:
    case SRB_FUNCTION_UNLOCK_QUEUE:
    case SRB_FUNCTION_ATTACH_DEVICE:
    case SRB_FUNCTION_RESET_BUS:
    case SRB_FUNCTION_RESET_DEVICE:
    case SRB_FUNCTION_RESET_LOGICAL_UNIT:
        srb->DataTransferLength = 0;
        return srb_done(irp, srb, SRB_STATUS_SUCCESS, STATUS_SUCCESS);
    default:
        return srb_done(irp, srb, SRB_STATUS_INVALID_REQUEST, STATUS_INVALID_DEVICE_REQUEST);
    }
}

/* ---- storage property queries ---- */

static NTSTATUS query_property(struct vd_disk *disk, PIRP irp, PIO_STACK_LOCATION sp)
{
    PSTORAGE_PROPERTY_QUERY q = irp->AssociatedIrp.SystemBuffer;
    ULONG out_len = sp->Parameters.DeviceIoControl.OutputBufferLength;
    UCHAR data[sizeof(STORAGE_DEVICE_DESCRIPTOR) + 64];
    ULONG n;

    if (sp->Parameters.DeviceIoControl.InputBufferLength < FIELD_OFFSET(STORAGE_PROPERTY_QUERY, AdditionalParameters))
        return vd_complete(irp, STATUS_INVALID_PARAMETER, 0);
    if (q->PropertyId != StorageDeviceProperty && q->PropertyId != StorageAdapterProperty)
        return vd_complete(irp, STATUS_NOT_SUPPORTED, 0);
    if (q->QueryType == PropertyExistsQuery)
        return vd_complete(irp, STATUS_SUCCESS, 0);
    if (q->QueryType != PropertyStandardQuery)
        return vd_complete(irp, STATUS_NOT_SUPPORTED, 0);
    RtlZeroMemory(data, sizeof(data));
    if (q->PropertyId == StorageDeviceProperty) {
        PSTORAGE_DEVICE_DESCRIPTOR d = (PSTORAGE_DEVICE_DESCRIPTOR)data;
        char *s = (char *)(d + 1);
        d->Version = sizeof(*d);
        d->DeviceType = DIRECT_ACCESS_DEVICE;
        d->BusType = BusTypeScsi;
        d->VendorIdOffset = (ULONG)(s - (char *)d);
        RtlCopyMemory(s, VENDOR, 8);
        s += 9;
        d->ProductIdOffset = (ULONG)(s - (char *)d);
        RtlCopyMemory(s, PRODUCT, 16);
        s += 17;
        d->ProductRevisionOffset = (ULONG)(s - (char *)d);
        RtlCopyMemory(s, REVISION, 4);
        s += 5;
        d->SerialNumberOffset = (ULONG)(s - (char *)d);
        RtlCopyMemory(s, SERIAL, sizeof(SERIAL));
        s += sizeof(SERIAL);
        n = d->Size = (ULONG)(s - (char *)d);
    } else {
        PSTORAGE_ADAPTER_DESCRIPTOR a = (PSTORAGE_ADAPTER_DESCRIPTOR)data;
        a->Version = a->Size = sizeof(*a);
        a->MaximumTransferLength = MAX_TRANSFER;
        a->MaximumPhysicalPages = MAX_TRANSFER / PAGE_SIZE + 1;
        a->AlignmentMask = 0;
        a->BusType = BusTypeScsi;
        a->BusMajorVersion = 2;
        a->SrbType = SRB_TYPE_SCSI_REQUEST_BLOCK;
        a->AddressType = STORAGE_ADDRESS_TYPE_BTL8;
        n = sizeof(*a);
    }
    n = min(n, out_len);
    RtlCopyMemory(irp->AssociatedIrp.SystemBuffer, data, n);
    return vd_complete(irp, STATUS_SUCCESS, n);
}

static NTSTATUS disk_ioctl(struct vd_disk *disk, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->Parameters.DeviceIoControl.IoControlCode) {
    case IOCTL_STORAGE_QUERY_PROPERTY:
        return query_property(disk, irp, sp);
    case IOCTL_SCSI_GET_ADDRESS: {
        PSCSI_ADDRESS a = irp->AssociatedIrp.SystemBuffer;
        if (sp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(*a))
            return vd_complete(irp, STATUS_BUFFER_TOO_SMALL, 0);
        RtlZeroMemory(a, sizeof(*a));
        a->Length = sizeof(*a);
        return vd_complete(irp, STATUS_SUCCESS, sizeof(*a));
    }
    default:
        return vd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

/* ---- PnP ---- */

static NTSTATUS query_id(struct vd_disk *disk, PIRP irp, BUS_QUERY_ID_TYPE type)
{
    static const WCHAR device_id[] = L"SCSI\\Disk&Ven_F2FSVD&Prod_VHDX_ON_F2FS&Rev_1.0";
    static const WCHAR hardware_ids[] = L"SCSI\\DiskF2FSVD__VHDX_ON_F2FS____1.0_\0"
                                        L"SCSI\\DiskF2FSVD__VHDX_ON_F2FS____\0"
                                        L"SCSI\\DiskF2FSVD__\0"
                                        L"SCSI\\F2FSVD__VHDX_ON_F2FS____1\0"
                                        L"F2FSVD__VHDX_ON_F2FS____1\0"
                                        L"GenDisk\0";
    static const WCHAR compatible_ids[] = L"SCSI\\Disk\0SCSI\\RAW\0";
    static const WCHAR instance_id[] = L"0";
    PWCHAR id;

    switch (type) {
    case BusQueryDeviceID: id = multi_sz(device_id, sizeof(device_id)); break;
    case BusQueryHardwareIDs: id = multi_sz(hardware_ids, sizeof(hardware_ids)); break;
    case BusQueryCompatibleIDs: id = multi_sz(compatible_ids, sizeof(compatible_ids)); break;
    case BusQueryInstanceID: id = multi_sz(instance_id, sizeof(instance_id)); break;
    default: return vd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    }
    if (!id)
        return vd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
    return vd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)id);
}

static NTSTATUS disk_pnp(struct vd_disk *disk, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MinorFunction) {
    case IRP_MN_START_DEVICE:
        disk->started = TRUE;
        VDLOG("disk started");
        return vd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_STOP_DEVICE:
    case IRP_MN_QUERY_REMOVE_DEVICE:
        return vd_complete(irp, STATUS_UNSUCCESSFUL, 0);         /* the boot disk */
    case IRP_MN_CANCEL_STOP_DEVICE:
    case IRP_MN_CANCEL_REMOVE_DEVICE:
    case IRP_MN_STOP_DEVICE:
    case IRP_MN_SURPRISE_REMOVAL:
    case IRP_MN_REMOVE_DEVICE:                                   /* still on the bus: keep the device */
        return vd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MN_QUERY_DEVICE_RELATIONS:
        if (sp->Parameters.QueryDeviceRelations.Type == TargetDeviceRelation) {
            PDEVICE_RELATIONS rel = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(DEVICE_RELATIONS), VD_TAG);
            if (!rel)
                return vd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
            rel->Count = 1;
            rel->Objects[0] = disk->self;
            ObReferenceObject(disk->self);
            return vd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)rel);
        }
        break;
    case IRP_MN_QUERY_ID:
        return query_id(disk, irp, sp->Parameters.QueryId.IdType);
    case IRP_MN_QUERY_DEVICE_TEXT: {
        static const WCHAR desc[] = L"f2fs VHDX disk", loc[] = L"VHDX on an f2fs partition";
        if (sp->Parameters.QueryDeviceText.DeviceTextType == DeviceTextDescription) {
            PWCHAR t = multi_sz(desc, sizeof(desc));
            return vd_complete(irp, t ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES, (ULONG_PTR)t);
        }
        if (sp->Parameters.QueryDeviceText.DeviceTextType == DeviceTextLocationInformation) {
            PWCHAR t = multi_sz(loc, sizeof(loc));
            return vd_complete(irp, t ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES, (ULONG_PTR)t);
        }
        break;
    }
    case IRP_MN_QUERY_CAPABILITIES: {
        PDEVICE_CAPABILITIES caps = sp->Parameters.DeviceCapabilities.Capabilities;
        if (caps->Version != 1 || caps->Size < sizeof(*caps))
            return vd_complete(irp, STATUS_UNSUCCESSFUL, 0);
        caps->LockSupported = FALSE;
        caps->EjectSupported = FALSE;
        caps->Removable = FALSE;
        caps->DockDevice = FALSE;
        caps->UniqueID = FALSE;
        caps->SilentInstall = TRUE;
        caps->RawDeviceOK = FALSE;
        caps->SurpriseRemovalOK = FALSE;
        caps->Address = 0;
        caps->UINumber = 0;
        caps->DeviceState[PowerSystemWorking] = PowerDeviceD0;
        for (int s = PowerSystemSleeping1; s < PowerSystemMaximum; s++)
            caps->DeviceState[s] = PowerDeviceD3;
        caps->DeviceWake = PowerDeviceUnspecified;
        caps->SystemWake = PowerSystemUnspecified;
        return vd_complete(irp, STATUS_SUCCESS, 0);
    }
    case IRP_MN_QUERY_BUS_INFORMATION: {
        PPNP_BUS_INFORMATION bi = ExAllocatePool2(POOL_FLAG_PAGED, sizeof(*bi), VD_TAG);
        if (!bi)
            return vd_complete(irp, STATUS_INSUFFICIENT_RESOURCES, 0);
        bi->BusTypeGuid = BusTypeGuid;
        bi->LegacyBusType = Internal;
        bi->BusNumber = 0;
        return vd_complete(irp, STATUS_SUCCESS, (ULONG_PTR)bi);
    }
    case IRP_MN_QUERY_PNP_DEVICE_STATE:
        return vd_complete(irp, STATUS_SUCCESS, irp->IoStatus.Information | PNP_DEVICE_NOT_DISABLEABLE);
    case IRP_MN_DEVICE_USAGE_NOTIFICATION:
        switch (sp->Parameters.UsageNotification.Type) {
        case DeviceUsageTypePaging:
        case DeviceUsageTypeBoot:
            return vd_complete(irp, STATUS_SUCCESS, 0);
        default:
            return vd_complete(irp, STATUS_NOT_SUPPORTED, 0);   /* no crash dump / hibernation on it */
        }
    default:
        break;
    }
    return vd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
}

NTSTATUS vd_disk_dispatch(struct vd_disk *disk, PIRP irp)
{
    PIO_STACK_LOCATION sp = IoGetCurrentIrpStackLocation(irp);

    switch (sp->MajorFunction) {
    case IRP_MJ_SCSI:
        return disk_scsi(disk, irp);
    case IRP_MJ_DEVICE_CONTROL:
        return disk_ioctl(disk, irp);
    case IRP_MJ_PNP:
        return disk_pnp(disk, irp);
    case IRP_MJ_POWER:
        PoStartNextPowerIrp(irp);
        if (sp->MinorFunction == IRP_MN_SET_POWER || sp->MinorFunction == IRP_MN_QUERY_POWER)
            return vd_complete(irp, STATUS_SUCCESS, 0);
        return vd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    case IRP_MJ_CREATE:
    case IRP_MJ_CLOSE:
    case IRP_MJ_CLEANUP:
        return vd_complete(irp, STATUS_SUCCESS, 0);
    case IRP_MJ_SYSTEM_CONTROL:
        return vd_complete(irp, irp->IoStatus.Status, irp->IoStatus.Information);
    default:
        return vd_complete(irp, STATUS_INVALID_DEVICE_REQUEST, 0);
    }
}

NTSTATUS vd_disk_create(struct vd_disk **out)
{
    PDEVICE_OBJECT pdo;
    struct vd_disk *disk;
    NTSTATUS status;

    /* a PDO must have a name */
    status = IoCreateDevice(g_vd.driver, sizeof(struct vd_disk), NULL, FILE_DEVICE_MASS_STORAGE,
                            FILE_AUTOGENERATED_DEVICE_NAME | FILE_DEVICE_SECURE_OPEN, FALSE, &pdo);
    if (!NT_SUCCESS(status))
        return status;
    disk = pdo->DeviceExtension;
    RtlZeroMemory(disk, sizeof(*disk));
    disk->kind = VD_DISK;
    disk->self = pdo;
    KeInitializeSpinLock(&disk->lock);
    InitializeListHead(&disk->queue);
    KeInitializeSemaphore(&disk->pending, 0, MAXLONG);
    pdo->Flags |= DO_DIRECT_IO;
    *out = disk;
    return STATUS_SUCCESS;
}
