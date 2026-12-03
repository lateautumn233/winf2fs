// SPDX-License-Identifier: GPL-3.0-or-later
/* Synchronous I/O to a lower device, shared by f2fs.sys and f2fsvd.sys. */
#ifndef WINF2FS_DEVIO_H
#define WINF2FS_DEVIO_H

#include <ntifs.h>

/* Read into a caller buffer (pool or other non-paging memory; it is probed and locked through a new MDL) */
NTSTATUS f2fs_device_read(PDEVICE_OBJECT dev, ULONGLONG offset, void *buf, ULONG len);
/* Read or write through a partial MDL of an existing, already locked MDL (paging I/O safe) */
NTSTATUS f2fs_device_rw_mdl(PDEVICE_OBJECT dev, UCHAR major, ULONGLONG offset, PMDL mdl, ULONG mdl_off, ULONG len);
NTSTATUS f2fs_device_rw_mdl_ex(PDEVICE_OBJECT dev, UCHAR major, ULONGLONG offset, PMDL mdl, ULONG mdl_off, ULONG len,
                               UCHAR sl_flags);
NTSTATUS f2fs_device_flush(PDEVICE_OBJECT dev);
NTSTATUS f2fs_device_ioctl(PDEVICE_OBJECT dev, ULONG code, void *in, ULONG in_len, void *out, ULONG out_len);

#endif
