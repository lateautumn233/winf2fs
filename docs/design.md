# winf2fs 技术文档

## 1. 背景

手机 warsaw 的 `/data` 是 f2fs，套在 dm-default-key 之下：

```
dmctl table userdata: default-key, aes-xts-plain64 ... sector_size:4096 iv_large_sectors wrappedkey_v0
fstab: metadata_encryption=aes-256-xts:wrappedkey_v0
       fileencryption=aes-256-xts:aes-256-cts:v2+inlinecrypt_optimized+wrappedkey_v0
mount: inlinecrypt, compress_mode=user, compress_cache, atgc, age_extent_cache, checkpoint=fs
/sys/fs/f2fs/dm-61/features: encryption, extra_attr, projquota, quota_ino, verity, casefold, pin_file
```

f2fs 的元数据也被 HWKM 包装密钥加密。本项目先完成"不加密 f2fs"的 Windows 驱动，加密层另做。
测试镜像的 phone 分区按上面这组特性生成（没有 compression、inode_checksum、flexible_inline_xattr）。

## 2. 目录结构

```
winf2fs/
  build.sh            统一构建入口（默认构建并签名 | nosign | host）
  core/               可移植 f2fs 只读核心（无 libc，宿主与内核共用）
  driver/sys/         Windows 文件系统驱动 f2fs.sys（write.c 为原地写）
  driver/ctl/         客户机工具 f2fsctl.exe（读日志、准备卸载）
  tests/image/        测试镜像生成（mkimage.sh / populate.sh / manifest.py）
  tests/host/         宿主侧核心库测试（walk.c + run.py）、写测试的宿主检查 check_write.py
  tests/guest/        客户机测试：verify.c/run.sh 只读校验、writetest.c/write.sh 原地写、exec/ 可执行文件
  tools/              vmdisk.py（VM 挂盘）、deploy.sh（部署到客户机）、minidump.py（蓝屏转储）
  docs/               plan.md 计划 / progress.md 进度 / design.md 本文
  build/              产物（不入库）
```

源码注释一律英文；文档中文。

## 3. 盘上格式要点（以 6.6 内核为准）

- superblock 在字节偏移 1024，两份（块 0 与块 1）；magic 0xF2F52010；只支持 4 KiB 块、512 块/段。
  sb_checksum 特性时 crc 覆盖 `[0, checksum_offset)`。
- f2fs 的 crc32：crc32_le 多项式，初值 F2FS_SUPER_MAGIC，无最终取反。
- checkpoint 两个 pack（cp_blkaddr 与其后一段），取头尾两块 CRC 有效、版本相同且版本较大者。
  checksum_offset 可小于 4092（large NAT bitmap），此时 CRC 跳过校验和字段继续算到块尾。
- cp 块后紧跟 cp_payload 个块，要拼成连续缓冲区；NAT 版本位图位置按内核 `__bitmap_ptr`：
  large NAT bitmap 标志时在 `sit_nat_version_bitmap + 4`，有 payload 时在 `sit_nat_version_bitmap`，
  否则在 `sit_nat_version_bitmap + sit_ver_bitmap_bytesize`。位图按 MSB 优先取位。
- NAT 块地址 = `nat_blkaddr + (blk_off << 1) - (blk_off & (blocks_per_seg - 1))`，位图置位时加一段。
  热数据 curseg summary 里的 NAT journal 优先（compact summary 在 cp_pack_start_sum 块开头；否则按
  CP_UMOUNT_FLAG 取 `pack + total - (6 或 3 + 1)` 块的 SUM_ENTRY_SIZE 偏移处）；journal 里 block_addr=0 表示已释放。
- inode：`extra_isize = i_extra_isize/4`（F2FS_EXTRA_ATTR 时）；inline xattr 槽数：有 flexible_inline_xattr
  特性用 `i_inline_xattr_size`，否则 inline xattr 或 inline dentry 的 inode 固定 50，其他为 0。
  `addrs_per_inode = 923 - extra_isize - inline_xattr`；数据地址从 `i_addr[extra_isize]` 起；
  inline 区从 `i_addr[extra_isize + 1]` 起，长 `4 * (addrs_per_inode - 1)`。
