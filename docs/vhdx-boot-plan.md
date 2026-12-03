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

- 看桌面：测试 VM 的显示改成 simplefb（app 里设置；daemon 会生成 `--simplefb` 和对应的显示服务，并去掉 `--gpu`，
  不要再在 extra_options 里重复加）。固件 SimpleFbDxe 的 GOP 在 ExitBootServices 后仍然有效，Windows 自带的
  基本显示驱动直接在上面画，不需要 virtio-gpu 驱动。截图用 `adb exec-out screencap`，不要从宿主读帧缓冲。
- 开机阶段收不到磁盘接口到达通知，f2fsvd 用线程每 100 ms 轮询 GUID_DEVINTERFACE_DISK。
- 打开物理盘：只要 FILE_READ_ATTRIBUTES（不会触发文件系统挂载）。不能在持有 FAST_MUTEX（APC_LEVEL）时打开，
  否则同步 create 等不到 APC，会卡死。ObReferenceObjectByName 取设备对象返回 0xC0000024，不能用。
- 这个 PE（BYDJ）的开机脚本假定系统盘是 X:（RAM 启动），平铺启动会弹"找不到 X:\Program Files\imdisk\imdisk.cmd"，与驱动无关。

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

### V3 f2fsvd.sys → PE 桌面 —— 完成 2026-12-04（PE 桌面出现，从 f2fs 上的 VHDX 平铺启动）
- 呈现方式：自己的总线驱动（参考 WinVBlock）。boot-start 遗留驱动，DriverEntry 里 IoReportDetectedDevice
  建根 PDO、自己挂 FDO；等物理盘接口出现后读 GPT 找 f2fs 分区、打开 VHDX，再报一个子 PDO（硬件 ID 按 SCSI
  磁盘，兼容 ID 含 GenDisk），由自带 disk.sys 接上，处理它的 SRB（INQUIRY / READ CAPACITY / READ / WRITE /
  MODE SENSE / SYNCHRONIZE CACHE 等）和存储属性查询。不用离线写设备节点（Storport 虚拟 miniport 需要）。
- 写：PE 平铺启动要系统盘可写。VHDX 改成每个块都已分配（mkbootdisk 直接写满 BAT，布局与 vhdmp 相同：
  区域之后按块顺序排列），这样所有写都是原地覆写；没分配的块拒绝写。
- 注入：`edit-pe.ps1 vd -Driver C:\f2fsvd.sys` 把驱动拷进 PE 的 System32\drivers，离线 SYSTEM hive 里加服务
  （Type=1、Start=0、Group=SCSI Class、可选 VhdxPath）。不写设备节点：根设备第一次由 IoReportDetectedDevice
  报出（服务键记 Detected=1），之后由 PnP 枚举、调 AddDevice；子盘靠内核按 GenDisk 从 DriverDatabase 装 disk.inf。
- 实现（`boot/vd/`，`./build.sh vd`）：vd.c = DriverEntry / AddDevice / 总线 FDO / 找盘（已有磁盘接口 + 到达通知，
  通知里只排工作项）；disk.c = 子 PDO（PnP ID、存储属性查询、SRB）。EXECUTE_SCSI 进队列由一个系统线程处理，
  读写按 bootdisk_map 切成连续段，用请求 MDL 的部分 MDL 直接下发到物理盘（driver/common/devio.c，与 f2fs.sys 共用），
  空洞读补零、写拒绝。日志同时走 DbgPrintEx 和 EMS 串口（HeadlessDispatch）。
- 验收：测试 VM 启动进 PE 桌面，PE 里看到 VHDX 的 NTFS 系统盘可读写，关机后宿主 fsck f2fs 干净。

### 之后
- 完整 Windows：同一套机制，换成装好的 Windows（体积、页面文件、休眠、更新）。
- 真机：userdata 分区识别、metadata 加密、把 f2fsboot 接进手机的 UEFI 启动链。
