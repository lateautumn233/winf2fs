/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Interface between f2fs.sys and f2fsctl.exe (control device \\.\F2fsCtl).
 * Shared by the kernel build (clang-cl, WDK) and the guest tool build (mingw).
 */
#ifndef WINF2FS_IOCTL_H
#define WINF2FS_IOCTL_H

#define F2FS_CTL_DEVICE_NAME   L"\\Device\\F2fsCtl"
#define F2FS_CTL_SYMLINK_NAME  L"\\DosDevices\\F2fsCtl"
#define F2FS_CTL_USER_PATH     L"\\\\.\\F2fsCtl"

#define F2FS_CTL_TYPE 0x8F2F

/* Drain the log ring: output buffer receives text, oldest first; bytes returned may be 0 */
#define IOCTL_F2FS_READ_LOG \
    CTL_CODE(F2FS_CTL_TYPE, 0x800, METHOD_BUFFERED, FILE_READ_ACCESS)

/* Driver version / build information (struct f2fs_ctl_info) */
#define IOCTL_F2FS_GET_INFO \
    CTL_CODE(F2FS_CTL_TYPE, 0x801, METHOD_BUFFERED, FILE_READ_ACCESS)

/*
 * Unregister the file system so that "sc stop" can unload the driver: IoRegisterFileSystem holds a
 * reference on the file system device, so the unload would otherwise stay pending forever.
 * Fails with STATUS_DEVICE_BUSY while volumes are mounted.
 */
#define IOCTL_F2FS_PREPARE_UNLOAD \
    CTL_CODE(F2FS_CTL_TYPE, 0x802, METHOD_BUFFERED, FILE_WRITE_ACCESS)

struct f2fs_ctl_info {
    unsigned int version;
    unsigned int mounted_volumes;
    unsigned int log_dropped;      /* bytes lost because the ring was full */
    char build[64];
};

#define WINF2FS_VERSION 1

#endif
