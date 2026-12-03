// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Guest-side check of a mounted f2fs volume against a manifest (TSV made by tests/guest/run.sh from the
 * kernel's manifest JSON). One line per entry:
 *   path(hex utf-8)  type  size  mtime_ns  sha256|-  target(hex)|-  flags(comma list)|-  children|-
 *
 * Per entry: exists with the right type; files: size, mtime and SHA-256 through cached reads (compressed
 * files must be refused); directories: number of children; symlinks: LX reparse point with the right
 * target, and a plain open must fail; fifo/chardev: reparse points.
 * Extra checks: non-cached aligned reads, case-insensitive opens, an unknown stream name.
 *
 * Usage: verify.exe D: manifest.tsv
 */
#include <windows.h>
#include <winioctl.h>
#include <bcrypt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef IO_REPARSE_TAG_LX_SYMLINK
#define IO_REPARSE_TAG_LX_SYMLINK 0xA000001DL
#endif

static int failures, checked, mapped_checks;
static WCHAR drive[8];

#define FAIL(...) do { failures++; printf("FAIL "); printf(__VA_ARGS__); printf("\n"); } while (0)

static int hexval(char c)
{
    return c <= '9' ? c - '0' : (c | 0x20) - 'a' + 10;
}

static size_t unhex(const char *s, unsigned char *out)
{
    size_t n = 0;
    while (s[0] && s[1]) {
        out[n++] = (unsigned char)(hexval(s[0]) << 4 | hexval(s[1]));
        s += 2;
    }
    return n;
}

static BOOL reserved(WCHAR c)
{
    return (c >= 1 && c <= 0x1F) || wcschr(L"<>:\"/\\|?*", c) != NULL;
}

/* f2fs path (utf-8, '/' separated) -> \\?\D:\... with the driver's name mapping */
static void win_path(const unsigned char *utf8, size_t len, WCHAR *out, size_t cap)
{
    WCHAR comp[600];
    size_t o = swprintf(out, cap, L"\\\\?\\%ls\\", drive), i = 0;

    while (i < len) {
        size_t j = i;
        int n;
        while (j < len && utf8[j] != '/')
            j++;
        n = MultiByteToWideChar(CP_UTF8, 0, (const char *)utf8 + i, (int)(j - i), comp, 600);
        for (int k = 0; k < n; k++)
            if (reserved(comp[k]))
                comp[k] = (WCHAR)(0xF000 | comp[k]);
        if (n && (comp[n - 1] == L'.' || comp[n - 1] == L' '))
            comp[n - 1] = (WCHAR)(0xF000 | comp[n - 1]);
        if (o + n + 2 < cap) {
            memcpy(out + o, comp, n * sizeof(WCHAR));
            o += n;
            if (j < len)
                out[o++] = L'\\';
        }
        i = j + 1;
    }
    out[o] = 0;
}

static int sha256_handle(HANDLE h, char hex[65], unsigned long long *bytes, DWORD chunk)
{
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE hash;
    unsigned char digest[32];
    unsigned char *buf = VirtualAlloc(NULL, chunk, MEM_COMMIT, PAGE_READWRITE);
    DWORD got;
    int ok = 1;

    *bytes = 0;
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0);
    BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0);
    for (;;) {
        if (!ReadFile(h, buf, chunk, &got, NULL)) {
            ok = 0;
            break;
        }
        if (!got)
            break;
        BCryptHashData(hash, buf, got, 0);
        *bytes += got;
    }
    BCryptFinishHash(hash, digest, 32, 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    VirtualFree(buf, 0, MEM_RELEASE);
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", digest[i]);
    return ok;
}

/* SHA-256 of a whole file through a read-only mapping (section + paging reads); 0 if mapping fails */
static int sha256_mapped(const WCHAR *path, unsigned long long size, char hex[65])
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), m;
    BCRYPT_ALG_HANDLE alg;
    BCRYPT_HASH_HANDLE hash;
    unsigned char digest[32];
    const unsigned char *view;

    if (h == INVALID_HANDLE_VALUE)
        return 0;
    m = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(h);
    if (!m)
        return 0;
    view = MapViewOfFile(m, FILE_MAP_READ, 0, 0, 0);
    CloseHandle(m);
    if (!view)
        return 0;
    BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0);
    BCryptCreateHash(alg, &hash, NULL, 0, NULL, 0, 0);
    BCryptHashData(hash, (PUCHAR)view, (ULONG)size, 0);
    BCryptFinishHash(hash, digest, 32, 0);
    BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    UnmapViewOfFile(view);
    for (int i = 0; i < 32; i++)
        sprintf(hex + 2 * i, "%02x", digest[i]);
    return 1;
}

