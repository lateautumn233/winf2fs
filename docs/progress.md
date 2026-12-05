# winf2fs 进度

按日期倒序追加；阶段定义见 `plan.md`，技术细节见 `design.md`。

## 2026-12-04 f2fsvd 多线程 + PE 内性能实测

DiskSpd（`tests/boot/bench.cmd`，-Sh 无缓存直写），PE 从 f2fs 上的 VHDX 启动：

| 测试 | 1 线程 | 8 线程 | 物理盘 #0 |
|---|---|---|---|
| 1M 顺序写 QD8 | 1509 MiB/s | 1847 MiB/s（FUA 已生效） | — |
| 1M 顺序读 QD8 | 2233 MiB/s | 4679 MiB/s | 1618 MiB/s |
| 4K 随机读 QD32×4 | 5719 IOPS | 28360 IOPS | 9813 IOPS |
| 4K 随机写 QD32×4 | 4218 IOPS | 29384 IOPS | — |
| 4K 随机读 QD1 | — | 1594 IOPS，0.63 ms | 4303 IOPS，0.23 ms |
| 4K 随机读 QD16 | — | 26102 IOPS | 19692 IOPS |

- 经 f2fsvd 的数字高于物理盘不代表更快：测试文件刚写过，在手机页缓存里；物理盘测的是整盘冷数据。要公平对比需先清宿主缓存。
- 物理盘 4K 随机读到 QD16 仍在上升（4.3k→19.7k），没有拐点；8 线程在高 QD 下可能偏少。
- QD1 每个 IO 比物理盘多约 0.4 ms：请求交给工作线程要唤醒另一个 vCPU，Gunyah 上空闲 vCPU 唤醒本身约 0.4 ms。改成在派发线程里直接异步下发可以去掉这一跳。

## 2026-12-06 开机那 1 次 SRB 错误：MODE SENSE 0x1C 探测

- 现在每条 io 统计后面都会附上最后一次失败（NTSTATUS、sense、SRB function、长度、CDB）。失败当下单独打一行会丢：
  HeadlessDispatch 在 SAC 或别的工作线程占着终端时直接丢输出，开机那 2 秒正是 SAC 打 machine-info 的时候。
- 结果：`0xc0000185 (sense 524) SRB function 0 len 192 CDB 1a 00 1c 00 c0`，即 MODE SENSE(6) 的 0x1C 页
  （Informational Exceptions，disk.sys 探测是否支持故障预测）。f2fsvd 只实现 Caching(0x08)/All(0x3F)，回答
  ILLEGAL REQUEST / INVALID FIELD IN CDB，这是规范上"不支持"的标准回答，无害。
- 这类"探测未实现功能"（VPD 页、mode 页、service action、未知命令）改为单独计入 `unsupported`，不算 errors；
  越界 LBA、长度不符仍算错误。健康开机现在是 `(1 unsupported), 0 errors`。

## 2026-12-04 VHDX 启动 V3：PE 桌面

- 新增 f2fsvd.sys（`boot/vd/`，`./build.sh vd`）：boot-start 总线驱动，轮询磁盘找 f2fs 分区里的 /vhd/pe.vhdx，
  报出一个 SCSI 样式的子盘交给自带的 disk.sys；SRB 读写经 bootdisk_map 用部分 MDL 直接下发到物理盘。
- mkbootdisk 生成每个块都已分配的 VHDX（满 BAT），所有写入都是原地覆写。
- 实测：PE 从 f2fs 上的 VHDX 启动到桌面（simplefb 显示），开机读约 0.9 GB，之后有少量写入，没有蓝屏。
- 修掉的问题：开机阶段收不到接口到达通知（改轮询）；持 FAST_MUTEX 打开磁盘卡死；ObReferenceObjectByName 0xC0000024。
- 待做：~~统计里有 1 次 SRB 错误（未记录原因）~~（2026-12-06 已查明，见下）；关机后 fsck f2fs；完整 Windows。

## 2026-12-04