- 块映射按 `get_node_path`：inode 内 → 2 个直接节点（各 1018）→ 2 个间接 → 1 个双重间接；
  NULL_ADDR 和 NEW_ADDR（fallocate 未写）都读为 0，COMPRESS_ADDR 不支持。节点 footer 的 nid/ino 要校验。
- 目录：inline dentry（布局随 max_inline 计算）或 4 KiB dentry 块（214 槽）；多级哈希目录的未分配桶是洞。
  枚举按 i_size 扫描全部块，不依赖哈希，所以 casefold 目录也能正确列出。

## 4. 核心库接口

见 `core/f2fs_core.h`。要点：
- 读回调只接受 4 KiB 对齐的偏移/长度；内存分配由调用方注入（内核里用分页/非分页池）。
- 挂载后 `f2fs_volume` 只读、可并发；每次调用自己分配临时块。
- `f2fs_bmap` 返回连续长度 run，整棵子树为洞时直接报告到子树末尾（6 GiB 稀疏文件从分钟级降到秒级）。
- readdir 游标 `pos = 块号 << 8 | 槽位`，回调给出 pos_next 供续读。

## 5. Windows 构建与加载的坑

- **lld-link 默认 TERMINAL_SERVER_AWARE**：内核加载器拒绝带这个标志的驱动，`sc start` 报 487，
  DriverEntry 不会执行。链接加 `/tsaware:no`。
- 段属性要显式不分页：`/section:.text,PRE /section:.rdata,PR /section:.data,PRW /section:.pdata,PR`。
- libcntpr 带进来的 load config 声明了 CF_INSTRUMENTED 却没有函数表；编译和链接都加 `/guard:cf`，
  生成真实的 CFG 表。
- 文件系统驱动作为 `type= filesys start= demand` 服务安装即可（testsigning 下不需要 INF/CAT），
  ImagePath 存为 `\??\C:\winf2fs\f2fs-<sha>.sys`。
- 已加载的驱动映像文件被锁，不能覆盖，所以每次构建换文件名。
- 卸载：`IoRegisterFileSystem` 给驱动对象置 DRVO_BASE_FILESYSTEM_DRIVER（0x80，注销不清），
  `IopCheckUnloadDriver` 对这种驱动只要还有设备对象就不调 DriverUnload，只标卸载挂起（控制设备随后
  返回 433）。所以卸载分两步：`f2fsctl unload` 注销、卸下所有卷、删除控制设备和文件系统设备；
  再 `sc stop`。卷上还有打开文件时请求保持武装，最后一个卷拆除时自动完成。
- 服务键下 `LastUnload`：DriverEntry 写 0、DriverUnload 写 1，用来确认卸载例程真的跑了。

## 6. 驱动结构与并发约定

- 设备对象：控制设备 `\Device\F2fsCtl`（日志/卸载 IOCTL）、文件系统设备 `\F2fs`（收挂载请求）、
  每个卷一个卷设备（扩展里是 VCB）。
- FCB 一个 inode 一个，挂在 `vcb->fcbs`（FAST_MUTEX 保护，读 inode 在锁外）；CCB 一个文件对象一个。
- 核心库的 `f2fs_volume` 挂载后只读，所有缓冲按调用分配，**不需要任何锁**，可多线程并发调用。
- 锁：main_resource 只在缓存读（共享，跨 CcCopyRead）和目录枚举（独占，仅目录 FCB，目录不进缓存）时拿；
  paging_resource 只在 section/flush/mod-write 回调里共享拿；预读回调不拿锁，只设 top-level IRP。
  任何回调都不能独占文件 FCB 的 main_resource，否则见下面的死锁。
- 下层读 `f2fs_device_read` 必须用异步 IRP + 完成例程：它会在分页 I/O（APC_LEVEL）里被调用，
  IoBuildSynchronousFsdRequest 的 APC 完成在那里永远投不进去。
- 文件数据读（`read.c` 的 read_extents）：整块部分按 f2fs_bmap 的连续区段，用 `f2fs_device_read_mdl`
  把**原请求 MDL 的部分 MDL**（IoBuildPartialMdl）发给下层，洞直接清零；不对齐的头尾、inline 数据、
  没有 MDL 的内核调用者走核心库 + 4 KiB bounce。**绝不能对分页读的页再做 MmProbeAndLockPages
  (IoWriteAccess)**：会把 PFN 标脏，映像节页被 modified page writer 扫到即蓝屏 0x1A/0x8840。
  `f2fs_device_read`（会探测锁页）只用于核心库自己的池缓冲。