/* Map len bytes at off (a multiple of 64 KiB) and compare the start with want */
static int mapped_bytes_equal(const WCHAR *path, unsigned long long off, const char *want)
{
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL), m;
    const char *view;
    int ok;

    if (h == INVALID_HANDLE_VALUE)
        return 0;
    m = CreateFileMappingW(h, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(h);
    if (!m)
        return 0;
    view = MapViewOfFile(m, FILE_MAP_READ, (DWORD)(off >> 32), (DWORD)off, strlen(want));
    CloseHandle(m);
    if (!view)
        return 0;
    ok = !memcmp(view, want, strlen(want));
    UnmapViewOfFile(view);
    return ok;
}

static unsigned long long nt_to_unix_100ns(FILETIME ft)
{
    unsigned long long t = (unsigned long long)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
    return t - 116444736000000000ULL;
}

static void check_file(const WCHAR *path, const char *name, unsigned long long size, unsigned long long mtime_ns,
                       const char *sha, const char *flags)
{
    BOOL refused = strstr(flags, "compressed") || strstr(flags, "encrypted");
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    BY_HANDLE_FILE_INFORMATION bi;
    char hex[65];
    unsigned long long got;

    if (h == INVALID_HANDLE_VALUE) {
        if (!refused)
            FAIL("%s: open error %lu", name, GetLastError());
        return;
    }
    GetFileInformationByHandle(h, &bi);
    if (((unsigned long long)bi.nFileSizeHigh << 32 | bi.nFileSizeLow) != size)
        FAIL("%s: size %lu:%lu != %llu", name, bi.nFileSizeHigh, bi.nFileSizeLow, size);
    if (nt_to_unix_100ns(bi.ftLastWriteTime) != mtime_ns / 100)
        FAIL("%s: mtime differs", name);
    if (bi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        FAIL("%s: attributes %#lx", name, bi.dwFileAttributes);
    if (!sha256_handle(h, hex, &got, 1 << 20)) {
        if (!refused)
            FAIL("%s: read error %lu after %llu bytes", name, GetLastError(), got);
    } else if (refused) {
        FAIL("%s: compressed/encrypted file was readable", name);
    } else if (strcmp(hex, sha) || got != size) {
        FAIL("%s: content %s (%llu bytes) != %s", name, hex, got, sha);
    }
    CloseHandle(h);
    if (!refused && size && size <= 64ull << 20) {
        mapped_checks++;
        if (!sha256_mapped(path, size, hex))
            FAIL("%s: mapping error %lu", name, GetLastError());
        else if (strcmp(hex, sha))
            FAIL("%s: mapped content %s != %s", name, hex, sha);
    }
}

static void check_dir(const WCHAR *path, const char *name, long children)
{
    WCHAR pattern[1100];
    WIN32_FIND_DATAW fd;
    HANDLE f;
    long n = 0;
    DWORD attrs = GetFileAttributesW(path);

    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        FAIL("%s: not a directory (attrs %#lx, error %lu)", name, attrs, GetLastError());
        return;
    }
    swprintf(pattern, 1100, L"%ls%ls*", path, path[wcslen(path) - 1] == L'\\' ? L"" : L"\\");
    f = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
    if (f == INVALID_HANDLE_VALUE) {
        FAIL("%s: enumerate error %lu", name, GetLastError());
        return;
    }
    do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L".."))
            n++;
    } while (FindNextFileW(f, &fd));
    FindClose(f);
    if (children >= 0 && n != children)
        FAIL("%s: %ld children, expected %ld", name, n, children);
}

static void check_reparse(const WCHAR *path, const char *name, const char *type, const unsigned char *target,
                          size_t target_len)
{
    HANDLE h = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    union {
        REPARSE_GUID_DATA_BUFFER g;
        unsigned char raw[MAXIMUM_REPARSE_DATA_BUFFER_SIZE];
    } rp;
    DWORD got = 0, attrs = GetFileAttributesW(path);

    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_REPARSE_POINT))
        FAIL("%s: not a reparse point (attrs %#lx)", name, attrs);
    if (h == INVALID_HANDLE_VALUE) {
        FAIL("%s: open reparse point error %lu", name, GetLastError());
        return;
    }
    if (!DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, NULL, 0, &rp, sizeof(rp), &got, NULL)) {
        FAIL("%s: FSCTL_GET_REPARSE_POINT error %lu", name, GetLastError());
    } else if (!strcmp(type, "symlink")) {
        /* tag, length, reserved, then ULONG version + utf-8 target */
        DWORD tag = *(DWORD *)rp.raw;
        WORD len = *(WORD *)(rp.raw + 4);
        if (tag != IO_REPARSE_TAG_LX_SYMLINK || len != 4 + target_len || memcmp(rp.raw + 12, target, target_len))
            FAIL("%s: reparse tag %#lx len %u does not hold the symlink target", name, tag, len);
    }
    CloseHandle(h);
    if (!strcmp(type, "symlink")) {
        HANDLE p = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        if (p != INVALID_HANDLE_VALUE) {
            FAIL("%s: plain open of an LX symlink succeeded", name);
            CloseHandle(p);
        }
    }
}

