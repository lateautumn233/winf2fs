// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * f2fsvd.sys: the boot disk inside a VHDX on an f2fs partition (docs/vhdx-boot-plan.md, V3).
 *
 * A boot-start legacy driver that is its own little bus:
 *   - DriverEntry reports a root-enumerated device (IoReportDetectedDevice) and attaches the bus FDO to it;
 *   - a thread polls every disk (as they arrive) for a GPT partition with an f2fs superblock holding
 *     the VHDX (service value VhdxPath, default /vhd/pe.vhdx), opened with the shared boot/bootdisk.c;
 *   - then the bus reports one child PDO that looks like a SCSI disk (hardware IDs as the SCSI port
 *     driver makes them, GenDisk): the inbox disk.sys becomes its function driver and sends SRBs;
 *   - SRBs are served by a worker thread: reads and writes go straight between the request's pages and
 *     the f2fs partition through partial MDLs (bootdisk_map), never through a copy.
 * Writes only overwrite VHDX blocks that are allocated (the boot test disk allocates all of them).
 */
#ifndef WINF2FS_VD_H
#define WINF2FS_VD_H

#include <ntifs.h>
#include <ntstrsafe.h>
#include <ntddstor.h>
#include <ntdddisk.h>
#include <ntddscsi.h>
#include <srb.h>
#include <scsi.h>
#include <wdmguid.h>

#include "bootdisk.h"
#include "devio.h"

#define VD_TAG 'dVfF'
#define VD_DEFAULT_PATH "/vhd/pe.vhdx"
/*
 * Worker threads = requests in flight on the physical disk. 8: the VM's virtio disk scales up to about
 * queue depth 8 (4K random reads); more only queue longer below. Service value WorkerThreads, 1..16.
 */
#define VD_DEFAULT_WORKERS 8
#define VD_MAX_WORKERS 16

enum vd_kind { VD_BUS = 1, VD_DISK = 2 };

struct vd_bus {
    enum vd_kind kind;
    PDEVICE_OBJECT self;
    PDEVICE_OBJECT pdo;            /* from IoReportDetectedDevice */
    PDEVICE_OBJECT lower;
};

struct vd_disk {
    enum vd_kind kind;
    PDEVICE_OBJECT self;
    /* the physical disk holding the f2fs partition */
    PDEVICE_OBJECT target;         /* top of its stack, referenced */
    ULONGLONG part_start;          /* byte offset of the f2fs partition on it */
    ULONGLONG part_bytes;
    struct bootdisk bd;
    BOOLEAN started;
    /* SRB queue, served by g_vd.workers system threads at PASSIVE_LEVEL (one semaphore count per SRB) */
    KSPIN_LOCK lock;
    LIST_ENTRY queue;
    KSEMAPHORE pending;
};

struct vd_global {
    PDRIVER_OBJECT driver;
    UNICODE_STRING registry_path;
    char vhdx_path[256];
    ULONG workers;
    struct vd_bus *bus;
    struct vd_disk *disk;          /* set once the VHDX was found */
};

extern struct vd_global g_vd;

void vd_log(const char *fmt, ...);
#define VDLOG(fmt, ...) vd_log("f2fsvd: " fmt "\r\n", ##__VA_ARGS__)

/* disk.c */
NTSTATUS vd_disk_create(struct vd_disk **out);
NTSTATUS vd_disk_dispatch(struct vd_disk *disk, PIRP irp);
NTSTATUS vd_disk_start_worker(struct vd_disk *disk);

/* vd.c */
NTSTATUS vd_complete(PIRP irp, NTSTATUS status, ULONG_PTR info);

#endif
