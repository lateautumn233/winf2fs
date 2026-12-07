/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Internal declarations of the f2fs Windows file system driver. */
#ifndef WINF2FS_DRV_H
#define WINF2FS_DRV_H

#include <ntifs.h>
#include <ntstrsafe.h>
#include <ntdddisk.h>

#include "f2fs_core.h"
#include "f2fs_ioctl.h"
#include "devio.h"

#define F2FS_POOL_TAG 'sf2F'

#ifndef IO_REPARSE_TAG_LX_SYMLINK
#define IO_REPARSE_TAG_LX_SYMLINK 0xA000001DL
#endif
#ifndef IO_REPARSE_TAG_AF_UNIX
#define IO_REPARSE_TAG_AF_UNIX 0x80000023L
#endif
#ifndef IO_REPARSE_TAG_LX_FIFO
#define IO_REPARSE_TAG_LX_FIFO 0x80000024L
#endif
#ifndef IO_REPARSE_TAG_LX_CHR
#define IO_REPARSE_TAG_LX_CHR 0x80000025L
#endif
#ifndef IO_REPARSE_TAG_LX_BLK
#define IO_REPARSE_TAG_LX_BLK 0x80000026L
#endif

enum f2fs_node_type {
    F2FS_NODE_VCB = 0xF201,
    F2FS_NODE_FCB = 0xF202,
    F2FS_NODE_CCB = 0xF203,
};

/* VCB flags */
#define VCB_LOCKED      0x01
#define VCB_DISMOUNTED  0x02
#define VCB_VPB_SWAPPED 0x04   /* vcb->vpb was replaced on the real device by spare_vpb (see dismount) */
#define VCB_VPB_RELEASED 0x08  /* vcb->vpb was unmounted in place (no file object referenced it) */

/* FCB flags */
#define FCB_VOLUME      0x01   /* the volume itself (DASD opens) */

/* Which path a read or write took (counters in g_f2fs.io_count / io_bytes) */
enum {
    F2FS_IO_READ_CACHED, F2FS_IO_READ_NOCACHE, F2FS_IO_READ_PAGING, F2FS_IO_READ_FORWARDED,
    F2FS_IO_WRITE_CACHED, F2FS_IO_WRITE_NOCACHE, F2FS_IO_WRITE_PAGING, F2FS_IO_WRITE_FORWARDED,
    F2FS_IO_KINDS
};

struct f2fs_global {
    PDRIVER_OBJECT driver;
    PDEVICE_OBJECT fs_device;      /* \F2fs, registered with IoRegisterFileSystem */
    PDEVICE_OBJECT ctl_device;     /* \Device\F2fsCtl, log and control IOCTLs */
    volatile LONG mounted_volumes;
    BOOLEAN fs_registered;
    BOOLEAN shutdown_registered;
    BOOLEAN unload_requested;      /* f2fsctl unload ran: no new mounts, devices go with the last volume */
    BOOLEAN devices_deleted;       /* the control and file system devices were deleted */
    CHAR unload_busy;              /* f2fs_unload_continue running */
    BOOLEAN trace;                 /* Trace (DWORD under the service key): log every create */
    UNICODE_STRING registry_path;  /* service key, for the InPlaceWrite value */
    ERESOURCE vcbs_lock;           /* vcbs list (shutdown flush) */
    LIST_ENTRY vcbs;
    FAST_IO_DISPATCH fast_io;
    CACHE_MANAGER_CALLBACKS cc_callbacks;
    volatile LONG64 io_count[F2FS_IO_KINDS];   /* read/write requests by path, logged by IOCTL_F2FS_GET_INFO */
    volatile LONG64 io_bytes[F2FS_IO_KINDS];
};

extern struct f2fs_global g_f2fs;

static __inline void f2fs_io_account(int kind, ULONG len)
{
    InterlockedIncrement64(&g_f2fs.io_count[kind]);
    InterlockedAdd64(&g_f2fs.io_bytes[kind], len);
}

typedef struct _F2FS_VCB F2FS_VCB;

/*
 * One per open stream (inode). FsContext of every file object points here, so the FsRtl header must
 * come first. The inode block is read once and stays read-only for the FCB's lifetime.
 */
