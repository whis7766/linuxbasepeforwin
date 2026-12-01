# 测试覆盖矩阵

所有功能均经自动化测试；GUI 另有人工/实机截图。测试分三层：

1. **宿主自检（CI `gui-check` / devtest）**：发行版 Qt6 + libwim/libhivex/libbde，`lbpe-selftest <mode>`。
2. **真机启动自检（CI `qemu-selftest` 矩阵 bios/uefi）**：QEMU 直接引导 ISO 的内核 6.12 + initrd，
   内核 cmdline `lbpe.selftest=all`，`S99lbpe` 把 `lbpe-selftest all` 结果打到串口后关机；
   CI 断言串口无 `[FAIL]` 且 `== ALL: 0 failure(s) ==`。uefi 腿用 OVMF，提供**真实 efivarfs**。
3. **PVE 实机（人工 + 截图）**：SeaBIOS VM 与 OVMF VM 各引导一次，Ctrl+Tab 遍历 8 页签截图归档
   `pve-shots-new/`（中文渲染、HighDPI、linuxfb 输入）。

## 功能 × 测试层

| 功能 | 宿主 devtest | 真机 QEMU(bios) | 真机 QEMU(uefi/OVMF) | PVE 实机截图 |
|---|---|---|---|---|
| GUI 8 页签构建 + 离屏截图 | ✅ gui | —(串口不依赖 offscreen) | — | ✅ 8 页签 |
| GUI 功能级操作（真实点击/填表/过确认框/捕获还原/新建/列对象/读元素/表格刷新） | ✅ guiops | — | — | ✅ 新界面截图 |
| WIM 捕获/还原/内容一致 | ✅ wim | ✅ all | ✅ all | ✅ 页签 |
| BCD 读/导出/元素读写 | ✅ bcd(真实 hive) | ✅ all(样本) | ✅ all | ✅ 页签 |
| BCD 创建 + 写读回 | ✅ bcdcreate | ✅ all | ✅ all | — |
| GPT 建/追加/重叠/槽位守卫 | ✅ gpt(loop) | ✅ all(loop) | ✅ all | ✅ 页签 |
| 磁盘零填 BLKZEROOUT / TRIM BLKDISCARD | ✅ diskextra | ✅ all | ✅ all | — |
| NTFS 挂载/写读/属性/ACL | ⚠️ runner 缺 ntfs3 时 SKIP | ✅ all(内核 ntfs3+样本) | ✅ all | ✅ 页签 |
| 文件管理 增/删/改名/目录 | ✅ fsops | ✅ all | ✅ all | ✅ 页签 |
| UEFI LOAD_OPTION 解析/截断守卫 | ✅ uefi | ✅ all | ✅ all | ✅ 页签 |
| UEFI 真实 efivarfs 增/删启动项+驱动项、DriverOrder roundtrip | ⚠️ 无 efivarfs SKIP | ⚠️ SKIP | ✅ uefilive 真实写 | ✅ OVMF 读到 Boot0001 |
| BCD 删除元素 / 块设备枚举 / 非 NVMe sanitize log 干净返回 | ✅ all | ✅ all | ✅ all | — |
| NTFS ACL 写回+读回一致 | ⚠️ runner 缺 ntfs3 时 SKIP | ✅ all | ✅ all | ✅ 页签 |
| BitLocker 非加密卷干净失败 | ✅ bde | ✅ all | ✅ all | ✅ 页签 |
| BitLocker 真实加密卷解密 | ⬜ 无公开样本 | ⬜ | ⬜ | ⬜ |
| 电源 reboot(2)/sysrq | 代码审查 | 自检末尾 poweroff 实证 | 同左 | ✅ 页签 |
| ReFS | ⬜ 预留（按需求留空） | ⬜ | ⬜ | ⬜ |

## 已知限制

- **BitLocker 真实加密卷**：无公开可分发的加密样本，端到端解密未自动化；libbde 通路已编译进镜像，
  非加密卷干净失败已测。需用户提供样本卷后补端到端用例。
- **NTFS ACL**：无独立 SECURITY_DESCRIPTOR 的文件返回默认 SD 语义（ntfs3 行为），已在 README 标注。
- **BCD 创建**：best-effort 骨架，非完整 bcdboot 等价物。
- **宿主 devtest 的 NTFS**：GitHub runner 内核可能无 ntfs3 → SKIP；真机 QEMU 腿用 ISO 内核 6.12 必测。

## 复现

```bash
# 宿主
cmake -S src/gui -B dev-build -DBUILD_SELFTEST=ON && cmake --build dev-build --target lbpe-selftest
./dev-build/lbpe-selftest all          # 需 root + loop；efivarfs 缺席自动 SKIP

# 真机（CI 自动）：qemu-system-x86_64 -kernel bzImage -initrd rootfs.cpio.gz \
#   -append "console=ttyS0,115200 lbpe.selftest=all" [-bios OVMF.fd] -serial file:log
```