### VHDX 启动验证（见 vhdx-boot-plan.md）—— V0、V2 完成
- 启动测试盘 `tests/boot/mkbootdisk.sh`：ESP + f2fs（6 GB pinned 固定 VHDX + PE 的 ISO），推到手机后同时挂到
  Windows VM（`vmdisk.py --disk bootdisk.img attach`）和新建的测试 VM（`tools/bootvm.py`）。
- V0：Windows VM 里经 f2fs.sys 原地写把 WinPE 平铺装进 VHDX（DISM 展开 3 GB、加 viostor、bcdboot 自动
  `winpe Yes`），Verifier 开着，无错误。
- V2：`f2fsboot.efi`（`boot/efi/`，可移植层 `boot/bootdisk.c` 与宿主测试 `vdcat` 共用）在测试 VM 里找到 f2fs
  分区、打开 VHDX（3 个区段）、装成固件 BlockIo、加载 VHDX 里 ESP 的 bootmgfw.efi；bootmgr 菜单正常，winload
  从虚拟盘加载内核，内核起来后 0x7B INACCESSIBLE_BOOT_DEVICE（参数 2 C0000034）—— 和预期一致，UEFI 半走通。
- 黑屏是因为 ExitBootServices 时固件 reset 了 virtio-gpu、PE 没有显示驱动；改走 EMS 串口看内核输出。
- 下一步 V3：内核虚拟盘驱动 f2fsvd.sys。

### Explorer 卷属性空白 + 由此暴露的两个蓝屏 —— 已修复
- 现象：D: 属性页容量正确，卷标框和"文件系统"空白。`GetVolumeInformationW` 本身正常，是 Explorer
  缓存了旧信息。修法：挂载 / 卸卷 / 锁卷时发 `FsRtlNotifyVolumeEvent`（NTFS、FAT 同样做法），
  之后属性页显示 f2fs-phone / F2FS。
- 卷事件让挂载变慢、卸卷后应用会立刻重开卷，Verifier 下随即两种蓝屏：
  - 0xA（写 0x4C，IopMountInitializeVpb）两次：拆除旧 VCB 时把原 VPB 换回真实设备，正好撞上新卷在
    备用 VPB 上挂载（还没 VPB_MOUNTED）。改为先 try 拿真实设备 `DeviceLock` 再换，拿不到就保留到卸载。
  - 卸载时 0xC4/0x62（1–2 块 0x60 字节 = VPB）：f2fs 注销后应用因卸卷通知重开卷，备用 VPB 被 NTFS 的
    卷设备拿去试挂（引用 12–14），收不回来。改为收不回就拒绝卸载（`f2fsctl unload` 返回 BUSY、
    日志说明哪个 VPB 在用），`deploy.sh` 重试后仍不行就重启。用 MmGetSystemRoutineAddress 取分配函数
    绕开 Verifier 的尝试无效（它也被挂钩），已放弃。
- Verifier 下：60 次卸卷后立刻访问无蓝屏；无压力直接卸载成功；压力后卸载成功（重试一次后收回）或被拒，
  均无蓝屏；换回新镜像后只读校验 3370 / 3373 项全过、exec 正常；Explorer / Shell 显示 f2fs-phone、F2FS。
- 新增 `tools/minidump.py`（读三角转储）、`tests/guest/remount-stress.ps1`。

### 驱动卸载 —— 已修复
- 现象：`sc stop` 永远 STOP_PENDING，DriverUnload 不被调用（DriverEntry/DriverUnload 往服务键写
  `LastUnload` 证实）。二分实验：不注册文件系统能卸、只注册关机通知能卸、注册后立刻注销仍卡。
- 根因（IDA 逆向客户机 ntoskrnl）：`IoRegisterFileSystem` 给驱动对象置 `DRVO_BASE_FILESYSTEM_DRIVER`
  (0x80)，注销不清；`IopCheckUnloadDriver` 对带 0x80 的驱动只要还有任何设备对象就不调 DriverUnload，
  只把设备标成卸载挂起——之后控制设备拒绝请求（433），谁也删不掉它们。