- 卸卷：FsRtlNotifyCleanupAll → 对每个 FCB 回写（可写卷）+ MmFlushImageSection + CcPurgeCacheSection
  （期间给 open_files 加 1，防止由此触发的 close 把 VCB 删掉）→ VPB：没有文件对象引用时原地清
  VPB_MOUNTED；否则给真实设备换上我们的备用 VPB。最后一个文件对象关闭时删 VCB。
- 备用 VPB（vpb.c）：每个都登记（设备、原 VPB）。拆除时备用 VPB 还没被挂载就把原 VPB 换回并释放备用；
  已被（或正在被）新挂载占用则保留原 VPB，卸载时（已无卷）统一换回。
  - 换回必须先 try 拿真实设备的 `DeviceLock`（零超时）：IopMountVolume 从读 `real->Vpb` 发挂载 IRP
    到 IopMountInitializeVpb 置 VPB_MOUNTED 全程持有它（DEVICE_OBJECT+0x118），这段时间里正在挂载的
    备用 VPB 既没 VPB_MOUNTED 也没引用计数。不加锁换回会让 I/O 管理器在 DeviceObject 为 NULL 的 VPB
    上收尾，蓝屏 0xA（写 0x4C，IopMountInitializeVpb）。拿不到锁就当作已被挂载处理。
  - 卸载时备用 VPB 不一定都能收回：卸卷通知让应用（PnP 卷句柄通知）先关句柄再重开，这时 f2fs 已注销，
    I/O 管理器拿备用 VPB 去试别的文件系统，实测 NTFS 的卷设备挂在上面、引用计数 12–14，几秒不降。
    这块 VPB 已经归 I/O 管理器，不能释放；不收回就卸载，Verifier 报 0xC4/0x62（剩一块 0x60 字节 =
    sizeof(VPB)）。所以 `f2fs_vpb_reclaim_all` 等 `DeviceLock`（PASSIVE 下最多 2 s）后能收的收，
    收不了的记录保留、`f2fsctl unload` 返回 BUSY、设备不删；`deploy.sh` 每秒重试 10 次，仍不行就重启。
    注意 Verifier 的导入挂钩也覆盖 `MmGetSystemRoutineAddress`，绕过分配统计行不通（也不该这样做）。
- 卷事件：挂载、卸卷、锁 / 锁失败 / 解锁时用 `IoCreateStreamFileObjectLite` 建一个流文件对象调
  `FsRtlNotifyVolumeEvent`（只在真实设备当前 VPB 就是本卷的时候，流文件对象会引用设备当前的 VPB）。
  Explorer 缓存卷标和文件系统名，只在收到这些事件时刷新：不发的话属性页里卷标和"文件系统"一直空白。
- 只读卷（InPlaceWrite=0）：写类请求返回 STATUS_MEDIA_WRITE_PROTECTED，卷属性带 FILE_READ_ONLY_VOLUME；
  `System Volume Information` 的创建请求被拒是正常日志。

## 7. 原地写（write.c）

- 开关（服务键 `HKLM\SYSTEM\CurrentControlSet\Services\f2fs`，DWORD，每次挂载读）：
  `InPlaceWrite` 0 只读 / 1 只写 pinned 文件 / 2 任何普通文件；`Trace` 1 记录每个 create 和 set information。
- 卷可写的前提：checkpoint 有 CP_UMOUNT 且没有 ERROR/FSCK/DISABLED/DISABLED_QUICK/RESIZEFS。
  原因：不干净的卷 Linux 下次挂载会从比 checkpoint 新的 node 块 roll-forward fsync 过的数据，
  本驱动只看 checkpoint，既读不到那些数据也不能和它们竞争。
- 文件可写（f2fs_fcb_writable）：普通文件、非 inline、未加密 / 压缩、非 verity，策略 1 时还要 pinned。
  可写文件的 create 才授予写权限；覆盖 / 替换 / 删除创建始终拒绝。
- 每次写先 check_allocated：区间内所有块都要有真实地址（洞、NEW_ADDR 拒绝）——缓存写也在进缓存前检查，
  否则脏页永远写不回去。非分页写不能越过 i_size（STATUS_DISK_FULL）；分页写可到最后一块的末尾。
