# winf2fs 进度

按日期倒序追加；阶段定义见 `plan.md`，技术细节见 `design.md`。

## 2026-12-03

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
- P4：原地写（VHDX 用）。先确认 vhdmp 挂载 VHDX 时对文件系统要的 FSCTL / 信息类。
- Explorer 图形界面浏览仍未看（需要看屏）。
- 卸载 STOP_PENDING 仍未解决（见上）。