- 修法：`f2fsctl unload`（IOCTL_F2FS_PREPARE_UNLOAD）注销文件系统和关机通知、卸下所有卷，然后**自己删掉
  控制设备和文件系统设备**，`sc stop` 随即卸载。卷上还有打开的文件时请求保持"已武装"，最后一个卷
  拆除时自动删设备，挂起的 `sc stop` 自行完成。`deploy.sh` 先尝试卸载，失败才重启；同一构建重部署约 10 s。
- 卸载时 Driver Verifier 两次蓝屏 0xC4/0x62（卸载时还有 2 块池没释放）：卸卷时换给真实设备的备用 VPB
  是我们分配的。改为：VPB 上没有文件对象时原地清 VPB_MOUNTED（不换，FastFat 做法）；必须换时记录备用
  VPB，拆除时能换回就换回原 VPB；备用 VPB 已被新挂载占用则保留原 VPB，卸载时统一换回并释放（vpb.c）。
  Verifier 下：持有文件卸卷再挂载 + 卸载两轮、完整只读校验、完整写测试、卸载，均无蓝屏。
- 服务改为自动启动（`start= auto`）：之前手动启动，客户机重启后驱动没加载，Explorer 里 D:/E: 显示
  空白、0 字节。`START=demand tools/deploy.sh` 可改回手动。

## 2026-12-03

### P4 原地写（VHDX 用）—— 完成
- 写路径 `driver/sys/write.c`：只覆盖文件已有物理地址的块，区间必须在 i_size 内；非缓存 / 分页写用
  部分 MDL 直接发给下层，缓存写走 CcCopyWrite（+ write-through 刷盘），可写映射经分页写回写；
  FLUSH_BUFFERS 刷缓存并下发设备 flush；注册关机通知，关机时回写所有可写卷。inode/NAT/SIT/checkpoint
  一概不动，mtime 不变。
- 开关：服务键下 `InPlaceWrite`（0 只读，默认；1 只写 pinned 文件；2 任何普通文件），每次挂载读取，
  不用重载驱动。另外要求 checkpoint 带 CP_UMOUNT 且无 ERROR/FSCK/DISABLED/RESIZEFS，否则强制只读。
  永远拒绝：inline、加密、压缩、verity 文件，洞 / NEW_ADDR 块，越过 EOF、改大小、删除、覆盖创建。
- vhdmp 实测需要：`FSCTL_QUERY_FILE_REGIONS`（报整个文件有效）、`FSCTL_MARK_HANDLE`（直接成功，块本来就不会动）、
  `FileStandardLinkInformation`；`FSCTL_FILE_LEVEL_TRIM`/`OFFLOAD_WRITE`/`VIRTUAL_STORAGE_QUERY_PROPERTY`/
  `IS_FILE_ON_CSV_VOLUME` 返回不支持即可（TRIM 绝不能放行）。
- 端到端 `tests/guest/write.sh`（约 2 分钟）：推新镜像 → writetest.exe（非缓存、非对齐缓存写、可写映射、
  各种拒绝）→ 两个卷上的 VHDX 各自 attach、GPT+NTFS 格式化、写文件、detach → 拉回镜像 →
  `tests/host/check_write.py`：两分区 fsck.f2fs 干净、其余 3000+ 项逐字节不变、pinned.bin 正好是原内容
  加写入的花样、VHDX 过 qemu-img check 且 Linux 读出 Windows 写进 NTFS 的文件哈希一致。全部通过。
- Driver Verifier 下完成；只读校验回归通过；可写卷带驱动重启干净。

### P4 遇到的问题
- vhdmp attach 报"磁盘空间不足"：qemu-img 生成的 fixed VHDX 尾部多 4 MiB 空白，vhdmp 要把文件
  截到 36 MiB，驱动不改大小所以拒绝。测试镜像里直接存成 36 MiB（qemu-img check 仍干净）。
  真实使用时在 Windows/NTFS 上建好的 VHDX 大小本来就对。
