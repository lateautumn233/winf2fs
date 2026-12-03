// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * In-place write test, run in the guest.
 *   writetest.exe D: pinned   volume mounted with InPlaceWrite=1: writes deterministic patterns into
 *                             files/pinned.bin (16 MiB, pinned, all blocks mapped), checks refusals
 *   writetest.exe D: any      volume mounted with InPlaceWrite=2: writes over holes (sparse-100m.bin)
 *                             and unwritten blocks (fallocated-zero.bin, NEW_ADDR) are refused
 * (f2fs fallocate on a pinned file maps whole sections, so a pinned file has no holes to test with.) tests/host/check_write.py
 * applies the same patterns to the original image and compares after the image is pulled back.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; printf("FAIL "); printf(__VA_ARGS__); \
                              printf(" (error %lu)\n", GetLastError()); } } while (0)

/* pattern bytes; keep in sync with check_write.py */
static unsigned char pattern(int which, unsigned long i)
{
    return (unsigned char)(which == 'A' ? i * 7 + 1 : which == 'B' ? i * 13 + 5 : i * 3 + 11);
}

static void fill(unsigned char *p, unsigned long n, int which)
{
    for (unsigned long i = 0; i < n; i++)
        p[i] = pattern(which, i);
}

static int write_at(HANDLE h, unsigned long long off, const void *buf, DWORD len)
{
    OVERLAPPED ov = { 0 };
    DWORD done = 0;
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    return WriteFile(h, buf, len, &done, &ov) && done == len;
}

static int read_at(HANDLE h, unsigned long long off, void *buf, DWORD len)
{
    OVERLAPPED ov = { 0 };
    DWORD done = 0;
    ov.Offset = (DWORD)off;
    ov.OffsetHigh = (DWORD)(off >> 32);
    return ReadFile(h, buf, len, &done, &ov) && done == len;
}

int main(int argc, char **argv)
{
    WCHAR drive[8], path[300];
    const DWORD mib = 1 << 20;
    unsigned char *a = VirtualAlloc(NULL, mib, MEM_COMMIT, PAGE_READWRITE);
    unsigned char *r = VirtualAlloc(NULL, mib, MEM_COMMIT, PAGE_READWRITE);
    unsigned char b[65536];
    HANDLE h, m;
    LARGE_INTEGER size;

    if (argc != 3 || (strcmp(argv[2], "pinned") && strcmp(argv[2], "any"))) {
        fprintf(stderr, "usage: writetest.exe D: pinned|any\n");
        return 2;
    }
    MultiByteToWideChar(CP_ACP, 0, argv[1], -1, drive, 8);
    fill(a, mib, 'A');
    if (!strcmp(argv[2], "any")) {
        static const WCHAR *const holes[] = { L"sparse-100m.bin", L"fallocated-zero.bin" };
        for (int i = 0; i < 2; i++) {
            swprintf(path, 300, L"%ls\\files\\%ls", drive, holes[i]);
            h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                            FILE_FLAG_NO_BUFFERING, NULL);
            CHECK(h != INVALID_HANDLE_VALUE, "write open of %ls", holes[i]);
            if (h == INVALID_HANDLE_VALUE)
                continue;
            CHECK(!write_at(h, 0, a, 8192) && GetLastError() == ERROR_WRITE_PROTECT, "write into %ls", holes[i]);
            CloseHandle(h);
            h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
            CHECK(!write_at(h, 4096, a, 100) && GetLastError() == ERROR_WRITE_PROTECT, "cached write into %ls",
                  holes[i]);
            CloseHandle(h);
        }
        /* inline data lives in the inode block: never writable */
        swprintf(path, 300, L"%ls\\files\\hello.txt", drive);
        h = CreateFileW(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
        CHECK(h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_WRITE_PROTECT, "write open of an inline file");
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
        printf("%s writetest %ls any: %d failures\n", failures ? "FAILED" : "OK", drive, failures);
        return failures ? 1 : 0;
    }

    /* not pinned (and inline): no write access */
    swprintf(path, 300, L"%ls\\files\\one-block.bin", drive);
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    CHECK(h == INVALID_HANDLE_VALUE && GetLastError() == ERROR_WRITE_PROTECT, "write open of an unpinned file");
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);

    swprintf(path, 300, L"%ls\\files\\pinned.bin", drive);
    /* 1. non-cached 1 MiB at 2 MiB, read back non-cached */
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                    FILE_FLAG_NO_BUFFERING | FILE_FLAG_WRITE_THROUGH, NULL);
    CHECK(h != INVALID_HANDLE_VALUE, "non-cached write open of pinned.bin");
    if (h != INVALID_HANDLE_VALUE) {
        CHECK(write_at(h, 2 * mib, a, mib), "non-cached write at 2 MiB");
        CHECK(read_at(h, 2 * mib, r, mib) && !memcmp(a, r, mib), "non-cached read back at 2 MiB");
        CloseHandle(h);
    }

    /* 2. cached, unaligned 64 KiB at 3 MiB + 4196; then flush; read back through a non-cached handle */
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                    NULL);
    CHECK(h != INVALID_HANDLE_VALUE, "cached write open of pinned.bin");
    if (h != INVALID_HANDLE_VALUE) {
        fill(b, sizeof(b), 'B');
        CHECK(write_at(h, 3 * mib + 4196, b, sizeof(b)), "cached write at 3 MiB + 4196");
        CHECK(FlushFileBuffers(h), "FlushFileBuffers");
        GetFileSizeEx(h, &size);
        /* past the end: the size never changes */
        CHECK(!write_at(h, size.QuadPart - 10, b, 20) && GetLastError() == ERROR_DISK_FULL, "write past EOF");
        CHECK(!SetFilePointerEx(h, (LARGE_INTEGER){ .QuadPart = size.QuadPart + 1 }, NULL, FILE_BEGIN) ||
              !SetEndOfFile(h), "SetEndOfFile beyond the size");
        {
            FILETIME ft;
            GetSystemTimeAsFileTime(&ft);
            CHECK(SetFileTime(h, NULL, NULL, &ft), "SetFileTime (accepted, not stored)");
        }
        CloseHandle(h);
        h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                        FILE_FLAG_NO_BUFFERING, NULL);
        CHECK(read_at(h, 3 * mib, r, 2 * 65536) && !memcmp(r + 4196, b, sizeof(b)), "cached write reached the disk");
        CloseHandle(h);
    }

    /* 3. through a writable mapping: 64 KiB of pattern C at 4 MiB */
    h = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0,
                    NULL);
    m = h != INVALID_HANDLE_VALUE ? CreateFileMappingW(h, NULL, PAGE_READWRITE, 0, 0, NULL) : NULL;
    CHECK(m != NULL, "writable mapping of pinned.bin");
    if (m) {
        unsigned char *v = MapViewOfFile(m, FILE_MAP_WRITE, 0, 4 * mib, 65536);
        CHECK(v != NULL, "MapViewOfFile for write");
        if (v) {
            fill(v, 65536, 'C');
            CHECK(FlushViewOfFile(v, 65536), "FlushViewOfFile");
            UnmapViewOfFile(v);
        }
        CloseHandle(m);
    }
    if (h != INVALID_HANDLE_VALUE) {
        CHECK(FlushFileBuffers(h), "FlushFileBuffers after the mapping");
        CloseHandle(h);
    }

    printf("%s writetest %ls pinned: %d failures\n", failures ? "FAILED" : "OK", drive, failures);
    return failures ? 1 : 0;
}
