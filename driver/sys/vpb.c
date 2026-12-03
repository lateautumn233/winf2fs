// SPDX-License-Identifier: GPL-3.0-or-later
/*
 * Spare VPBs.
 *
 * Dismounting a volume while file objects still reference its VPB means giving the real device a fresh
 * VPB for the next mount (the old file objects keep routing through the old one). That spare is our pool
 * allocation, and Driver Verifier (rightly) bugchecks 0xC4/0x62 if it is still allocated when the driver
 * unloads. So every spare is recorded with the real device it went to and, once the spare gets mounted
 * and the original can no longer be put back at teardown, the original VPB as well. At unload, with no
 * volume left, the originals go back onto their devices and the spares are freed.
 *
 * VPB fields are only touched under the I/O manager's VPB spin lock; the record list has its own lock
 * and is never held together with it.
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

/* Unload with no volume left: give every device its own VPB back and free all spares */
void f2fs_vpb_restore_all(void)
{
    for (;;) {
        struct spare_vpb *s = NULL;
        PVPB free_vpb = NULL, free_original = NULL;
        KIRQL irql, vpb_irql;

        KeAcquireSpinLock(&g_lock, &irql);
        if (!IsListEmpty(&g_spares)) {
            s = CONTAINING_RECORD(RemoveHeadList(&g_spares), struct spare_vpb, link);
        }
        KeReleaseSpinLock(&g_lock, irql);
        if (!s)
            return;
        IoAcquireVpbSpinLock(&vpb_irql);
        if (s->original && s->real->Vpb == s->vpb && !(s->vpb->Flags & VPB_MOUNTED) && !s->vpb->ReferenceCount) {
            s->original->Flags = s->vpb->Flags & VPB_REMOVE_PENDING;
            s->original->DeviceObject = NULL;
            s->real->Vpb = s->original;
            free_vpb = s->vpb;
        } else {
            /* mounted by someone else meanwhile (RAW, say): the spare stays, the original is unused */
            free_original = s->original;
            if (s->real->Vpb != s->vpb && !s->vpb->ReferenceCount)
                free_vpb = s->vpb;                   /* not on the device any more (cannot happen) */
        }
        IoReleaseVpbSpinLock(vpb_irql);
        if (free_vpb)
            ExFreePoolWithTag(free_vpb, 'bpVF');
        else
            F2LOG("spare VPB %p stays on %p (mounted by someone else): it outlives the driver", s->vpb, s->real);
        if (free_original)
            ExFreePool(free_original);
        ExFreePoolWithTag(s, 'bpVF');
    }
}
