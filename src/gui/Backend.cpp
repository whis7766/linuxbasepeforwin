#include "Backend.h"

#include <wimlib.h>
#include <hivex.h>

#include <fcntl.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/xattr.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <cstring>
#include <linux/reboot.h>
#include <linux/fs.h>
#include <linux/blkpg.h>
#include <linux/nvme_ioctl.h>
#include <linux/loop.h>

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QRandomGenerator>
#include <QProcess>
#include <QElapsedTimer>
#include <cstring>
#include <cstdio>

#ifdef LBPE_HAVE_LIBBDE
#include <libbde.h>
#endif

namespace bk {

static bool mbrInfoOfPartition(const QString &partDev, quint32 *diskSig, quint32 *startByte);
static QString partitionDeviceHex(const QString &partDev);
static QString bcdResetOsEntry(const QString &file, const QString &osGuid, const QString &devHex,
                               const QString &osPath, const QString &systemRoot,
                               const QString &desc, const QString &locale);
QString partitionDeviceHexOf(const QString &partDev);
QString diskMbrSummary(const QString &diskDev);
QString readSectorHex(const QString &dev, quint64 off, int len);

static QString err(const char *op) { return QString("%1 failed: %2").arg(op, strerror(errno)); }

// ---------------- WIM (libwim) ----------------
static enum wimlib_progress_status prog(enum wimlib_progress_msg msg,
                                        union wimlib_progress_info *info, void *ctx)
{
    auto *log = static_cast<LogFn *>(ctx);
    if (log && info && msg == WIMLIB_PROGRESS_MSG_WRITE_STREAMS) {
        quint64 total = info->write_streams.total_bytes;
        quint64 done = info->write_streams.completed_bytes;
        if (total) (*log)(QString("progress %1%").arg(done * 100 / total));
    }
    if (log && info && msg == WIMLIB_PROGRESS_MSG_EXTRACT_STREAMS) {
        static int lastPct = -1;
        quint64 total = info->extract.total_bytes;
        quint64 done = info->extract.completed_bytes;
        if (total) {
            int pct = int(done * 100 / total);
            if (pct / 10 != lastPct / 10) {
                lastPct = pct;
                (*log)(QString("解包 %1%（%2 / %3 MiB，文件 %4/%5）")
                       .arg(pct).arg(done >> 20).arg(total >> 20)
                       .arg(info->extract.current_file_count).arg(info->extract.end_file_count));
            }
        }
    }
    return WIMLIB_PROGRESS_STATUS_CONTINUE;
}

QString wimCapture(const QString &src, const QString &wim, const QString &excludeFile, LogFn log)
{
    WIMStruct *w = nullptr;
    int r = wimlib_create_new_wim(WIMLIB_COMPRESSION_TYPE_LZX, &w);
    if (r) return QString("create_new_wim: %1").arg(wimlib_get_error_string((enum wimlib_error_code)r));
    wimlib_register_progress_function(w, prog, &log);
    wimlib_set_print_errors(true);
    QByteArray s = src.toUtf8(), d = wim.toUtf8(), e = excludeFile.toUtf8();

    // 捕获 wimlib 的 stderr 详情（含具体失败路径与 errno），失败时回传给 GUI
    QString detail;
    FILE *ef = fopen("/tmp/wim.err", "w+");
    int saved = -1;
    if (ef) { fflush(stderr); saved = dup(2); if (saved >= 0) dup2(fileno(ef), 2); }

    // 默认保留 NTFS 安全描述符（备份保真）；文件系统或权限不支持时回退。
    r = wimlib_add_image(w, s.constData(), "capture", e.isEmpty() ? nullptr : e.constData(), 0);
    if (r) {
        wimlib_free(w);
        r = wimlib_create_new_wim(WIMLIB_COMPRESSION_TYPE_LZX, &w);
        if (r) return QString("create_new_wim: %1").arg(wimlib_get_error_string((enum wimlib_error_code)r));
        wimlib_register_progress_function(w, prog, &log);
        wimlib_set_print_errors(true);
        r = wimlib_add_image(w, s.constData(), "capture", e.isEmpty() ? nullptr : e.constData(),
                             WIMLIB_ADD_FLAG_NO_ACLS);
    }

    if (ef) {
        fflush(stderr);
        if (saved >= 0) { dup2(saved, 2); close(saved); }
        fseek(ef, 0, SEEK_SET);
        char b[8192]; size_t n = fread(b, 1, sizeof b, ef);
        fclose(ef);
        if (n) detail = QString::fromUtf8(b, int(n)).trimmed();
    }

    if (!r) r = wimlib_write(w, d.constData(), WIMLIB_ALL_IMAGES, 0, 0);
    wimlib_free(w);
    if (r) {
        QString msg = QString("wimlib: %1").arg(wimlib_get_error_string((enum wimlib_error_code)r));
        if (!detail.isEmpty()) msg += "\n" + detail;
        return msg;
    }
    return QString("OK");
}

QString wimApply(const QString &wim, int index, const QString &dest, LogFn log)
{
    WIMStruct *w = nullptr;
    QByteArray p = wim.toUtf8(), t = dest.toUtf8();
    int r = wimlib_open_wim(p.constData(), 0, &w);
    if (r) return QString("open_wim: %1").arg(wimlib_get_error_string((enum wimlib_error_code)r));
    wimlib_register_progress_function(w, prog, &log);
    wimlib_set_print_errors(true);

    // 把 wimlib 自己的 stderr 详情（具体哪个文件、errno 是什么）带回去，
    // 否则只剩一句 "Failed to open a file"，没法定位。
    QString detail;
    FILE *ef = fopen("/tmp/wim-apply.err", "w+");
    int saved = -1;
    if (ef) { fflush(stderr); saved = dup(2); if (saved >= 0) dup2(fileno(ef), 2); }

    r = wimlib_extract_image(w, index, t.constData(), 0);
    if (r == WIMLIB_ERR_NTFS_3G) {
        // 目标文件系统不支持安全描述符时，退回不还原 ACL。
        r = wimlib_extract_image(w, index, t.constData(), WIMLIB_EXTRACT_FLAG_NO_ACLS);
    }
    if (r) {
        // 内核把目标卷降级成只读时，wimlib 的报错是 "Read-only file system"。
        // 这种失败是可恢复的：MS_REMOUNT 要回写权限后重来一次。
        fflush(stderr);
        if (ef) { fseek(ef, 0, SEEK_SET); char b[16384]; size_t n = fread(b, 1, sizeof b, ef);
                  if (n && QByteArray(b, int(n)).contains("Read-only")) {
                      QString rw = fsRemountRw(dest);
                      if (log) log(QStringLiteral("[remount] ") + rw);
                      if (rw.startsWith("remounted")) r = wimlib_extract_image(w, index, t.constData(), 0);
                  } }
    }

    if (ef) {
        fflush(stderr);
        if (saved >= 0) { dup2(saved, 2); close(saved); }
        fseek(ef, 0, SEEK_SET);
        char b[16384]; size_t n = fread(b, 1, sizeof b, ef);
        fclose(ef);
        if (n) detail = QString::fromUtf8(b, int(n)).trimmed();
    }
    wimlib_free(w);
    if (!r) return QString("OK");
    QString msg = QString("wimlib: %1").arg(wimlib_get_error_string((enum wimlib_error_code)r));
    if (!detail.isEmpty()) msg += "\n" + detail;
    return msg;
}

// ---------------- Disk (ioctl) ----------------
static int openDev(const QString &dev, int flags) { return open(dev.toUtf8().constData(), flags); }

static bool isPartitionDev(const QString &dev)
{
    QFile f("/sys/class/block/" + QFileInfo(dev).fileName() + "/partition");
    return f.exists();
}

QStringList blockDevices()
{
    QStringList out;
    QFile f("/proc/partitions");
    if (!f.open(QIODevice::ReadOnly)) return out;
    const QStringList lines = QString::fromUtf8(f.readAll()).split('\n', Qt::SkipEmptyParts);
    QRegularExpression re("^(sd[a-z]+\\d*|nvme\\d+n\\d+(p\\d+)?|vd[a-z]+\\d*|xvd[a-z]+\\d*)$");
    for (int i = 1; i < lines.size(); ++i) {
        const QStringList cols = lines[i].split(QRegularExpression("\\s+"), Qt::SkipEmptyParts);
        if (cols.size() < 4) continue;
        const QString name = cols[3];
        if (!re.match(name).hasMatch()) continue;
        out << "/dev/" + name;
    }
    return out;
}

QString diskList()
{
    QString out;
    QDir sys("/sys/block");
    for (const QString &n : sys.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
        QFile sz("/sys/block/" + n + "/size");
        quint64 sectors = 0;
        if (sz.open(QIODevice::ReadOnly)) sectors = sz.readAll().trimmed().toULongLong();
        QFile model("/sys/block/" + n + "/device/model");
        QString m = model.open(QIODevice::ReadOnly) ? model.readAll().trimmed() : "";
        QFile rota("/sys/block/" + n + "/queue/rotational");
        QString r = rota.open(QIODevice::ReadOnly) ? rota.readAll().trimmed() : "?";
        out += QString("%1  %2 GiB  rota=%3  %4\n").arg(n).arg(sectors * 512 / 1073741824.0, 0, 'f', 1).arg(r, m);
        QDir parts("/sys/block/" + n);
        for (const QString &p : parts.entryList(QDir::Dirs | QDir::NoDotAndDotDot)) {
            if (!p.startsWith(n)) continue;
            QFile ps("/sys/block/" + n + "/" + p + "/size");
            if (ps.open(QIODevice::ReadOnly))
                out += QString("   %1  %2 MiB\n").arg(p).arg(ps.readAll().trimmed().toULongLong() * 512 / 1048576);
        }
    }
    return out.isEmpty() ? QString("(no block devices)") : out;
}

#pragma pack(push, 1)
struct GptEntry {
    quint8 type[16];
    quint8 guid[16];
    quint64 first;
    quint64 last;
    quint64 attrs;
    quint8 name[72];
};
struct GptHdr {
    char sig[8];
    quint32 rev;
    quint32 size;
    quint32 crc;
    quint32 rsv;
    quint64 cur;
    quint64 backup;
    quint64 firstUse;
    quint64 lastUse;
    quint8 diskGuid[16];
    quint64 entLba;
    quint32 entNum;
    quint32 entSize;
    quint32 entCrc;
};
#pragma pack(pop)

static quint32 crc32g(const void *data, size_t len)
{
    const unsigned char *p = static_cast<const unsigned char *>(data);
    quint32 crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    return ~crc;
}

static void guidRandom(quint8 *g)
{
    for (int i = 0; i < 16; i += 4) {
        quint32 v = QRandomGenerator::global()->generate();
        memcpy(g + i, &v, 4);
    }
    g[6] = (g[6] & 0x0F) | 0x40;
    g[8] = (g[8] & 0x3F) | 0x80;
}

static bool pwriteAll(int fd, const void *buf, size_t n, off_t off)
{
    const char *p = static_cast<const char *>(buf);
    while (n) {
        ssize_t w = pwrite(fd, p, n, off);
        if (w <= 0) return false;
        p += w; n -= size_t(w); off += w;
    }
    return true;
}

static bool preadAll(int fd, void *buf, size_t n, off_t off)
{
    char *p = static_cast<char *>(buf);
    while (n) {
        ssize_t r = pread(fd, p, n, off);
        if (r <= 0) return false;
        p += r; n -= size_t(r); off += r;
    }
    return true;
}

QString diskPartition(const QString &dev, int pno, quint64 startSector, quint64 endSector)
{
    if (isPartitionDev(dev)) return err("目标是分区，请选择整块磁盘");
    int fd = openDev(dev, O_RDWR);
    if (fd < 0) return err("open");

    quint64 bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 1024 * 1024) {
        close(fd);
        return err("BLKGETSIZE64");
    }
    const quint64 total = bytes / 512;
    if (endSector >= total) { close(fd); return QString("end sector beyond device (%1)").arg(total); }

    GptHdr h{};
    if (pread(fd, &h, sizeof h, 512) != ssize_t(sizeof h)) { close(fd); return err("read GPT header"); }
    const bool hasGpt = memcmp(h.sig, "EFI PART", 8) == 0 && h.size >= 92 && h.size <= 512;

    if (hasGpt) {
        // 追加条目到现有 GPT
        const quint32 entBytes = h.entNum * h.entSize;
        if (h.entSize != sizeof(GptEntry) || entBytes == 0 || entBytes > 1024 * 1024) {
            close(fd); return QStringLiteral("unsupported GPT entry layout");
        }
        QByteArray ents(int(entBytes), 0);
        if (pread(fd, ents.data(), entBytes, off_t(h.entLba) * 512) != ssize_t(entBytes)) {
            close(fd); return err("read GPT entries");
        }
        GptEntry *items = reinterpret_cast<GptEntry *>(ents.data());
        if (pno < 1 || quint32(pno) > h.entNum) { close(fd); return QStringLiteral("partition number out of GPT range"); }
        int slot = pno - 1;
        bool zero = true;
        for (int k = 0; k < 16; k++) if (items[slot].type[k]) { zero = false; break; }
        if (!zero) { close(fd); return QString("GPT slot %1 already in use").arg(pno); }
        for (quint32 i = 0; i < h.entNum; i++) {
            if (items[i].first == 0 && items[i].last == 0) continue;
            if (startSector <= items[i].last && endSector >= items[i].first) {
                close(fd);
                return QString("sector range overlaps existing partition %1").arg(i + 1);
            }
        }

        static const quint8 dataType[16] = {0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x43,0x33,0x87,0xC3,0x68,0xB6,0xB7,0x26,0x99,0xC7};
        memcpy(items[slot].type, dataType, 16);
        guidRandom(items[slot].guid);
        items[slot].first = startSector;
        items[slot].last = endSector;
        items[slot].attrs = 0;
        memset(items[slot].name, 0, sizeof items[slot].name);

        h.entCrc = crc32g(ents.constData(), size_t(entBytes));
        h.crc = 0;
        h.crc = crc32g(&h, 92);

        bool ok = pwriteAll(fd, ents.constData(), entBytes, off_t(h.entLba) * 512) &&
                  pwriteAll(fd, &h, 92, off_t(h.cur) * 512);
        if (ok && h.backup) {
            GptHdr hb = h;
            hb.cur = h.backup;
            hb.backup = h.cur;
            hb.entLba = h.backup - quint64((entBytes + 511) / 512);
            hb.crc = 0;
            hb.crc = crc32g(&hb, 92);
            ok = pwriteAll(fd, ents.constData(), entBytes, off_t(hb.entLba) * 512) &&
                 pwriteAll(fd, &hb, 92, off_t(hb.cur) * 512);
        }
        if (!ok) { close(fd); return err("write GPT"); }
        ioctl(fd, BLKRRPART, 0);
        close(fd);
        return QString("GPT partition added: slot %1, sectors %2-%3").arg(slot + 1).arg(startSector).arg(endSector);
    }

    // 无 GPT：仅允许在空白盘上新建，避免误毁 MBR 分区表
    unsigned char mbr[512]{};
    if (pread(fd, mbr, sizeof mbr, 0) != ssize_t(sizeof mbr)) { close(fd); return err("read MBR"); }
    if (mbr[510] == 0x55 && mbr[511] == 0xAA) {
        bool hasEntry = false;
        for (int i = 0; i < 4; i++) if (mbr[446 + i * 16 + 4]) { hasEntry = true; break; }
        if (hasEntry) { close(fd); return QStringLiteral("existing MBR partition table; refusing to convert to GPT"); }
    }
    if (total < 4096) { close(fd); return QStringLiteral("device too small for GPT"); }

    QByteArray zero(512 * 34, 0);
    if (!pwriteAll(fd, zero.constData(), size_t(zero.size()), 0)) { close(fd); return err("zero GPT area"); }

    mbr[446 + 1] = 0x00; mbr[446 + 2] = 0x02; mbr[446 + 3] = 0x00;
    mbr[446 + 4] = 0xEE;
    mbr[446 + 5] = 0xFF; mbr[446 + 6] = 0xFF; mbr[446 + 7] = 0xFF;
    quint32 pstart = 1;
    quint32 plen = (total - 1) > 0xFFFFFFFFull ? 0xFFFFFFFFu : quint32(total - 1);
    memcpy(mbr + 446 + 8, &pstart, 4);
    memcpy(mbr + 446 + 12, &plen, 4);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (!pwriteAll(fd, mbr, 512, 0)) { close(fd); return err("write MBR"); }

    QByteArray ents(128 * 128, 0);
    GptEntry *items = reinterpret_cast<GptEntry *>(ents.data());
    if (pno < 1 || pno > 128) { close(fd); return QStringLiteral("partition number must be 1..128"); }
    const int slot = pno - 1;
    static const quint8 dataType[16] = {0xA2,0xA0,0xD0,0xEB,0xE5,0xB9,0x43,0x33,0x87,0xC3,0x68,0xB6,0xB7,0x26,0x99,0xC7};
    memcpy(items[slot].type, dataType, 16);
    guidRandom(items[slot].guid);
    items[slot].first = startSector;
    items[slot].last = endSector;

    GptHdr ph{};
    memcpy(ph.sig, "EFI PART", 8);
    ph.rev = 0x00010000; ph.size = 92;
    ph.cur = 1; ph.backup = total - 1;
    ph.firstUse = 34; ph.lastUse = total - 34;
    guidRandom(ph.diskGuid);
    ph.entLba = 2; ph.entNum = 128; ph.entSize = 128;
    ph.entCrc = crc32g(ents.constData(), size_t(ents.size()));
    ph.crc = crc32g(&ph, 92);

    const off_t backupEntOff = off_t(total - 33) * 512;
    const off_t backupHdrOff = off_t(total - 1) * 512;
    bool ok = pwriteAll(fd, ents.constData(), size_t(ents.size()), 1024) &&
              pwriteAll(fd, &ph, 92, 512);
    if (ok) {
        GptHdr bh = ph;
        bh.cur = total - 1; bh.backup = 1; bh.entLba = total - 33;
        bh.crc = 0; bh.crc = crc32g(&bh, 92);
        ok = pwriteAll(fd, ents.constData(), size_t(ents.size()), backupEntOff) &&
             pwriteAll(fd, &bh, 92, backupHdrOff);
    }
    if (!ok) { close(fd); return err("write GPT"); }
    ioctl(fd, BLKRRPART, 0);
    close(fd);
    return QString("new GPT created + partition %1 at sectors %2-%3").arg(pno).arg(startSector).arg(endSector);
}

