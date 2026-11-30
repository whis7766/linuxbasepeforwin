# Changelog

## v1.0.0（待 tag 触发 Actions Release）

首个完整功能版。单一 Qt6 GUI，USB/ISO 便携启动、整系统驻留 RAM，BIOS + UEFI 双启动。

### 功能
- WIM 备份 / 还原（libwim C API）。
- 文件管理器：浏览 / 增删改名 / NTFS 属性与 ACL（xattr）。
- 磁盘管理：枚举、GPT 分区创建（原生 MBR/GPT/CRC32）、零填 BLKZEROOUT、TRIM BLKDISCARD、NVMe sanitize。
- BCD 读取 / 导出 / 元素编辑 / 创建（libhivex）。
- UEFI 启动项 / 驱动项 增删改序（efivarfs 真实读写）。
- BitLocker 解密通路（libbde，恢复密码）；非加密卷干净失败。
- Windows 引导修复（ESP + BCD 骨架）。
- 电源：关机 / 重启 / 冷重启（reboot(2)/sysrq）。
- 全局 HighDPI（EDID PPI 优先）+ 中文字体 + linuxfb 原生输入指针。
- ReFS 预留（按需求留空）。

### 工程
- 保留完整 Buildroot 2025.02 + Linux 6.12；构建/发布全走 GitHub Actions 多机矩阵
  （base → parts(qt/storage) → final → qemu-selftest(bios/uefi)）。
- 真机启动全功能自检：`lbpe.selftest=all` 串口输出，QEMU OVMF 提供真实 efivarfs。
- PVE 实机验证：SeaBIOS + OVMF 双引导，8 页签中文截图归档。

### 已知限制
- BitLocker 真实加密卷端到端解密待样本（见 docs/TESTING.md）。
- NTFS ACL 对无独立 SD 的文件返回默认 SD 语义。
- BCD 创建为 best-effort 骨架。