static void extra_checks(void)
{
    WCHAR path[300];
    HANDLE h;
    char hex[65], hex2[65];
    unsigned long long got, got2;

    /* case-insensitive open of files/hello.txt */
    swprintf(path, 300, L"%ls\\FILES\\Hello.TXT", drive);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE)
        FAIL("case-insensitive open of FILES\\Hello.TXT: error %lu", GetLastError());
    else
        CloseHandle(h);
    /* exact match wins between readme.txt and README.TXT */
    swprintf(path, 300, L"%ls\\dirs\\case\\README.TXT", drive);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        char buf[16] = { 0 };
        DWORD n;
        ReadFile(h, buf, sizeof(buf) - 1, &n, NULL);
        if (strncmp(buf, "upper", 5))
            FAIL("README.TXT opened the wrong file (%s)", buf);
        CloseHandle(h);
    } else {
        FAIL("open README.TXT: error %lu", GetLastError());
    }
    /* non-cached aligned reads give the same bytes as cached reads */
    swprintf(path, 300, L"%ls\\files\\indirect-8m.bin", drive);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
    if (h == INVALID_HANDLE_VALUE || !sha256_handle(h, hex, &got, 64 * 1024)) {
        FAIL("non-cached read of indirect-8m.bin: error %lu", GetLastError());
    } else {
        HANDLE c = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
        sha256_handle(c, hex2, &got2, 1 << 20);
        CloseHandle(c);
        if (strcmp(hex, hex2) || got != got2)
            FAIL("non-cached and cached reads of indirect-8m.bin differ");
    }
    if (h != INVALID_HANDLE_VALUE)
        CloseHandle(h);
    /* write access is refused */
    h = CreateFileW(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        FAIL("write open succeeded");
        CloseHandle(h);
    } else if (GetLastError() != ERROR_WRITE_PROTECT) {
        FAIL("write open: error %lu, expected ERROR_WRITE_PROTECT", GetLastError());
    }
    /* mapped views far into sparse files (data placed by populate.sh) */
    swprintf(path, 300, L"%ls\\files\\sparse-6g.bin", drive);
    if (!mapped_bytes_equal(path, 6ull << 30, "tail-after-6g"))
        FAIL("mapped view at 6 GiB of sparse-6g.bin: error %lu", GetLastError());
    swprintf(path, 300, L"%ls\\files\\sparse-100m.bin", drive);
    if (!mapped_bytes_equal(path, 50ull << 20, "middle"))
        FAIL("mapped view at 50 MiB of sparse-100m.bin: error %lu", GetLastError());
    /* unknown stream */
    swprintf(path, 300, L"%ls\\files\\hello.txt:nostream", drive);
    h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        FAIL("alternate stream open succeeded");
        CloseHandle(h);
    }
    checked += 7;
}

int main(int argc, char **argv)
{
    static char line[16384];
    FILE *f;
    int verbose = getenv("VERIFY_VERBOSE") != NULL;

    if (argc != 3) {
        fprintf(stderr, "usage: verify.exe D: manifest.tsv\n");
        return 2;
    }
    MultiByteToWideChar(CP_ACP, 0, argv[1], -1, drive, 8);
    f = fopen(argv[2], "rb");
    if (!f) {
        perror(argv[2]);
        return 2;
    }
    while (fgets(line, sizeof(line), f)) {
        char *fields[8] = { 0 };
        unsigned char *raw = malloc(strlen(line) / 2 + 1), target[8192];
        WCHAR path[2048];
        size_t raw_len, target_len = 0;
        int nf = 0;
        char *save = NULL;

        line[strcspn(line, "\r\n")] = 0;
        for (char *t = strtok_s(line, "\t", &save); t && nf < 8; t = strtok_s(NULL, "\t", &save))
            fields[nf++] = t;
        if (nf != 8) {
            free(raw);
            continue;
        }
        raw_len = !strcmp(fields[0], "-") ? 0 : unhex(fields[0], raw);
        win_path(raw, raw_len, path, 2048);
        if (strcmp(fields[5], "-"))
            target_len = unhex(fields[5], target);
        {
            char name[600];
            snprintf(name, sizeof(name), "%.*s", (int)raw_len, raw);
            if (verbose) {
                printf("... %s %s\n", fields[1], name);
                fflush(stdout);
            }
            if (!strcmp(fields[1], "file"))
                check_file(path, name, _strtoui64(fields[2], NULL, 10), _strtoui64(fields[3], NULL, 10), fields[4],
                           fields[6]);
            else if (!strcmp(fields[1], "dir"))
                check_dir(path, name, strcmp(fields[7], "-") ? atol(fields[7]) : -1);
            else
                check_reparse(path, name, fields[1], target, target_len);
        }
        checked++;
        free(raw);
    }
    fclose(f);
    if (verbose) {
        printf("... extra checks\n");
        fflush(stdout);
    }
    extra_checks();
    printf("%s %ls: %d checks (%d also mapped), %d failures\n", failures ? "FAILED" : "OK", drive, checked,
           mapped_checks, failures);
    return failures ? 1 : 0;
}