- f2fs 对 pinned 文件 fallocate 按整 section（2 MiB）分配真实地址，所以 pinned 文件里造不出洞；
  已有数据的文件 pin 会 EFBIG，往 pinned 文件的洞里写会 EIO（只能先 fallocate 再原地写）。
  洞 / NEW_ADDR 的拒绝改在 InPlaceWrite=2 下用 sparse-100m / fallocated-zero 测。
- 日志 `f2fsctl log` 读一次就清空（deploy 会先读掉）；排查 create 问题打开服务键下 `Trace=1`。

### P3 内存映射与执行 —— 完成
- 测试镜像加了 `exec/hello.exe` + `exec/helper.dll`（`tests/guest/exec/`，hello 通过导入表加载 helper，
  带重定位和已初始化数据）；`run.sh` 直接从两个 f2fs 卷运行它，退出码 42 才算过。
- verify.exe 新增映射校验：≤64 MiB 的文件整文件只读映射后算 SHA-256（每卷 30 个），
  稀疏文件在 6 GiB / 50 MiB 处映射视图核对内容。
- Driver Verifier 下：两卷全量校验 + exec 通过；之后在 3.2 GB 客户机里压 1.9 GB 内存逼出
  modified page writer，两轮都无蓝屏、无 delayed write 失败事件，exec 仍正常。
- `tools/vmdisk.py push --live`：客户机先把盘脱机（`Set-Disk -IsOffline`），原地 dd 覆盖镜像，再联机；
  不用重启 VM，顺带测了 PnP 移除路径（两卷正常拆除）。

### P3 遇到的问题
- **蓝屏 0x1A / 0x8840**（MiMappedPageWriter）：分页读把 Mm 的 MDL 映射成系统地址交给核心库，
  下层读又用 IoBuildAsynchronousFsdRequest 对这些页做了 MmProbeAndLockPages(IoWriteAccess)，
  PFN 被标脏；只读的映像节页一旦被 modified page writer 扫到就蓝屏（数据页则会变成回写失败）。
  改为驱动自己 f2fs_bmap 拿物理区段，用 IoBuildPartialMdl 从原 MDL 切出部分 MDL 直接发给下层，
  不再重新锁页；只有块内不对齐的头尾和 inline 数据走 4 KiB bounce。整段连续区段一个 IRP，顺带更快。

### P2 Windows 只读 FSD —— 完成
- `driver/sys/`：挂载识别、VCB/FCB/CCB、CREATE/CLEANUP/CLOSE、目录枚举（8 个信息类、通配符、续读）、
  READ（Cc 缓存读 / MDL 读 / 非缓存 / 分页）、Fast I/O、信息查询、卷信息、字节范围锁、目录变更通知、
  锁卷/卸卷/PnP、符号链接与特殊文件以 LX reparse point 呈现、Windows 非法字符映射到 U+F000 区。
- 客户机全清单校验 `tests/guest/run.sh`：full 3366 项、phone 3363 项全部一致（大小、mtime、SHA-256、
  reparse 目标、大小写不敏感打开、精确匹配优先、非缓存与缓存读一致、写打开返回 ERROR_WRITE_PROTECT），约 30 s。
- Driver Verifier（/standard）下：全量校验、每卷 2 进程并发校验、反复读+卸卷 4 轮，均无蓝屏；
  卸卷后卷对象 2 s 内删除，池分配不随轮数增长；带驱动重启干净（无 41/6008 事件）。
- 未做：Explorer 图形界面浏览（需要看屏，留到 P3 一并看）。

### P2 遇到的问题
- **缓存读全局挂死**（verify.exe 卡在 Wait/Executive，之后两个卷所有需要分页读的缓存读都挂）：
  `f2fs_device_read` 用 IoBuildSynchronousFsdRequest，完成要靠给发起线程投 APC；分页读在 APC_LEVEL /
  预读线程里发出，APC 投不进去。改为异步 IRP + 自己的完成例程设事件、自己释放 IRP/MDL。