// 整盘 MBR 布局：p1 = 起始 2048 扇区、FAT32、激活、不隐藏；p2 = 其余空间 NTFS。
// 引导分区放最前面且打上 0x80 激活标志，是 BIOS/混合启动能找到 BCD 的前提。
QString diskLayoutMbr(const QString &dev, int bootMiB)
{
    if (isPartitionDev(dev)) return err("目标是分区，请选择整块磁盘");
    int fd = openDev(dev, O_RDWR);
    if (fd < 0) return err("open");
    quint64 bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 128ull * 1024 * 1024) {
        close(fd);
        return err("BLKGETSIZE64（设备太小，至少 128MiB）");
    }
    const quint64 total = bytes / 512;
    if (bootMiB < 16) bootMiB = 100;
    const quint64 p1Start = 2048;
    const quint64 p1Len = quint64(bootMiB) * 2048;      // MiB -> 512B 扇区
    if (p1Start + p1Len + 2048 >= total) { close(fd); return QStringLiteral("设备空间不足以容纳引导分区"); }
    const quint64 p2Start = p1Start + p1Len;
    const quint64 p2Len = total - p2Start - 1;

    // 清掉可能残留的 GPT 头/表，否则固件会优先按 GPT 解析这张盘
    QByteArray zero(512 * 34, 0);
    if (!pwriteAll(fd, zero.constData(), size_t(zero.size()), 512)) { close(fd); return err("清除残留 GPT"); }

    unsigned char mbr[512]{};
    quint32 sig = quint32(QRandomGenerator::global()->generate());
    if (sig == 0) sig = 0x4c425050;                      // 0 是保留值
    memcpy(mbr + 0x1B8, &sig, 4);

    auto setEntry = [](unsigned char *e, bool bootable, quint8 type, quint64 start, quint64 len) {
        e[0] = bootable ? 0x80 : 0x00;
        e[1] = 0x00; e[2] = 0x02; e[3] = 0x00;           // CHS 起始占位
        e[4] = type;
        e[5] = 0xFE; e[6] = 0xFF; e[7] = 0xFF;           // CHS 结束占位（超出时表示按 LBA 为准）
        quint32 s = quint32(start), l = quint32(len);
        memcpy(e + 8, &s, 4);
        memcpy(e + 12, &l, 4);
    };
    // UEFI 固件/Windows 只认类型 0xEF 的分区为 EFI 系统分区(ESP)，0x0C 会被当成普通 FAT 卷，
    // 于是 Sysprep 打不开“系统存储”(0xC0000098)。默认按用户要求用 0x0C，可用
    // LBPE_ESP_TYPE=ef 切到 0xEF 做对照实验。
    quint8 p1Type = 0x0C;
    {
        const QByteArray t = qgetenv("LBPE_ESP_TYPE").toLower();
        if (t == "ef" || t == "0xef") p1Type = 0xEF;
    }
    setEntry(mbr + 0x1BE, true, p1Type, p1Start, p1Len);
    setEntry(mbr + 0x1BE + 16, false, 0x07, p2Start, p2Len);
    mbr[510] = 0x55; mbr[511] = 0xAA;
    if (!pwriteAll(fd, mbr, 512, 0)) { close(fd); return err("写 MBR"); }
    ioctl(fd, BLKRRPART, 0);
    close(fd);
    return QString("已建立 MBR：p1 FAT32 激活 %1MiB 类型 0x%2（扇区 %3-%4），p2 NTFS 其余（扇区 %5-%6），磁盘签名 %7")
        .arg(bootMiB).arg(p1Type, 2, 16, QChar('0')).arg(p1Start).arg(p1Start + p1Len - 1)
        .arg(p2Start).arg(p2Start + p2Len - 1).arg(sig, 8, 16, QChar('0'));
}

// 格式化分区：fat32 走 mkfs.vfat，ntfs 走 mkntfs；两者都在 PE 镜像里。
// 抹掉分区首尾若干字节，清掉上一次的引导扇区/备份引导与卷元数据残影
static void wipeEdges(const QString &partDev, quint64 span)
{
    int fd = openDev(partDev, O_RDWR);
    if (fd < 0) return;
    quint64 bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < span * 2) { close(fd); return; }
    QByteArray zero(1 << 20, '\0');
    for (quint64 off = 0; off < span; off += zero.size()) pwriteAll(fd, zero.constData(), size_t(zero.size()), off_t(off));
    for (quint64 off = bytes - span; off < bytes; off += zero.size())
        pwriteAll(fd, zero.constData(), size_t(zero.size()), off_t(off));
    ioctl(fd, BLKFLSBUF, 0);
    close(fd);
}

// 诊断：读任意偏移的一段原始字节，十六进制返回（定位引导扇区/BPB 用）
QString readSectorHex(const QString &dev, quint64 off, int len)
{
    int fd = openDev(dev, O_RDONLY);
    if (fd < 0) return err("open");
    QByteArray b(len, '\0');
    bool ok = preadAll(fd, b.data(), size_t(len), off_t(off));
    close(fd);
    if (!ok) return err("pread");
    return QString::fromLatin1(b.toHex());
}

QString partitionDeviceHexOf(const QString &partDev) { return partitionDeviceHex(partDev); }

QString diskMbrSummary(const QString &diskDev)
{
    int fd = openDev(diskDev, O_RDONLY);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    bool ok = preadAll(fd, sec, 512, 0);
    close(fd);
    if (!ok) return err("pread");
    quint32 sig = 0; memcpy(&sig, sec + 0x1B8, 4);
    QString out = QString("MBR 签名 %1（0x1B8=%2）").arg(sig).arg(QString("%1").arg(sig, 8, 16, QChar('0')));
    for (int i = 0; i < 4; ++i) {
        const unsigned char *e = sec + 0x1BE + 16 * i;
        if (!e[4]) continue;
        quint32 lba = 0, cnt = 0; memcpy(&lba, e + 8, 4); memcpy(&cnt, e + 12, 4);
        out += QString("\n  项%1 标志=0x%2 类型=0x%3 起LBA=%4 扇区数=%5 起字节=%6")
                   .arg(i + 1).arg(e[0], 2, 16, QChar('0')).arg(e[4], 2, 16, QChar('0'))
                   .arg(lba).arg(cnt).arg(quint64(lba) * 512);
    }
    return out;
}

// 修 BPB 里的磁盘几何：mkntfs/mkfs.vfat 在 PE 里拿不到父盘几何，会把每磁道扇区数、
// 磁头数、隐藏扇区留成 0。Windows 的 bootmgr/winload 对 MBR 盘是要看这几个字段的
// （mkntfs 自己也会警告 "Windows will not be able to boot from this device"），
// 留 0 的典型后果就是启动时 0xc0000225。
static QString patchBpbGeometry(const QString &partDev)
{
    quint32 sig = 0, startByte = 0;
    if (!mbrInfoOfPartition(partDev, &sig, &startByte))
        return QStringLiteral("读不到分区起始扇区，跳过 BPB 几何");
    const quint32 startLba = startByte / 512;
    int fd = openDev(partDev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    if (!preadAll(fd, sec, 512, 0)) { close(fd); return err("读引导扇区"); }
    if (sec[510] != 0x55 || sec[511] != 0xAA) { close(fd); return QStringLiteral("引导扇区签名不是 55AA"); }
    quint64 bytes = 0;
    if (ioctl(fd, BLKGETSIZE64, &bytes) != 0 || bytes < 1ull << 20) { close(fd); return err("BLKGETSIZE64"); }

    auto setGeo = [&](unsigned char *b) {
        b[0x18] = 63; b[0x19] = 0;        // 每磁道 63 扇区
        b[0x1A] = 0xFF; b[0x1B] = 0;      // 255 个磁头
        memcpy(b + 0x1C, &startLba, 4);   // 隐藏扇区 = 分区起始 LBA
    };
    setGeo(sec);
    if (!pwriteAll(fd, sec, 512, 0)) { close(fd); return err("写引导扇区"); }

    // NTFS 有卷尾备份引导扇区，一起改，避免 bootmgr 校验到不一致
    unsigned char tail[512]{};
    if (preadAll(fd, tail, 512, off_t(bytes - 512)) && tail[510] == 0x55 && tail[511] == 0xAA) {
        setGeo(tail);
        pwriteAll(fd, tail, 512, off_t(bytes - 512));
    }
    ioctl(fd, BLKFLSBUF, 0);
    close(fd);
    return QString("BPB 几何已修正：63 扇区/磁道、255 磁头、隐藏扇区 %1").arg(startLba);
}

QString fsFormat(const QString &partDev, const QString &kind, const QString &label)
{
    QString prog;
    QStringList args;
    if (kind == QStringLiteral("fat32")) {
        prog = QStringLiteral("mkfs.vfat");
        args << "-F" << "32" << "-n" << (label.isEmpty() ? QStringLiteral("BOOT") : label) << partDev;
    } else if (kind == QStringLiteral("ntfs")) {
        prog = QStringLiteral("mkntfs");
        // 只做快速格式化会在卷上留下上一次部署的元数据/位图残影，ntfs3 挂上去后
        // 可能按旧位图判满（apply 报 ENOSPC）。这里改成把卷头卷尾各抹 32MiB 再整卷格式化。
        wipeEdges(partDev, 32ull * 1024 * 1024);
        args << "-F" << "-f" << "-Q" << "-L" << (label.isEmpty() ? QStringLiteral("Windows") : label) << partDev;
    } else {
        return QStringLiteral("不支持的格式类型: ") + kind;
    }
    // 诊断用：设备大小 + /proc/partitions 现场，格式化失败时能看出卷到底多大
    QString diag;
    {
        quint64 bytes = 0;
        int fd = openDev(partDev, O_RDONLY);
        if (fd >= 0) {
            if (ioctl(fd, BLKGETSIZE64, &bytes) != 0) bytes = 0;
            close(fd);
        }
        QFile pp(QStringLiteral("/proc/partitions"));
        QString partTxt;
        if (pp.open(QIODevice::ReadOnly)) {
            partTxt = QString::fromLocal8Bit(pp.readAll()).split('\n')
                          .filter(QRegularExpression(QStringLiteral("sda"))).join(';');
            pp.close();
        }
        diag = QStringLiteral(" 设备=%1MiB [%2]").arg(bytes / (1024 * 1024)).arg(partTxt.trimmed());
    }
    // PE 里这些工具装在 /sbin 或 /usr/sbin，GUI 进程的 PATH 不一定包含它们
    QString exe;
    const QStringList cands = {"/sbin/" + prog, "/usr/sbin/" + prog, "/bin/" + prog, "/usr/bin/" + prog};
    for (const QString &c : cands) if (QFile::exists(c)) { exe = c; break; }
    if (exe.isEmpty()) return QStringLiteral("镜像里缺少工具 ") + prog;
    QProcess p;
    p.setProcessChannelMode(QProcess::MergedChannels);
    p.start(exe, args);
    if (!p.waitForStarted(5000)) return QStringLiteral("无法启动 ") + exe;
    // 不能直接 waitForFinished：子进程输出（mkntfs 的进度行）超过管道缓冲就会把它自己阻塞死，
    // 表现是格式化永远"执行中"。这里边等边把输出抽走。
    QString out;
    QElapsedTimer et; et.start();
    while (p.state() != QProcess::NotRunning) {
        p.waitForFinished(200);
        out += QString::fromLocal8Bit(p.readAll());
        const int limit = (kind == QStringLiteral("ntfs")) ? 90 : 600;
        if (et.elapsed() > limit * 1000) {
            p.kill();
            p.waitForFinished(3000);
            return QStringLiteral("%1 超时（已跑 %2s，尾部输出: %3）%4")
                       .arg(prog).arg(et.elapsed() / 1000).arg(out.right(300)).arg(diag);
        }
    }
    out += QString::fromLocal8Bit(p.readAll());
    out = out.trimmed();
    if (p.exitCode() != 0)
        return QString("%1 失败(rc=%2): %3%4").arg(prog).arg(p.exitCode()).arg(out.right(400)).arg(diag);
    const QString geo = patchBpbGeometry(partDev);
    // 回读格式化后的文件系统自报的大小：卷被写成多大于/小于分区，一眼就能看出来
    quint64 fsSectors = 0;
    if (int fd = openDev(partDev, O_RDONLY); fd >= 0) {
        unsigned char bs[512]{};
        if (preadAll(fd, bs, 512, 0)) {
            if (kind == QStringLiteral("ntfs")) {
                quint64 tot = 0; memcpy(&tot, bs + 0x28, 8);
                fsSectors = tot;
            } else {
                quint32 tot32 = 0, tot16 = 0;
                memcpy(&tot32, bs + 0x20, 4);
                memcpy(&tot16, bs + 0x13, 2);
                fsSectors = tot32 ? quint64(tot32) : quint64(tot16);
            }
        }
        close(fd);
    }
    QString size = fsSectors ? QStringLiteral("，卷 %1 GiB").arg(double(fsSectors) * 512.0 / 1073741824.0, 0, 'f', 1)
                             : QStringLiteral("，卷大小未知");
    return QString("%1 完成: %2%3，%4").arg(prog, partDev, size, geo);
}

QString nvmeSanitize(const QString &dev, int action){
    if (isPartitionDev(dev)) return err("目标是分区，不能执行 NVMe sanitize");
    int fd = openDev(dev, O_RDWR);
    if (fd < 0) return err("open");
    struct nvme_admin_cmd cmd{};
    cmd.opcode = 0x84; // sanitize
    cmd.nsid = 0xffffffff;
    cmd.cdw10 = action & 0x7;
    int r = ioctl(fd, NVME_IOCTL_ADMIN_CMD, &cmd);
    close(fd);
    return r ? err("NVME_SANITIZE") : QString("sanitize action %1 issued").arg(action);
}

QString nvmeSanitizeLog(const QString &dev)
{
    int fd = openDev(dev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char buf[512]{};
    struct nvme_admin_cmd cmd{};
    cmd.opcode = 0x02; // get log page
    cmd.nsid = 0xffffffff;
    cmd.addr = (uintptr_t)buf;
    cmd.data_len = sizeof(buf);
    cmd.cdw10 = 0x81 | (127 << 16); // sanitize status log, 512B
    int r = ioctl(fd, NVME_IOCTL_ADMIN_CMD, &cmd);
    close(fd);
    if (r) return err("NVME_GETLOG");
    QString hex;
    for (int i = 0; i < 16; i++) hex += QString("%1 ").arg(buf[i], 2, 16, QChar('0'));
    return QString("sanitize-log: %1").arg(hex);
}

static QString wholeDevOp(const QString &dev, unsigned long req, const char *name)
{
    if (isPartitionDev(dev)) return err("目标是分区，请选择整块磁盘");
    int fd = openDev(dev, O_RDWR);
    if (fd < 0) return err("open");
    quint64 size = 0;
    ioctl(fd, BLKGETSIZE64, &size);
    quint64 range[2] = {0, size};
    int r = ioctl(fd, req, range);
    close(fd);
    return r ? err(name) : QString("%1 OK (%2 bytes)").arg(name).arg(size);
}

QString diskZero(const QString &dev) { return wholeDevOp(dev, BLKZEROOUT, "BLKZEROOUT"); }
QString diskTrim(const QString &dev) { return wholeDevOp(dev, BLKDISCARD, "BLKDISCARD"); }

// ---------------- BCD (libhivex) ----------------
static QString utf16ToQString(const char *data, size_t len)
{
    return QString::fromUtf16(reinterpret_cast<const char16_t *>(data), len / 2);
}

static QString nodeName(hive_h *h, hive_node_h node)
{
    size_t len = hivex_node_name_len(h, node);
    char *name = hivex_node_name(h, node);
    QString s;
    if (name) {
        s = QString::fromUtf8(name, int(len));
        free(name);
    }
    if (s.isEmpty()) s = QStringLiteral("(unnamed len=%1)").arg(qlonglong(len));
    return s;
}

static void dumpNode(hive_h *h, hive_node_h node, const QString &path, QString &out, int depth)
{
    if (depth > 12) return;
    QString nm = nodeName(h, node);
    QString p = path + "/" + nm;
    out += p + "\n";
    hive_value_h *vals = hivex_node_values(h, node);
    if (vals) {
        for (int i = 0; vals[i]; i++) {
            char *k = hivex_value_key(h, vals[i]);
            out += QString("  %1\n").arg(k ? k : "");
            free(k);
        }
        free(vals);
    }
    hive_node_h *children = hivex_node_children(h, node);
    if (children) {
        for (int i = 0; children[i]; i++) dumpNode(h, children[i], p, out, depth + 1);
        free(children);
    }
}

QString bcdExport(const QString &file)
{
    hive_h *h = hivex_open(file.toUtf8().constData(), 0);
    if (!h) return err("hivex_open");
    QString out;
    dumpNode(h, hivex_root(h), "", out, 0);
    hivex_close(h);
    return out;
}

static QByteArray toUtf16(const QString &s)
{
    QByteArray b;
    for (QChar c : s) { quint16 u = c.unicode(); b.append((char)(u & 0xff)); b.append((char)(u >> 8)); }
    b.append((char)0); b.append((char)0);
    return b;
}

static void bcdBackup(const QString &file)
{
    const QString bak = file + ".bak";
    if (!QFile::exists(bak) && QFile::exists(file))
        QFile::copy(file, bak);
}

// 注册表 hive 的 base block 校验和（regf 头 0x1FC 处的 dword）。
// Windows 的 hive 加载器会校验它：不匹配就返回 ERROR_FILE_INVALID
// （bcdedit 报 “The volume for a file has been externally altered so that the opened file
// is no longer valid”），Sysprep_Specialize_Bcd 于是打不开系统存储、Setup 直接报
// “Windows Setup could not configure Windows to run on this computer's hardware”。
// 算法：0x000-0x1FB 按 32 位小端逐字异或；结果为 0xFFFFFFFF→0xFFFFFFFE，为 0→1。
// 序列号 seq1(0x04)/seq2(0x08) 也必须相等，否则加载器会去重放不存在的 .LOG 事务日志。
static void bcdFixHiveHeader(const QString &file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadWrite)) return;
    QByteArray hdr = f.read(512);
    if (hdr.size() < 512 || hdr.left(4) != QByteArrayLiteral("regf")) { f.close(); return; }
    for (int i = 0; i < 4; i++) hdr[0x08 + i] = hdr[0x04 + i];       // seq2 := seq1
    quint32 sum = 0;
    for (int i = 0; i < 0x1FC; i += 4)
        sum ^= quint32(quint8(hdr[i])) | (quint32(quint8(hdr[i + 1])) << 8)
             | (quint32(quint8(hdr[i + 2])) << 16) | (quint32(quint8(hdr[i + 3])) << 24);
    if (sum == 0xFFFFFFFFu) sum = 0xFFFFFFFEu;
    else if (sum == 0) sum = 1;
    hdr[0x1FC] = char(sum & 0xff);         hdr[0x1FD] = char((sum >> 8) & 0xff);
    hdr[0x1FE] = char((sum >> 16) & 0xff); hdr[0x1FF] = char((sum >> 24) & 0xff);
    f.seek(0);
    f.write(hdr, 512);
    f.close();
}