- 非缓存写要求扇区对齐；物理偏移 = 块地址 × 4096 + 块内偏移，按 bmap 的连续区段一个 IRP，
  数据来自原请求 MDL 的部分 MDL（与读一样不能对分页 MDL 重新探测锁页）。非分页的非缓存写先对该区间
  CcFlushCache + CcPurgeCacheSection，保持缓存一致。
- set information：位置照常；可写文件上 Basic 接受不落盘，EndOfFile 等于当前大小、Allocation /
  ValidDataLength 不超过现有值时成功，否则 STATUS_DISK_FULL；其余写保护。
- 回写时机：FLUSH_BUFFERS（文件或整卷 + 设备 flush）、卸卷（先刷再 purge）、关机通知（所有可写卷）。
- vhdmp 需要的 FSCTL：QUERY_FILE_REGIONS、MARK_HANDLE（成功）；TRIM / OFFLOAD_WRITE /
  VIRTUAL_STORAGE_QUERY_PROPERTY / IS_FILE_ON_CSV_VOLUME 返回不支持。VHDX 必须预分配好、大小就是
  vhdmp 期望的大小（它会尝试截掉尾部空白）。

## 8. 测试环境

- 宿主：`tests/image/mkimage.sh` 用 loop 设备 + 内核 f2fs 生成镜像和清单，`fsck.f2fs` 校验。
- 客户机：`tools/vmdisk.py push/attach` 把镜像放到手机 `/data/media/0/DroidVM/winf2fs/f2fs-test.img`，
  经 daemon 配置事务给 Windows VM（id 33a5c535…）的 extra_options 追加 `--block <img>,lock=false`，
  其余设置不变。手机 adb 序列号由 `WINF2FS_PHONE` 指定，默认 192.168.1.203:33445。
- 客户机日志：驱动写入 256 KiB 环形缓冲，`f2fsctl log` 读取，同时输出到 DbgPrintEx。
- 可执行文件：`tests/guest/exec/build.sh` 编 hello.exe + helper.dll，mkimage.sh 放进每个分区的 `exec/`。
- 换镜像不重启 VM：客户机 `Set-Disk -Number 1 -IsOffline $true` → `tools/vmdisk.py push --live IMG`
  （同 inode 原地覆盖，crosvm 一直开着这个文件）→ `-IsOffline $false`。普通 `push` 是 mv 换 inode，要重启 VM。
- 内存压力：客户机里起一个 PowerShell 分配并触碰"空闲内存 + 1 GB"，逼 modified page writer 扫脏页；
  映射/分页路径的 MDL 问题平时不一定暴露，这样能复现。
- 写测试：`tests/guest/write.sh` 自带推新镜像、切换 InPlaceWrite、拉回镜像和宿主检查
  （`tests/host/check_write.py`，需要 sudo、qemu-img、ntfs3/ntfs-3g）。它会改写手机上的测试盘，
  之后再跑只读校验前要重新推镜像（`push --live`）。`vmdisk.py pull IMG` 拉回测试盘（先脱机）。
- 客户机校验：`tests/guest/run.sh` 编 verify.exe、把清单转成 TSV 拷进客户机、按卷标找盘符逐项比对；
  `VERIFY_VERBOSE=1 VERIFY_TAIL="n +1"` 逐项打印，用来定位挂起的条目。
- Driver Verifier：`VERIFIER=1 tools/deploy.sh`；池统计用 `verifier /query`，稳态应只剩真实设备上的
  备用 VPB（每个 0x60 字节）。
- 卸卷 / 重挂压力：`tests/guest/remount-stress.ps1`（拷到客户机执行），每轮卸下 D:/E: 后立刻访问。
- 蓝屏分析：`tools/minidump.py C:\Windows\Minidump 里拉回的 .dmp` 打印停止码、故障地址和栈上落在
  驱动映像内的地址（模块+偏移），ntoskrnl 偏移再用 IDA 打开 `build/re/ntoskrnl.exe` 对函数。
- 挂起排查：guest 里线程卡在 Wait/Executive 且杀不掉时，用 PowerShell `Start-Job` + `Wait-Job -Timeout`
  分步试（目录、打开、缓存读、非缓存读、裸盘读），能很快区分是锁、分页 I/O 还是磁盘。