typedef struct _F2FS_FCB {
    FSRTL_ADVANCED_FCB_HEADER header;
    FAST_MUTEX header_mutex;
    SECTION_OBJECT_POINTERS section;
    ERESOURCE main_resource;
    ERESOURCE paging_resource;
    F2FS_VCB *vcb;
    LIST_ENTRY link;              /* in vcb->fcbs */
    LONG refs;                    /* file objects not yet closed (+1 for the root held by the VCB) */
    LONG handles;                 /* open handles (cleanup not yet seen) */
    ULONG flags;
    SHARE_ACCESS share;
    FILE_LOCK lock;
    ULONG attributes;             /* FILE_ATTRIBUTE_* */
    ULONG reparse_tag;            /* IO_REPARSE_TAG_LX_* for non-regular, non-directory inodes */
    struct f2fs_inode_info ii;
    FAST_MUTEX ext_mutex;         /* serializes building ext */
    volatile LONG ext_state;      /* FCB_EXT_*: ext is usable once FCB_EXT_READY is seen */
    struct f2fs_extents ext;      /* block map for non-cached I/O, see f2fs_fcb_bmap */
} F2FS_FCB;

enum { FCB_EXT_NONE, FCB_EXT_READY, FCB_EXT_FAILED };

/* One per file object (FsContext2) */
typedef struct _F2FS_CCB {
    USHORT node_type;
    UNICODE_STRING path;          /* full path as opened, e.g. "\dir\file" (FileNameInformation, notify) */
    UNICODE_STRING pattern;       /* directory search pattern (upcased when it has wildcards) */
    BOOLEAN pattern_set;
    BOOLEAN pattern_wild;
    BOOLEAN pattern_all;          /* "*" or none: every entry matches */
    ULONG dir_phase;              /* 0: "." next, 1: ".." next, 2: entries from dir_pos */
    ULONGLONG dir_pos;            /* f2fs_readdir resume cursor */
} F2FS_CCB;

/* InPlaceWrite (DWORD under the service key), read at every mount */
enum f2fs_write_policy {
    F2FS_WRITE_NONE = 0,     /* read-only volume (default) */
    F2FS_WRITE_PINNED = 1,   /* overwrite allocated blocks of pinned files only */
    F2FS_WRITE_ANY = 2,      /* overwrite allocated blocks of any plain regular file */
};

struct _F2FS_VCB {
    USHORT node_type;
    LIST_ENTRY global_link;       /* in g_f2fs.vcbs */
    ULONG write_policy;           /* enum f2fs_write_policy, NONE unless the checkpoint is clean */
    PDEVICE_OBJECT volume_device; /* our volume device object; the VCB is its extension */
    PDEVICE_OBJECT target;        /* device the volume is read from (MountVolume.DeviceObject) */
    PDEVICE_OBJECT real_device;   /* vpb->RealDevice */
    PVPB vpb;
    PVPB spare_vpb;               /* our VPB given to the real device at a swapping dismount */
    ULONG sector_size;
    ULONGLONG device_bytes;
    ULONG serial;
    ULONG flags;
    PFILE_OBJECT locked_by;
    struct f2fs_volume vol;
    FAST_MUTEX fcb_lock;          /* fcbs list */
    LIST_ENTRY fcbs;
    volatile LONG open_files;     /* file objects of this volume not yet closed */
    volatile LONG open_handles;   /* handles not yet cleaned up */
    LIST_ENTRY notify_list;
    PNOTIFY_SYNC notify_sync;
    F2FS_FCB *root;
    F2FS_FCB volume_fcb;          /* FsContext of volume (DASD) opens */
};

/* main.c */
void f2fs_unload_continue(void);

/* vpb.c */
void f2fs_vpb_init(void);
BOOLEAN f2fs_vpb_try_lock_device(PDEVICE_OBJECT real);
void f2fs_vpb_unlock_device(PDEVICE_OBJECT real);
PVPB f2fs_vpb_alloc_spare(PDEVICE_OBJECT real);
void f2fs_vpb_free(PVPB vpb, PVPB heir);
void f2fs_vpb_park(PVPB old, PVPB spare);
ULONG f2fs_vpb_reclaim_all(void);

/* log.c */
void f2fs_log_init(void);
void f2fs_log(const char *fmt, ...);
ULONG f2fs_log_drain(char *out, ULONG size);
ULONG f2fs_log_dropped(void);