static hive_node_h bcdChildCI(hive_h *h, hive_node_h parent, const QString &name)
{
    hive_node_h n = hivex_node_get_child(h, parent, name.toUtf8().constData());
    if (n) return n;
    hive_node_h *kids = hivex_node_children(h, parent);
    if (!kids) return 0;
    hive_node_h found = 0;
    for (int i = 0; kids[i]; i++) {
        QString nm = nodeName(h, kids[i]);
        if (nm.compare(name, Qt::CaseInsensitive) == 0) { found = kids[i]; break; }
    }
    free(kids);
    return found;
}

static hive_node_h bcdObjects(hive_h *h, bool create);

QString bcdCreate(const QString &file, const QString &label, const QString &winroot)
{
    bcdBackup(file);
    hive_h *h = hivex_open(file.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(write)");
    hive_node_h root = hivex_root(h);
    hive_node_h objs = bcdObjects(h, true);
    if (!objs) { hivex_close(h); return QStringLiteral("cannot create Objects"); }
    const char *bm = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}";
    const char *os = "{b2721d73-1db4-4c62-bf78-c548a880142d}";
    hive_node_h bmn = hivex_node_get_child(h, objs, bm);
    if (!bmn) bmn = hivex_node_add_child(h, objs, bm);
    hive_node_h osn = hivex_node_get_child(h, objs, os);
    if (!osn) osn = hivex_node_add_child(h, objs, os);
    hive_node_h bme = hivex_node_get_child(h, bmn, "Elements");
    if (!bme) bme = hivex_node_add_child(h, bmn, "Elements");
    hive_node_h ose = hivex_node_get_child(h, osn, "Elements");
    if (!ose) ose = hivex_node_add_child(h, osn, "Elements");
    QByteArray lab = toUtf16(label);
    QByteArray path = toUtf16("\\Windows\\system32\\winload.efi");
    QByteArray wr = toUtf16(winroot);
    auto setSz = [&](hive_node_h parent, const char *sub, const QByteArray &val) {
        hive_node_h n = bcdChildCI(h, parent, QString::fromUtf8(sub));
        if (n && hivex_node_get_value(h, n, "Element"))
            return; // 已有元素不覆盖，避免改动现有 Windows 引导配置
        if (!n) n = hivex_node_add_child(h, parent, sub);
        struct hive_set_value v{};
        v.key = const_cast<char *>("Element");
        v.t = hive_t_REG_SZ;
        v.len = val.size();
        v.value = const_cast<char *>(val.constData());
        hivex_node_set_value(h, n, &v, 0);
    };
    setSz(bme, "12000004", lab);
    setSz(ose, "12000002", path);
    setSz(ose, "12000004", lab);
    setSz(ose, "22000002", wr);

    auto setType = [&](hive_node_h obj, quint32 type) {
        hive_node_h d = hivex_node_get_child(h, obj, "Description");
        if (!d) d = hivex_node_add_child(h, obj, "Description");
        struct hive_set_value v{};
        v.key = const_cast<char *>("Type");
        v.t = hive_t_REG_DWORD;
        v.len = 4;
        v.value = reinterpret_cast<char *>(&type);
        hivex_node_set_value(h, d, &v, 0);
    };
    setType(bmn, 0x10100002); // boot manager
    setType(osn, 0x10200003); // OS loader

    int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit");
    bcdFixHiveHeader(file);
    return QStringLiteral("BCD created");
}

static hive_node_h bcdObjects(hive_h *h, bool create)
{
    hive_node_h root = hivex_root(h);
    hive_node_h *kids = hivex_node_children(h, root);
    hive_node_h o = 0;
    if (kids) {
        for (int i = 0; kids[i]; i++) {
            QString nm = nodeName(h, kids[i]);
            if (nm.compare(QStringLiteral("Objects"), Qt::CaseInsensitive) == 0) { o = kids[i]; break; }
        }
        free(kids);
    }
    if (!o) o = hivex_node_get_child(h, root, "Objects");
    if (!o && create) o = hivex_node_add_child(h, root, "Objects");
    return o;
}

static hive_node_h bcdElemNode(hive_h *h, const QString &guid, const QString &elem, bool create)
{
    hive_node_h o = bcdObjects(h, create);
    if (!o) return 0;
    QByteArray g = guid.trimmed().toUtf8(), e = elem.trimmed().toUtf8();
    hive_node_h obj = bcdChildCI(h, o, guid.trimmed());
    if (!obj) {
        if (!create) return 0;
        obj = hivex_node_add_child(h, o, g.constData());
    }
    hive_node_h els = bcdChildCI(h, obj, QStringLiteral("Elements"));
    if (!els) {
        if (!create) return 0;
        els = hivex_node_add_child(h, obj, "Elements");
    }
    hive_node_h n = bcdChildCI(h, els, elem.trimmed());
    if (!n && create) n = hivex_node_add_child(h, els, e.constData());
    return n;
}

static QString bcdValueText(hive_h *h, hive_value_h v, hive_type *typeOut = nullptr)
{
    hive_type t; size_t len = 0;
    if (hivex_value_type(h, v, &t, &len) < 0) return QStringLiteral("(unreadable)");
    if (typeOut) *typeOut = t;
    if (t == hive_t_REG_SZ || t == hive_t_REG_EXPAND_SZ) {
        char *s = hivex_value_string(h, v);
        QString r = s ? QString::fromUtf8(s) : QString();
        free(s);
        return r;
    }
    if (t == hive_t_REG_MULTI_SZ) {
        char **ss = hivex_value_multiple_strings(h, v);
        QStringList parts;
        if (ss) { for (int i = 0; ss[i]; i++) parts << QString::fromUtf8(ss[i]); free(ss); }
        return parts.join("\n");
    }
    if (t == hive_t_REG_DWORD) return QString::number(hivex_value_dword(h, v));
    char *raw = hivex_value_value(h, v, &t, &len);
    QString hex;
    if (raw) {
        for (size_t i = 0; i < len && i < 64; i++) hex += QString("%1").arg((unsigned char)raw[i], 2, 16, QChar('0'));
        if (len > 64) hex += "...";
        free(raw);
    }
    return hex;
}

QString bcdList(const QString &file)
{
    hive_h *h = hivex_open(file.toUtf8().constData(), 0);
    if (!h) return err("hivex_open");
    QString out;
    hive_node_h root = hivex_root(h);
    QString rootName = nodeName(h, root);
    hive_node_h *rk = hivex_node_children(h, root);
    int rn = 0; while (rk && rk[rn]) rn++;
    if (rk) free(rk);
    hive_node_h objs = bcdObjects(h, false);
    if (!objs) { hivex_close(h); return QString("(no Objects key; root=%1 children=%2)").arg(rootName).arg(rn); }
    hive_node_h *os = hivex_node_children(h, objs);
    if (os) {
        for (int i = 0; os[i]; i++) {
            char *nm = hivex_node_name(h, os[i]);
            QString guid = nm ? QString::fromUtf8(nm) : QString();
            free(nm);
            out += guid + "\n";
            hive_node_h els = hivex_node_get_child(h, os[i], "Elements");
            hive_node_h *es = els ? hivex_node_children(h, els) : nullptr;
            if (es) {
                for (int k = 0; es[k]; k++) {
                    char *en = hivex_node_name(h, es[k]);
                    QString eid = en ? QString::fromUtf8(en) : QString();
                    free(en);
                    hive_value_h v = hivex_node_get_value(h, es[k], "Element");
                    hive_type t = hive_t_REG_NONE;
                    QString text = v ? bcdValueText(h, v, &t) : QStringLiteral("(no Element value)");
                    out += QString("  %1  type=%2  %3\n").arg(eid).arg(int(t)).arg(text);
                }
                free(es);
            }
        }
        free(os);
    }
    hivex_close(h);
    return out;
}

QStringList bcdObjectGuids(const QString &file)
{
    QStringList out;
    hive_h *h = hivex_open(file.toUtf8().constData(), 0);
    if (!h) return out;
    hive_node_h objs = bcdObjects(h, false);
    if (!objs) { hivex_close(h); return out; }
    hive_node_h *os = hivex_node_children(h, objs);
    if (os) {
        for (int i = 0; os[i]; i++) {
            char *nm = hivex_node_name(h, os[i]);
            if (nm && nm[0]) out << QString::fromUtf8(nm);
            free(nm);
        }
        free(os);
    }
    hivex_close(h);
    return out;
}

QStringList bcdElementIds(const QString &file, const QString &guid)
{
    QStringList out;
    hive_h *h = hivex_open(file.toUtf8().constData(), 0);
    if (!h) return out;
    hive_node_h objs = bcdObjects(h, false);
    hive_node_h obj = objs ? bcdChildCI(h, objs, guid.trimmed()) : 0;
    hive_node_h els = obj ? bcdChildCI(h, obj, QStringLiteral("Elements")) : 0;
    hive_node_h *es = els ? hivex_node_children(h, els) : nullptr;
    if (es) {
        for (int i = 0; es[i]; i++) {
            char *nm = hivex_node_name(h, es[i]);
            if (nm && nm[0]) out << QString::fromUtf8(nm);
            free(nm);
        }
        free(es);
    }
    hivex_close(h);
    return out;
}

QString bcdGetElement(const QString &file, const QString &guid, const QString &elem)
{
    hive_h *h = hivex_open(file.toUtf8().constData(), 0);
    if (!h) return err("hivex_open");
    hive_node_h n = bcdElemNode(h, guid, elem, false);
    if (!n) { hivex_close(h); return QStringLiteral("element not found"); }
    hive_value_h v = hivex_node_get_value(h, n, "Element");
    if (!v) { hivex_close(h); return QStringLiteral("element has no Element value"); }
    hive_type t = hive_t_REG_NONE;
    QString text = bcdValueText(h, v, &t);
    hivex_close(h);
    return QString("t=%1\n%2").arg(int(t)).arg(text);
}

