// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Spare VPBs.
 *
 * Dismounting a volume while file objects still reference its VPB means giving the real device a fresh
 * VPB for the next mount (the old file objects keep routing through the old one). Every spare is recorded
 * with the real device it went to and, once the spare gets mounted and the original can no longer be put
 * back at teardown, the original VPB as well. At unload, with no volume left, the originals go back onto
 * their devices and the spares are freed.
 *
 * A spare can only be taken back while nothing mounts it: at unload the dismount notification has just
 * made applications reopen the volumes, so a mount (of another file system, f2fs is unregistered by then)
 * may be in progress on it, or opens in flight may hold references on it. Unload waits for the device's
 * DeviceLock and is refused while any spare is still in use (f2fs_vpb_reclaim_all).
 */
#include "f2fs_drv.h"

struct spare_vpb {
    LIST_ENTRY link;
    PVPB vpb;                  /* our allocation */
    PDEVICE_OBJECT real;       /* the device it was given to */
    PVPB original;             /* the device's own VPB, kept until it can be restored (or NULL) */
};

static KSPIN_LOCK g_lock;
static LIST_ENTRY g_spares;

void f2fs_vpb_init(void)
{
    KeInitializeSpinLock(&g_lock);
    InitializeListHead(&g_spares);
}

/*
 * The I/O manager holds the real device's DeviceLock across a whole mount: from reading real->Vpb into
 * the mount IRP until IopMountInitializeVpb marks that VPB mounted. A spare that is being mounted is
 * neither VPB_MOUNTED nor referenced yet, so putting the original VPB back in that window makes the
 * I/O manager finish the mount on a VPB without a DeviceObject (bugcheck 0xA in IopMountInitializeVpb).
 * Swapping back is therefore only done while holding DeviceLock; it is only tried (zero timeout), since
 * the caller may run inside a mount on the same device. FALSE: a mount is in progress, leave the VPB.
 */
BOOLEAN f2fs_vpb_try_lock_device(PDEVICE_OBJECT real)
{
    LARGE_INTEGER zero;

    zero.QuadPart = 0;
    return KeWaitForSingleObject(&real->DeviceLock, Executive, KernelMode, FALSE, &zero) == STATUS_SUCCESS;
}

/* Wait up to 2 s for a mount in progress to finish (at PASSIVE_LEVEL; otherwise only try) */
static BOOLEAN lock_device_wait(PDEVICE_OBJECT real)
{
    LARGE_INTEGER timeout;

    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return f2fs_vpb_try_lock_device(real);
    timeout.QuadPart = -2000LL * 10000;
    return KeWaitForSingleObject(&real->DeviceLock, Executive, KernelMode, FALSE, &timeout) == STATUS_SUCCESS;
}

void f2fs_vpb_unlock_device(PDEVICE_OBJECT real)
{
    KeSetEvent(&real->DeviceLock, IO_NO_INCREMENT, FALSE);
}

static struct spare_vpb *find_locked(PVPB vpb)
{
    for (PLIST_ENTRY e = g_spares.Flink; e != &g_spares; e = e->Flink) {
        struct spare_vpb *s = CONTAINING_RECORD(e, struct spare_vpb, link);
        if (s->vpb == vpb)
            return s;
    }
    return NULL;
}

/* A spare VPB for real, recorded; NULL when out of memory */
PVPB f2fs_vpb_alloc_spare(PDEVICE_OBJECT real)
{
    struct spare_vpb *s = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*s), 'bpVF');
    PVPB vpb = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(VPB), 'bpVF');
    KIRQL irql;

    if (!s || !vpb) {
        if (s)
            ExFreePoolWithTag(s, 'bpVF');
        if (vpb)
            ExFreePoolWithTag(vpb, 'bpVF');
        return NULL;
    }
    vpb->Type = IO_TYPE_VPB;
    vpb->Size = sizeof(VPB);
    vpb->RealDevice = real;
    s->vpb = vpb;
    s->real = real;
    s->original = NULL;
    KeAcquireSpinLock(&g_lock, &irql);
    InsertTailList(&g_spares, &s->link);
    KeReleaseSpinLock(&g_lock, irql);
    return vpb;
}

/*
 * Free a VPB that nothing references any more. If it is one of our spares, its record goes too and a
 * kept original is handed to heir (the VPB now on the device) when heir is a spare as well.
 */
