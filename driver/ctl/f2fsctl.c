// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Guest-side tool for f2fs.sys.
 *   f2fsctl info          driver version, mounted volume count, dropped log bytes
 *   f2fsctl log           print and drain the driver's log ring
 *   f2fsctl log -f        keep draining until Ctrl+C
 *   f2fsctl unload        dismount all volumes and delete the devices so that "sc stop f2fs" unloads
 */
#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <wchar.h>

#include "f2fs_ioctl.h"

static HANDLE open_ctl(void)
{
    HANDLE h = CreateFileW(F2FS_CTL_USER_PATH, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        fprintf(stderr, "cannot open %ls: error %lu (driver not started?)\n", F2FS_CTL_USER_PATH, GetLastError());
    return h;
}

static int cmd_info(HANDLE h)
{
    struct f2fs_ctl_info info;
    DWORD got = 0;
    if (!DeviceIoControl(h, IOCTL_F2FS_GET_INFO, NULL, 0, &info, sizeof(info), &got, NULL)) {
        fprintf(stderr, "IOCTL_F2FS_GET_INFO failed: %lu\n", GetLastError());
        return 1;
    }
    printf("version %u, built %s, mounted volumes %u, log bytes dropped %u\n", info.version, info.build,
           info.mounted_volumes, info.log_dropped);
    return 0;
}

static int cmd_log(HANDLE h, int follow)
{
    static char buf[64 * 1024];
    for (;;) {
        DWORD got = 0;
        if (!DeviceIoControl(h, IOCTL_F2FS_READ_LOG, NULL, 0, buf, sizeof(buf), &got, NULL)) {
            fprintf(stderr, "IOCTL_F2FS_READ_LOG failed: %lu\n", GetLastError());
            return 1;
        }
        if (got)
            fwrite(buf, 1, got, stdout);
        fflush(stdout);
        if (!follow && got < sizeof(buf))
            return 0;
        if (!got)
            Sleep(200);
    }
}

/* Prepare the unload; the log is printed either way (afterwards the control device is gone) */
static int cmd_unload(HANDLE h)
{
    DWORD got = 0;
    BOOL ok = DeviceIoControl(h, IOCTL_F2FS_PREPARE_UNLOAD, NULL, 0, NULL, 0, &got, NULL);
    DWORD err = GetLastError();

    cmd_log(h, 0);
    if (!ok) {
        fprintf(stderr, "IOCTL_F2FS_PREPARE_UNLOAD failed: %lu (files still open on a volume, or a spare VPB still in use: see the log)\n", err);
        return 1;
    }
    printf("ready: run \"sc stop f2fs\"\n");
    return 0;
}

int wmain(int argc, wchar_t **argv)
{
    HANDLE h;
    int ret;

    if (argc < 2) {
        fprintf(stderr, "usage: f2fsctl info | log [-f] | unload\n");
        return 2;
    }
    if (!wcscmp(argv[1], L"unload")) {
        /* an earlier unload request completed meanwhile (the last volume closed): the device is gone */
        h = CreateFileW(L"\\\\.\\F2fsCtl", GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        if (h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_FILE_NOT_FOUND) {
            printf("control device already gone: run \"sc stop f2fs\"\n");
            return 0;
        }
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
    h = open_ctl();
    if (h == INVALID_HANDLE_VALUE)
        return 1;
    if (!wcscmp(argv[1], L"info"))
        ret = cmd_info(h);
    else if (!wcscmp(argv[1], L"unload"))
        ret = cmd_unload(h);
    else if (!wcscmp(argv[1], L"log"))
        ret = cmd_log(h, argc > 2 && !wcscmp(argv[2], L"-f"));
    else {
        fprintf(stderr, "unknown command\n");
        ret = 2;
    }
    CloseHandle(h);
    return ret;
}