- **潜在三方死锁**：Fast I/O 表没提供 section/flush/mod-write 回调时，FsRtl 默认独占 header.Resource；
  别的进程映射文件（杀软扫描）时会排在持共享锁做 CcCopyRead 的读者后面，预读线程再排在它后面。
  补齐回调（只共享拿 paging 资源），预读回调不拿任何 FCB 锁。
- 带压缩标志的**目录**被当成不可读（ACCESS_DENIED）：压缩标志只对普通文件有意义。
- 卸卷后 Cc/Mm 的流文件对象一直挂着（"12 file objects still open"），VCB 删不掉，带驱动重启时关机卡死
  （VM 断网、只能强关）。卸卷时对每个 FCB 做 MmFlushImageSection + CcPurgeCacheSection 后解决。
- 每次卸卷泄漏 96 字节：换下来的旧 VPB 归文件系统所有，删除 VCB 时要释放。
- `build.sh` 默认不签名导致部署后 577；现在默认就签名（`nosign` 才不签）。
  `VERIFIER=1 tools/deploy.sh` 会把 verifier 指向新文件名并重启。

### P1 可移植只读核心 —— 完成
- `core/f2fs_layout.h`、`core/f2fs_core.{h,c}`：挂载（两份 superblock、sb_checksum、两个 cp pack 选新、
  cp_payload/large NAT bitmap）、NAT（journal 优先）、inode（extra_attr、flexible inline xattr、crtime）、
  块映射（直接/间接/双重间接，带连续长度，整棵子树为洞时一次跳过）、inline data/dentry、多级哈希目录、
  可续读的 readdir、lookup；加密/压缩返回 EUNSUPP。
- 宿主测试 `./build.sh host && tests/host/run.py`：phone 分区 3358/3358、full 分区 3361/3361 全部一致
  （类型、大小、nlink、mtime、SHA-256、链接目标；压缩文件按预期 EUNSUPP），ASan/UBSan 干净。耗时约 3 分钟
  （6 GiB 稀疏文件哈希 + 3000 项目录逐项 lookup）。
- 同一份核心代码在 clang-cl 内核模式下编译无告警。

### P0 环境 —— 完成
- 目录骨架、`build.sh`（clang-cl + lld-link-21，复用 win3d 的 WDK NuGet 缓存）、宿主签名（win3d 测试证书）。
- 测试镜像 `tests/image/mkimage.sh`：GPT 两个 Basic Data 分区（phone / full 特性组合），各自清单 + fsck。
- `tools/vmdisk.py`：通过 DroidVM daemon 配置事务给 Windows VM 追加 `--block`（已挂上，客户机里是 D:/E:，RAW）。
- `tools/deploy.sh`：带哈希文件名部署、按需重启、启动、读日志。
- 空驱动在 VM 里加载成功，挂载请求能收到（P0 一律拒绝）。

### 遇到的问题
- 驱动启动报 487（ERROR_INVALID_ADDRESS），DriverEntry 根本没执行：lld-link 默认给映像打
  TERMINAL_SERVER_AWARE，内核加载器拒绝。加 `/tsaware:no` 解决（详见 design.md §5）。
- **卸载挂起（未解决）**：`f2fsctl unload`（IoUnregisterFileSystem，之后 fs 设备 ReferenceCount=0、
  fltmgr 已摘除附加设备）再 `sc stop`，服务仍停在 STOP_PENDING，ctl 设备返回 433，DriverUnload 未被调用。
  暂以"带哈希文件名 + 重启"规避；之后再查（候选：还有谁持有设备引用）。
- 手机/VM 状态：手机 adb 用 192.168.1.203:33445；DroidVM daemon 需要先启动 App；adbd 非 root，需 su。

### 下一步
- 计划内 P0–P4 全部完成。之后（plan.md "之后"）：手机 userdata 分区（类型 GUID 不是 Basic Data）、
  metadata 加密、原生启动链。
- Explorer 界面已看（2026-12-04 截图：卷标、文件系统、容量正确）；卸载已修（2026-12-04）。
