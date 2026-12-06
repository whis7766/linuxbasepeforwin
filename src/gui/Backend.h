#pragma once
// Native kernel / low-level library backend. No external CLI processes.
#include <QString>
#include <QStringList>
#include <functional>

using LogFn = std::function<void(const QString &)>;

namespace bk {

// WIM via libwim C API
QString wimCapture(const QString &src, const QString &wim, const QString &excludeFile, LogFn log);
QString wimApply(const QString &wim, int index, const QString &dest, LogFn log);

// Disk via ioctl (BLKPG / BLKDISCARD / BLKZEROOUT / NVMe passthrough)
QString diskList();
QStringList blockDevices();
QString diskPartition(const QString &dev, int pno, quint64 startSector, quint64 endSector);
QString diskLayoutMbr(const QString &dev, int bootMiB);
// 诊断：整盘 MBR 摘要（签名 + 四个分区项）与某分区的 BCD device 元素 hex
QString diskMbrSummary(const QString &diskDev);
QString partitionDeviceHexOf(const QString &partDev);
QString readSectorHex(const QString &dev, quint64 off, int len);
QString fsFormat(const QString &partDev, const QString &kind, const QString &label);
QString nvmeSanitize(const QString &dev, int action);
QString nvmeSanitizeLog(const QString &dev);
QString diskZero(const QString &dev);
QString diskTrim(const QString &dev);

// BCD via libhivex C API
QString bcdExport(const QString &file);
QString bcdCreate(const QString &file, const QString &label, const QString &winroot);
QString bcdList(const QString &file);
QStringList bcdObjectGuids(const QString &file);
QStringList bcdElementIds(const QString &file, const QString &guid);
QString bcdGetElement(const QString &file, const QString &guid, const QString &elem);
QString bcdSetElement(const QString &file, const QString &guid, const QString &elem, int type, const QString &value);
QString bcdDeleteElement(const QString &file, const QString &guid, const QString &elem);

// UEFI via efivarfs direct read/write
QString uefiList();
// 解析 EFI_LOAD_OPTION 二进制（Boot####/Driver#### 变量内容），供 UI 与自检共用
QString uefiParseLoadOption(const QByteArray &data, QString *desc, QString *devicePathHex);
QString uefiDevicePath(const QString &espDev, const QString &fileRel);
QString uefiAdd(const QString &desc, const QString &devicePathHex);
QString uefiDel(const QString &num);
QString uefiSetOrder(const QString &csv);
QString uefiAddDriver(const QString &desc, const QString &devicePathHex);
QString uefiDelDriver(const QString &num);
QString uefiSetDriverOrder(const QString &csv);
QString uefiDrvList();
QString uefiDrvOrder();
QString windowsBootRepair(const QString &espMount, const QString &winMount);
QString registryRebindDriveLetters(const QString &systemHive, quint32 diskSig, quint64 partOffBytes, const QString &mode = QStringLiteral("letters"));
QString systemHiveSummary(const QString &systemHive);
QString softwarePathsSummary(const QString &swHive);
QString registrySetSetupPaths(const QString &systemHive, const QString &systemPartition);
QString registryRewriteSoftwareDrive(const QString &swHive, const QString &newLetter);
QString patchSpecializeXml(const QString &winMount);
QString registrySkipSetup(const QString &systemHive, bool keepOobe = true);
QString provisionFirstBootAccount(const QString &winMount, const QString &user, const QString &pass);
QString samEnableBuiltinAdmin(const QString &winMount, const QString &password);
QString biosBootInstall(const QString &espMount, const QString &winMount, const QString &isoMount);

// NTFS via mount(2) + xattr syscalls
QString fsMount(const QString &dev, const QString &dir);
QString fsRemountRw(const QString &dir);
QString isoMount(const QString &dev, const QString &dir);
QString fsUnmount(const QString &dir);
QString fsAttrGet(const QString &path);
QString fsAttrSet(const QString &path, quint32 value);
QString fsAclGet(const QString &path);
QString fsAclSet(const QString &path, const QString &hex);
// 镜像/明文镜像挂到 loop（LOOP_SET_FD），用于解密后直接挂载浏览
QString fsAttachLoop(const QString &image, QString *devOut);
QString fsDetachLoop(const QString &dev);

// BitLocker via libbde (native library API, recovery password unlock)
QString bdeInfo(const QString &dev);
QString bdeExtract(const QString &dev, const QString &recoveryPassword,
                   const QString &outImage, LogFn log);

// Power via reboot(2) / sysrq
QString powerReboot();
QString powerCold();
QString powerOff();

} // namespace bk