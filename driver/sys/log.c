// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * In-memory log ring, drained by f2fsctl.exe through IOCTL_F2FS_READ_LOG; every line also goes to
 * DbgPrintEx. Safe at IRQL <= DISPATCH_LEVEL.
 */
#include "f2fs_drv.h"

#define LOG_RING_SIZE (256 * 1024)

static char g_ring[LOG_RING_SIZE];
static ULONG g_head;      /* next byte to write */
static ULONG g_used;      /* bytes not yet drained */
static ULONG g_dropped;
static KSPIN_LOCK g_lock;

void f2fs_log_init(void)
{
    KeInitializeSpinLock(&g_lock);
}

void f2fs_log(const char *fmt, ...)
{
    char line[512];
    va_list ap;
    size_t len = 0;
    KIRQL irql;
    LARGE_INTEGER now;
    TIME_FIELDS tf;
    int prefix;

    KeQuerySystemTimePrecise(&now);
    ExSystemTimeToLocalTime(&now, &now);
    RtlTimeToTimeFields(&now, &tf);
    prefix = 0;
    if (NT_SUCCESS(RtlStringCbPrintfA(line, sizeof(line), "%02u:%02u:%02u.%03u ", tf.Hour, tf.Minute,
                                      tf.Second, tf.Milliseconds)))
        prefix = 13;
    va_start(ap, fmt);
    RtlStringCbVPrintfA(line + prefix, sizeof(line) - prefix, fmt, ap);
    va_end(ap);
    RtlStringCbLengthA(line, sizeof(line), &len);

    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_INFO_LEVEL, "f2fs: %s", line + prefix);

    KeAcquireSpinLock(&g_lock, &irql);
    for (size_t i = 0; i < len; i++) {
        if (g_used == LOG_RING_SIZE) {
            g_dropped += (ULONG)(len - i);
            break;
        }
        g_ring[g_head] = line[i];
        g_head = (g_head + 1) % LOG_RING_SIZE;
        g_used++;
    }
    KeReleaseSpinLock(&g_lock, irql);
}

ULONG f2fs_log_drain(char *out, ULONG size)
{
    KIRQL irql;
    ULONG n, tail;

    KeAcquireSpinLock(&g_lock, &irql);
    n = g_used < size ? g_used : size;
    tail = (g_head + LOG_RING_SIZE - g_used) % LOG_RING_SIZE;
    for (ULONG i = 0; i < n; i++)
        out[i] = g_ring[(tail + i) % LOG_RING_SIZE];
    g_used -= n;
    KeReleaseSpinLock(&g_lock, irql);
    return n;
}

ULONG f2fs_log_dropped(void)
{
    return g_dropped;
}
