# winf2fs 开发计划

目标：一个 Windows ARM64 内核文件系统驱动，能识别并挂载**不加密**的 f2fs 卷，先只读，
再支持对已分配块的原地写。最终用途是在手机原生 Windows 里访问 Android userdata 上的
VHDX（背景见 `design.md` §1），但本计划只覆盖"不加密 f2fs"这一层，加密（ICE/HWKM）
和原生启动另立计划。

进度记录在 `progress.md`，技术细节在 `design.md`。本文件只在范围或阶段变化时修改。

## 范围

做：
- f2fs 只读：superblock/checkpoint/NAT/node 树/inline data/inline dentry/多级目录/
  extra_attr 与 flexible inline xattr 布局/符号链接（只报告，不跟随）。
- Windows 文件系统驱动（FSD）：挂载识别、打开、目录枚举、读（缓存与非缓存、分页 I/O）、
  文件与卷信息查询、卸载；之后支持内存映射与可执行文件。
- 原地写：只覆盖文件已分配的块（不分配、不改大小、不改任何 f2fs 元数据），
  对象是 pinned/fallocate 过的大文件（VHDX）。

不做（遇到时明确拒绝而不是读错）：
- 加密文件与加密卷（`encrypt` 特性的加密 inode）——返回 ACCESS_DENIED。
- 压缩文件（`i_flags` 带 COMPR）——首版拒绝读，后续再评估。
- casefold 的大小写不敏感查找语义、xattr/ACL、quota、多设备 f2fs、zoned。
- 通用写（创建/删除/扩展/重命名）——需要另立计划，风险最高。

## 参考与复用

- 核心解析以 GRUB 2.04 `grub-core/fs/f2fs.c`（GPL-3.0+，本地
  `~/vhdx/Ventoy/GRUB2/SRC/grub-2.04/grub-core/fs/f2fs.c`）为基础改成可移植库，
  因此本项目许可为 GPL-3.0-or-later。
- 盘上格式以手机同版本内核 `~/Xiaomi_Kernel_OpenSource/include/linux/f2fs_fs.h`
  （6.6，与手机 6.6.118 同代）为准。
- 构建复用 win3d 的 WDK/SDK NuGet 缓存（`~/crosvm/win3d/.cache/kmd/sdk-*-arm64`）、
  clang-cl + lld-link；签名复用 `~/crosvm/win3d/signing/host-debug.*`（osslsigncode）。
- 设备 IPC 复用 `~/crosvm/ios/tools/droidvm-app.py` 的 `Ipc`（只 import，不改原文件）。
- 后续 VHDX 层可复用 `~/vhdx` 里已测过的 VHDX 解析（ventoy_vhdx.c）。

## 测试环境

- 宿主：Linux 内核 f2fs + f2fs-tools 1.16 生成测试镜像并作为基准（`tests/image/`）。
  核心库在宿主用 ASan/UBSan 跑，对比基准清单（`tests/host/`）。
- 客户机：DroidVM 里的 Windows 11 ARM64（USER@192.168.1.121）。给它加一块 raw 磁盘
  （GPT，单个 Basic Data 类型分区，内容是 f2fs），通过 daemon 配置事务以最小替换
  追加 `--block <img>,lock=false`，不动用户的其他设置（绑核等）。镜像放
  `/data/media/0/DroidVM/winf2fs/`。
- 客户机内比对脚本在 `tests/guest/`（PowerShell，按清单校验 SHA-256、列表、属性）。

## 阶段

### P0 环境
- 目录骨架、`build.sh`（clang-cl 目标 arm64 内核模式，链接 ntoskrnl/hal/BufferOverflowFastFailK）。
- 测试镜像生成：`tests/image/mkimage.sh` → GPT raw + f2fs（开启 Android userdata 常见特性：
  extra_attr、inode_checksum、sb_checksum、flexible_inline_xattr、inode_crtime、quota、
  compression、verity、encrypt），并写清单 `manifest.json`。
- `tools/vmdisk.py`：在 Windows VM 上挂上/摘下测试盘、推送镜像。
- 一个只打日志的空驱动在客户机里能加载/卸载（验证签名、服务安装、DbgPrint 抓取）。

退出条件：空驱动在 VM 里 `sc start`/`sc stop` 正常；客户机能看到测试盘分区（无驱动时为 RAW）。

### P1 可移植只读核心（宿主验证）
- `core/`：块读回调、挂载（选有效 checkpoint、CRC 校验）、NAT（含 curseg journal）、
  inode/直接/间接节点、文件块映射（含 extent 缓存命中）、inline data、目录迭代（普通块与 inline）、
  按路径查找、对拒绝特性返回明确错误。无 libc 依赖（内核里可用），内存由调用方注入。
- `tests/host/`：用核心库遍历测试镜像，对比 `manifest.json`；畸形镜像（坏 CRC、越界地址、
  循环）不崩。

退出条件：所有清单项一致，ASan/UBSan 干净。

### P2 Windows 只读 FSD
- 注册文件系统、`IRP_MN_MOUNT_VOLUME` 识别 f2fs、创建 VCB/卷设备、FCB/CCB。
- CREATE/CLEANUP/CLOSE、DIRECTORY_CONTROL（各信息类）、READ（缓存 CcCopyRead、非缓存、分页）、
  QUERY_INFORMATION、QUERY_VOLUME_INFORMATION、FILE_SYSTEM_CONTROL（锁卷/卸载/is_volume_mounted）、
  写类请求统一返回 STATUS_MEDIA_WRITE_PROTECTED。
- 测试：盘符出现、Explorer 浏览、`tests/guest/run.sh`（verify.exe）全清单一致、反复挂/卸不泄漏。

退出条件：全清单一致；Driver Verifier（标准设置）下跑完验证不蓝屏。

### P3 内存映射与执行
- 节对象（SECTION_OBJECT_POINTERS）、AcquireForCreateSection/ModWrite 回调、Fast I/O 读。
- 测试：从 f2fs 卷直接运行 exe、加载 dll、映射大文件读；内存压力下不蓝屏（modified page writer）。

### P4 原地写（VHDX 用）
- 只允许对已分配块覆盖写：写区间必须完全落在 `i_size` 内且每个块地址有效（非 NULL/NEW/COMPRESS），
  否则 STATUS_MEDIA_WRITE_PROTECTED；不修改 inode（mtime 也不改）。
- 支持 VHDX 挂载需要的 FSCTL/信息类（以实测 vhdmp 请求为准）。
- 测试：Windows 里 attach 位于 f2fs 的 VHDX、读写、卸载；回宿主 Linux 挂载后数据一致、
  `fsck.f2fs` 无错误。
- 实现上加了开关：服务键 `InPlaceWrite`（默认 0 只读），且只对干净卸载的卷生效（见 design.md §7）。

### 之后（不在本计划内）
- 手机 userdata 的分区类型 GUID 不是 Basic Data，Windows 不会为它建卷：需要自建卷设备或
  直接在驱动里暴露 VHDX 虚拟盘。
- metadata 加密（ICE/HWKM 临时包装密钥跨 kexec）。
- 原生启动链（UEFI 侧的 f2fs/VHDX 驱动）。

## 风险

- 内核 FSD 的缓存管理器/锁协议容易出死锁和蓝屏：先只读、每个阶段过 Driver Verifier。
- 客户机 C 盘仅约 1 GB 可用（见 win3d 记录）：驱动和测试脚本要小，日志不落 C 盘大文件。
- 手机/VM 不在线时只能推进 P1 和构建，设备相关验证集中做。