#define F2LOG(fmt, ...) f2fs_log("%s: " fmt "\n", __func__, ##__VA_ARGS__)

/* util.c */
void *f2fs_alloc(SIZE_T size);
void f2fs_free(void *p);
NTSTATUS f2fs_status(int core_err);
void *f2fs_map_user_buffer(PIRP irp, ULONG len, LOCK_OPERATION op, NTSTATUS *status);
NTSTATUS f2fs_complete(PIRP irp, NTSTATUS status, ULONG_PTR info);
LONGLONG f2fs_nt_time(f2fs_u64 sec, f2fs_u32 nsec);

/* names.c */
#define F2FS_MAX_NAME_WCHARS 512
NTSTATUS f2fs_name_to_nt(const f2fs_u8 *name, f2fs_u32 len, PWCHAR out, ULONG out_chars, ULONG *out_len_chars);
NTSTATUS f2fs_name_from_nt(PCWSTR name, ULONG chars, f2fs_u8 *out, ULONG out_cap, ULONG *out_len);
NTSTATUS f2fs_lookup_nt(F2FS_VCB *vcb, const struct f2fs_inode_info *dir, PCUNICODE_STRING name,
                        BOOLEAN case_sensitive, f2fs_u32 *ino);

/* fcb.c */
NTSTATUS f2fs_fcb_get(F2FS_VCB *vcb, f2fs_u32 ino, F2FS_FCB **out);
void f2fs_fcb_release(F2FS_VCB *vcb, F2FS_FCB *fcb);
/* f2fs_bmap for the I/O paths: an F2FS_ error code, same results */
int f2fs_fcb_bmap(F2FS_VCB *vcb, F2FS_FCB *fcb, f2fs_u64 fblk, f2fs_u32 *addr, f2fs_u32 *run);
void f2fs_fcb_init_volume(F2FS_VCB *vcb);
void f2fs_fcb_free_volume(F2FS_VCB *vcb);
F2FS_CCB *f2fs_ccb_alloc(PCUNICODE_STRING path);
void f2fs_ccb_free(F2FS_CCB *ccb);
ULONG f2fs_inode_attributes(const struct f2fs_inode_info *ii, ULONG *reparse_tag);

/* write.c */
NTSTATUS f2fs_irp_write(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_flush_buffers(F2FS_VCB *vcb, PIRP irp);
BOOLEAN f2fs_fcb_writable(const F2FS_VCB *vcb, const F2FS_FCB *fcb);

/* fsctl.c */
NTSTATUS f2fs_fs_control(PDEVICE_OBJECT dev, PIRP irp);
NTSTATUS f2fs_pnp(F2FS_VCB *vcb, PIRP irp);
void f2fs_vcb_try_teardown(F2FS_VCB *vcb);
void f2fs_vcb_flush(F2FS_VCB *vcb, BOOLEAN purge);
void f2fs_shutdown_flush(void);
void f2fs_dismount_all(void);
ULONG f2fs_read_dword(PCWSTR name);

/* create.c */
NTSTATUS f2fs_create(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_cleanup(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_close(F2FS_VCB *vcb, PIRP irp);

/* dirctrl.c */
NTSTATUS f2fs_directory_control(F2FS_VCB *vcb, PIRP irp);

/* read.c */
NTSTATUS f2fs_irp_read(F2FS_VCB *vcb, PIRP irp);
BOOLEAN f2fs_forward_noncached(F2FS_VCB *vcb, F2FS_FCB *fcb, PIRP irp, ULONGLONG off, ULONG len, NTSTATUS *status);
void f2fs_fast_io_init(void);

/* info.c */
NTSTATUS f2fs_query_information(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_set_information(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_query_volume_information(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_lock_control(F2FS_VCB *vcb, PIRP irp);
NTSTATUS f2fs_get_reparse_point(F2FS_FCB *fcb, void *out, ULONG out_len, ULONG_PTR *written);
NTSTATUS f2fs_build_reparse_buffer(F2FS_FCB *fcb, PREPARSE_DATA_BUFFER *out);

static inline BOOLEAN f2fs_is_volume_fcb(const F2FS_FCB *fcb)
{
    return (fcb->flags & FCB_VOLUME) != 0;
}

#endif
