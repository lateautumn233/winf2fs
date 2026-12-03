# winf2fs 进度

按日期倒序追加；阶段定义见 `plan.md`，技术细节见 `design.md`。

## 2026-12-03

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
- P2：只读 FSD（挂载识别、VCB/FCB/CCB、CREATE、目录枚举、读、信息查询）。