QString bcdSetElement(const QString &file, const QString &guid, const QString &elem, int type, const QString &value)
{
    QByteArray val;
    if (type == hive_t_REG_SZ || type == hive_t_REG_EXPAND_SZ) {
        val = toUtf16(value);
    } else if (type == hive_t_REG_MULTI_SZ) {
        // 每个串只保留内容，终止符统一在末尾补一次（否则会写出多余的 NUL 串）
        for (const QString &s : value.split('\n', Qt::SkipEmptyParts)) {
            QByteArray u = toUtf16(s);
            u.chop(2);
            val += u;
            val.append((char)0);
        }
        val.append((char)0);
    } else if (type == hive_t_REG_DWORD) {
        quint32 v = value.trimmed().startsWith("0x", Qt::CaseInsensitive)
                    ? value.trimmed().toUInt(nullptr, 16) : value.trimmed().toUInt();
        val.append((char)(v & 0xff)); val.append((char)((v >> 8) & 0xff));
        val.append((char)((v >> 16) & 0xff)); val.append((char)((v >> 24) & 0xff));
    } else if (type == hive_t_REG_BINARY) {
        QString hex = value;
        hex.remove(QRegularExpression("\\s"));
        if (hex.size() % 2 || hex.size() > 65536) return QStringLiteral("invalid hex length");
        val = QByteArray::fromHex(hex.toLatin1());
        if (val.size() * 2 != hex.size()) return QStringLiteral("invalid hex characters");
    } else {
        return QStringLiteral("unsupported type (use 1/3/4/7)");
    }

    bcdBackup(file);
    hive_h *h = hivex_open(file.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(write)");
    hive_node_h n = bcdElemNode(h, guid, elem, true);
    if (!n) { hivex_close(h); return QStringLiteral("cannot create element node"); }
    struct hive_set_value sv{};
    sv.key = const_cast<char *>("Element");
    sv.t = (hive_type)type;
    sv.len = val.size();
    sv.value = const_cast<char *>(val.constData());
    int r = hivex_node_set_value(h, n, &sv, 0);
    if (!r) r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex set/commit");
    bcdFixHiveHeader(file);
    return QString("element %1 set (%2 bytes)").arg(elem).arg(val.size());
}

QString bcdDeleteElement(const QString &file, const QString &guid, const QString &elem)
{
    bcdBackup(file);
    hive_h *h = hivex_open(file.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(write)");
    hive_node_h n = bcdElemNode(h, guid, elem, false);
    if (!n) { hivex_close(h); return QStringLiteral("element not found"); }
    int r = hivex_node_delete_child(h, n);
    if (!r) r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex delete/commit");
    bcdFixHiveHeader(file);
    return QString("element %1 deleted; remount/reload BCD in Windows").arg(elem);
}

// ---------------- UEFI (efivarfs) ----------------
static const QString EV = "/sys/firmware/efi/efivars/";
static const QString GUID = "8be4df61-93ca-11d2-aa0d-00e098032b8c";

static QByteArray readVar(const QString &name, quint32 *attr)
{
    QFile f(EV + name);
    if (!f.open(QIODevice::ReadOnly)) return QByteArray();
    QByteArray b = f.readAll();
    if (b.size() < 4) return QByteArray();
    if (attr) *attr = (quint32)(unsigned char)b[0] | ((quint32)(unsigned char)b[1] << 8) |
                      ((quint32)(unsigned char)b[2] << 16) | ((quint32)(unsigned char)b[3] << 24);
    return b.mid(4);
}

static bool writeVar(const QString &name, quint32 attr, const QByteArray &data)
{
    QByteArray b;
    b.append((char)(attr & 0xff)); b.append((char)((attr >> 8) & 0xff));
    b.append((char)((attr >> 16) & 0xff)); b.append((char)((attr >> 24) & 0xff));
    b.append(data);
    QFile f(EV + name);
    if (!f.open(QIODevice::WriteOnly)) return false;
    return f.write(b) == b.size();
}

static QString uefiAddEntry(const QString &prefix, const QString &desc, const QString &devicePathHex);
static QString uefiDelEntry(const QString &prefix, const QString &num);
static QString uefiListEntries(const QString &prefix);
static quint16 parseBootNum(const QString &s);

QString uefiList()
{
    QByteArray order = readVar("BootOrder-" + GUID, nullptr);
    QString out;
    QDir d(EV);
    QStringList names = d.entryList(QDir::Files);
    names.sort();
    for (const QString &n : names) {
        if (!n.startsWith("Boot") || !n.contains('-')) continue;
        quint32 attr = 0;
        QByteArray data = readVar(n, &attr);
        QString desc, dpath, perr = uefiParseLoadOption(data, &desc, &dpath);
        if (!perr.isEmpty()) desc = "(" + perr + ")";
        out += QString("%1  %2\n").arg(n.left(8), desc);
        if (!dpath.isEmpty()) out += QString("    dp: %1\n").arg(dpath.left(160));
    }
    out += "BootOrder: ";
    for (int i = 0; i + 1 < order.size(); i += 2)
        out += QString("%1 ").arg((unsigned char)order[i] | ((unsigned char)order[i + 1] << 8), 4, 16, QChar('0'));
    return out;
}

static QString parentDiskDev(const QString &partDev)
{
    const QString name = QFileInfo(partDev).fileName();
    const QString sys = QStringLiteral("/sys/class/block/") + name;
    QFileInfo fi(sys);
    if (fi.isSymLink()) {
        const QString target = fi.symLinkTarget();
        if (!target.isEmpty()) {
            const QFileInfo targetInfo(fi.dir(), target);
            const QString diskName = QFileInfo(targetInfo.absolutePath()).fileName();
            if (!diskName.isEmpty() && QFile::exists(QStringLiteral("/sys/class/block/") + diskName))
                return QStringLiteral("/dev/") + diskName;
        }
    }
    QString disk = name;
    if (name.startsWith(QStringLiteral("nvme"), Qt::CaseInsensitive))
        disk.remove(QRegularExpression("p\\d+$"));
    else
        disk.remove(QRegularExpression("\\d+$"));
    return disk == name ? QString() : QStringLiteral("/dev/") + disk;
}

QString uefiDevicePath(const QString &espDev, const QString &fileRel)
{
    const QString base = QFileInfo(espDev).fileName();
    QRegularExpression pn(QStringLiteral("(\\d+)$"));
    QRegularExpressionMatch pm = pn.match(base);
    if (!pm.hasMatch()) return QStringLiteral("error: ESP 设备需为分区，如 /dev/sda1");
    int pno = pm.captured(1).toInt();
    if (pno < 1) return QStringLiteral("error: 分区号无效");

    const QString diskDev = parentDiskDev(espDev);
    if (diskDev.isEmpty()) return QStringLiteral("error: 无法从分区定位整块磁盘");
    QFile f(diskDev);
    if (!f.open(QIODevice::ReadOnly)) return QStringLiteral("error: 打不开 ESP 所在整块磁盘");
    int fd = f.handle();
    GptHdr h{};
    if (pread(fd, &h, sizeof h, 512) != ssize_t(sizeof h) || memcmp(h.sig, "EFI PART", 8) != 0)
        return QStringLiteral("error: ESP 所在磁盘不是 GPT（仅支持 GPT/UEFI）");
    if (h.entSize != sizeof(GptEntry) || h.entNum == 0 || h.entNum > 1024)
        return QStringLiteral("error: GPT 条目布局不支持");
    QByteArray ents(int(h.entNum) * int(h.entSize), 0);
    if (pread(fd, ents.data(), ents.size(), off_t(h.entLba) * 512) != ssize_t(ents.size()))
        return QStringLiteral("error: 读 GPT 分区表失败");
    const GptEntry *e = reinterpret_cast<const GptEntry *>(ents.constData());
    if (pno > int(h.entNum)) return QStringLiteral("error: 分区号超出 GPT 表");
    const GptEntry &pe = e[pno - 1];
    bool zero = true;
    for (int i = 0; i < 16; i++) if (pe.type[i]) { zero = false; break; }
    if (zero) return QStringLiteral("error: 该分区在 GPT 中不存在");
    f.close();

    auto node = [](quint8 type, quint8 sub, const QByteArray &payload) {
        QByteArray n;
        n.append(char(type)); n.append(char(sub));
        quint16 len = quint16(4 + payload.size());
        n.append(char(len & 0xff)); n.append(char((len >> 8) & 0xff));
        n.append(payload);
        return n;
    };
    QByteArray hd(38, 0); // Hard Drive device path payload
    auto put32 = [](QByteArray &b, int off, quint32 v) {
        for (int i = 0; i < 4; i++) b[off + i] = char((v >> (8 * i)) & 0xff);
    };
    auto put64 = [](QByteArray &b, int off, quint64 v) {
        for (int i = 0; i < 8; i++) b[off + i] = char((v >> (8 * i)) & 0xff);
    };
    put32(hd, 0, quint32(pno));
    put64(hd, 4, pe.first);
    put64(hd, 12, pe.last - pe.first + 1);
    memcpy(hd.data() + 20, pe.guid, 16);
    hd[36] = char(0x02); // Partition Format: GPT
    hd[37] = char(0x02); // Signature Type: GUID

    QByteArray filePath;
    QString rel = fileRel.trimmed();
    rel.replace('\\', '/');
    if (!rel.startsWith('/')) rel.prepend('/');
    rel.replace('/', '\\');
    for (QChar c : rel) { filePath.append(char(c.unicode() & 0xff)); filePath.append(char((c.unicode() >> 8) & 0xff)); }
    filePath.append(char(0)); filePath.append(char(0));

    QByteArray dp;
    dp += node(0x04, 0x01, hd);
    dp += node(0x04, 0x04, filePath);
    dp += node(0x7f, 0xff, QByteArray());
    return QString::fromLatin1(dp.toHex());
}

QString uefiAdd(const QString &desc, const QString &devicePathHex)
{
    return uefiAddEntry(QStringLiteral("Boot"), desc, devicePathHex);
}

static quint16 parseBootNum(const QString &s)
{
    QString t = s.trimmed();
    if (t.startsWith("Boot", Qt::CaseInsensitive)) t = t.mid(4);
    if (t.startsWith("Driver", Qt::CaseInsensitive)) t = t.mid(6);
    if (t.contains('-')) t = t.section('-', 0, 0);
    return quint16(t.toUShort(nullptr, 16));
}

// Shared EFI_LOAD_OPTION writer for Boot#### and Driver#### variables.
static QString uefiAddEntry(const QString &prefix, const QString &desc, const QString &devicePathHex)
{
    QString hex = devicePathHex;
    hex.remove(' '); hex.remove(','); hex.remove('\n');
    QByteArray dp = QByteArray::fromHex(hex.toLatin1());
    if (dp.size() < 4) return QStringLiteral("invalid device path hex");

    QByteArray opt;
    quint32 attr = 0x1;                  // LOAD_OPTION_ACTIVE
    opt.append((char)(attr & 0xff)); opt.append((char)((attr >> 8) & 0xff));
    opt.append((char)((attr >> 16) & 0xff)); opt.append((char)((attr >> 24) & 0xff));
    // EFI_LOAD_OPTION.FilePathListLength counts only the device path bytes.
    opt.append((char)(dp.size() & 0xff)); opt.append((char)((dp.size() >> 8) & 0xff));
    for (QChar c : desc) { opt.append((char)(c.unicode() & 0xff)); opt.append((char)((c.unicode() >> 8) & 0xff)); }
    opt.append(QByteArray(2, '\0'));     // description NUL
    opt.append(dp);

    quint16 num = 0;
    for (; num < 0xFFFE; ++num) {
        QString n = QString("%1%2-%3").arg(prefix).arg(num, 4, 16, QChar('0')).arg(GUID);
        if (!QFile::exists(EV + n)) break;
    }
    QString name = QString("%1%2-%3").arg(prefix).arg(num, 4, 16, QChar('0')).arg(GUID);
    if (!writeVar(name, 0x7, opt)) return err("write load option");

    QByteArray order = readVar(prefix + "Order-" + GUID, nullptr);
    order.append((char)(num & 0xff)); order.append((char)((num >> 8) & 0xff));
    if (!writeVar(prefix + "Order-" + GUID, 0x7, order))
        return QString("entry %1 written, but %2Order update failed").arg(name, prefix);
    return QString("added %1  %2").arg(name, desc);
}

QString uefiParseLoadOption(const QByteArray &data, QString *desc, QString *devicePathHex)
{
    // EFI_LOAD_OPTION: Attributes(4) | FilePathListLength(2) | Description(UTF-16, NUL 结尾)
    //                 | FilePathList(FilePathListLength 字节)
    if (data.size() < 6) return QStringLiteral("load option too short");
    const int flen = (unsigned char)data[4] | ((unsigned char)data[5] << 8);
    QString d;
    int pos = 6;
    while (pos + 1 < data.size()) {
        char16_t c = (char16_t)((unsigned char)data[pos] | ((unsigned char)data[pos + 1] << 8));
        pos += 2;
        if (!c) break;
        d.append(QChar(c));
    }
    if (pos + flen > data.size()) return QStringLiteral("file path list exceeds variable size");
    if (desc) *desc = d;
    if (devicePathHex) *devicePathHex = QString::fromLatin1(data.mid(pos, flen).toHex());
    return QString();
}

static QString uefiListEntries(const QString &prefix)
{
    QString out;
    QDir d(EV);
    QStringList names = d.entryList(QStringList(prefix + "*"), QDir::Files);
    names.sort();
    for (const QString &n : names) {
        if (!n.contains('-') || n.startsWith(prefix + "Order")) continue;
        quint32 attr = 0;
        QByteArray data = readVar(n, &attr);
        QString desc, dpath, perr = uefiParseLoadOption(data, &desc, &dpath);
        if (!perr.isEmpty()) desc = "(" + perr + ")";
        out += QString("%1  %2\n").arg(n.left(prefix.size() + 4), desc);
        if (!dpath.isEmpty()) out += QString("    dp: %1\n").arg(dpath.left(160));
    }
    QByteArray order = readVar(prefix + "Order-" + GUID, nullptr);
    out += prefix + "Order: ";
    for (int i = 0; i + 1 < order.size(); i += 2)
        out += QString("%1 ").arg((unsigned char)order[i] | ((unsigned char)order[i + 1] << 8), 4, 16, QChar('0'));
    return out.trimmed().isEmpty() ? QString("(none)") : out;
}

QString uefiDel(const QString &num)
{
    return uefiDelEntry(QStringLiteral("Boot"), num);
}

static QString uefiDelEntry(const QString &prefix, const QString &num)
{
    quint16 v = parseBootNum(num);
    QString name = QString("%1%2-%3").arg(prefix).arg(v, 4, 16, QChar('0')).arg(GUID);
    if (!QFile::remove(EV + name)) return err("unlink");

    QByteArray order = readVar(prefix + "Order-" + GUID, nullptr);
    QByteArray next;
    for (int i = 0; i + 1 < order.size(); i += 2) {
        quint16 item = (quint16)(unsigned char)order[i] | ((quint16)(unsigned char)order[i + 1] << 8);
        if (item != v) { next.append(order[i]); next.append(order[i + 1]); }
    }
    if (next != order) writeVar(prefix + "Order-" + GUID, 0x7, next);
    return QString("deleted %1 and removed it from %2Order").arg(name, prefix);
}

QString uefiAddDriver(const QString &desc, const QString &devicePathHex)
{
    return uefiAddEntry(QStringLiteral("Driver"), desc, devicePathHex);
}

QString uefiDelDriver(const QString &num)
{
    return uefiDelEntry(QStringLiteral("Driver"), num);
}

QString uefiSetDriverOrder(const QString &csv)
{
    QByteArray data;
    for (const QString &s : csv.split(',', Qt::SkipEmptyParts)) {
        quint16 v = parseBootNum(s);
        data.append((char)(v & 0xff)); data.append((char)(v >> 8));
    }
    return writeVar("DriverOrder-" + GUID, 0x7, data) ? QString("DriverOrder set") : err("write DriverOrder");
}

QString uefiSetOrder(const QString &csv)
{
    QByteArray data;
    for (const QString &s : csv.split(',', Qt::SkipEmptyParts)) {
        quint16 v = parseBootNum(s);
        data.append((char)(v & 0xff)); data.append((char)(v >> 8));
    }
    return writeVar("BootOrder-" + GUID, 0x7, data) ? QString("BootOrder set") : err("write BootOrder");
}

QString uefiDrvList()
{
    return uefiListEntries(QStringLiteral("Driver"));
}

// Windows UEFI 引导文件修复：确保 ESP 上有 bootmgfw.efi / bootmgr.efi。
// 仅复制缺失文件，不覆盖已有文件，不改动 BCD。
// ---- WIM 直接部署后的引导卷：从 GPT 读出分区/磁盘 GUID，重写 BCD 设备元素 ----
static QString devOfMountPath(const QString &dir)
{
    struct stat st{};
    if (stat(dir.toUtf8().constData(), &st) != 0) return QString();
    const QString p = QStringLiteral("/sys/dev/block/%1:%2").arg(int(major(st.st_dev))).arg(int(minor(st.st_dev)));
    const QString real = QFileInfo(p).canonicalFilePath();
    if (real.isEmpty()) return QString();
    return QStringLiteral("/dev/") + QFileInfo(real).fileName();
}

static quint64 leToU64(const uchar *p)
{
    quint64 v = 0;
    for (int i = 7; i >= 0; --i) v = (v << 8) | p[i];
    return v;
}

// 纯文件读取 GPT：按分区起始 LBA 找到条目，取分区唯一 GUID 与磁盘 GUID。
static bool gptGuidsOfPartition(const QString &partDev, QByteArray *partGuid, QByteArray *diskGuid)
{
    if (partDev.isEmpty()) return false;
    const QString name = QFileInfo(partDev).fileName();
    QFile startFile("/sys/class/block/" + name + "/start");
    if (!startFile.open(QIODevice::ReadOnly)) return false;
    const quint64 startSector = startFile.readAll().trimmed().toULongLong();
    if (startSector == 0) return false;
    const QString real = QFileInfo("/sys/class/block/" + name).canonicalFilePath();
    const QString diskName = QFileInfo(QFileInfo(real).path()).fileName();
    QFile disk("/dev/" + diskName);
    if (!disk.open(QIODevice::ReadOnly)) return false;
    uchar hdr[512];
    // QFile::seek 返回 bool，不能和偏移比较
    if (!disk.seek(512) || disk.read(reinterpret_cast<char *>(hdr), 512) != 512) return false;
    if (memcmp(hdr, "EFI PART", 8) != 0) return false;
    const quint64 entLba = leToU64(hdr + 72);
    const quint32 entNum = quint32(leToU64(hdr + 80) & 0xffffffffu);
    const quint32 entSize = quint32(leToU64(hdr + 84) & 0xffffffffu);
    if (entNum == 0 || entSize < 128 || entSize > 512) return false;
    if (diskGuid) *diskGuid = QByteArray(reinterpret_cast<const char *>(hdr + 56), 16);
    QByteArray ent(entSize, '\0');
    for (quint32 i = 0; i < entNum; ++i) {
        if (!disk.seek(qint64(entLba * 512) + qint64(i) * entSize)) return false;
        if (disk.read(ent.data(), entSize) != qint64(entSize)) return false;
        if (leToU64(reinterpret_cast<const uchar *>(ent.constData())) == 0) continue;
        if (leToU64(reinterpret_cast<const uchar *>(ent.constData() + 32)) != startSector) continue;
        if (partGuid) *partGuid = ent.mid(16, 16);
        return true;
    }
    return false;
}

// MBR：分区在 BCD 里用「磁盘签名 + 分区起始字节偏移」描述，不是 GUID。
// 磁盘签名在 MBR 偏移 0x1B8（4 字节）；分区表在 0x1BE 起 4 个 16 字节条目。
static bool mbrInfoOfPartition(const QString &partDev, quint32 *diskSig, quint32 *startByte)
{
    if (partDev.isEmpty()) return false;
    const QString name = QFileInfo(partDev).fileName();
    QFile startFile("/sys/class/block/" + name + "/start");
    if (!startFile.open(QIODevice::ReadOnly)) return false;
    const quint64 startSector = startFile.readAll().trimmed().toULongLong();
    if (startSector == 0) return false;
    const QString real = QFileInfo("/sys/class/block/" + name).canonicalFilePath();
    const QString diskName = QFileInfo(QFileInfo(real).path()).fileName();
    QFile disk("/dev/" + diskName);
    if (!disk.open(QIODevice::ReadOnly)) return false;
    uchar sec[512];
    if (!disk.seek(0) || disk.read(reinterpret_cast<char *>(sec), 512) != 512) return false;
    if (sec[510] != 0x55 || sec[511] != 0xAA) return false;
    quint32 sig = 0;
    memcpy(&sig, sec + 0x1B8, 4);
    bool found = false;
    quint32 off = 0;
    for (int i = 0; i < 4; ++i) {
        const uchar *e = sec + 0x1BE + i * 16;
        quint32 lba = 0;
        memcpy(&lba, e + 8, 4);
        if (lba && quint64(lba) == startSector) { found = true; break; }
    }
    if (!found) {
        // 起始扇区对不上时，仍按 sysfs 的扇区号换算，签名是可信的
        off = quint32(startSector * 512);
    } else {
        off = quint32(startSector * 512);
    }
    if (diskSig) *diskSig = sig;
    if (startByte) *startByte = off;
    return true;
}

static QString bcdPartitionDeviceHexMbr(quint32 diskSig, quint32 startByte)
{
    QByteArray d(0x58, '\0');
    d[0x10] = char(0x06);          // 设备类型：分区
    d[0x18] = char(0x48);          // 元素长度 0x48
    d[0x34] = char(0x01);          // 分区表类型：MBR
    // 0x20 起是 8 字节「分区起始字节偏移」（与 GPT 版 0x20 的分区 GUID 同一个槽位）。
    // 早期只写 0x22 起的 4 字节，等于把偏移左移 16 位 —— bootmgr 会去读错的分区，
    // 报 0xc0000225 + \Windows\system32\winload.efi 丢失。
    quint64 off = startByte;
    memcpy(d.data() + 0x20, &off, 8);
    memcpy(d.data() + 0x38, &diskSig, 4);     // 磁盘签名
    return QString::fromLatin1(d.toHex());
}

// BCD 设备元素（0x21000001/0x11000001）的二进制结构：分区设备 + GPT GUID。
static QString bcdPartitionDeviceHex(const QByteArray &partGuid, const QByteArray &diskGuid)
{
    if (partGuid.size() != 16 || diskGuid.size() != 16) return QString();
    QByteArray d(0x58, '\0');
    d[0x10] = char(0x06);          // 设备类型：分区
    d[0x18] = char(0x48);
    d[0x34] = char(0x00);          // 分区表类型：GPT
    memcpy(d.data() + 0x20, partGuid.constData(), 16);
    memcpy(d.data() + 0x38, diskGuid.constData(), 16);
    return QString::fromLatin1(d.toHex());
}

// 统一入口：GPT 用分区/磁盘 GUID，MBR 用磁盘签名 + 分区偏移。
static QString partitionDeviceHex(const QString &partDev)
{
    QByteArray pg, dg;
    if (gptGuidsOfPartition(partDev, &pg, &dg)) return bcdPartitionDeviceHex(pg, dg);
    quint32 sig = 0, off = 0;
    if (mbrInfoOfPartition(partDev, &sig, &off)) return bcdPartitionDeviceHexMbr(sig, off);
    return QString();
}


// ---------------- BIOS(MBR) 引导 ----------------
// 16 位装载器：扫描分区表找激活项 → INT13 扩展读该分区 VBR 到 0:0x7c00 → 跳转执行。
// 0x7C00 处的原始副本先把整个扇区搬到 0:0x0600 再从那里跑，否则读进来的 VBR 会覆盖
// 正在执行的代码。装载器本身（含提示串）230 字节，安全落在 0..0x1B7 的引导代码区。
// 两个坑（实机踩过，别改回去）：
//   1) 分区表在 0x7C00+0x1BE=0x7DBE，不是 0x7CBE；指错就永远扫不到激活项，
//      退化成「读 LBA0 无限自举」= 屏幕全黑无输出。
//   2) BIOS 传进来的 DL 必须自己存下来（0x0500）。原版在这里 pop dx，
//      弹出的是 0x7C00 处的首两字节，DL 变成垃圾值，INT13 读 VBR 必失败。
static const unsigned char kMbrCode[] = {
    0xfa, 0x31, 0xc0, 0x8e, 0xd0, 0xbc, 0x00, 0x7c, 0xfb, 0x31, 0xc0, 0x8e,
    0xd8, 0x8e, 0xc0, 0x88, 0x16, 0x00, 0x05, 0xbe, 0x00, 0x7c, 0xbf, 0x00,
    0x06, 0xb9, 0x00, 0x01, 0xf3, 0xa5, 0xea, 0x23, 0x06, 0x00, 0x00, 0x8a,
    0x16, 0x00, 0x05, 0xbe, 0xbe, 0x7d, 0xb9, 0x04, 0x00, 0x80, 0x3c, 0x80,
    0x74, 0x0a, 0x83, 0xc6, 0x10, 0xe2, 0xf6, 0xbe, 0xb0, 0x06, 0xeb, 0x3c,
    0x66, 0x8b, 0x44, 0x08, 0xbf, 0x00, 0x70, 0xc6, 0x05, 0x10, 0xc6, 0x45,
    0x01, 0x00, 0xc7, 0x45, 0x02, 0x01, 0x00, 0xc7, 0x45, 0x04, 0x00, 0x7c,
    0xc7, 0x45, 0x06, 0x00, 0x00, 0x66, 0x89, 0x45, 0x08, 0x66, 0xc7, 0x45,
    0x0c, 0x00, 0x00, 0x00, 0x00, 0xbe, 0x00, 0x70, 0xb4, 0x42, 0xcd, 0x13,
    0x73, 0x05, 0xbe, 0xd0, 0x06, 0xeb, 0x05, 0xea, 0x00, 0x7c, 0x00, 0x00,
    0xac, 0x84, 0xc0, 0x74, 0x09, 0xb4, 0x0e, 0xbb, 0x07, 0x00, 0xcd, 0x10,
    0xeb, 0xf2, 0xeb, 0xfe, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x4d, 0x42, 0x52, 0x3a,
    0x20, 0x6e, 0x6f, 0x20, 0x61, 0x63, 0x74, 0x69, 0x76, 0x65, 0x20, 0x70,
    0x61, 0x72, 0x74, 0x69, 0x74, 0x69, 0x6f, 0x6e, 0x0d, 0x0a, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x4d, 0x42, 0x52, 0x3a, 0x20, 0x64, 0x69, 0x73,
    0x6b, 0x20, 0x72, 0x65, 0x61, 0x64, 0x20, 0x65, 0x72, 0x72, 0x6f, 0x72,
    0x0d, 0x0a,
};

// 整盘设备：/dev/sda2 -> /dev/sda（走 /sys/class/block 的真实路径）
static QString diskOfPartition(const QString &partDev)
{
    const QString p = QStringLiteral("/sys/class/block/%1").arg(QFileInfo(partDev).fileName());
    const QString real = QFileInfo(p).canonicalFilePath();
    if (real.isEmpty()) return QString();
    return QStringLiteral("/dev/") + QFileInfo(QFileInfo(real).path()).fileName();
}

// 往 LBA0 写引导代码（保留分区表、磁盘签名、55AA）
static QString writeMbrCode(const QString &diskDev)
{
    int fd = openDev(diskDev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    if (!preadAll(fd, sec, 512, 0)) { close(fd); return err("读 LBA0"); }
    memcpy(sec, kMbrCode, sizeof kMbrCode);
    if (!pwriteAll(fd, sec, 512, 0)) { close(fd); return err("写 LBA0"); }
    ioctl(fd, BLKRRPART, 0);
    close(fd);
    return QStringLiteral("已写入 MBR 引导代码（%1 字节）").arg(int(sizeof kMbrCode));
}

// 把硬盘引导扇区模板（bootsect /nt60 写入的 512 字节）落到分区 VBR：
// 0x00-0x02 跳转指令与 0x03-0x0A OEM 标识取自模板，BPB 区保留目标分区原值，
// BPB 之后整段换成模板的装载代码，末尾补 55AA。NTFS 的 BPB 到 0x53，FAT 的到 0x59。
static QString patchVbrFromTemplate(const QString &partDev, const QString &tmplPath)
{
    QFile tf(tmplPath);
    if (!tf.open(QIODevice::ReadOnly)) return QStringLiteral("缺少引导扇区模板 ") + tmplPath;
    QByteArray t = tf.read(512);
    tf.close();
    if (t.size() < 512) return QStringLiteral("引导扇区模板不足 512 字节：") + tmplPath;

    int fd = openDev(partDev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    if (!preadAll(fd, sec, 512, 0)) { close(fd); return err("读 VBR"); }

    const bool ntfs = (sec[3] == 'N' && sec[4] == 'T' && sec[5] == 'F' && sec[6] == 'S');
    bool fat32 = false;
    if (!ntfs) {
        // BPB: 0x16 FATSz16=0 且 0x11 RootEntCnt=0 → FAT32
        const unsigned char *p = sec;
        fat32 = (p[0x16] == 0 && p[0x17] == 0 && p[0x11] == 0 && p[0x12] == 0);
    }
    const size_t bpbEnd = ntfs ? 0x54 : (fat32 ? 0x5A : 0x3E);   // 从这里开始是装载代码
    memcpy(sec, t.constData(), 0x0B);                                     // jmp + OEM
    memcpy(sec + bpbEnd, t.constData() + bpbEnd, 512 - bpbEnd);           // 装载代码
    sec[510] = 0x55; sec[511] = 0xAA;

    if (!pwriteAll(fd, sec, 512, 0)) { close(fd); return err("写 VBR"); }
    close(fd);
    return QStringLiteral("已写入分区引导扇区（模板 %1，%2，装载代码 %3 字节）")
        .arg(QFileInfo(tmplPath).fileName(), ntfs ? "NTFS" : "FAT", QString::number(512 - bpbEnd));
}

// FAT32 硬盘 VBR：bootsect.exe 提取的模板（vbr_fat32.bin）反汇编后是「多段加载器」，
// 0x7CC3 处 call read 之后 jmp 0x807F，跳到刚读进 0x8000 的数据上继续执行，
// 与硬盘单段 VBR 的语义不符，实机验证必然黑屏。这里改用自研单段加载器：
// 只用 LBA 扩展读（INT13 AH=42h），按 BPB 算出 FAT→数据区，扫根目录时 32 字节步进找 BOOTMGR，
// 按簇链读进 0x2000:0000，最后用 BPB[0x40] 的驱动器号跳过去。
// 0x00-0x02 固定 eb 58 90（跳进 0x5A），0x0B-0x59 保留目标分区自己的 BPB，0x5A 起放代码。
static QString patchFat32VbrOwn(const QString &partDev)
{
    const QString codePath = QStringLiteral("/usr/share/lbpe/vbr_fat32_own.bin");
    QFile cf(codePath);
    if (!cf.open(QIODevice::ReadOnly)) return QStringLiteral("缺少 FAT32 引导代码 ") + codePath;
    QByteArray code = cf.readAll();
    cf.close();
    if (code.size() < 64 || code.size() > 512 - 0x5A)
        return QStringLiteral("FAT32 引导代码长度异常：%1 字节").arg(code.size());

    int fd = openDev(partDev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    if (!preadAll(fd, sec, 512, 0)) { close(fd); return err("读 VBR"); }
    if (!(sec[0x16] == 0 && sec[0x17] == 0 && sec[0x11] == 0 && sec[0x12] == 0)) {
        close(fd);
        return QStringLiteral("目标分区 BPB 不是 FAT32：") + partDev;
    }
    sec[0] = 0xEB; sec[1] = 0x58; sec[2] = 0x90;
    memcpy(sec + 3, "MSWIN4.1", 8);
    memset(sec + 0x5A, 0, 512 - 0x5A);
    memcpy(sec + 0x5A, code.constData(), size_t(code.size()));
    sec[510] = 0x55; sec[511] = 0xAA;
    if (!pwriteAll(fd, sec, 512, 0)) { close(fd); return err("写 VBR"); }
    close(fd);
    return QStringLiteral("已写入 FAT32 分区引导扇区（自研单段加载器 %1 字节，BPB 保留原值）")
        .arg(code.size());
}

// 把 Windows 媒体里的 boot/etfsboot.com 拼到 NTFS 分区 VBR 上：
// 0x00-0x0A 用 etfsboot 的跳转/OEM，0x0B-0x53 保留原有的 NTFS BPB，
// 0x54 之后整段换成 etfsboot 的装载代码（bootsect /nt60 就是这么做的）。
static QString patchNtfsVbr(const QString &partDev, const QString &etfsboot)
{
    QFile f(etfsboot);
    if (!f.open(QIODevice::ReadOnly)) return QStringLiteral("无法读取 ") + etfsboot;
    QByteArray eb = f.read(512);
    f.close();
    if (eb.size() < 512) return QStringLiteral("etfsboot.com 不足 512 字节：") + etfsboot;
    int fd = openDev(partDev, O_RDWR);
    if (fd < 0) return err("open");
    unsigned char sec[512]{};
    if (!preadAll(fd, sec, 512, 0)) { close(fd); return err("读 VBR"); }
    if (sec[3] != 'N' || sec[4] != 'T' || sec[5] != 'F' || sec[6] != 'S') {
        close(fd);
        return QStringLiteral("目标分区不是 NTFS（VBR OEM 不是 NTFS）：") + partDev;
    }
    memcpy(sec, eb.constData(), 0x0B);                       // jmp + OEM
    memcpy(sec + 0x54, eb.constData() + 0x54, 512 - 0x54);   // 装载代码
    if (!pwriteAll(fd, sec, 512, 0)) { close(fd); return err("写 VBR"); }
    close(fd);
    return QStringLiteral("已写入 NTFS 分区引导扇区（来自 ") + etfsboot + "）";
}

// Legacy BIOS(MBR) 引导安装：活动引导分区(espMount, FAT32) 根放 PCAT bootmgr，
// \Boot\BCD 写 legacy 条目(winload.exe)，OS 设备指向 Windows 分区(winMount, NTFS)，
// 再写 MBR 引导代码。UEFI 链路由 windowsBootRepair 另写 EFI\Microsoft\Boot\BCD，两份互不覆盖。
QString biosBootInstall(const QString &espMount, const QString &winMount, const QString &isoMount)
{
    QStringList steps;
    const QString winDev = devOfMountPath(winMount);
    const QString espDev = devOfMountPath(espMount);
    const QString diskDev = diskOfPartition(winDev);
    steps << "引导分区 " + espDev + "，Windows 分区 " + winDev + "，整盘 " + diskDev;

    // ① PCAT bootmgr 落到活动引导分区根（bootmgr 从自身所在卷的 \Boot\BCD 读配置）
    QString srcMgr = winMount + "/Windows/Boot/PCAT/bootmgr";
    if (!QFile::exists(srcMgr)) srcMgr = isoMount + "/bootmgr";
    const QString dstMgr = espMount + "/bootmgr";
    if (!QFile::exists(srcMgr)) {
        steps << "缺少 PCAT bootmgr（" + srcMgr + "）";
    } else {
        QFile::remove(dstMgr);
        steps << (QFile::copy(srcMgr, dstMgr) ? "已复制 bootmgr 到引导分区根" : "复制 bootmgr 失败");
    }

    // ② legacy BCD：引导分区 \Boot\BCD，OS 条目指向 NTFS 分区的 winload.exe
    const QString bcdPath = espMount + "/Boot/BCD";
    const QString tmpl = QStringLiteral("/usr/share/lbpe/BCD-template");
    const QString winBcd = winMount + "/Boot/BCD";
    QDir().mkpath(espMount + "/Boot");
    if (!QFile::exists(bcdPath)) {
        if (QFile::exists(winBcd)) {
            steps << (QFile::copy(winBcd, bcdPath) ? "已从 Windows 卷复制 BCD 到引导分区" : "复制 Windows 卷 BCD 失败");
        } else if (QFile::exists(tmpl)) {
            steps << (QFile::copy(tmpl, bcdPath) ? "已用内置模板生成 \\Boot\\BCD" : "复制 BCD 模板失败");
        } else {
            steps << "缺少 BCD 模板，未生成 \\Boot\\BCD";
        }
    } else {
        steps << "\\Boot\\BCD 已存在，按本次部署重写设备元素";
    }

    const char *bm = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}";
    const char *os = "{b2721d73-1db4-4c62-bf78-c548a880142d}";
    const QString winHex = partitionDeviceHex(winDev);
    const QString espHex = partitionDeviceHex(espDev);
    if (QFile::exists(bcdPath)) {
        if (!espHex.isEmpty())
            steps << "BCD {bootmgr} device -> " + espDev + " " + bcdSetElement(bcdPath, bm, "11000001", 3, espHex);
        if (!winHex.isEmpty()) {
            steps << "BCD {default} device -> " + winDev + " " + bcdSetElement(bcdPath, os, "11000001", 3, winHex);
            steps << "BCD {default} osdevice -> " + winDev + " " + bcdSetElement(bcdPath, os, "21000001", 3, winHex);
        }
        steps << "BCD {bootmgr} path " + bcdSetElement(bcdPath, bm, "12000002", 1, QStringLiteral("\\bootmgr"));
        if (!winHex.isEmpty()) {
            steps << bcdResetOsEntry(bcdPath, os, winHex,
                                     QStringLiteral("\\Windows\\system32\\winload.exe"),
                                     QStringLiteral("\\Windows"), QStringLiteral("Windows"), QStringLiteral("en-us"));
        }
        steps << "BCD 默认项 -> {default} " + bcdSetElement(bcdPath, bm, "23000003", 1, QString::fromUtf8(os));
        steps << "BCD 显示顺序 -> {default} " + bcdSetElement(bcdPath, bm, "24000001", 7, QString::fromUtf8(os));
        steps << "BCD 超时 30s " + bcdSetElement(bcdPath, bm, "25000004", 3, QStringLiteral("1e000000"));
    }

    // ③ MBR 引导代码（扫描活动分区 → 读其 VBR → 跳转）
    steps << (diskDev.isEmpty() ? QStringLiteral("无法定位整盘设备，未写 MBR 代码") : writeMbrCode(diskDev));

    // ④ 分区 VBR 装载代码：MBR 跳过来之后必须先有能拉起 bootmgr 的加载器。
    //    FAT32 用自研单段加载器（vbr_fat32_own.bin）；NTFS/FAT16 仍用 bootsect 提取的模板。
    QString vbrKind = QStringLiteral("fat16");
    {
        int fd = openDev(espDev, O_RDONLY);
        if (fd >= 0) {
            unsigned char s[512]{};
            if (preadAll(fd, s, 512, 0)) {
                if (s[3] == 'N' && s[4] == 'T' && s[5] == 'F' && s[6] == 'S') vbrKind = QStringLiteral("ntfs");
                else if (s[0x16] == 0 && s[0x17] == 0 && s[0x11] == 0 && s[0x12] == 0) vbrKind = QStringLiteral("fat32");
            }
            close(fd);
        }
    }
    steps << (vbrKind == QStringLiteral("fat32")
              ? patchFat32VbrOwn(espDev)
              : patchVbrFromTemplate(espDev, QStringLiteral("/usr/share/lbpe/vbr_") + vbrKind + QStringLiteral(".bin")));

    // ⑤ Windows 卷上也要有一份 \Boot\BCD：真实安装用 bcdboot 时两个位置都会写。
    //    缺这份时 Sysprep_Specialize_Bcd 打开系统存储直接报 0xC000000F（找不到文件），
    //    Setup 随即弹 “could not configure Windows to run on this computer's hardware”。
    QDir().mkpath(winMount + "/Boot");
    const QString winBcdDst = winMount + "/Boot/BCD";
    if (!QFile::exists(bcdPath)) {
        steps << "引导分区没有 BCD，跳过 Windows 卷副本";
    } else {
        QFile::remove(winBcdDst);
        steps << (QFile::copy(bcdPath, winBcdDst)
                  ? QStringLiteral("已写 Windows 卷 \\Boot\\BCD 副本（Sysprep 打开系统存储用）")
                  : QStringLiteral("写 Windows 卷 \\Boot\\BCD 失败"));
        bcdFixHiveHeader(winBcdDst);
    }
    sync();
    return steps.join('\n');
}


// 用真实 Windows 安装环境的元素集合重建 OS 入口对象（{default}）。
// 安装介质 BCD 里的 {default} 是指向 boot.wim 的“安装引导”条目，直接改设备/路径会残留
// 只属于 WIM 启动的引用，Windows 的 Sysprep_Specialize_Bcd 打不开系统存储（0xC0000098）。
static QString bcdResetOsEntry(const QString &file, const QString &osGuid, const QString &devHex,
                               const QString &osPath, const QString &systemRoot,
                               const QString &desc, const QString &locale)
{
    bcdBackup(file);
    hive_h *h = hivex_open(file.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(write)");
    hive_node_h objs = bcdObjects(h, true);
    if (!objs) { hivex_close(h); return QStringLiteral("cannot open Objects"); }
    hive_node_h old = bcdChildCI(h, objs, osGuid);
    if (old) hivex_node_delete_child(h, old);
    hive_node_h osn = hivex_node_add_child(h, objs, osGuid.toUtf8().constData());
    hive_node_h dsc = hivex_node_add_child(h, osn, "Description");
    quint32 type = 0x10200003;                       // OS loader
    struct hive_set_value tv{};
    tv.key = const_cast<char *>("Type");
    tv.t = hive_t_REG_DWORD;
    tv.len = 4;
    tv.value = reinterpret_cast<char *>(&type);
    hivex_node_set_value(h, dsc, &tv, 0);
    hive_node_h els = hivex_node_add_child(h, osn, "Elements");

    auto put = [&](const char *id, hive_type t, const QByteArray &val) {
        hive_node_h n = hivex_node_add_child(h, els, id);
        struct hive_set_value v{};
        v.key = const_cast<char *>("Element");
        v.t = t;
        v.len = val.size();
        v.value = const_cast<char *>(val.constData());
        hivex_node_set_value(h, n, &v, 0);
    };
    put("11000001", hive_t_REG_BINARY, QByteArray::fromHex(devHex.toLatin1()));
    put("21000001", hive_t_REG_BINARY, QByteArray::fromHex(devHex.toLatin1()));
    put("12000002", hive_t_REG_SZ, toUtf16(osPath));
    put("22000002", hive_t_REG_SZ, toUtf16(systemRoot));
    put("12000004", hive_t_REG_SZ, toUtf16(desc));
    put("12000005", hive_t_REG_SZ, toUtf16(locale));
    QByteArray one(4, 0); one[0] = 1;                // 250000c2 = 1（和真实安装一致）
    put("250000c2", hive_t_REG_BINARY, one);
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit");
    bcdFixHiveHeader(file);
    return QStringLiteral("已重建 {default} 对象（设备/路径/描述/区域）");
}

// 摘掉 Sysprep specialize 里的 BCD 动作。
// 事实：Windows\System32\Sysprep\ActionFiles\Specialize.xml 里有
//   <sysprepOrder order="0x1200"><sysprepModule methodName="Sysprep_Specialize_Bcd"
//     moduleName="$(runtime.system32)\bcd.dll">...</sysprepModule></sysprepOrder>
// 这个动作会 BcdOpenSystemStore 打开“系统存储”；对 PE 部署出来的盘，它在这个阶段
// 恒返回 0xC000000F（The boot configuration data store could not be opened），
// 而 bcdedit /store <盘>:\Boot\BCD 读同一个文件是好的 —— 说明问题是“系统存储”这条
// 路径解析，不是 hive 字节。它失败会让整个 specialize 失败，Windows 就此卡在
// “could not configure Windows / could not complete the installation”。
// 引导文件已经由本工具写好了，这一步对成品没有任何必要，所以直接从动作表里摘掉，
// 让 specialize 正常走完，进而进 OOBE 建账户。
QString patchSpecializeXml(const QString &winMount)
{
    const QString f = winMount + QStringLiteral("/Windows/System32/Sysprep/ActionFiles/Specialize.xml");
    if (!QFile::exists(f)) return QStringLiteral("跳过：没有 ") + f;
    QFile in(f);
    if (!in.open(QIODevice::ReadOnly)) return err("open(Specialize.xml)");
    const QByteArray raw = in.readAll();
    in.close();
    const bool utf16 = raw.size() >= 2 && (quint8)raw[0] == 0xFF && (quint8)raw[1] == 0xFE;
    QString text = utf16 ? QString::fromUtf16(reinterpret_cast<const char16_t *>(raw.constData() + 2), (raw.size() - 2) / 2)
                         : QString::fromUtf8(raw);
    const QString tag = QStringLiteral("Sysprep_Specialize_Bcd");
    int removed = 0;
    // 先删成对标签，再删自闭合标签；两种写法在真机 ActionFiles 里都出现过。
    for (;;) {
        const int at = text.indexOf(tag);
        if (at < 0) break;
        int start = text.lastIndexOf(QStringLiteral("<sysprepModule"), at);
        if (start < 0) break;
        const int close = text.indexOf(QStringLiteral("</sysprepModule>"), at);
        const int selfClose = text.indexOf(QStringLiteral("/>"), at);
        int end = -1;
        if (close >= 0 && (selfClose < 0 || selfClose > close)) end = close + int(qstrlen("</sysprepModule>"));
        else if (selfClose >= 0) end = selfClose + 2;
        if (end < 0) break;
        text.remove(start, end - start);
        ++removed;
    }
    // 顺手清掉被掏空的 <sysprepOrder order="0x1200"></sysprepOrder>
    QRegularExpression emptyOrder(QStringLiteral("<sysprepOrder[^>]*>\\s*</sysprepOrder>"));
    int emptied = 0;
    while (true) {
        QRegularExpressionMatch m = emptyOrder.match(text);
        if (!m.hasMatch()) break;
        text.remove(m.capturedStart(), m.capturedLength());
        ++emptied;
    }
    // 真机教训：这些组件是用平坦的 <assemblyIdentity name="...SpBcd"> 声明的（没有 <assembly> 包裹）。
    // 只删 sysprepModule 会留下空组件声明，Setup 报「No actions were found for component
    // Microsoft-Windows-Sysprep-SpBcd」(0x0f00be) 后整轮 specialize 失败。
    // 所以 assemblyIdentity（x86 与 amd64/wow64 两处）要一并摘掉，让组件在 XML 里彻底消失。
    int ids = 0;
    QRegularExpression idPair(QStringLiteral("<assemblyIdentity[^>]*Sysprep-SpBcd[^>]*>\\s*</assemblyIdentity>"));
    QRegularExpression idSelf(QStringLiteral("<assemblyIdentity[^>]*Sysprep-SpBcd[^>]*/>"));
    for (;;) {
        QRegularExpressionMatch m = idPair.match(text);
        if (m.hasMatch()) { text.remove(m.capturedStart(), m.capturedLength()); ++ids; continue; }
        m = idSelf.match(text);
        if (!m.hasMatch()) break;
        text.remove(m.capturedStart(), m.capturedLength());
        ++ids;
    }
    if (!removed && !ids && !emptied) return QStringLiteral("Specialize.xml 里没有 Sysprep_Specialize_Bcd（无需修改）");
    QByteArray out;
    if (utf16) {
        out.append(char(0xFF)); out.append(char(0xFE));
        out.append(reinterpret_cast<const char *>(text.utf16()), text.size() * 2);
    } else {
        out = text.toUtf8();
    }
    QFile o(f);
    if (!o.open(QIODevice::WriteOnly | QIODevice::Truncate)) return err("write(Specialize.xml)");
    o.write(out);
    o.close();
    return QStringLiteral("已从 Specialize.xml 摘掉 %1 个 Sysprep_Specialize_Bcd 动作 / %2 个组件声明（清空 order 元素 %3 个，共 %4 字节）")
        .arg(removed).arg(ids).arg(emptied).arg(out.size());
}

// 把离线 SYSTEM 的 Setup 键改成“安装已完成”，让 Windows 直接进 OOBE/桌面。
// 为什么需要：市面上的精简版/封装版 install.esd/wim 多数是「装机后封装」的镜像，
// 它们的 SYSTEM\Setup 还带着 SysprepStatus/specialize 状态；这种镜像在新硬件上跑
// specialize 往往死在 Sysprep_Specialize_Bcd（打开系统存储 0xC000000F）之类的动作上，
// 表现为 “Windows Setup could not configure Windows to run on this computer's hardware”
// 或 “Windows could not complete the installation”。PE 工具的标准做法就是把这段跳过。
// 保留 OOBEInProgress=1，让 Windows 起来后自己走 OOBE（地区/账户），而不是黑屏等登录。
QString registrySkipSetup(const QString &systemHive, bool keepOobe)
{
    if (!QFile::exists(systemHive)) return QStringLiteral("找不到 ") + systemHive;
    hive_h *h = hivex_open(systemHive.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SYSTEM)");
    hive_node_h setup = bcdChildCI(h, hivex_root(h), QStringLiteral("Setup"));
    if (!setup) { hivex_close(h); return QStringLiteral("SYSTEM 里没有 Setup 键"); }

    auto setDword = [&](const char *name, quint32 v) {
        struct hive_set_value sv{};
        QByteArray nm(name);
        quint32 val = v;
        sv.key = nm.data();
        sv.t = hive_t_REG_DWORD;
        sv.len = 4;
        sv.value = reinterpret_cast<char *>(&val);
        hivex_node_set_value(h, setup, &sv, 0);
    };
    // 这版 hivex 没有 hivex_node_delete_value，用“写空 REG_SZ”代替删除。
    auto clearString = [&](const char *name) {
        struct hive_set_value sv{};
        QByteArray nm(name);
        QByteArray val; val.append("\0\0", 2);
        sv.key = nm.data();
        sv.t = hive_t_REG_SZ;
        sv.len = val.size();
        sv.value = val.data();
        hivex_node_set_value(h, setup, &sv, 0);
    };

    setDword("SetupType", 0);                 // 0 = 安装已完成，不再跑 SetupPlatform
    setDword("SystemSetupInProgress", 0);
    setDword("SetupPhase", 0);
    setDword("RestartSetup", 0);
    setDword("OOBEInProgress", keepOobe ? 1 : 0);
    clearString("CmdLine");                   // 清掉 specialize/oobe 的续跑命令行
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r == 0) bcdFixHiveHeader(systemHive);
    return r ? err("hivex_commit(SYSTEM)") : QStringLiteral("SYSTEM\\Setup 已标记安装完成（SetupType=0/SystemSetupInProgress=0/OOBEInProgress=%1，hive 头校验和已重算）").arg(keepOobe ? 1 : 0);
}

// 首次启动预置账户（封装镜像的兜底路径）。
// 为什么这么做：捕获/封装的 install.esd 在新硬件上第一次启动就跑 specialize，
// 往往死在 Sysprep_Specialize_Bcd（0xC000000F，打不开系统 BCD 存储），SetupPlatform
// 随即中止，弹出 “Windows Setup could not configure…/could not complete the installation”，
// 也永远建不出账户。实机验证过可行的做法：跳过 SetupPlatform，让 winlogon 在首次启动时
// 以 SYSTEM 身份跑一个一次性 cmd —— 用 net user 建本地管理员，然后把 Setup 状态清成
// 「已安装完成」并重启；第二次启动就是正常登录界面，用这个账户直接进桌面。
QString provisionFirstBootAccount(const QString &winMount, const QString &user, const QString &pass)
{
    if (user.trimmed().isEmpty() || pass.isEmpty())
        return QStringLiteral("账户名和密码都不能为空");
    // cmd 脚本里没有安全转义手段，账户/密码限制成安全字符。
    for (const QChar ch : user + pass) {
        if (!(ch.isLetterOrNumber() || ch == QLatin1Char('_') || ch == QLatin1Char('-') || ch == QLatin1Char('.') || ch == QLatin1Char('@')))
            return QStringLiteral("账户名/密码只允许字母数字 . _ - @（避免 cmd 转义问题）");
    }
    const QString winDir = winMount + QStringLiteral("/Windows");
    if (!QDir(winDir).exists()) return QStringLiteral("找不到 Windows 目录 ") + winDir;

    const QString scriptPath = winDir + QStringLiteral("/lbpe-provision.cmd");
    QStringList lines;
    lines << QStringLiteral("@echo off")
          << QStringLiteral("net user %1 %2 /add").arg(user, pass)
          << QStringLiteral("net localgroup administrators %1 /add").arg(user)
          << QStringLiteral("reg add HKLM\\SYSTEM\\Setup /v SetupType /t REG_DWORD /d 0 /f")
          << QStringLiteral("reg add HKLM\\SYSTEM\\Setup /v SystemSetupInProgress /t REG_DWORD /d 0 /f")
          << QStringLiteral("reg add HKLM\\SYSTEM\\Setup /v OOBEInProgress /t REG_DWORD /d 0 /f")
          << QStringLiteral("reg add HKLM\\SYSTEM\\Setup /v SetupPhase /t REG_DWORD /d 0 /f")
          << QStringLiteral("reg add HKLM\\SYSTEM\\Setup /v RestartSetup /t REG_DWORD /d 0 /f")
          << QStringLiteral("reg delete HKLM\\SYSTEM\\Setup /v CmdLine /f")
          << QStringLiteral("del \"%~f0\"")
          << QStringLiteral("shutdown /r /t 5");
    QByteArray body = lines.join(QStringLiteral("\r\n")).toUtf8();
    body.append("\r\n");
    QFile sf(scriptPath);
    if (!sf.open(QIODevice::WriteOnly | QIODevice::Truncate)) return err("write(lbpe-provision.cmd)");
    sf.write(body);
    sf.close();

    const QString sysHive = winMount + QStringLiteral("/Windows/System32/config/SYSTEM");
    hive_h *h = hivex_open(sysHive.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SYSTEM)");
    hive_node_h setup = bcdChildCI(h, hivex_root(h), QStringLiteral("Setup"));
    if (!setup) { hivex_close(h); return QStringLiteral("SYSTEM 里没有 Setup 键"); }
    auto setDword = [&](const char *name, quint32 v) {
        struct hive_set_value sv{};
        QByteArray nm(name);
        quint32 val = v;
        sv.key = nm.data();
        sv.t = hive_t_REG_DWORD;
        sv.len = 4;
        sv.value = reinterpret_cast<char *>(&val);
        hivex_node_set_value(h, setup, &sv, 0);
    };
    auto setString = [&](const char *name, const QString &v) {
        struct hive_set_value sv{};
        QByteArray nm(name);
        QByteArray val = v.toUtf8();
        val.append('\0');                      // REG_SZ 需要结尾 NUL
        sv.key = nm.data();
        sv.t = hive_t_REG_SZ;
        sv.len = val.size();
        sv.value = val.data();
        hivex_node_set_value(h, setup, &sv, 0);
    };
    // SetupType=2 + SystemSetupInProgress=1：让 winlogon 走“安装阶段”分支去执行 CmdLine。
    setDword("SetupType", 2);
    setDword("SystemSetupInProgress", 1);
    setDword("SetupPhase", 0);
    setDword("RestartSetup", 0);
    setDword("OOBEInProgress", 0);
    setDword("SetupShutdownRequired", 0);
    setString("CmdLine", QStringLiteral("C:\\Windows\\System32\\cmd.exe /c C:\\Windows\\lbpe-provision.cmd"));
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r == 0) bcdFixHiveHeader(sysHive);
    if (r) return err("hivex_commit(SYSTEM)");
    return QStringLiteral("已预置首次启动账户 %1（脚本 %2，Setup\\CmdLine 指向它；首次启动建号后自动重启进登录界面）").arg(user, scriptPath);
}

// 离线启用内置Administrator（SAM 手术）。
// 结构依据 chntpw 的 sam.h：V 的前 0xCC 字节是"指针/长度表"，数据基址是 V+0xCC；
// 用户名 0x0C/0x10，LM 哈希 0x9C/0xA0，NT 哈希 0xA8/0xAC；F 里的 ACB 位在 0x38（16 位），
// ACB_DISABLED=0x0001、ACB_PWNOTREQ=0x0004、ACB_NORMAL=0x0010。
// 用途：封装镜像跳过 SetupPlatform 后没有可用账户，启用内置管理员（可带密码）才能进桌面。
static void md4Hash(const QByteArray &in, unsigned char out[16])
{
    auto rol = [](quint32 x, int s) { return (x << s) | (x >> (32 - s)); };
    quint32 a = 0x67452301u, b = 0xefcdab89u, c = 0x98badcfeu, d = 0x10325476u;
    const int blocks = int((in.size() + 8) / 64) + 1;
    QByteArray buf((blocks) * 64, '\0');
    memcpy(buf.data(), in.constData(), size_t(in.size()));
    const quint64 bits = quint64(in.size()) * 8;
    for (int i = 0; i < 8; i++) buf[in.size() + i] = char((bits >> (8 * i)) & 0xFF);
    for (int off = 0; off < buf.size(); off += 64) {
        quint32 x[16];
        for (int i = 0; i < 16; i++)
            x[i] = quint32(quint8(buf[off + 4 * i])) | (quint32(quint8(buf[off + 4 * i + 1])) << 8)
                 | (quint32(quint8(buf[off + 4 * i + 2])) << 16) | (quint32(quint8(buf[off + 4 * i + 3])) << 24);
        quint32 aa = a, bb = b, cc = c, dd = d;
        auto F = [](quint32 X, quint32 Y, quint32 Z) { return (X & Y) | (~X & Z); };
        auto G = [](quint32 X, quint32 Y, quint32 Z) { return (X & Y) | (X & Z) | (Y & Z); };
        auto H = [](quint32 X, quint32 Y, quint32 Z) { return X ^ Y ^ Z; };
        for (int i = 0; i < 16; i++) {
            quint32 t = rol(a + F(b, c, d) + x[i], (i % 4 == 0) ? 3 : (i % 4 == 1) ? 7 : (i % 4 == 2) ? 11 : 19);
            a = d; d = c; c = b; b = t;
        }
        for (int i = 0; i < 16; i++) {
            const int k = (i % 4) * 4 + (i / 4);
            quint32 t = rol(a + G(b, c, d) + x[k] + 0x5a827999u, (i % 4 == 0) ? 3 : (i % 4 == 1) ? 5 : (i % 4 == 2) ? 9 : 13);
            a = d; d = c; c = b; b = t;
        }
        static const int ord[16] = {0, 8, 4, 12, 2, 10, 6, 14, 1, 9, 5, 13, 3, 11, 7, 15};
        for (int i = 0; i < 16; i++) {
            quint32 t = rol(a + H(b, c, d) + x[ord[i]] + 0x6ed9eba1u, (i % 4 == 0) ? 3 : (i % 4 == 1) ? 9 : (i % 4 == 2) ? 11 : 15);
            a = d; d = c; c = b; b = t;
        }
        a = aa + a; b = bb + b; c = cc + c; d = dd + d;
    }
    const quint32 h[4] = {a, b, c, d};
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) out[4 * i + j] = (unsigned char)((h[i] >> (8 * j)) & 0xFF);
}

QString samEnableBuiltinAdmin(const QString &winMount, const QString &password)
{
    const QString samPath = winMount + QStringLiteral("/Windows/System32/config/SAM");
    if (!QFile::exists(samPath)) return QStringLiteral("找不到 ") + samPath;
    hive_h *h = hivex_open(samPath.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SAM)");
    hive_node_h n = hivex_root(h);
    for (const char *step : {"SAM", "Domains", "Account", "Users", "000001F4"}) {
        n = bcdChildCI(h, n, QString::fromLatin1(step));
        if (!n) { hivex_close(h); return QStringLiteral("SAM 里找不到 SAM\\Domains\\Account\\Users\\000001F4（内置管理员）"); }
    }
    auto getVal = [&](const char *want, QByteArray *out, hive_type *typeOut) -> bool {
        hive_value_h *vals = hivex_node_values(h, n);
        if (!vals) return false;
        bool ok = false;
        for (int i = 0; vals[i]; i++) {
            char *k = hivex_value_key(h, vals[i]);
            const QString kn = k ? QString::fromUtf8(k) : QString();
            free(k);
            if (kn.compare(QString::fromLatin1(want), Qt::CaseInsensitive) != 0) continue;
            hive_type t{};
            size_t len = 0;
            char *raw = hivex_value_value(h, vals[i], &t, &len);
            if (raw) { *out = QByteArray(raw, int(len)); free(raw); }
            if (typeOut) *typeOut = t;
            ok = true;
            break;
        }
        free(vals);
        return ok;
    };
    QByteArray vData, fData;
    hive_type vt{}, ft{};
    if (!getVal("V", &vData, &vt) || !getVal("F", &fData, &ft)) { hivex_close(h); return QStringLiteral("000001F4 里没有 V/F 值"); }
    if (vData.size() < 0xCC || fData.size() < 0x40) { hivex_close(h); return QStringLiteral("V/F 结构长度异常，放弃修改"); }

    const quint16 acb0 = quint16(quint8(fData[0x38]) | (quint16(quint8(fData[0x39])) << 8));
    quint16 acb = quint16(acb0 & ~0x0001u);      // 清 ACB_DISABLED
    acb = quint16(acb | 0x0004u);                 // 置 ACB_PWNOTREQ（空密码也允许登录）
    if (!(acb & 0x0010u)) acb = quint16(acb | 0x0010u);  // ACB_NORMAL
    fData[0x38] = char(acb & 0xFF);
    fData[0x39] = char((acb >> 8) & 0xFF);

    auto le32 = [&](int off) {
        return quint32(quint8(vData[off])) | (quint32(quint8(vData[off + 1])) << 8)
             | (quint32(quint8(vData[off + 2])) << 16) | (quint32(quint8(vData[off + 3])) << 24);
    };
    const quint32 lmLen = le32(0xA0), lmOfs = le32(0x9C);
    const quint32 ntLen = le32(0xAC), ntOfs = le32(0xA8);
    const int base = 0xCC;
    QString hashNote;
    if (password.isEmpty()) {
        for (quint32 i = 0; i < lmLen && i < 32 && int(base + lmOfs + i) < vData.size(); i++) vData[int(base + lmOfs) + int(i)] = 0;
        for (quint32 i = 0; i < ntLen && i < 32 && int(base + ntOfs + i) < vData.size(); i++) vData[int(base + ntOfs) + int(i)] = 0;
        hashNote = QStringLiteral("密码已清空（哈希置零）");
    } else {
        QByteArray u16;
        for (const QChar ch : password) {
            u16.append(char(ch.unicode() & 0xFF));
            u16.append(char((ch.unicode() >> 8) & 0xFF));
        }
        unsigned char nt[16];
        md4Hash(u16, nt);
        if (ntLen >= 16 && int(base + ntOfs) + 16 <= vData.size()) {
            memcpy(vData.data() + base + ntOfs, nt, 16);
            for (quint32 i = 0; i < lmLen && i < 32 && int(base + lmOfs + i) < vData.size(); i++) vData[int(base + lmOfs) + int(i)] = 0;
            hashNote = QStringLiteral("NT 哈希已写入（LM 置零）");
        } else {
            hivex_close(h);
            return QStringLiteral("V 里找不到 16 字节 NT 哈希区（offset=%1 len=%2）").arg(ntOfs).arg(ntLen);
        }
    }
    auto putVal = [&](const char *name, const QByteArray &data) {
        struct hive_set_value sv{};
        QByteArray nm(name);
        sv.key = nm.data();
        sv.t = hive_t_REG_BINARY;
        sv.len = size_t(data.size());
        sv.value = const_cast<char *>(data.constData());
        hivex_node_set_value(h, n, &sv, 0);
    };
    putVal("V", vData);
    putVal("F", fData);
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit(SAM)");
    bcdFixHiveHeader(samPath);
    return QStringLiteral("已启用内置 Administrator（ACB 0x%1→0x%2，%3，SAM 头校验和已重算）")
        .arg(acb0, 4, 16, QChar('0')).arg(acb, 4, 16, QChar('0')).arg(hashNote);
}

// 把离线 SYSTEM 里的 MountedDevices 重新绑成“本机磁盘 + 本机分区”：
// 镜像多半是从别的机器上捕获的，MountedDevices 里还留着那台机器的磁盘签名/偏移，
// Windows 首次启动时 SetupPlatform 会判定“文件路径非法（没有保证盘符一致）”，
// 弹 “The system registry contains invalid file paths” 并中止安装。
QString registryRebindDriveLetters(const QString &systemHive, quint32 diskSig, quint64 partOffBytes, const QString &mode)
{
    if (!QFile::exists(systemHive)) return QStringLiteral("找不到 ") + systemHive;
    hive_h *h = hivex_open(systemHive.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SYSTEM)");
    hive_node_h root = hivex_root(h);
    hive_node_h *kids = hivex_node_children(h, root);
    int sets = 0, cleared = 0, rebound = 0;
    QStringList setNames;
    if (kids) {
        for (int i = 0; kids[i]; i++) {
            const QString nm = nodeName(h, kids[i]);
            if (!nm.startsWith(QStringLiteral("ControlSet"))) continue;
            hive_node_h md = bcdChildCI(h, kids[i], QStringLiteral("MountedDevices"));
            if (!md) continue;
            ++sets;
            setNames << nm;
            hive_value_h *vals = hivex_node_values(h, md);
            if (vals) {
                struct hive_set_value empty{};
                empty.key = const_cast<char *>("\DosDevices\X:");
                empty.t = hive_t_REG_BINARY;
                empty.len = 0;
                empty.value = const_cast<char *>("");
                for (int k = 0; vals[k]; k++) {
                    char *name = hivex_value_key(h, vals[k]);
                    QString vn = name ? QString::fromUtf8(name) : QString();
                    free(name);
                    if (vn.isEmpty()) continue;
                    if (vn.compare(QStringLiteral("\\DosDevices\\C:"), Qt::CaseInsensitive) == 0) continue;
                    // mode=letters 时只动盘符项（\DosDevices\X:），保留 \??\Volume{GUID} 卷标识，
                    // 后者是 sysprep / mountmgr 定位引导卷的依据，清掉会让 Sysprep_Specialize_Bcd 打不开 BCD(0xC0000098)。
                    if (mode == QStringLiteral("letters") && !vn.startsWith(QStringLiteral("\\DosDevices"), Qt::CaseInsensitive)) continue;
                    struct hive_set_value v = empty;
                    QByteArray keyName = vn.toUtf8();
                    v.key = keyName.data();
                    if (hivex_node_set_value(h, md, &v, 0) == 0) ++cleared;
                }
                free(vals);
            }
            QByteArray data(12, 0);
            memcpy(data.data(), &diskSig, 4);
            memcpy(data.data() + 4, &partOffBytes, 8);
            struct hive_set_value cv{};
            QByteArray cn("\\DosDevices\\C:");
            cv.key = cn.data();
            cv.t = hive_t_REG_BINARY;
            cv.len = size_t(data.size());
            cv.value = data.data();
            if (hivex_node_set_value(h, md, &cv, 0) == 0) ++rebound;
        }
        free(kids);
    }
    int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit(SYSTEM)");
    return QString("MountedDevices 重绑(%0)：%1 个控制集(%2)，清空 %3 项，写 C: -> 磁盘%4+偏移%5")
        .arg(mode).arg(sets).arg(setNames.join('/')).arg(cleared)
        .arg(diskSig, 8, 16, QChar('0')).arg(partOffBytes);
}

// 诊断：把离线 SYSTEM 里 Setup 键的值与各 ControlSet 的 MountedDevices 项列出来。
// specialize 报 “registry contains invalid file paths” 时用它看到底缺哪条映射。
QString systemHiveSummary(const QString &systemHive)
{
    if (!QFile::exists(systemHive)) return QStringLiteral("缺文件 ") + systemHive;
    hive_h *h = hivex_open(systemHive.toUtf8().constData(), 0);
    if (!h) return err("hivex_open(SYSTEM)");
    QStringList out;
    hive_node_h root = hivex_root(h);
    hive_node_h setup = bcdChildCI(h, root, QStringLiteral("Setup"));
    if (setup) {
        out << QStringLiteral("[SYSTEM\\Setup]");
        hive_value_h *vals = hivex_node_values(h, setup);
        if (vals) {
            for (int i = 0; vals[i]; i++) {
                char *nm = hivex_value_key(h, vals[i]);
                const QString t = bcdValueText(h, vals[i]).left(140);
                out << QStringLiteral("  %1 = %2")
                           .arg(nm ? QString::fromUtf8(nm) : QStringLiteral("?"), t);
                free(nm);
            }
            free(vals);
        }
    } else {
        out << QStringLiteral("[SYSTEM\\Setup] 不存在");
    }
    hive_node_h *kids = hivex_node_children(h, root);
    if (kids) {
        for (int i = 0; kids[i]; i++) {
            const QString nm = nodeName(h, kids[i]);
            if (!nm.startsWith(QStringLiteral("ControlSet"))) continue;
            hive_node_h md = bcdChildCI(h, kids[i], QStringLiteral("MountedDevices"));
            if (!md) { out << QStringLiteral("[%1\\MountedDevices] 不存在").arg(nm); continue; }
            QStringList names;
            hive_value_h *vs = hivex_node_values(h, md);
            if (vs) {
                for (int k = 0; vs[k]; k++) {
                    char *n2 = hivex_value_key(h, vs[k]);
                    names << (n2 ? QString::fromUtf8(n2) : QStringLiteral("?"));
                    free(n2);
                }
                free(vs);
            }
            out << QStringLiteral("[%1\\MountedDevices] %2 项: %3")
                       .arg(nm).arg(names.size())
                       .arg(names.mid(0, 10).join(QStringLiteral(" | ")));
            hive_node_h sel = bcdChildCI(h, kids[i], QStringLiteral("Select"));
            if (sel) {
                hive_value_h cv = hivex_node_get_value(h, sel, "Current");
                if (cv) out << QStringLiteral("  Select\\Current = %1").arg(bcdValueText(h, cv));
            }
        }
        free(kids);
    }
    hivex_close(h);
    return out.join('\n');
}

// 诊断：读 SOFTWARE hive 里 CurrentVersion 的盘符相关值（ProgramFilesDir/CommonFilesDir 等）。
// specialize 校验“注册表绝对路径合法”时，这些若还指向旧机器盘符就会报 invalid file paths。
QString softwarePathsSummary(const QString &swHive)
{
    if (!QFile::exists(swHive)) return QStringLiteral("缺文件 ") + swHive;
    hive_h *h = hivex_open(swHive.toUtf8().constData(), 0);
    if (!h) return err("hivex_open(SOFTWARE)");
    hive_node_h root = hivex_root(h);
    hive_node_h ms = bcdChildCI(h, root, QStringLiteral("Microsoft"));
    hive_node_h win = ms ? bcdChildCI(h, ms, QStringLiteral("Windows")) : 0;
    hive_node_h cv = win ? bcdChildCI(h, win, QStringLiteral("CurrentVersion")) : 0;
    if (!cv) { hivex_close(h); return QStringLiteral("[SOFTWARE\\Microsoft\\Windows\\CurrentVersion] 不存在"); }
    QStringList out;
    const char *keys[] = {"ProgramFilesDir", "ProgramFilesDir (x86)", "CommonFilesDir",
                          "CommonFilesDir (x86)", "ProgramW6432Dir", "SystemRoot", "DevicePath"};
    for (const char *k : keys) {
        hive_value_h v = hivex_node_get_value(h, cv, k);
        out << QStringLiteral("  %1 = %2")
                   .arg(QString::fromUtf8(k), v ? bcdValueText(h, v).left(120) : QStringLiteral("(缺)"));
    }
    hivex_close(h);
    return out.join('\n');
}
// 映像是从别的机器捕获的，Setup\SystemPartition 等还指向原机器；Windows 首启的
// 把离线 SYSTEM 的 Setup\SystemPartition 改成本机引导分区路径。
// 注意：SystemPartition 指“引导分区”（放 boot 文件的那块 ESP/System Reserved），
// 不是 Windows 安装分区；编号以本机 mountmgr 枚举为准。
QString registrySetSetupPaths(const QString &systemHive, const QString &systemPartition)
{
    if (!QFile::exists(systemHive)) return QStringLiteral("缺文件 ") + systemHive;
    hive_h *h = hivex_open(systemHive.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SYSTEM)");
    hive_node_h root = hivex_root(h);
    hive_node_h setup = bcdChildCI(h, root, QStringLiteral("Setup"));
    if (!setup) setup = hivex_node_add_child(h, root, "Setup");
    int done = 0;
    auto setSz = [&](const char *key, const QString &val) {
        QByteArray u = toUtf16(val);
        struct hive_set_value v{};
        v.key = const_cast<char *>(key);
        v.t = hive_t_REG_SZ;
        v.len = size_t(u.size());
        v.value = const_cast<char *>(u.constData());
        if (hivex_node_set_value(h, setup, &v, 0) == 0) ++done;
    };
    setSz("SystemPartition", systemPartition);
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit(SYSTEM)");
    return QStringLiteral("SYSTEM\\Setup\\SystemPartition 已更新 %1 项 -> %2")
        .arg(done).arg(systemPartition);
}

// 离线改写 SOFTWARE\Microsoft\Windows\CurrentVersion 下各路径值的盘符：
// 捕获镜像里这些还指向封装机盘符（实测为 X:\），本机 Windows 分区是 C:，
// specialize 校验注册表绝对路径合法时，旧盘符会报 "registry contains invalid file paths"。
QString registryRewriteSoftwareDrive(const QString &swHive, const QString &newLetter)
{
    if (!QFile::exists(swHive)) return QStringLiteral("缺文件 ") + swHive;
    hive_h *h = hivex_open(swHive.toUtf8().constData(), HIVEX_OPEN_WRITE);
    if (!h) return err("hivex_open(SOFTWARE)");
    hive_node_h root = hivex_root(h);
    hive_node_h ms = bcdChildCI(h, root, QStringLiteral("Microsoft"));
    hive_node_h win = ms ? bcdChildCI(h, ms, QStringLiteral("Windows")) : 0;
    hive_node_h cv = win ? bcdChildCI(h, win, QStringLiteral("CurrentVersion")) : 0;
    if (!cv) { hivex_close(h); return QStringLiteral("[SOFTWARE\\Microsoft\\Windows\\CurrentVersion] 不存在"); }
    const char *keys[] = {"ProgramFilesDir", "ProgramFilesDir (x86)", "CommonFilesDir",
                          "CommonFilesDir (x86)", "ProgramW6432Dir", "SystemRoot"};
    QStringList out;
    int done = 0;
    QRegularExpression reDrive("^([A-Za-z]):(.*)$");
    for (const char *k : keys) {
        hive_value_h v = hivex_node_get_value(h, cv, k);
        if (!v) { out << QStringLiteral("  %1 = (缺)").arg(QString::fromUtf8(k)); continue; }
        hive_type t; size_t len = 0;
        if (hivex_value_type(h, v, &t, &len) < 0) continue;
        const QString old = bcdValueText(h, v);
        auto m = reDrive.match(old);
        if (!m.hasMatch()) { out << QStringLiteral("  %1 = %2 (无盘符前缀, 保留)").arg(QString::fromUtf8(k), old); continue; }
        const QString nv = newLetter + ":" + m.captured(2);
        if (old.compare(nv, Qt::CaseInsensitive) == 0) {
            out << QStringLiteral("  %1 = %2 (已是目标盘符)").arg(QString::fromUtf8(k), old); continue;
        }
        QByteArray u = toUtf16(nv);
        struct hive_set_value sv{};
        sv.key = const_cast<char *>(k);
        sv.t = (t == hive_t_REG_EXPAND_SZ) ? hive_t_REG_EXPAND_SZ : hive_t_REG_SZ;
        sv.len = size_t(u.size());
        sv.value = const_cast<char *>(u.constData());
        if (hivex_node_set_value(h, cv, &sv, 0) == 0) {
            ++done;
            out << QStringLiteral("  %1: %2 -> %3").arg(QString::fromUtf8(k), old, nv);
        } else {
            out << QStringLiteral("  %1: 写回失败 (旧 %2)").arg(QString::fromUtf8(k), old);
        }
    }
    const int r = hivex_commit(h, nullptr, 0);
    hivex_close(h);
    if (r) return err("hivex_commit(SOFTWARE)");
    return QStringLiteral("SOFTWARE 盘符改写 %1 项 -> %2:\n%3").arg(done).arg(newLetter + ":").arg(out.join('\n'));
}

QString windowsBootRepair(const QString &espMount, const QString &winMount)
{
    const QString espDir = espMount + "/EFI/Microsoft/Boot";
    const QString espFw = espDir + "/bootmgfw.efi";
    const QString espMgr = espDir + "/bootmgr.efi";
    const QString srcDir = winMount + "/Windows/Boot/EFI";
    QStringList steps;

    if (QFile::exists(espFw)) {
        steps << "ESP 已有 bootmgfw.efi";
    } else {
        const QString srcFw = srcDir + "/bootmgfw.efi";
        if (!QFile::exists(srcFw)) {
            steps << "未找到源文件 " + srcFw + "（Windows 分区未挂载或缺少 EFI 引导文件）";
            return steps.join('\n');
        }
        if (!QDir().mkpath(espDir)) { steps << "无法创建 " + espDir; return steps.join('\n'); }
        steps << (QFile::copy(srcFw, espFw) ? "已复制 bootmgfw.efi 到 ESP" : "复制 bootmgfw.efi 失败");
    }

    // 真实 bcdboot 会把 Windows\Boot\EFI 整棵树（含 fonts / mui）搬上 ESP，
    // Sysprep_Specialize_Bcd 会去看这套文件是否齐；缺了会判定引导分区不完整。
    {
        const QString srcTree = winMount + "/Windows/Boot/EFI";
        const QString dstTree = espDir;
        const QStringList entries = QDir(srcTree).entryList(QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot);
        int copied = 0;
        for (const QString &e : entries) {
            const QString s2 = srcTree + "/" + e, d2 = dstTree + "/" + e;
            if (QFileInfo(s2).isDir()) {
                QDir().mkpath(d2);
                for (const QString &f : QDir(s2).entryList(QDir::Files))
                    if (QFile::copy(s2 + "/" + f, d2 + "/" + f)) ++copied;
            } else if (QFile::copy(s2, d2)) {
                ++copied;
            }
        }
        steps << QStringLiteral("已同步 Windows\Boot\EFI 到 ESP（%1 个文件）").arg(copied);
    }

    if (!QFile::exists(espMgr)) {
        const QString srcMgr = srcDir + "/bootmgr.efi";
        if (QFile::exists(srcMgr)) {
            QDir().mkpath(espDir);
            steps << (QFile::copy(srcMgr, espMgr) ? "已复制 bootmgr.efi 到 ESP" : "复制 bootmgr.efi 失败");
        }
    }
    // 兜底路径：固件在没有任何启动项时会按可移除介质约定启动 \EFI\Boot\BOOTX64.EFI，
    // bcdboot 也会写这一份；没有它，新盘首次 UEFI 启动可能直接停在固件菜单。
    const QString fbDir = espMount + "/EFI/Boot";
    const QString fbEfi = fbDir + "/BOOTX64.EFI";
    if (!QFile::exists(fbEfi)) {
        QDir().mkpath(fbDir);
        steps << (QFile::copy(espFw, fbEfi) ? "已写入兜底启动文件 EFI/Boot/BOOTX64.EFI"
                                            : "写入兜底启动文件失败");
    }

    // BCD 存储：WIM 直接部署的镜像里没有 /Boot/BCD（那是 Windows 安装程序用 bcdboot 生成的），
    // 所以优先从 Windows 卷复制；没有就用内置模板生成一份，再把设备元素重写到真实分区。
    const QString espBcd = espDir + "/BCD";
    const QString srcBcd = winMount + "/Boot/BCD";
    const QString tmplBcd = QStringLiteral("/usr/share/lbpe/BCD-template");
    if (QFile::exists(espBcd)) {
        steps << "ESP 已有 BCD 存储，未覆盖";
    } else if (QFile::exists(srcBcd)) {
        QDir().mkpath(espDir);
        steps << (QFile::copy(srcBcd, espBcd) ? "已从 Windows 卷复制 BCD 存储到 ESP" : "复制 BCD 存储失败");
    } else if (QFile::exists(tmplBcd)) {
        QDir().mkpath(espDir);
        steps << (QFile::copy(tmplBcd, espBcd) ? "已用内置模板生成 ESP 上的 BCD 存储" : "复制 BCD 模板失败");
    } else {
        steps << "未找到可用的 BCD 来源（Windows 卷 /Boot/BCD 与内置模板都缺失）";
    }

    // 设备元素必须指向本次部署的 ESP / Windows 分区，否则 bootmgr 会在别处找 winload，
    // 表现为 0xc000000f（找不到引导设备）。
    if (QFile::exists(espBcd)) {
        const QString espDev = devOfMountPath(espMount);
        const QString winDev = devOfMountPath(winMount);
        QByteArray espPg, espDg, winPg, winDg;
        const char *bm = "{9dea862c-5cdd-4e70-acc1-f32b344d4795}";
        const char *os = "{b2721d73-1db4-4c62-bf78-c548a880142d}";
        const QString espHex = partitionDeviceHex(espDev);
        const QString winHex = partitionDeviceHex(winDev);
        if (!espHex.isEmpty()) {
            steps << "BCD {bootmgr} 设备 -> " + espDev + " " + bcdSetElement(espBcd, QString::fromUtf8(bm), "11000001", 3, espHex);
        } else {
            steps << "无法读出 ESP 的分区标识（" + espDev + "），未重写 {bootmgr} 设备";
        }
        if (!winHex.isEmpty()) {
            steps << "BCD {default} device -> " + winDev + " " + bcdSetElement(espBcd, QString::fromUtf8(os), "11000001", 3, winHex);
            steps << "BCD {default} osdevice -> " + winDev + " " + bcdSetElement(espBcd, QString::fromUtf8(os), "21000001", 3, winHex);
        } else {
            steps << "无法读出 Windows 分区的分区标识（" + winDev + "），未重写 {default} 设备";
        }
        steps << "BCD {bootmgr} path " + bcdSetElement(espBcd, QString::fromUtf8(bm), "12000002", 1,
                                                       QStringLiteral("\\EFI\\Microsoft\\Boot\\bootmgfw.efi"));
        steps << "BCD {default} path " + bcdSetElement(espBcd, QString::fromUtf8(os), "12000002", 1,
                                                       QStringLiteral("\\Windows\\system32\\winload.efi"));
        steps << "BCD {default} systemroot " + bcdSetElement(espBcd, QString::fromUtf8(os), "22000002", 1,
                                                             QStringLiteral("\\Windows"));
        steps << "BCD 默认项 -> {default} " + bcdSetElement(espBcd, QString::fromUtf8(bm), "23000003", 1, QString::fromUtf8(os));
        steps << "BCD 显示顺序 -> {default} " + bcdSetElement(espBcd, QString::fromUtf8(bm), "24000001", 7, QString::fromUtf8(os));
        steps << "BCD 超时 30s " + bcdSetElement(espBcd, QString::fromUtf8(bm), "25000004", 3, QStringLiteral("1e000000"));

        // 介质 BCD 的 {default} 是 boot.wim 安装条目，按真实安装的元素集合整对象重建
        if (!winHex.isEmpty()) {
            steps << bcdResetOsEntry(espBcd, QString::fromUtf8(os), winHex,
                                     QStringLiteral("\\Windows\\system32\\winload.efi"),
                                     QStringLiteral("\\Windows"), QStringLiteral("Windows"), QStringLiteral("en-us"));
            steps << "BCD 默认项 -> {default} " + bcdSetElement(espBcd, QString::fromUtf8(bm), "23000003", 1, QString::fromUtf8(os));
            steps << "BCD 显示顺序 -> {default} " + bcdSetElement(espBcd, QString::fromUtf8(bm), "24000001", 7, QString::fromUtf8(os));
        }

        // Windows 的 Sysprep_Specialize_Bcd 会去“打开系统存储”。MBR 盘上系统分区是那块激活
        // 分区，除了 EFI\Microsoft\Boot\BCD，也在 \Boot\BCD 留一份，免得它按 BIOS 约定去找而扑空。
        // 注意：\Boot\BCD 是 Legacy 链路的系统存储（winload.exe 条目），由 biosBootInstall 写入；
        // 这里只在它尚不存在时兜底复制一份 EFI 版，绝不覆盖 legacy 已写好的那份。
        const QString espBootBcd = espMount + "/Boot/BCD";
        QDir().mkpath(espMount + "/Boot");
        if (!QFile::exists(espBootBcd)) {
            if (QFile::copy(espBcd, espBootBcd)) {
                steps << "已兜底复制 BCD 到 ESP 上的 \\Boot\\BCD（legacy 安装会再改写为 winload.exe 条目）";
            } else {
                steps << "写 ESP 上的 \\Boot\\BCD 失败";
            }
        } else {
            steps << "\\Boot\\BCD 已由 legacy 链路写入，UEFI 修复不再覆盖";
        }

        // Windows 卷上那份 \Boot\BCD 同样要有：Sysprep_Specialize_Bcd 打开系统存储时
        // 会按 Windows 卷去找，缺了就是 0xC000000F（找不到文件）→ Setup 报硬件不兼容。
        const QString winBootBcd = winMount + "/Boot/BCD";
        if (QFile::exists(winBootBcd)) {
            steps << "Windows 卷 \\Boot\\BCD 已存在（legacy 链路已写，内容一致）";
        } else {
            QDir().mkpath(winMount + "/Boot");
            if (QFile::copy(espBcd, winBootBcd)) {
                bcdFixHiveHeader(winBootBcd);
                steps << "已写 Windows 卷 \\Boot\\BCD 副本（Sysprep 打开系统存储用）";
            } else {
                steps << "写 Windows 卷 \\Boot\\BCD 失败";
            }
        }
    }

    steps << "下一步：用 ESP 分区生成设备路径，路径填 \\EFI\\Microsoft\\Boot\\bootmgfw.efi，再添加为启动项并置顶";
    return steps.join('\n');
}

QString uefiDrvOrder()
{
    QByteArray b = readVar("DriverOrder-" + GUID, nullptr);
    QString out;
    for (int i = 0; i + 1 < b.size(); i += 2)
        out += QString("%1 ").arg((unsigned char)b[i] | ((unsigned char)b[i + 1] << 8), 4, 16, QChar('0'));
    return out.isEmpty() ? QString("(empty)") : out;
}

// ---------------- NTFS (mount(2) + xattr) ----------------

// 写探针：在挂载点上真建一个文件再删掉。ntfs3 在内核判定卷"需要修复"
// 时会静默把卷挂成只读，mount(2) 依然返回 0；不探一次，后面 wimlib 展开
// 才会以 "Read-only file system" 失败，定位成本很高。
static QString writeProbe(const QString &dir, QString *out)
{
    const QString p = dir + "/.lbpe-rw-probe";
    QFile f(p);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        if (out) *out = p;
        return QStringLiteral("挂载点只读（EBUSY/EROFS）：") + p;
    }
    f.write("ok");
    f.close();
    QFile::remove(p);
    return QString();
}

QString fsMount(const QString &dev, const QString &dir)
{
    QDir().mkpath(dir);
    QByteArray s = dev.toUtf8(), t = dir.toUtf8();
    if (mount(s.constData(), t.constData(), "ntfs3", 0, nullptr) == 0) {
        QString why; if (writeProbe(dir, &why).isEmpty()) return QString("mounted ntfs3");
        return QStringLiteral("mounted ntfs3，但") + why;
    }
    const int first = errno;
    // ntfs3 拒绝脏卷时用 force 重试（Windows 未正常关机后的常见状态），
    // force 同时会把卷按可写方式打开。
    if (mount(s.constData(), t.constData(), "ntfs3", 0, "force") == 0) {
        QString why; if (writeProbe(dir, &why).isEmpty()) return QString("mounted ntfs3 (force)");
        return QStringLiteral("mounted ntfs3 (force)，但") + why;
    }
    // ESP / U 盘通常是 FAT32：ntfs3 必然失败，这时改按 vfat 挂载（UEFI 引导修复需要它）。
    if (mount(s.constData(), t.constData(), "vfat", 0, nullptr) == 0)
        return QString("mounted vfat");
    if (mount(s.constData(), t.constData(), "exfat", 0, nullptr) == 0)
        return QString("mounted exfat");
    errno = first;
    return err("mount ntfs3/vfat/exfat");
}

// 把已挂载的卷强行改回可写：内核把卷降级为只读后，需要 MS_REMOUNT 才能恢复。
QString fsRemountRw(const QString &dir)
{
    if (dir.isEmpty()) return QStringLiteral("挂载点不能为空");
    if (mount(nullptr, dir.toUtf8().constData(), nullptr, MS_REMOUNT, nullptr) == 0) {
        QString why;
        if (writeProbe(dir, &why).isEmpty()) return QStringLiteral("remounted rw");
        return QStringLiteral("remount rw 后仍不可写：") + why;
    }
    return err("remount rw");
}

// 挂载源 ISO：Windows 官方 ISO 多为 UDF，先 udf 再退回 iso9660。
QString isoMount(const QString &dev, const QString &dir)
{
    if (dev.isEmpty() || dir.isEmpty()) return QStringLiteral("设备和挂载点不能为空");
    if (!QFile::exists(dev)) return QStringLiteral("设备不存在: ") + dev;
    QDir().mkpath(dir);
    const char *types[] = {"udf", "iso9660", nullptr};
    int firstErrno = 0;
    for (int i = 0; types[i]; ++i) {
        if (mount(dev.toUtf8().constData(), dir.toUtf8().constData(), types[i], MS_RDONLY, nullptr) == 0)
            return QString("mounted %1 %2 -> %3").arg(types[i], dev, dir);
        if (!firstErrno) firstErrno = errno;
    }
    errno = firstErrno;
    return err("mount iso");
}

QString fsUnmount(const QString &dir)
{
    sync();
    if (umount2(dir.toUtf8().constData(), 0) == 0) return QString("unmounted");
    if (umount2(dir.toUtf8().constData(), MNT_DETACH) == 0) return QString("unmounted (lazy)");
    return err("umount");
}

QString fsAttrGet(const QString &path)
{
    quint32 v = 0;
    ssize_t n = getxattr(path.toUtf8().constData(), "system.ntfs_attrib", &v, sizeof(v));
    if (n < 0) return err("getxattr attrib");
    return QString::number(v);
}

QString fsAttrSet(const QString &path, quint32 value)
{
    quint32 le = value; // x86 little-endian
    if (setxattr(path.toUtf8().constData(), "system.ntfs_attrib", &le, sizeof(le), 0) < 0)
        return err("setxattr attrib");
    return QString("attributes set");
}

QString fsAclGet(const QString &path)
{
    QByteArray buf(4096, 0);
    ssize_t n = getxattr(path.toUtf8().constData(), "system.ntfs_security", buf.data(), buf.size());
    if (n < 0) {
        if (errno == ENOENT || errno == ENODATA)
            return QStringLiteral("(no per-file security descriptor; default SD)");
        return err("getxattr security");
    }
    QString hex;
    for (int i = 0; i < n; i++) hex += QString("%1").arg((unsigned char)buf[i], 2, 16, QChar('0'));
    return hex;
}

QString fsAclSet(const QString &path, const QString &hex)
{
    QString t = hex;
    t.remove(QRegularExpression("\\s"));
    if (t.size() < 20 || (t.size() % 2))
        return QStringLiteral("invalid hex: need >=20 bytes, even length");
    QByteArray b = QByteArray::fromHex(t.toLatin1());
    if (b.size() * 2 != t.size())
        return QStringLiteral("invalid hex characters");
    if (setxattr(path.toUtf8().constData(), "system.ntfs_security", b.constData(), b.size(), 0) < 0)
        return err("setxattr security");
    return QString("security descriptor set (%1 bytes)").arg(b.size());
}

// ---------------- Loop devices (image -> /dev/loopN) ----------------
QString fsAttachLoop(const QString &image, QString *devOut)
{
    const QByteArray img = image.toUtf8();
    int cfd = open("/dev/loop-control", O_RDWR);
    if (cfd < 0) return err("open /dev/loop-control");
    int num = ioctl(cfd, LOOP_CTL_GET_FREE);
    close(cfd);
    if (num < 0) return err("LOOP_CTL_GET_FREE");

    QString dev = QString("/dev/loop%1").arg(num);
    int ffd = open(img.constData(), O_RDWR);
    if (ffd < 0) return err("open image");
    int lfd = open(dev.toUtf8().constData(), O_RDWR);
    if (lfd < 0) { close(ffd); return err("open loop device"); }
    if (ioctl(lfd, LOOP_SET_FD, ffd) != 0) {
        const int e = errno; close(lfd); close(ffd); errno = e;
        return err("LOOP_SET_FD");
    }
    struct loop_info64 info{};
    info.lo_offset = 0;
    ioctl(lfd, LOOP_SET_STATUS64, &info);  // 部分内核需要显式状态；失败不致命
    close(lfd);
    close(ffd);
    if (devOut) *devOut = dev;
    return QString("attached %1").arg(dev);
}

QString fsDetachLoop(const QString &dev)
{
    int lfd = open(dev.toUtf8().constData(), O_RDONLY);
    if (lfd < 0) return err("open loop device");
    int r = ioctl(lfd, LOOP_CLR_FD, 0);
    close(lfd);
    return r == 0 ? QString("detached %1").arg(dev) : err("LOOP_CLR_FD");
}

// ---------------- BitLocker (libbde) ----------------
#ifdef LBPE_HAVE_LIBBDE
static QString bdeErr(libbde_error_t **e, const QString &op)
{
    QString msg = op;
    if (e && *e) {
        char b[512] = {0};
        libbde_error_sprint(*e, b, sizeof b - 1);
        if (b[0]) msg += QString(": ") + QString::fromUtf8(b);
        libbde_error_free(e);
    }
    return msg;
}

static QString bdeMethodName(quint16 m)
{
    switch (m) {
    case 0x2000: return "AES-CBC 128 + Elephant";
    case 0x2001: return "AES-CBC 256 + Elephant";
    case 0x8000: return "AES-XTS 128";
    case 0x8001: return "AES-XTS 256";
    default: return QString("method 0x%1").arg(m, 4, 16, QChar('0'));
    }
}
#endif

// BitLocker 卷在 OEM 区偏移 3 打 -FVE-FS- 签名；先看签名能给出更明确的提示，
// 也避免把普通 NTFS 卷交给 libbde 报一串底层错误。
static bool bdeHasSignature(const QString &dev)
{
    QFile f(dev);
    if (!f.open(QIODevice::ReadOnly)) return false;
    QByteArray h = f.read(512);
    return h.size() >= 11 && h.mid(3, 8) == QByteArray("-FVE-FS-", 8);
}

QString bdeInfo(const QString &dev)
{
#ifdef LBPE_HAVE_LIBBDE
    if (!bdeHasSignature(dev))
        return QStringLiteral("该卷未启用 BitLocker（未找到 -FVE-FS- 卷头签名）");
    libbde_volume_t *vol = nullptr;
    libbde_error_t *e = nullptr;
    if (libbde_volume_initialize(&vol, &e) != 1) return bdeErr(&e, "initialize");
    if (libbde_volume_open(vol, dev.toUtf8().constData(), LIBBDE_OPEN_READ, &e) != 1) {
        QString m = bdeErr(&e, "open");
        libbde_volume_free(&vol, nullptr);
        return m + "（可能不是 BitLocker 卷或卷头损坏）";
    }
    uint16_t method = 0; size64_t size = 0;
    libbde_volume_get_encryption_method(vol, &method, nullptr);
    libbde_volume_get_size(vol, &size, nullptr);
    int np = 0;
    libbde_volume_get_number_of_key_protectors(vol, &np, nullptr);

    QString out = QString("卷: %1\n加密方法: %2\n大小: %3 GiB\n密钥保护器: %4 个\n")
                      .arg(dev, bdeMethodName(method))
                      .arg(size / (1024.0 * 1024 * 1024), 0, 'f', 2)
                      .arg(np);
    for (int i = 0; i < np; i++) {
        libbde_key_protector_t *kp = nullptr;
        if (libbde_volume_get_key_protector_by_index(vol, i, &kp, nullptr) == 1 && kp) {
            uint16_t t = 0;
            libbde_key_protector_get_type(kp, &t, nullptr);
            out += QString("  #%1 type 0x%2\n").arg(i + 1).arg(t, 4, 16, QChar('0'));
            libbde_key_protector_free(&kp, nullptr);
        }
    }
    libbde_volume_free(&vol, nullptr);
    return out.trimmed();
#else
    Q_UNUSED(dev);
    return QStringLiteral("此构建未启用 BitLocker（缺少 libbde）");
#endif
}

QString bdeExtract(const QString &dev, const QString &recoveryPassword,
                   const QString &outImage, LogFn log)
{
#ifdef LBPE_HAVE_LIBBDE
    if (!bdeHasSignature(dev))
        return QStringLiteral("该卷未启用 BitLocker（未找到 -FVE-FS- 卷头签名），无需解密");
    libbde_volume_t *vol = nullptr;
    libbde_error_t *e = nullptr;
    if (libbde_volume_initialize(&vol, &e) != 1) return bdeErr(&e, "initialize");

    // 恢复密码必须在 open 之前设入；返回 0 表示密码无效
    QByteArray pw = recoveryPassword.toUtf8();
    int set = libbde_volume_set_utf8_recovery_password(vol, (const uint8_t *)pw.constData(),
                                                       (size_t)pw.size(), &e);
    if (set != 1) {
        QString m = bdeErr(&e, "set recovery password");
        libbde_volume_free(&vol, nullptr);
        return m + "（恢复密码应为 48 位数字，可带连字符）";
    }
    if (libbde_volume_open(vol, dev.toUtf8().constData(), LIBBDE_OPEN_READ, &e) != 1) {
        QString m = bdeErr(&e, "open");
        libbde_volume_free(&vol, nullptr);
        return m + "（密码可能不匹配此卷）";
    }

    size64_t total = 0;
    libbde_volume_get_size(vol, &total, nullptr);
    QFile out(outImage);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        libbde_volume_free(&vol, nullptr);
        return QString("cannot create %1: %2").arg(outImage, out.errorString());
    }

    QByteArray buf(4 * 1024 * 1024, 0);
    size64_t done = 0;
    while (done < total) {
        const size_t chunk = (size_t)qMin<size64_t>((size64_t)buf.size(), total - done);
        const ssize_t n = libbde_volume_read_buffer(vol, buf.data(), chunk, nullptr);
        if (n < 0) {
            out.close(); QFile::remove(outImage);
            libbde_volume_free(&vol, nullptr);
            return QString("read failed at offset %1").arg((quint64)done);
        }
        if (n == 0) break;
        if (!out.write(buf.constData(), size_t(n))) {
            out.close(); QFile::remove(outImage);
            libbde_volume_free(&vol, nullptr);
            return QString("write failed: %1").arg(out.errorString());
        }
        done += size_t(n);
        if (log && (done / (64 * 1024 * 1024)) != ((done - size_t(n)) / (64 * 1024 * 1024)))
            log(QString("decrypt %1 / %2 MiB").arg(done / (1024 * 1024)).arg(total / (1024 * 1024)));
    }
    out.close();
    libbde_volume_free(&vol, nullptr);
    return QString("OK: %1 bytes -> %2").arg((quint64)done).arg(outImage);
#else
    Q_UNUSED(dev); Q_UNUSED(recoveryPassword); Q_UNUSED(outImage); Q_UNUSED(log);
    return QStringLiteral("此构建未启用 BitLocker（缺少 libbde）");
#endif
}

// ---------------- Power (reboot(2) / sysrq) ----------------
static void writeProc(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd >= 0) { ssize_t n = write(fd, val, strlen(val)); (void)n; close(fd); }
}

QString powerReboot() { sync(); reboot(LINUX_REBOOT_CMD_RESTART); return QString("reboot issued"); }
QString powerOff() { sync(); reboot(LINUX_REBOOT_CMD_POWER_OFF); return QString("poweroff issued"); }
QString powerCold()
{
    sync();
    writeProc("/proc/sys/kernel/sysrq", "1");
    writeProc("/proc/sysrq-trigger", "b");
    return QString("cold reboot issued");
}

} // namespace bk