/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Internal declarations of the f2fs Windows file system driver. */
#ifndef WINF2FS_DRV_H
#define WINF2FS_DRV_H

#include <ntifs.h>
#include <ntstrsafe.h>

#include "f2fs_core.h"
#include "f2fs_ioctl.h"

#define F2FS_POOL_TAG 'sf2F'

struct f2fs_global {
    PDRIVER_OBJECT driver;
    PDEVICE_OBJECT fs_device;      /* \Device\F2fs, registered with IoRegisterFileSystem */
    PDEVICE_OBJECT ctl_device;     /* \Device\F2fsCtl, log and control IOCTLs */
    volatile LONG mounted_volumes;
    BOOLEAN fs_registered;
};

extern struct f2fs_global g_f2fs;

/* log.c */
void f2fs_log_init(void);
void f2fs_log(const char *fmt, ...);
ULONG f2fs_log_drain(char *out, ULONG size);
ULONG f2fs_log_dropped(void);

#define F2LOG(fmt, ...) f2fs_log("%s: " fmt "\n", __func__, ##__VA_ARGS__)

#endif
