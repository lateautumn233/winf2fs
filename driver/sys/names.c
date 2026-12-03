// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Name conversion between f2fs (UTF-8 bytes) and Windows (UTF-16).
 *
 * Characters Windows does not allow in a name component (0x01-0x1F and < > : " / \ | ? *) and a
 * trailing '.' or ' ' are mapped to the private-use code point U+F000 + c, as Cygwin and WSL do, so
 * every f2fs name can be listed and opened; the reverse mapping restores the original byte.
 * Invalid UTF-8 is converted with U+FFFD replacements (such names cannot be opened back yet).
 */
#include "f2fs_drv.h"

static BOOLEAN reserved_char(WCHAR c)
{
    return (c >= 0x01 && c <= 0x1F) || c == L'<' || c == L'>' || c == L':' || c == L'"' || c == L'/' ||
           c == L'\\' || c == L'|' || c == L'?' || c == L'*';
}

NTSTATUS f2fs_name_to_nt(const f2fs_u8 *name, f2fs_u32 len, PWCHAR out, ULONG out_chars, ULONG *out_len_chars)
{
    ULONG bytes = 0;
    NTSTATUS status = RtlUTF8ToUnicodeN(out, out_chars * sizeof(WCHAR), &bytes, (PCCH)name, len);
    ULONG n;

    if (!NT_SUCCESS(status) && status != STATUS_SOME_NOT_MAPPED)
        return status;
    n = bytes / sizeof(WCHAR);
    for (ULONG i = 0; i < n; i++) {
        if (reserved_char(out[i]))
            out[i] = (WCHAR)(0xF000 | out[i]);
    }
    if (n && (out[n - 1] == L'.' || out[n - 1] == L' '))
        out[n - 1] = (WCHAR)(0xF000 | out[n - 1]);
    *out_len_chars = n;
    return STATUS_SUCCESS;
}

NTSTATUS f2fs_name_from_nt(PCWSTR name, ULONG chars, f2fs_u8 *out, ULONG out_cap, ULONG *out_len)
{
    WCHAR tmp[F2FS_MAX_NAME_WCHARS];
    ULONG bytes = 0;
    NTSTATUS status;

    if (chars > F2FS_MAX_NAME_WCHARS)
        return STATUS_OBJECT_NAME_INVALID;
    for (ULONG i = 0; i < chars; i++) {
        WCHAR c = name[i];
        if ((c & 0xFF80) == 0xF000) {
            WCHAR orig = c & 0x7F;
            if (reserved_char(orig) || ((orig == L'.' || orig == L' ') && i == chars - 1))
                c = orig;
        }
        tmp[i] = c;
    }
    status = RtlUnicodeToUTF8N((PCHAR)out, out_cap, &bytes, tmp, chars * sizeof(WCHAR));
    if (!NT_SUCCESS(status))
        return status == STATUS_BUFFER_TOO_SMALL ? STATUS_OBJECT_NAME_INVALID : status;
    *out_len = bytes;
    return STATUS_SUCCESS;
}

struct ci_lookup {
    PCUNICODE_STRING want;
    WCHAR buf[F2FS_MAX_NAME_WCHARS];
    f2fs_u32 ino;
    BOOLEAN found;
};

static int ci_cb(void *arg, const f2fs_u8 *name, f2fs_u32 len, f2fs_u32 ino, f2fs_u8 type, f2fs_u64 pos_next)
{
    struct ci_lookup *c = (struct ci_lookup *)arg;
    ULONG n;
    UNICODE_STRING s;

    UNREFERENCED_PARAMETER(type);
    UNREFERENCED_PARAMETER(pos_next);
    if (!NT_SUCCESS(f2fs_name_to_nt(name, len, c->buf, F2FS_MAX_NAME_WCHARS, &n)))
        return 0;
    s.Buffer = c->buf;
    s.Length = s.MaximumLength = (USHORT)(n * sizeof(WCHAR));
    if (!RtlEqualUnicodeString(&s, c->want, TRUE))
        return 0;
    c->ino = ino;
    c->found = TRUE;
    return 1;
}

/* Look a Windows name up in a directory: exact byte match first, then case-insensitive unless asked not to */
NTSTATUS f2fs_lookup_nt(F2FS_VCB *vcb, const struct f2fs_inode_info *dir, PCUNICODE_STRING name,
                        BOOLEAN case_sensitive, f2fs_u32 *ino)
{
    f2fs_u8 utf8[F2FS_NAME_LEN + 1];
    ULONG len = 0;
    f2fs_u8 type;
    NTSTATUS status;
    int err;

    status = f2fs_name_from_nt(name->Buffer, name->Length / sizeof(WCHAR), utf8, F2FS_NAME_LEN, &len);
    if (!NT_SUCCESS(status))
        return STATUS_OBJECT_NAME_NOT_FOUND;
    err = f2fs_lookup(&vcb->vol, dir, utf8, len, ino, &type);
    if (err != F2FS_ENOENT || case_sensitive)
        return f2fs_status(err);

    {
        struct ci_lookup *c = f2fs_alloc(sizeof(*c));
        f2fs_u64 pos = 0;
        if (!c)
            return STATUS_INSUFFICIENT_RESOURCES;
        c->want = name;
        c->found = FALSE;
        err = f2fs_readdir(&vcb->vol, dir, &pos, ci_cb, c);
        status = err ? f2fs_status(err) : c->found ? STATUS_SUCCESS : STATUS_OBJECT_NAME_NOT_FOUND;
        if (c->found)
            *ino = c->ino;
        f2fs_free(c);
    }
    return status;
}
