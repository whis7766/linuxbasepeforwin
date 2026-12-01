# Changelog

## v1.1.0（界面可用性重做 + GUI 功能级自检）

### 界面（针对"不适合人类使用"的整体重做）
- Fusion 风格 + 统一 stylesheet；每页"标题 + 一句话说明"页头，GroupBox 分区、QFormLayout 带标签/占位符/tooltip。
- 磁盘列表与 UEFI 启动项/驱动项改为 QTableWidget（设备/容量/型号/分区数；编号/描述/设备路径 hex）。
- 整页 QScrollArea 滚动，小屏不再截断；底部状态栏提示快捷键与危险操作约定。
- 异步操作带忙进度条并禁用按钮防重复点击；危险操作（擦除/还原/增删启动项）红色按钮 + 二次确认（默认 No）。
- Ctrl+1..8 切页；等宽字体操作日志；文件管理器补路径栏/上级/刷新/双击进目录/新建文件夹/新建文件/选中信息。
- BitLocker 密码 Password 回显 + 显示开关。

### 测试
- 新增 guiops：offscreen 真实点击/填表/自动应答确认框与输入框/日志断言/逐页截图，纳入 devtest。
- 真机自检扩展：驱动项增删、DriverOrder roundtrip、NTFS ACL 写读回、BCD 删元素、diskList/非 NVMe sanitize log。
- 纯 Live-CD 无 sd/nvme 目标盘时块设备枚举记 SKIP（不再误报 FAIL）。

## v1.0.0（已发布）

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