# 从 f2fs 上的 VHDX 启动 —— VM 验证计划

目标：在 DroidVM 里验证"Windows 从 f2fs 分区上的 VHDX 启动"的完整链路。用 WinPE
（`~/BYDJ-PE-v4.0.3-VI.iso`，ARM64，`CPRA_A64FRE`）**平铺安装进 VHDX**（微软的"WinPE 安装到硬盘 /
flat boot"：boot.wim 展开到 NTFS 分区，不用内存盘），所以内核阶段系统盘就是 VHDX 本身 —— 和以后完整
Windows 的情况一样，只是系统小、装得快。

## 为什么不用原生 VHD 启动（BCD `vhd=`）

`vhd=` 要 bootmgr/winload 用自带的文件系统（NTFS，1809 起加 exFAT）在宿主分区上打开 VHDX，内核阶段再由
vhdmp + FsDepends 经宿主卷文件系统挂上它。bootmgr/winload 闭源、没有文件系统插件接口，读不了 f2fs，
第一步就失败；内核那半也依赖 winload 交过来的 VHD 启动信息。所以两半都自己做：

1. **UEFI 半（f2fsboot.efi）**：找到 f2fs 分区 → 用 `core/` 打开 VHDX → 把 VHDX 的虚拟盘装成一个固件
   BlockIo 设备 → 链式启动虚拟盘 ESP 里的 bootmgr。bootmgr/winload 把它当普通物理盘，BCD 是普通的
   `device=partition=`，winload 从虚拟盘读内核和启动驱动。
2. **内核半（f2fsvd.sys，boot-start）**：ExitBootServices 之后固件虚拟盘消失。f2fsvd 在启动驱动阶段
   等物理盘（virtio，viostor）出现 → 直接读 f2fs 分区、同一份 `core/` + VHDX 解析 → 向系统报告一块
   磁盘，内容就是 VHDX 的虚拟盘。disk / partmgr / volmgr / NTFS 照常接上，内核按 GPT 磁盘 GUID 认出
   启动盘。写：固定 VHDX + pinned 文件，写入落在文件已有的块上（与 f2fs.sys 的原地写同一原理）。

两半共用 `boot/bootdisk.c`（f2fs 文件 → 区段表 → VHDX BAT → 虚拟盘读写的可移植层），宿主可测。

## 目录

```
boot/
  bootdisk.c/.h       可移植层：core/ 打开文件、区段表、VHDX 解析、虚拟盘读
  host/vdcat.c        宿主测试：从盘镜像读出整个虚拟盘，和 qemu-img convert 比对
  efi/                f2fsboot.efi（UEFI 应用，clang + lld-link，借用 edk2 MdePkg 头文件）
  vd/                 f2fsvd.sys（内核虚拟盘驱动）
tests/boot/         启动测试盘生成、PE 安装脚本（guest 侧）
tools/bootvm.py     在 app 里建 / 删 / 启动测试 VM（复制 Windows VM 配置，换盘，不碰原 VM）
```

## 实测要点

- 看不到画面不等于没启动：ExitBootServices 时 edk2 的 virtio-gpu 驱动会 reset 设备，PE 没有 virtio-gpu
  显示驱动，之后一直黑屏。诊断走串口：BCD 开 EMS（`bcdedit /ems {default} on`），内核文本控制台、SAC、
  蓝屏信息都会输出到 sbsa1；`tools/bootvm.py serial` 读 daemon 记录的串口日志（固件、f2fsboot、bootmgr 也在里面）。
- app 只接受登记在磁盘库（disks.json）里的盘；测试 VM 用 extra_options 的 `--block` 挂测试盘，不需要登记。
- qemu 的 "fixed" VHDX 只预留文件空间，BAT 全是 ZERO；vhdmp 首次写入时按顺序把块排在区域之后，并把文件截到
  正好结束的位置（mkbootdisk 预先算好大小）。
- 测试盘同时挂在 Windows VM（装 PE、改 BCD / 注册表：`tests/boot/install-pe.ps1`、`edit-pe.ps1`）和测试 VM 上，
  两个 VM 不能同时开。

## 阶段

### V0 装好 PE 的 VHDX（用现有驱动在 Windows VM 里做）—— 完成 2026-12-04
- 宿主：新测试盘 f2fs 分区里放 `/vhd/pe.vhdx`（pinned、固定 VHDX、约 6 GB）和 `/iso/pe.iso`。
- guest（InPlaceWrite=1，VHDX 经我们的 f2fs.sys 原地写挂载）：GPT = ESP(FAT32) + NTFS；挂 ISO，
  `dism /apply-image` 展开 boot.wim；`dism /add-driver` 加 viostor；`bcdboot /f UEFI` 建 ESP 和 BCD；
  开 testsigning。C: 只剩约 120 MB，DISM 临时目录放在 VHDX 里。
- 顺带是 P4 原地写的大流量测试（几个 GB 经 f2fs.sys 写进 VHDX），宿主 fsck + qemu-img check 验证。

### V1 宿主验证可移植层 —— 解析已通，整盘比对未做（宿主盘放不下 8.6 GB 拉回的镜像）
- `vdcat`：同一份 bootdisk.c + core/ 编成 Linux 程序，从测试盘读出整个虚拟盘，和
  `qemu-img convert -O raw` 的结果比 SHA-256。

### V2 f2fsboot.efi —— 完成 2026-12-04（bootmgr 菜单出现，内核起来后 0x7B，参数 2 = C0000034）
- 测试 VM（app 可见，复制 Windows VM 配置，唯一的盘是启动测试盘，ESP 里 `\EFI\BOOT\BOOTAA64.EFI` =
  f2fsboot.efi）。
- 验收：bootmgr → winload 从虚拟盘加载，进内核后因为没有 f2fsvd 蓝屏 0x7B INACCESSIBLE_BOOT_DEVICE
  —— 这就证明 UEFI 半走通了。
- 风险：bootmgr / winload 对 VenHw 开头的设备路径不认。退路：改成普通盘样式的路径。

### V3 f2fsvd.sys → PE 桌面
- 呈现方式：自己的总线驱动（参考 WinVBlock）。boot-start 遗留驱动，DriverEntry 里 IoReportDetectedDevice
  建根 PDO、自己挂 FDO；等物理盘接口出现后读 GPT 找 f2fs 分区、打开 VHDX，再报一个子 PDO（硬件 ID 按 SCSI
  磁盘，兼容 ID 含 GenDisk），由自带 disk.sys 接上，处理它的 SRB（INQUIRY / READ CAPACITY / READ / WRITE /
  MODE SENSE / SYNCHRONIZE CACHE 等）和存储属性查询。不用离线写设备节点（Storport 虚拟 miniport 需要）。
- 写：PE 平铺启动要系统盘可写。VHDX 改成每个块都已分配（mkbootdisk 直接写满 BAT，布局与 vhdmp 相同：
  区域之后按块顺序排列），这样所有写都是原地覆写；没分配的块拒绝写。
- 注入：离线加载 VHDX 里 PE 的 SYSTEM hive，加服务（Start=0）和需要的设备节点。
- 验收：测试 VM 启动进 PE 桌面，PE 里看到 VHDX 的 NTFS 系统盘可读写，关机后宿主 fsck f2fs 干净。

### 之后
- 完整 Windows：同一套机制，换成装好的 Windows（体积、页面文件、休眠、更新）。
- 真机：userdata 分区识别、metadata 加密、把 f2fsboot 接进手机的 UEFI 启动链。