void f2fs_vpb_free(PVPB vpb, PVPB heir)
{
    struct spare_vpb *s, *h;
    PVPB orphan = NULL;
    KIRQL irql;

    KeAcquireSpinLock(&g_lock, &irql);
    s = find_locked(vpb);
    if (s) {
        RemoveEntryList(&s->link);
        if (s->original) {
            h = heir ? find_locked(heir) : NULL;
            if (h && !h->original)
                h->original = s->original;
            else if (s->original != heir)
                orphan = s->original;       /* cannot happen: the chain always ends in a spare */
        }
    }
    KeReleaseSpinLock(&g_lock, irql);
    if (s) {
        ExFreePoolWithTag(s, 'bpVF');
        ExFreePoolWithTag(vpb, 'bpVF');
    } else {
        ExFreePool(vpb);                    /* an I/O manager VPB that became ours at a swap */
    }
    if (orphan)
        ExFreePool(orphan);
}

/*
 * The swapped-out VPB old cannot go back on its device because the spare there is mounted: keep it as
 * that spare's original (if old is the device's own) instead of freeing it.
 */
void f2fs_vpb_park(PVPB old, PVPB spare)
{
    struct spare_vpb *s;
    BOOLEAN parked = FALSE;
    KIRQL irql;

    KeAcquireSpinLock(&g_lock, &irql);
    if (!find_locked(old)) {
        s = find_locked(spare);
        if (s && !s->original) {
            s->original = old;
            parked = TRUE;
        }
    }
    KeReleaseSpinLock(&g_lock, irql);
    if (!parked)
        f2fs_vpb_free(old, spare);          /* old is a spare itself: free it, pass its original on */
}

/*
 * Unload with no volume left: give every device its own VPB back and free the spares. A spare the I/O
 * manager still uses (opens in flight hold references on it, or another file system mounted it) cannot
 * be taken back: its record stays and the count of those is returned, and the driver must not unload yet
 * (Driver Verifier would rightly report the spare as leaked pool, bugcheck 0xC4/0x62).
 */
ULONG f2fs_vpb_reclaim_all(void)
{
    LIST_ENTRY work, keep;
    ULONG left = 0;
    KIRQL irql;

    InitializeListHead(&work);
    InitializeListHead(&keep);
    KeAcquireSpinLock(&g_lock, &irql);
    while (!IsListEmpty(&g_spares))
        InsertTailList(&work, RemoveHeadList(&g_spares));
    KeReleaseSpinLock(&g_lock, irql);

    while (!IsListEmpty(&work)) {
        struct spare_vpb *s = CONTAINING_RECORD(RemoveHeadList(&work), struct spare_vpb, link);
        PVPB free_vpb = NULL;
        BOOLEAN locked = lock_device_wait(s->real);
        KIRQL vpb_irql;

        IoAcquireVpbSpinLock(&vpb_irql);
        if (s->vpb->ReferenceCount || (s->vpb->Flags & VPB_MOUNTED) || !locked) {
            /* in use: keep it */
        } else if (s->real->Vpb != s->vpb) {
            free_vpb = s->vpb;                       /* not on the device any more */
        } else if (s->original) {
            s->original->Flags = s->vpb->Flags & VPB_REMOVE_PENDING;
            s->original->DeviceObject = NULL;
            s->real->Vpb = s->original;
            s->original = NULL;
            free_vpb = s->vpb;
        }
        IoReleaseVpbSpinLock(vpb_irql);
        if (locked)
            f2fs_vpb_unlock_device(s->real);
        if (free_vpb) {
            if (s->original)
                ExFreePool(s->original);             /* the device has another VPB: the original is unused */
            ExFreePoolWithTag(free_vpb, 'bpVF');
            ExFreePoolWithTag(s, 'bpVF');
        } else {
            F2LOG("spare VPB %p on %p still in use (%s, flags %#x, refs %lu, volume device %p)", s->vpb, s->real,
                  locked ? "referenced or mounted" : "mount in progress", s->vpb->Flags, s->vpb->ReferenceCount,
                  s->vpb->DeviceObject);
            InsertTailList(&keep, &s->link);
            left++;
        }
    }
    KeAcquireSpinLock(&g_lock, &irql);
    while (!IsListEmpty(&keep))
        InsertTailList(&g_spares, RemoveHeadList(&keep));
    KeReleaseSpinLock(&g_lock, irql);
    return left;
}
