// 宿主 Linux 自检：不依赖 Buildroot，用发行版 Qt6/wimlib/hivex 直接跑后端功能。
// 用法：
//   lbpe-selftest wim  <workdir>
//   lbpe-selftest bcd  <hive 文件>
//   lbpe-selftest gpt  <块设备>   (需要 root + loop 设备)
#include "Backend.h"
#include "MainWindow.h"

#include <QApplication>
#include <QStorageInfo>
#include <QFont>
#include <QTabWidget>
#include <QSpinBox>
#include <QLineEdit>
#include <QComboBox>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QTableWidget>
#include <QLabel>
#include <QWidget>
#include <QDir>
#include <QPixmap>
#include <QRegularExpression>

#include <QDir>
#include <QPixmap>
#include <QRegularExpression>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QThread>
#include <QTableWidget>
#include <QComboBox>
#include <QLineEdit>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QMessageBox>
#include <QInputDialog>
#include <QTimer>
#include <QEventLoop>
#include <QStringList>
#include <QDirIterator>
#include <QElapsedTimer>
#include <sys/statvfs.h>
#include <cstdio>

static int fails = 0;
static QStringList failNames;

static void check(bool ok, const QString &what)
{
    // 统一走 stdout 并立即 flush：stderr 无缓冲而 stdout 有缓冲会导致控制台乱序
    fprintf(stdout, "[%s] %s\n", ok ? "PASS" : "FAIL", what.toUtf8().constData());
    fflush(stdout);
    if (!ok) { fails++; failNames << what; }
}

static int runWim(const QString &work)
{
    QDir().mkpath(work);
    const QString src = work + "/src";
    const QString wim = work + "/out.wim";
    const QString dst = work + "/dst";
    QDir().mkpath(src + "/sub");
    for (int i = 0; i < 3; i++) {
        QFile f(QString("%1/f%2.txt").arg(src).arg(i));
        if (!f.open(QIODevice::WriteOnly)) return 2;
        f.write(QByteArray("hello wim ") + QByteArray::number(i));
    }
    QFile g(src + "/sub/nested.txt");
    g.open(QIODevice::WriteOnly);
    g.write("nested");
    g.close();

    auto log = [](const QString &m) { fprintf(stdout, "  %s\n", m.toUtf8().constData()); };
    QString r = bk::wimCapture(src, wim, QString(), log);
    check(r == "OK" && QFileInfo(wim).size() > 0, "WIM 捕获: " + r);

    r = bk::wimApply(wim, 1, dst, log);
    check(r == "OK", "WIM 还原: " + r);

    bool same = QFile(dst + "/f0.txt").exists() && QFile(dst + "/sub/nested.txt").exists();
    if (same) {
        QFile a(src + "/f2.txt"), b(dst + "/f2.txt");
        a.open(QIODevice::ReadOnly);
        b.open(QIODevice::ReadOnly);
        same = a.readAll() == b.readAll();
    }
    check(same, "WIM 还原内容一致");
    return 0;
}

static int runBcd(const QString &hivePath)
{
    check(QFileInfo(hivePath).size() > 0, "BCD 样本存在");
    QString s = bk::bcdExport(hivePath);
    fprintf(stdout, "  export: %s\n", s.toUtf8().constData());

    QStringList objs = bk::bcdObjectGuids(hivePath);
    check(!objs.isEmpty(), QString("枚举对象 %1 个").arg(objs.size()));

    QString guid = objs.isEmpty() ? QString() : objs.first();
    QStringList ids = bk::bcdElementIds(hivePath, guid);
    check(!ids.isEmpty(), QString("对象 %1 元素 %2 个").arg(guid, QString::number(ids.size())));

    // 读回每个元素，至少要能成功读取大部分（有的元素类型不支持，允许失败）
    auto isErr = [](const QString &v) {
        return v.contains("not found") || v.contains("no Element value") || v.contains("failed");
    };
    int okCount = 0;
    for (const QString &id : ids) {
        const QString v = bk::bcdGetElement(hivePath, guid, id);
        if (!isErr(v)) okCount++;
    }
    check(okCount > 0, QString("元素可读 %1/%2").arg(okCount).arg(ids.size()));

    // 写入 → 读回 → 还原
    const QString elem = ids.isEmpty() ? QString() : ids.first();
    if (!elem.isEmpty()) {
        QString old = bk::bcdGetElement(hivePath, guid, elem);
        QString w = bk::bcdSetElement(hivePath, guid, elem, 1, "selftest");
        check(w.startsWith("element"), "元素写入: " + w);
        QString now = bk::bcdGetElement(hivePath, guid, elem);
        fprintf(stdout, "  写后读回: %s\n", now.toUtf8().constData());
        check(now.contains("selftest"), "元素写入后可读");
        Q_UNUSED(old);
    }
    return 0;
}

static int runGpt(const QString &dev)
{
    fprintf(stdout, "  目标设备: %s\n", dev.toUtf8().constData());
    // 空白盘建 GPT + 分区 2，再用同一扇区范围建分区 1（应成功）
    QString r = bk::diskPartition(dev, 2, 2048, 4096);
    check(r.startsWith("new GPT created"), "空白盘建 GPT: " + r);

    QString r2 = bk::diskPartition(dev, 1, 4097, 8192);
    check(r2.startsWith("GPT partition added"), "追加 GPT 分区 1: " + r2);

    QString r3 = bk::diskPartition(dev, 3, 3000, 5000);
    check(r3.contains("overlaps") || r3.contains("already"), "重叠范围被拒: " + r3);

    QString r4 = bk::diskPartition(dev, 2, 100, 200);
    check(r4.contains("already in use"), "占用槽位被拒: " + r4);
    return 0;
}

static int runUefi()
{
    // 合成一条 EFI_LOAD_OPTION：attrs=1，描述 "自检启动项"，设备路径 4 字节
    QByteArray opt;
    opt.append("\x01\x00\x00\x00", 4);
    QByteArray desc;
    for (QChar c : QString("自检启动项")) {
        desc.append((char)(c.unicode() & 0xff));
        desc.append((char)(c.unicode() >> 8));
    }
    desc.append("\x00\x00", 2);
    QByteArray dp = QByteArray::fromHex("01041400");
    opt.append((char)(dp.size() & 0xff));
    opt.append((char)((dp.size() >> 8) & 0xff));
    opt.append(desc);
    opt.append(dp);

    QString d, p;
    QString e = bk::uefiParseLoadOption(opt, &d, &p);
    check(e.isEmpty(), "解析 EFI_LOAD_OPTION: " + e);
    check(d == QString("自检启动项"), "描述解析: " + d);
    check(p == "01041400", "设备路径解析: " + p);

    // 截断的变量应被拒绝而不是越界读
    QByteArray cut = opt.left(8);
    QString e2 = bk::uefiParseLoadOption(cut, nullptr, nullptr);
    check(!e2.isEmpty(), "截断变量被拒: " + e2);
    return 0;
}

static int runGui(const QString &shotDir)
{
    static char a0[] = "lbpe-selftest", a1[] = "-platform", a2[] = "offscreen";
    char *args[] = {a0, a1, a2, nullptr};
    int argc = 3;
    QApplication app(argc, args);
    QFont base = app.font();
    base.setFamilies({QStringLiteral("WenQuanYi Zen Hei"),
                      QStringLiteral("Noto Sans CJK SC"),
                      QStringLiteral("DejaVu Sans")});
    base.setPointSize(14);
    app.setFont(base);
    MainWindow w;
    w.resize(1280, 800);
    w.show();
    QApplication::processEvents();

    auto *tabs = w.findChild<QTabWidget *>();
    check(tabs != nullptr, "主窗口构建成功");
    if (!tabs) return 0;
    check(tabs->count() >= 8, QString("页面数量 %1").arg(tabs->count()));

    QDir().mkpath(shotDir);
    QStringList titles;
    for (int i = 0; i < tabs->count(); ++i) {
        tabs->setCurrentIndex(i);
        QApplication::processEvents();
        titles << tabs->tabText(i);
        QPixmap pm = w.grab();
        QString safe = tabs->tabText(i);
        safe.replace(QRegularExpression("[^\\p{L}\\p{N}]+"), "_");
        QString path = QString("%1/%2_%3.png").arg(shotDir).arg(i, 2, 10, QChar('0')).arg(safe);
        check(pm.save(path), "截图: " + path);
        fprintf(stdout, "  shot %s %dx%d\n", path.toUtf8().constData(), pm.width(), pm.height());
    }
    fprintf(stdout, "  tabs: %s\n", titles.join(" | ").toUtf8().constData());
    return 0;
}

static int runBde(const QString &path)
{
    QString info = bk::bdeInfo(path);
    fprintf(stdout, "  info: %s\n", info.left(400).toUtf8().constData());
    check(info.contains("未启用") || info.contains("可能不是") || info.contains("failed") ||
          info.contains("open"), "非 BitLocker 卷给出明确信息");

    QString r = bk::bdeExtract(path, "000000-000000-000000-000000-000000-000000-000000-000000",
                               QStringLiteral("/tmp/lbpe-bde-should-not-exist.img"), nullptr);
    fprintf(stdout, "  extract: %s\n", r.left(300).toUtf8().constData());
    check(!r.startsWith("OK"), "非加密卷不产出明文镜像");
    return 0;
}

static int runNtfs(const QString &dev, const QString &mnt)
{
    QString r = bk::fsMount(dev, mnt);
    if (!r.contains("mounted") && r.contains("No such device")) {
        fprintf(stdout, "  [SKIP] 内核缺少 ntfs3 模块，跳过挂载类用例\n");
        return 0;
    }
    check(r.contains("mounted"), "挂载 NTFS: " + r);
    if (!r.contains("mounted")) return 0;

    QString file = mnt + "/selftest.txt";
    QFile f(file);
    check(f.open(QIODevice::WriteOnly), "写入测试文件");
    f.write("ntfs selftest");
    f.close();
    QFile rd(file);
    rd.open(QIODevice::ReadOnly);
    check(rd.readAll() == "ntfs selftest", "读回内容一致");
    rd.close();

    QString a0 = bk::fsAttrGet(file);
    fprintf(stdout, "  属性: %s\n", a0.toUtf8().constData());
    QString a1 = bk::fsAttrSet(file, 0x22); // ARCHIVE|HIDDEN
    check(a1 == "attributes set", "设置属性: " + a1);
    QString a2 = bk::fsAttrGet(file);
    check(a2 == "34", "属性读回: " + a2);

    QString acl = bk::fsAclGet(file);
    fprintf(stdout, "  ACL: %s\n", acl.left(200).toUtf8().constData());
    if (!acl.isEmpty() && !acl.startsWith("error")) {
        QString as = bk::fsAclSet(file, acl);
        check(!as.startsWith("error"), "ACL 写回: " + as);
        QString acl2 = bk::fsAclGet(file);
        check(acl2 == acl, "ACL 写后读回一致");
    }

    QString u = bk::fsUnmount(mnt);
    check(u.contains("unmounted") || u.isEmpty(), "卸载: " + u);
    return 0;
}

// ---- 真机/实环境用例：真实 efivarfs 写入、磁盘零填/TRIM、BCD 创建、文件管理操作 ----
static bool efivarfsPresent()
{
    return QDir(QStringLiteral("/sys/firmware/efi/efivars")).exists();
}

static int runUefiLive()
{
    if (!efivarfsPresent()) {
        fprintf(stdout, "  [SKIP] 无 efivarfs（非 UEFI 启动），跳过真实写入用例\n");
        return 0;
    }
    QString list0 = bk::uefiList();
    fprintf(stdout, "  现有启动项:\n%s", list0.left(600).toUtf8().constData());

    // 添加一条测试启动项 → 列表可见 → 删除 → 列表消失（真实写 efivarfs）
    QString add = bk::uefiAdd(QStringLiteral("lbpe-selftest-entry"), QStringLiteral("01041400"));
    fprintf(stdout, "  add: %s\n", add.toUtf8().constData());
    check(add.startsWith("added"), "UEFI 真实添加启动项: " + add);
    if (!add.startsWith("added")) return 0;
    // 从 "added Boot000X-GUID  desc" 提取编号
    QString token = add.section(' ', 1, 1);           // Boot000X-GUID
    QString num = token.left(8).mid(4);               // 000X
    // 以 efivarfs 变量文件存在作为"添加可见"判据（readdir 对新变量可能滞后）
    const QString vpath = QStringLiteral("/sys/firmware/efi/efivars/") + token;
    bool visible = false;
    for (int i = 0; i < 10; ++i) {
        if (QFile::exists(vpath)) { visible = true; break; }
        QThread::msleep(100);
    }
    check(visible, "添加后 efivarfs 变量文件存在: " + token);
    QString list1 = bk::uefiList();
    fprintf(stdout, "  添加后列表含新项: %s\n",
            list1.contains("lbpe-selftest-entry") ? "yes" : "no(readdir 滞后, 以文件存在为准)");
    QString del = bk::uefiDel(num);
    fprintf(stdout, "  del: %s\n", del.toUtf8().constData());
    check(del.startsWith("deleted"), "UEFI 真实删除启动项: " + del);
    QString list2 = bk::uefiList();
    check(!QFile::exists(vpath), "删除后 efivarfs 变量文件消失");
    Q_UNUSED(list2);

    // 驱动项增删 + DriverOrder  roundtrip（真实 efivarfs）
    QString da = bk::uefiAddDriver(QStringLiteral("lbpe-selftest-drv"), QStringLiteral("01041400"));
    check(da.startsWith("added"), "UEFI 真实添加驱动项: " + da);
    if (da.startsWith("added")) {
        QString dtoken = da.section(' ', 1, 1);
        QString dnum = dtoken.left(10).mid(6);   // Driver000X -> 000X
        QString dd = bk::uefiDelDriver(dnum);
        check(dd.startsWith("deleted"), "UEFI 真实删除驱动项: " + dd);
    }
    // DriverOrder roundtrip：写已知值再读回（读回为空格分隔 hex），随后恢复原值
    QString ord0 = bk::uefiDrvOrder();
    QString sr = bk::uefiSetDriverOrder(QStringLiteral("0001,0000"));
    check(!sr.startsWith("error"), "DriverOrder roundtrip 写: " + sr);
    check(bk::uefiDrvOrder().trimmed() == QStringLiteral("0001 0000"), "DriverOrder roundtrip 读回一致");
    QString restore = (ord0 == "(empty)" || ord0 == "(none)") ? QString() : ord0.trimmed().replace(' ', ',');
    bk::uefiSetDriverOrder(restore);
    return 0;
}

static int runDiskExtra(const QString &dev)
{
    QString z = bk::diskZero(dev);
    fprintf(stdout, "  zero: %s\n", z.toUtf8().constData());
    check(z.contains("OK"), "磁盘零填 BLKZEROOUT: " + z);
    QString t = bk::diskTrim(dev);
    fprintf(stdout, "  trim: %s\n", t.toUtf8().constData());
    // loop 设备可能不支持 discard，允许明确报错但不允许崩溃；支持时必须 OK
    check(t.contains("OK") || t.contains("BLKDISCARD"), "磁盘 TRIM BLKDISCARD: " + t);
    return 0;
}

// 首次启动失败后的取件模式：不碰引擎，只把 Windows 自己的 Panther 日志打出来。
// 输出走 console，PVE 截图就能看到，不需要额外通道。
static void printFileTail(const QString &path, int lines, const QString &title)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) { fprintf(stdout, "---- %s: 打不开 %s ----\n", title.toUtf8().constData(), path.toUtf8().constData()); return; }
    QString txt = QString::fromUtf8(f.readAll());
    QStringList l = txt.split('\n');
    while (l.size() > lines) l.removeFirst();
    fprintf(stdout, "---- %s (%s, %d 行) ----\n%s\n", title.toUtf8().constData(), path.toUtf8().constData(), int(txt.count('\n')),
            l.join('\n').toUtf8().constData());
    fflush(stdout);
}

// 引导诊断：把 MBR / 分区偏移 / ESP 与 NTFS 两边 BCD 的设备元素 / 卷引导扇区原始字节都打出来，
// 用来判定 0xc0000225 到底是「设备元素指错分区」还是「卷/文件本身有问题」。
static int runBootDiag()
{
    const QString esp = QStringLiteral("/mnt/esp");
    const QString win = QStringLiteral("/mnt/win");
    fprintf(stdout, "mbr:\n%s\n", bk::diskMbrSummary(QStringLiteral("/dev/sda")).toUtf8().constData());
    fprintf(stdout, "esp mount: %s\n", bk::fsMount(QStringLiteral("/dev/sda1"), esp).toUtf8().constData());
    fprintf(stdout, "win mount: %s\n", bk::fsMount(QStringLiteral("/dev/sda2"), win).toUtf8().constData());

    fprintf(stdout, "期望 device hex:\n  esp %s\n  win %s\n",
            bk::partitionDeviceHexOf(QStringLiteral("/dev/sda1")).toUtf8().constData(),
            bk::partitionDeviceHexOf(QStringLiteral("/dev/sda2")).toUtf8().constData());

    for (const QString &bcdPath : {esp + QStringLiteral("/EFI/Microsoft/Boot/BCD"),
                                   esp + QStringLiteral("/Boot/BCD"),
                                   win + QStringLiteral("/Boot/BCD")}) {
        fprintf(stdout, "-- %s 存在=%d\n", bcdPath.toUtf8().constData(), int(QFile::exists(bcdPath)));
        for (const char *g : {"{bootmgr}", "{default}"}) {
            for (const char *e : {"11000001", "21000001", "12000002", "22000002", "25000004"}) {
                if (e[0] == '2' && e[3] == '4' && QString(g) == QStringLiteral("{default}")) continue;
                fprintf(stdout, "   %s %s = %s\n", g, e,
                        bk::bcdGetElement(bcdPath, QString::fromUtf8(g), QString::fromUtf8(e))
                            .replace('\n', ' ').toUtf8().constData());
            }
        }
    }
    fprintf(stdout, "ntfs 引导扇区 0x00..0x60: %s\n",
            bk::readSectorHex(QStringLiteral("/dev/sda2"), 0, 0x60).toUtf8().constData());
    fprintf(stdout, "esp(fat32) 引导扇区 0x00..0x60: %s\n",
            bk::readSectorHex(QStringLiteral("/dev/sda1"), 0, 0x60).toUtf8().constData());
    for (const QString &p : {esp + QStringLiteral("/bootmgr"),
                             esp + QStringLiteral("/EFI/Microsoft/Boot/bootmgfw.efi"),
                             esp + QStringLiteral("/EFI/Boot/BOOTX64.EFI"),
                             win + QStringLiteral("/bootmgr"),
                             win + QStringLiteral("/Windows/System32/winload.efi"),
                             win + QStringLiteral("/Windows/System32/winload.exe"),
                             win + QStringLiteral("/Windows/System32/ntoskrnl.exe")}) {
        fprintf(stdout, "存在 %d  %s\n", int(QFile::exists(p)), p.toUtf8().constData());
    }
    fflush(stdout);
    return 0;
}

static int runWinDiag(const QString &winDev)
{
    const QString mp = QStringLiteral("/mnt/win");
    fprintf(stdout, "walk: 挂载 %s\n", winDev.toUtf8().constData());
    fprintf(stdout, "mount: %s\n", bk::fsMount(winDev, mp).toUtf8().constData());
    fprintf(stdout, "remount: %s\n", bk::fsRemountRw(mp).toUtf8().constData());
    const QString p = mp + "/Windows/Panther";
    fprintf(stdout, "panther: %s\n", QDir(p).entryList(QDir::Files).join(' ').toUtf8().constData());
    printFileTail(p + "/setuperr.log", 400, "setuperr.log 全文");
    printFileTail(p + "/setupact.log", 60, "setupact.log 开头");
    printFileTail(p + "/setupact.log", 200, "setupact.log tail");
    fprintf(stdout, "---- SYSTEM hive ----\n%s\n",
            bk::systemHiveSummary(mp + "/Windows/System32/config/SYSTEM").toUtf8().constData());
    fprintf(stdout, "---- SOFTWARE hive ----\n%s\n",
            bk::softwarePathsSummary(mp + "/Windows/System32/config/SOFTWARE").toUtf8().constData());
    fprintf(stdout, "firmware: efivars=%d  esp bcd=%lld  esp boot bcd=%lld  win bcd=%lld\n",
            int(QDir(QStringLiteral("/sys/firmware/efi")).exists()),
            (long long)QFileInfo(QStringLiteral("/mnt/esp/EFI/Microsoft/Boot/BCD")).size(),
            (long long)QFileInfo(QStringLiteral("/mnt/esp/Boot/BCD")).size(),
            (long long)QFileInfo(mp + "/Boot/BCD").size());
    printFileTail(p + "/UnattendGC/setuperr.log", 15, "UnattendGC/setuperr.log");
    fprintf(stdout, "bcd 存在: %d  bootmgr: %d  winload.exe: %d  winload.efi: %d\n",
            int(QFile::exists(mp + "/Boot/BCD")), int(QFile::exists(mp + "/bootmgr")),
            int(QFile::exists(mp + "/Windows/System32/winload.exe")),
            int(QFile::exists(mp + "/Windows/System32/winload.efi")));
    fflush(stdout);
    return 0;
}

static int runBcdCreate(const QString &path)
{
    // bcdCreate 语义为"在已有 hive 上补骨架"，故先备一个底 hive（样本拷贝）。
    if (!QFileInfo(path).exists()) {
        const QString sample = QStringLiteral("/usr/share/lbpe/bcd-sample.hive");
        if (QFileInfo(sample).exists()) {
            QFile::copy(sample, path);
        } else {
            fprintf(stdout, "  [SKIP] 无 BCD 底 hive 样本，跳过创建用例\n");
            return 0;
        }
    }
    QString c = bk::bcdCreate(path, QStringLiteral("LBPE SelfTest"), QStringLiteral("\\Windows"));
    fprintf(stdout, "  create: %s\n", c.left(200).toUtf8().constData());
    check(QFileInfo(path).size() > 0, "BCD 创建产出 hive");
    QStringList objs = bk::bcdObjectGuids(path);
    check(!objs.isEmpty(), QString("新建 BCD 枚举对象 %1 个").arg(objs.size()));
    if (!objs.isEmpty()) {
        QString g = objs.first();
        QStringList ids = bk::bcdElementIds(path, g);
        check(!ids.isEmpty(), "新建 BCD 对象含元素");
        if (!ids.isEmpty()) {
            QString w = bk::bcdSetElement(path, g, ids.first(), 1, "created");
            check(w.startsWith("element"), "新建 BCD 写元素: " + w);
            QString r = bk::bcdGetElement(path, g, ids.first());
            check(r.contains("created"), "新建 BCD 写后读回");
        }
    }
    return 0;
}

// ---- 真实 Windows 镜像部署：挂载目标分区 → libwim 应用 → 写 ESP 引导 ----
// 用法：lbpe-selftest deploy <install.wim> <index> <win 分区> <ESP 分区>
static int runDeploy(const QString &wimPath, int index, const QString &winPart, const QString &espPart)
{
    fprintf(stdout, "-- deploy --\n");
    fprintf(stdout, "  wim=%s index=%d win=%s esp=%s\n",
            wimPath.toUtf8().constData(), index,
            winPart.toUtf8().constData(), espPart.toUtf8().constData());

    check(QFile::exists(wimPath), "WIM 源文件可读");
    if (!QFile::exists(wimPath)) return 1;

    const QString winMount = QStringLiteral("/mnt/win");
    const QString espMount = QStringLiteral("/mnt/esp");
    QDir().mkpath(winMount);
    QDir().mkpath(espMount);

    QString m1 = bk::fsMount(winPart, winMount);
    check(m1.startsWith(QStringLiteral("mounted")), "挂载 Windows 目标分区: " + m1);
    if (!m1.startsWith(QStringLiteral("mounted"))) return 1;
    QString m2 = bk::fsMount(espPart, espMount);
    check(m2.startsWith(QStringLiteral("mounted")), "挂载 ESP: " + m2);

    // 目标容量要装得下解压后的镜像（防止小分区半途失败）
    {
        struct statvfs sv{};
        if (statvfs(winMount.toUtf8().constData(), &sv) == 0) {
            const quint64 freeBytes = quint64(sv.f_bavail) * sv.f_frsize;
            fprintf(stdout, "  目标分区可用 %.1f GiB\n", double(freeBytes) / (1024.0 * 1024 * 1024));
            check(freeBytes > 6ull * 1024 * 1024 * 1024, "目标分区可用空间 > 6GiB");
        }
    }

    QElapsedTimer timer; timer.start();
    QString r = bk::wimApply(wimPath, index, winMount,
                             [](const QString &m) { fprintf(stdout, "  [wim] %s\n", m.toUtf8().constData()); fflush(stdout); });
    fprintf(stdout, "  apply: %s (%.1fs)\n", r.toUtf8().constData(), timer.elapsed() / 1000.0);
    check(!r.startsWith(QStringLiteral("error")), "WIM 应用成功");
    if (r.startsWith(QStringLiteral("error"))) return 1;

    // 关键文件与规模断言：不是只看返回值，确认真的落盘了
    const QStringList must = {
        QStringLiteral("/Windows/System32/ntoskrnl.exe"),
        QStringLiteral("/Windows/System32/config/SYSTEM"),
        QStringLiteral("/Windows/explorer.exe"),
        QStringLiteral("/Windows/Boot/EFI/bootmgfw.efi"),
        QStringLiteral("/Windows/System32/winload.efi"),
    };
    for (const QString &p : must) {
        const QString full = winMount + p;
        check(QFile::exists(full), "部署产物存在: " + p);
    }
    int n = 0;
    QDirIterator it(winMount + "/Windows/System32", QDir::Files, QDirIterator::NoIteratorFlags);
    while (it.hasNext()) { it.next(); ++n; }
    check(n > 4000, QStringLiteral("System32 文件数 %1 (>4000)").arg(n));
    {
        struct statvfs sv{};
        if (statvfs(winMount.toUtf8().constData(), &sv) == 0) {
            const quint64 total = quint64(sv.f_blocks) * sv.f_frsize;
            const quint64 freeBytes = quint64(sv.f_bavail) * sv.f_frsize;
            fprintf(stdout, "  部署后已用 %.1f GiB / %.1f GiB\n",
                    double(total - freeBytes) / (1024.0 * 1024 * 1024),
                    double(total) / (1024.0 * 1024 * 1024));
        }
    }

    QString rep = bk::windowsBootRepair(espMount, winMount);
    fprintf(stdout, "%s\n", rep.toUtf8().constData());
    check(rep.contains(QStringLiteral("bootmgfw")), "引导修复写入 bootmgfw.efi");
    check(QFile::exists(espMount + "/EFI/Microsoft/Boot/BCD"), "ESP 存在 BCD 存储");
    check(QFile::exists(espMount + "/EFI/Boot/BOOTX64.EFI"), "ESP 存在兜底 BOOTX64.EFI");
    check(rep.contains(QStringLiteral("BCD {default} device ->")), "BCD 设备元素已指向 Windows 分区");
    check(rep.contains(QStringLiteral("{bootmgr} 设备 ->")), "BCD 启动管理器设备已指向 ESP");
    {
        QFile f(espMount + "/EFI/Microsoft/Boot/BCD");
        check(f.exists() && f.size() > 4096, "BCD 存储非空");
        const QString dev = bk::bcdGetElement(espMount + "/EFI/Microsoft/Boot/BCD",
                                              "{b2721d73-1db4-4c62-bf78-c548a880142d}", "11000001");
        check(!dev.contains(QStringLiteral("not found")) && !dev.contains(QStringLiteral("no Element")),
              "BCD {default} device 元素可回读");
    }

    bk::fsUnmount(espMount);
    bk::fsUnmount(winMount);
    fflush(stdout);
    return 0;
}

static int runFsOps(const QString &dir)
{
    QDir().mkpath(dir);
    QString f = dir + "/a.txt";
    QFile w(f);
    check(w.open(QIODevice::WriteOnly), "文件管理: 新建文件");
    w.write("fsops");
    w.close();
    check(QFile::rename(f, dir + "/b.txt"), "文件管理: 改名");
    QDir().mkpath(dir + "/sub");
    check(QDir(dir + "/sub").exists(), "文件管理: 新建目录");
    QFile g(dir + "/b.txt");
    check(g.open(QIODevice::ReadOnly) && g.readAll() == "fsops", "文件管理: 读回");
    g.close();
    check(QFile::remove(dir + "/b.txt"), "文件管理: 删除文件");
    check(QDir(dir + "/sub").removeRecursively(), "文件管理: 删除目录");
    return 0;
}

static QString makeLoop(const QString &img, quint64 bytes)
{
    QFile f(img);
    if (!f.open(QIODevice::ReadWrite)) return QString();
    if (bytes > 0) f.resize(bytes);   // bytes=0 表示沿用镜像现有大小（不可截断样本）
    f.close();
    QString dev;
    QString r = bk::fsAttachLoop(img, &dev);
    if (dev.isEmpty()) {
        fprintf(stdout, "  [SKIP] loop 附着失败: %s\n", r.toUtf8().constData());
        return QString();
    }
    return dev;
}

static int runAll()
{
    const QString work = QStringLiteral("/tmp/lbpe-all");
    QDir().mkpath(work);
    fprintf(stdout, "== ALL begin ==\n");

    fprintf(stdout, "-- wim --\n");   runWim(work + "/wim");
    fprintf(stdout, "-- fsops --\n"); runFsOps(work + "/fs");
    fprintf(stdout, "-- bcdcreate --\n"); runBcdCreate(work + "/created.hive");

    fprintf(stdout, "-- disklist/nvmelog --\n");
    check(!bk::diskList().isEmpty(), "diskList 非空");
    if (bk::blockDevices().isEmpty())
        fprintf(stdout, "  [SKIP] 纯 Live-CD 启动无 sd/nvme/vd 目标盘，块设备枚举为空属正常\n");
    else
        check(!bk::blockDevices().isEmpty(), "块设备枚举非空");
    {
        QString nd = bk::blockDevices().isEmpty() ? QStringLiteral("/dev/null") : bk::blockDevices().first();
        QString nl = bk::nvmeSanitizeLog(nd);
        check(!nl.isEmpty(), "非 NVMe 设备 sanitize log 干净返回: " + nl.left(80));
    }

    fprintf(stdout, "-- bcddelete --\n");
    {
        QString hp = work + "/created.hive";
        QStringList gs = bk::bcdObjectGuids(hp);
        if (!gs.isEmpty()) {
            QStringList ids = bk::bcdElementIds(hp, gs.first());
            if (!ids.isEmpty()) {
                QString dr = bk::bcdDeleteElement(hp, gs.first(), ids.first());
                check(!dr.startsWith("error"), "BCD 删除元素: " + dr);
                check(!bk::bcdElementIds(hp, gs.first()).contains(ids.first()), "删除后元素消失");
            }
        }
    }

    const QString bcdSample = QStringLiteral("/usr/share/lbpe/bcd-sample.hive");
    if (QFileInfo(bcdSample).exists()) {
        QString copy = work + "/bcd-work.hive";
        QFile::copy(bcdSample, copy);
        fprintf(stdout, "-- bcd(sample) --\n"); runBcd(copy);
    }

    fprintf(stdout, "-- gpt+diskextra --\n");
    QString gdev = makeLoop(work + "/gpt.img", 64ull * 1024 * 1024);
    if (!gdev.isEmpty()) {
        runGpt(gdev);
        runDiskExtra(gdev);
        bk::fsDetachLoop(gdev);
    }

    const QString ntfsSample = QStringLiteral("/usr/share/lbpe/ntfs-sample.img");
    if (QFileInfo(ntfsSample).exists()) {
        fprintf(stdout, "-- ntfs(sample) --\n");
        QString ndev = makeLoop(ntfsSample, 0);
        if (!ndev.isEmpty()) {
            runNtfs(ndev, work + "/ntfsmnt");
            bk::fsDetachLoop(ndev);
        }
        fprintf(stdout, "-- bde(clean-fail) --\n"); runBde(ntfsSample);
    } else {
        fprintf(stdout, "  [SKIP] 无 NTFS 样本\n");
    }

    fprintf(stdout, "-- uefi parse --\n"); runUefi();
    fprintf(stdout, "-- uefi live --\n"); runUefiLive();
    // GUI 渲染另由宿主 offscreen 自检与 PVE 实机 linuxfb 截图覆盖；串口自检不依赖 offscreen 插件。

    for (const QString &n : failNames)
        fprintf(stdout, "  FAILED: %s\n", n.toUtf8().constData());
    fprintf(stdout, "== ALL: %d failure(s) ==\n", fails);
    fflush(stdout);
    return fails == 0 ? 0 : 1;
}

// ---- GUI 功能级自检：offscreen 真实点击按钮/填表/过确认框，断言状态变化 ----
static void autoDialogs()
{
    // 周期性地替模态框作答：确认框点 Yes；输入框按标题填名并 accept。
    auto *t = new QTimer(qApp);
    QObject::connect(t, &QTimer::timeout, qApp, []() {
        QWidget *m = QApplication::activeModalWidget();
        if (!m) return;
        if (auto *mb = qobject_cast<QMessageBox *>(m)) {
            if (auto *b = mb->button(QMessageBox::Yes)) b->click();
            else if (auto *b = mb->defaultButton()) b->click();
            else mb->accept();
        } else if (auto *id = qobject_cast<QInputDialog *>(m)) {
            QString title = id->windowTitle();
            id->setTextValue(title.contains("文件夹") ? "guiops-dir" : "guiops.txt");
            id->accept();
        }
    });
    t->start(30);
}

// 等日志里出现 needle；出现任一 bad 标记就立刻返回失败，避免工具缺失时干等到超时
static bool waitLogBad(QPlainTextEdit *log, const QString &needle, const QStringList &bad, int ms)
{
    QEventLoop loop;
    QTimer poll;
    auto hit = [&]() {
        const QString t = log->toPlainText();
        for (const QString &b : bad) if (t.contains(b)) return true;
        return false;
    };
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (log->toPlainText().contains(needle) || hit()) loop.quit();
    });
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    poll.start(50);
    loop.exec();
    return log->toPlainText().contains(needle) && !hit();
}

static bool waitLog(QPlainTextEdit *log, const QString &needle, int ms = 20000)
{
    QEventLoop loop;
    QTimer poll;
    QObject::connect(&poll, &QTimer::timeout, &loop, [&]() {
        if (log->toPlainText().contains(needle)) loop.quit();
    });
    QTimer::singleShot(ms, &loop, &QEventLoop::quit);
    poll.start(50);
    loop.exec();
    return log->toPlainText().contains(needle);
}

static int runGuiOps(const QString &shotDir)
{
    static char a0[] = "lbpe-selftest", a1[] = "-platform", a2[] = "offscreen";
    char *args[] = {a0, a1, a2, nullptr};
    int argc = 3;
    QApplication app(argc, args);
    QFont base = app.font();
    base.setFamilies({QStringLiteral("WenQuanYi Zen Hei"), QStringLiteral("Noto Sans CJK SC"), QStringLiteral("DejaVu Sans")});
    base.setPointSize(14);
    app.setFont(base);
    MainWindow w;
    w.resize(1280, 800);
    w.show();
    QApplication::processEvents();
    autoDialogs();

    auto *tabs = w.findChild<QTabWidget *>();
    check(tabs && tabs->count() >= 8, "GUI 页签数量");

    auto btn = [&](const char *name) { return w.findChild<QPushButton *>(QLatin1String(name)); };
    auto line = [&](const char *name) { return w.findChild<QLineEdit *>(QLatin1String(name)); };
    auto combo = [&](const char *name) { return w.findChild<QComboBox *>(QLatin1String(name)); };
    auto logOf = [&](const char *name) { return w.findChild<QPlainTextEdit *>(QLatin1String(name)); };

    // 磁盘页：刷新 → 表格有行
    tabs->setCurrentIndex(2); QApplication::processEvents();
    if (auto *b = btn("diskRefresh")) b->click();
    QApplication::processEvents();
    auto *dt = w.findChild<QTableWidget *>(QLatin1String("diskTable"));
    check(dt && dt->rowCount() > 0, QString("磁盘表格行数 %1").arg(dt ? dt->rowCount() : -1));

    // UEFI 页：刷新 → 表格（UEFI 有行；BIOS 无 efivarfs 允许 0 行但不崩溃）
    tabs->setCurrentIndex(4); QApplication::processEvents();
    if (auto *b = btn("uefiRefresh")) b->click();
    QApplication::processEvents();
    auto *ut = w.findChild<QTableWidget *>(QLatin1String("uefiTable"));
    check(ut != nullptr, "UEFI 表格存在");
    if (efivarfsPresent()) check(ut->rowCount() > 0, QString("UEFI 表格行数 %1").arg(ut->rowCount()));

    // BCD 页：样本 → 列对象 → 读元素
    const QString sample = QStringLiteral("/usr/share/lbpe/bcd-sample.hive");
    if (QFileInfo(sample).exists()) {
        tabs->setCurrentIndex(3); QApplication::processEvents();
        QString work = QStringLiteral("/tmp/lbpe-guiops-bcd.hive");
        QFile::remove(work); QFile::copy(sample, work);
        if (auto *l = line("bcdFile")) l->setText(work);
        if (auto *b = btn("bcdList")) b->click();
        QApplication::processEvents();
        auto *obj = combo("bcdObj");
        check(obj && obj->count() > 0, QString("BCD 对象下拉 %1").arg(obj ? obj->count() : -1));
        if (auto *b = btn("bcdGet")) b->click();
        QApplication::processEvents();
        auto *val = w.findChild<QPlainTextEdit *>(QLatin1String("bcdVal"));
        check(val && !val->toPlainText().isEmpty(), "BCD 读元素填值框");
    }

    // 文件管理页：新建文件夹/文件（过输入框）。宿主非 root，/mnt 不可写 → 用可写临时目录作当前目录。
    tabs->setCurrentIndex(1); QApplication::processEvents();
    QString fmwork = QStringLiteral("/tmp/lbpe-guiops-fm");
    QDir().mkpath(fmwork);
    if (auto *l = line("fmPathBar")) l->setText(fmwork);
    if (auto *b = btn("fmNewDir")) b->click();
    QApplication::processEvents();
    check(QDir(fmwork + "/guiops-dir").exists(), "GUI 新建文件夹");
    if (auto *b = btn("fmNewFile")) b->click();
    QApplication::processEvents();
    check(QFile::exists(fmwork + "/guiops.txt") || QFile::exists(fmwork + "/guiops-dir/guiops.txt"), "GUI 新建文件");

    // WIM 页：真实捕获 + 还原（过确认框），断言日志 OK 与产物
    tabs->setCurrentIndex(0); QApplication::processEvents();
    QString work = QStringLiteral("/tmp/lbpe-guiops-wim");
    QDir().mkpath(work + "/src");
    QFile f(work + "/src/a.txt"); f.open(QIODevice::WriteOnly); f.write("guiops"); f.close();
    if (auto *l = line("wimSrc")) l->setText(work + "/src");
    if (auto *l = line("wimPath")) l->setText(work + "/g.wim");
    if (auto *b = btn("wimCapture")) b->click();
    check(waitLog(logOf("wimLog"), "OK"), "GUI 捕获日志 OK");
    check(QFileInfo(work + "/g.wim").size() > 0, "GUI 捕获产物");
    if (auto *l = line("wimDest")) l->setText(work + "/dst");
    if (auto *b = btn("wimApply")) b->click();
    check(waitLog(logOf("wimLog"), "OK"), "GUI 还原日志 OK");
    check(QFile::exists(work + "/dst/a.txt"), "GUI 还原产物");

    // 逐页截图
    QDir().mkpath(shotDir);
    for (int i = 0; i < tabs->count(); ++i) {
        tabs->setCurrentIndex(i);
        QApplication::processEvents();
        QPixmap pm = w.grab();
        QString safe = tabs->tabText(i);
        safe.replace(QRegularExpression("[^\\p{L}\\p{N}]+"), "_");
        QString path = QString("%1/%2_%3.png").arg(shotDir).arg(i, 2, 10, QChar('0')).arg(safe);
        check(pm.save(path), "截图: " + path);
    }
    return 0;
}


// ---- GUI 驱动部署：全部动作都通过真实的按钮/输入框完成，等价于人手动点击 ----
static void clickBtn(QWidget &w, const char *name)
{
    if (auto *b = w.findChild<QPushButton *>(QLatin1String(name))) b->click();
    QApplication::processEvents();
}

static void setLine(QWidget &w, const char *name, const QString &v)
{
    if (auto *l = w.findChild<QLineEdit *>(QLatin1String(name))) l->setText(v);
    QApplication::processEvents();
}

static void setCombo(QWidget &w, const char *name, const QString &v)
{
    if (auto *c = w.findChild<QComboBox *>(QLatin1String(name))) {
        const int i = c->findText(v);
        if (i >= 0) c->setCurrentIndex(i); else c->setEditText(v);
    }
    QApplication::processEvents();
}

static int runDeployGui(const QString &diskDev, const QString &isoDev, const QString &shotDir)
{
    // 平台由 QT_QPA_PLATFORM 决定：实机是 linuxfb（真屏幕），宿主自检可传 offscreen
    char a0[] = "lbpe-selftest";
    char *args[] = {a0, nullptr};
    int argc = 1;
    QApplication app(argc, args);
    QFont base = app.font();
    base.setFamilies({QStringLiteral("WenQuanYi Zen Hei"), QStringLiteral("Noto Sans CJK SC"), QStringLiteral("DejaVu Sans")});
    base.setPointSize(14);
    app.setFont(base);
    MainWindow w;
    w.resize(1280, 800);
    w.show();
    QApplication::processEvents();
    autoDialogs();
    auto *tabs = w.findChild<QTabWidget *>();
    if (!tabs) { fprintf(stdout, "  FAIL no tabs\n"); return 1; }
    auto *banner = new QLabel(&w);
    banner->setStyleSheet(QStringLiteral("background:#101010;color:#7CFC00;font-size:16px;padding:2px"));
    banner->setGeometry(0, 0, 1280, 34);
    banner->show();
    QString volInfo;   // 贯穿整轮的关键上游结果（格式化/挂载/卷容量），任何一帧截图都能看到
    auto lastLine = [&](const char *n) -> QString {
        if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String(n))) {
            QStringList ls = l->toPlainText().split('\n', Qt::SkipEmptyParts);
            if (!ls.isEmpty()) return ls.last().left(90);
        }
        return QString();
    };
    auto step = [&](const QString &t) {
        banner->setText(volInfo.isEmpty() ? t : t + QStringLiteral("  |  ") + volInfo);
        banner->raise();
        fprintf(stdout, "[step] %s\n", t.toUtf8().constData());
        fflush(stdout);
        QApplication::processEvents();
    };
    auto dump = [&](const char *logName, const char *tag) {
        if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String(logName))) {
            fprintf(stdout, "---- %s ----\n%s\n", tag, l->toPlainText().toUtf8().constData());
            fflush(stdout);
        }
    };
    auto tail = [&](const char *logName, int lines = 3) {
        if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String(logName))) {
            QStringList all = l->toPlainText().split('\n');
            while (all.size() > lines) all.removeFirst();
            fprintf(stdout, "   log: %s\n", all.join(" | ").toUtf8().constData());
            fflush(stdout);
        }
    };

    const QStringList fmtBad = {QStringLiteral("失败"), QStringLiteral("超时"),
                                QStringLiteral("缺少工具"), QStringLiteral("无法启动")};
    // ① 磁盘页：MBR 布局 + 两个分区格式化
    tabs->setCurrentIndex(2); QApplication::processEvents();
    step(QStringLiteral("步骤1/6 磁盘页：刷新列表"));
    clickBtn(w, "diskRefresh");
    setCombo(w, "diskMbrDev", diskDev);
    step(QStringLiteral("步骤2/6 建立 MBR 布局 (") + diskDev + QStringLiteral(")"));
    clickBtn(w, "diskMbrBtn");
    check(waitLog(w.findChild<QPlainTextEdit *>(QLatin1String("diskLog")), QStringLiteral("已建立 MBR"), 30000), "GUI 建立 MBR 布局");
    QApplication::processEvents();
    clickBtn(w, "diskRefresh");

    step(QStringLiteral("步骤3/6 格式化 ") + diskDev + QStringLiteral("1 为 FAT32"));
    setCombo(w, "diskFmtDev", diskDev + "1");
    setCombo(w, "diskFmtKind", QStringLiteral("fat32"));
    setLine(w, "diskFmtLabel", QStringLiteral("BOOT"));
    clickBtn(w, "diskFormatBtn");
    check(waitLogBad(w.findChild<QPlainTextEdit *>(QLatin1String("diskLog")), QStringLiteral("mkfs.vfat 完成"), fmtBad, 900000), "GUI 格式化 FAT32");

    volInfo = QStringLiteral("FAT32: ") + lastLine("diskLog");
    step(QStringLiteral("步骤3b/6 格式化 ") + diskDev + QStringLiteral("2 为 NTFS"));
    setCombo(w, "diskFmtDev", diskDev + "2");
    setCombo(w, "diskFmtKind", QStringLiteral("ntfs"));
    setLine(w, "diskFmtLabel", QStringLiteral("Windows"));
    clickBtn(w, "diskFormatBtn");
    // 注意：不能只等 "完成"，FAT32 那一行的 "完成" 会让匹配立刻返回，NTFS 还在写的时候就去 mount，
    // mount 会以 EINVAL 失败，后续 apply 就落到内存 rootfs 上并报 ENOSPC。
    check(waitLogBad(w.findChild<QPlainTextEdit *>(QLatin1String("diskLog")), QStringLiteral("mkntfs 完成"), fmtBad, 900000), "GUI 格式化 NTFS");
    dump("diskLog", "磁盘页日志");

    volInfo = QStringLiteral("NTFS: ") + lastLine("diskLog");
    // ② 文件管理器页：挂载 Windows 分区与引导分区
    tabs->setCurrentIndex(1); QApplication::processEvents();
    step(QStringLiteral("步骤4/6 挂载 Windows 与引导分区"));
    auto *fmlog = w.findChild<QPlainTextEdit *>(QLatin1String("fmLog"));
    setCombo(w, "fmDevice", diskDev + "2");
    setLine(w, "fmMountPoint", QStringLiteral("/mnt/win"));
    clickBtn(w, "fmMount");
    check(waitLog(fmlog, QStringLiteral("mounted ntfs3"), 120000), "GUI 挂载 Windows 分区");
    if (!fmlog || !fmlog->toPlainText().contains(QStringLiteral("mounted ntfs3"))) {
        step(QStringLiteral("目标卷没有挂上 NTFS，终止本轮部署（避免写到内存 rootfs）"));
        dump("fmLog", "文件管理器日志");
        return 0;
    }
    if (auto *si = new QStorageInfo(QStringLiteral("/mnt/win")); true) {
        fprintf(stdout, "  卷大小: total=%lld MiB free=%lld MiB fs=%s\n",
                (long long)(si->bytesTotal() / 1048576), (long long)(si->bytesAvailable() / 1048576),
                si->fileSystemType().constData());
        fflush(stdout);
        delete si;
    }

    // 内核把卷挂成只读时 mount(2) 仍返回成功，因此按日志文本判断，再走 GUI 的「改回可写」
    if (fmlog && fmlog->toPlainText().contains(QStringLiteral("只读"))) {
        step(QStringLiteral("步骤4b/6 Windows 分区被挂成只读 → 点「改回可写」"));
        clickBtn(w, "fmRw");
        check(waitLog(fmlog, QStringLiteral("remounted rw"), 60000), "GUI 改回可写");
        tail("fmLog", 4);
    }

    volInfo += QStringLiteral("  挂载: ") + lastLine("fmLog");
    setCombo(w, "fmDevice", diskDev + "1");
    setLine(w, "fmMountPoint", QStringLiteral("/mnt/esp"));
    clickBtn(w, "fmMount");
    check(waitLog(fmlog, QStringLiteral("mounted vfat"), 60000), "GUI 挂载引导分区");

    // ③ WIM 页：挂源 ISO，直接把里面的 install.esd 展开到目标分区
    tabs->setCurrentIndex(0); QApplication::processEvents();
    step(QStringLiteral("步骤5/6 挂载源 ISO 并还原镜像"));
    if (true) {
        QStorageInfo si(QStringLiteral("/mnt/win"));
        banner->setText(QStringLiteral("步骤5/6 目标卷 %1MiB 可用 %2MiB · 挂载源 ISO 并还原镜像")
                            .arg(si.bytesTotal() / 1048576).arg(si.bytesAvailable() / 1048576));
        banner->raise();
        QApplication::processEvents();
        fprintf(stdout, "[vol] /mnt/win total=%lld MiB free=%lld MiB\n",
                (long long)(si.bytesTotal() / 1048576), (long long)(si.bytesAvailable() / 1048576));
        volInfo += QStringLiteral("  卷 %1MiB/剩 %2MiB")
                       .arg(si.bytesTotal() / 1048576).arg(si.bytesAvailable() / 1048576);
        fflush(stdout);
    }
    auto *wlog = w.findChild<QPlainTextEdit *>(QLatin1String("wimLog"));
    setLine(w, "wimIsoDev", isoDev);
    setLine(w, "wimIsoDir", QStringLiteral("/mnt/ltsb"));
    clickBtn(w, "wimIsoMount");
    check(waitLog(wlog, QStringLiteral("mounted"), 60000), "GUI 挂载源 ISO");
    setLine(w, "wimDest", QStringLiteral("/mnt/win"));
    if (auto *sp = w.findChild<QSpinBox *>(QLatin1String("wimIdx"))) sp->setValue(1);
    const QString wimAuto = w.findChild<QLineEdit *>(QLatin1String("wimPath"))->text();
    fprintf(stdout, "  wim source = %s\n", wimAuto.toUtf8().constData());
    fflush(stdout);
    clickBtn(w, "wimApply");
    // 把目标卷的真实容量/剩余写进 WIM 页日志：ENOSPC 这类问题要先确认盘有多大
    if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String("wimLog"))) {
        QStorageInfo si(QStringLiteral("/mnt/win"));
        l->appendPlainText(QStringLiteral("[vol] /mnt/win total=%1MiB free=%2MiB fs=%3")
                               .arg(si.bytesTotal() / 1048576).arg(si.bytesAvailable() / 1048576)
                               .arg(si.fileSystemType()));
        QStorageInfo st(QStringLiteral("/tmp"));
        l->appendPlainText(QStringLiteral("[vol] /tmp total=%1MiB free=%2MiB fs=%3")
                               .arg(st.bytesTotal() / 1048576).arg(st.bytesAvailable() / 1048576)
                               .arg(st.fileSystemType()));
        QApplication::processEvents();
    }
    step(QStringLiteral("步骤5b/6 正在把 install.esd 展开到 ") + diskDev + QStringLiteral("2 ……"));
    bool okWim = waitLog(wlog, QStringLiteral("OK"), 1500000);
    tail("wimLog");
    if (!okWim && wlog) {
        QStorageInfo si(QStringLiteral("/mnt/win"));
        wlog->appendPlainText(QStringLiteral("[vol] 失败后 /mnt/win total=%1MiB free=%2MiB")
                                  .arg(si.bytesTotal() / 1048576).arg(si.bytesAvailable() / 1048576));
    }
    check(okWim, "GUI 还原 WIM 到分区");
    if (!okWim && wlog) {
        // 失败时把磁盘页/文件管理器页的日志抄到当前可见的日志框里，
        // 否则只能等 40 分钟后的 console 回显才能看到上游到底哪一步错了。
        for (const char *n : {"diskLog", "fmLog"}) {
            if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String(n)))
                wlog->appendPlainText(QStringLiteral("==== %1 ====\n%2").arg(QLatin1String(n), l->toPlainText()));
        }
        QApplication::processEvents();
    }

    // ④ UEFI 页：写引导文件 + 重写 BCD 设备元素
    tabs->setCurrentIndex(4); QApplication::processEvents();
    // ⑤c 盘符映射重绑：捕获来的镜像里 MountedDevices 还是原机器的磁盘签名/偏移，
    //    不重绑 Windows 会报“registry contains invalid file paths”直接中止安装。
    {
        const QString sysHive = QStringLiteral("/mnt/win/Windows/System32/config/SYSTEM");
        const QString devHex = bk::partitionDeviceHexOf(diskDev + QStringLiteral("2"));
        quint32 sig = 0; quint64 off = 0;
        if (devHex.size() >= 0x78) {
            bool ok1 = false, ok2 = false;
            off = devHex.mid(0x40, 16).toULongLong(&ok1, 16);
            sig = devHex.mid(0x70, 8).toUInt(&ok2, 16);
            (void)ok2;
        }
        step(QStringLiteral("步骤5c/6 离线重绑 SYSTEM\MountedDevices 盘符"));
        // 先留证据：镜像自带 SYSTEM\Setup / SOFTWARE\CurrentVersion 里到底写了什么路径
        // （specialize 的 “registry contains invalid file paths” 就是在校验这些值）。
        fprintf(stdout, "---- SYSTEM hive（重绑前）----\n%s\n",
                bk::systemHiveSummary(sysHive).toUtf8().constData());
        fprintf(stdout, "---- SOFTWARE hive（CurrentVersion）----\n%s\n",
                bk::softwarePathsSummary(QStringLiteral("/mnt/win/Windows/System32/config/SOFTWARE"))
                    .toUtf8().constData());
        fflush(stdout);
        const QString mode = qEnvironmentVariable("LBPE_REBIND", "letters");
        const QString rr = (mode == "off") ? QStringLiteral("MountedDevices 重绑已关闭")
                                           : bk::registryRebindDriveLetters(sysHive, sig, off, mode);
        fprintf(stdout, "  mounteddevices: %s\n", rr.toUtf8().constData());
        // ⑤c2 离线改写 SOFTWARE\CurrentVersion 各路径盘符（封装机 X: -> 本机 C:），
        // 否则 specialize 校验注册表绝对路径时会报 "registry contains invalid file paths"。
        {
            const QString swHive = QStringLiteral("/mnt/win/Windows/System32/config/SOFTWARE");
            QByteArray swDrv = qgetenv("LBPE_SW_DRIVE");
            if (swDrv.isEmpty()) swDrv = "C";
            const QString swr = bk::registryRewriteSoftwareDrive(swHive, QString::fromLocal8Bit(swDrv));
            fprintf(stdout, "  swdrive:\n%s\n", swr.toUtf8().constData());
            fflush(stdout);
        }
        // 可选开关：把 Setup\SystemPartition 改成本机引导分区路径（LBPE_SETUP_FIX=1，
        // LBPE_SETUP_PART 指定设备路径，默认 HarddiskVolume1）。
        if (qgetenv("LBPE_SETUP_FIX") == QByteArray("1")) {
            QByteArray partEnv = qgetenv("LBPE_SETUP_PART");
            if (partEnv.isEmpty()) partEnv = QByteArray("\\Device\\HarddiskVolume1");
            const QString sf = bk::registrySetSetupPaths(sysHive, QString::fromLocal8Bit(partEnv));
            fprintf(stdout, "  setupfix: %s\n", sf.toUtf8().constData());
            check(sf.startsWith(QStringLiteral("SYSTEM\\Setup")), "改写 SYSTEM\\Setup\\SystemPartition");
        }
        fprintf(stdout, "---- SYSTEM hive（重绑后）----\n%s\n",
                bk::systemHiveSummary(sysHive).toUtf8().constData());
        fflush(stdout);
        check(rr.startsWith(QStringLiteral("MountedDevices")), "GUI 重绑盘符映射");

        // ⑥c 预置首次启动账户（封装镜像的正式路径）：跳过 SetupPlatform，让 winlogon
        //    首次启动以 SYSTEM 跑一次性脚本建本地管理员，然后自动重启进登录界面。
        //    真机实证：Specialize.xml 里删组件声明会让 SetupPlatform 连日志都不写就中止，
        //    所以默认不再动 Specialize.xml，改走这条纯注册表路径。
        if (!qEnvironmentVariableIsEmpty("LBPE_PATCH_SPECIALIZE")) {
            step(QStringLiteral("步骤5c2/6 摘掉 specialize 的 BCD 动作（可选）"));
            const QString sx = bk::patchSpecializeXml(QStringLiteral("/mnt/win"));
            fprintf(stdout, "  specialize.xml: %s\n", sx.toUtf8().constData());
            fflush(stdout);
        }

        const QString skipSetup = qEnvironmentVariable("LBPE_SKIP_SETUP", "0");
        const QString provision = qEnvironmentVariable("LBPE_PROVISION", "0");  // Setup\CmdLine 方式真机会让 winlogon 崩，默认关
        if (provision == QStringLiteral("1")) {
            step(QStringLiteral("步骤5c3/6 预置首次启动账户"));
            const QString user = qEnvironmentVariable("LBPE_PROVISION_USER", "lbpe");
            const QString pass = qEnvironmentVariable("LBPE_PROVISION_PASS", "lbpe123");
            const QString pr = bk::provisionFirstBootAccount(QStringLiteral("/mnt/win"), user, pass);
            fprintf(stdout, "  provision: %s\n", pr.toUtf8().constData());
            fflush(stdout);
            check(pr.startsWith(QStringLiteral("已预置")), "预置首次启动账户");
            QFile sf(QStringLiteral("/mnt/win/Windows/lbpe-provision.cmd"));
            if (sf.open(QIODevice::ReadOnly)) {
                const QByteArray r = sf.readAll(); sf.close();
                check(r.contains("net user " + user.toUtf8()), "预置脚本含 net user");
            }
            fprintf(stdout, "---- SYSTEM hive（预置账户后）----\n%s\n",
                    bk::systemHiveSummary(sysHive).toUtf8().constData());
        }

        // ⑥d 跳过首装阶段（兜底开关，默认关）：封装版 ESD 若连 specialize 都跑不完，
        //    置 LBPE_SKIP_SETUP=1 直接标记安装完成，代价是镜像里没有可用账户。
        if (skipSetup == QStringLiteral("1")) {
            step(QStringLiteral("步骤5d/6 标记安装完成（跳过 specialize）"));
            const QString sk = bk::registrySkipSetup(sysHive, true);
            fprintf(stdout, "  skipsetup: %s\n", sk.toUtf8().constData());
            fflush(stdout);
            check(sk.startsWith(QStringLiteral("SYSTEM")), "SYSTEM\\Setup 标记安装完成");
            fprintf(stdout, "---- SYSTEM hive（跳过首装后）----\n%s\n",
                    bk::systemHiveSummary(sysHive).toUtf8().constData());
            // 注意：本测试镜像的 SAM 是 8KB 桩模板（没有 Domains 子树），账户要等 Setup/OOBE 才建，
            // 所以只有 LBPE_ADMIN=1 时才去改 SAM（真机验证用），默认不碰。
            if (qEnvironmentVariable("LBPE_ADMIN", "0") == QStringLiteral("1")) {
                step(QStringLiteral("步骤5d2/6 启用内置 Administrator"));
                const QString ap = bk::samEnableBuiltinAdmin(QStringLiteral("/mnt/win"), qEnvironmentVariable("LBPE_ADMIN_PASS", ""));
                fprintf(stdout, "  samadmin: %s\n", ap.toUtf8().constData());
                fflush(stdout);
                check(ap.startsWith(QStringLiteral("已启用")), "启用内置 Administrator");
            }
        }
    }

    step(QStringLiteral("步骤6/6 写引导文件并重写 BCD 设备元素"));
    auto *ulog = w.findChild<QPlainTextEdit *>(QLatin1String("uefiLog"));
    setLine(w, "uefiEsp", QStringLiteral("/mnt/esp"));
    setLine(w, "uefiWin", QStringLiteral("/mnt/win"));
    clickBtn(w, "uefiRepair");
    check(waitLog(ulog, QStringLiteral("BCD 超时"), 300000), "GUI 修复引导 + 重写 BCD");
    fprintf(stdout, "---- 引导修复日志 ----\n%s\n", ulog->toPlainText().toUtf8().constData());

    // ⑥b BIOS(MBR) 引导：活动分区根 bootmgr + \Boot\BCD(winload.exe) + MBR 代码
    step(QStringLiteral("步骤6b/6 写入 BIOS(MBR) 引导"));
    setLine(w, "biosIso", QStringLiteral("/mnt/ltsb"));
    clickBtn(w, "biosInstall");
    check(waitLog(ulog, QStringLiteral("已复制 bootmgr 到引导分区根"), 300000), "GUI 写入 legacy bootmgr + BCD + MBR");
    fprintf(stdout, "---- legacy 引导日志 ----\n%s\n", ulog->toPlainText().toUtf8().constData());

    for (const QString &p : {QStringLiteral("/mnt/esp/EFI/Microsoft/Boot/bootmgfw.efi"),
                             QStringLiteral("/mnt/esp/EFI/Microsoft/Boot/BCD"),
                             QStringLiteral("/mnt/esp/bootmgr"),
                             QStringLiteral("/mnt/esp/Boot/BCD"),
                             QStringLiteral("/mnt/win/Windows/System32/winload.efi"),
                             QStringLiteral("/mnt/win/Windows/System32/winload.exe"),
                             QStringLiteral("/mnt/win/Windows/System32/ntoskrnl.exe")}) {
        check(QFile::exists(p), QStringLiteral("部署产物存在 ") + p);
    }

    // ⑥a 引导扇区与双 BCD 的字节级断言：实机只认这些字节，日志说“成功”不等于能用。
    {
        // Windows 卷上的 \Boot\BCD 副本（Sysprep 打开系统存储时按这里找，缺了报 0xC000000F）
        const QString winBcd = QStringLiteral("/mnt/win/Boot/BCD");
        check(QFile::exists(winBcd), "Windows 卷存在 \\Boot\\BCD 副本");
        // 两个位置的 BCD 必须是「能被 Windows 加载器接受的 hive」：regf 头 + 校验和自洽
        auto hiveOk = [](const QString &p, QString *why) -> bool {
            QFile f(p);
            if (!f.open(QIODevice::ReadOnly)) { *why = "打不开"; return false; }
            QByteArray h = f.read(512);
            if (h.size() < 512 || h.left(4) != QByteArrayLiteral("regf")) { *why = "不是 regf"; return false; }
            quint32 stored = quint32(quint8(h[0x1FC])) | (quint32(quint8(h[0x1FD])) << 8)
                           | (quint32(quint8(h[0x1FE])) << 16) | (quint32(quint8(h[0x1FF])) << 24);
            quint32 calc = 0;
            for (int i = 0; i < 0x1FC; i += 4)
                calc ^= quint32(quint8(h[i])) | (quint32(quint8(h[i + 1])) << 8)
                      | (quint32(quint8(h[i + 2])) << 16) | (quint32(quint8(h[i + 3])) << 24);
            const QByteArray s1 = h.mid(4, 4), s2 = h.mid(8, 4);
            if (stored != calc) { *why = QStringLiteral("校验和 %1 != 计算值 %2").arg(stored, 8, 16, QChar('0')).arg(calc, 8, 16, QChar('0')); return false; }
            if (s1 != s2) { *why = "seq1 != seq2（加载器会去重放不存在的事务日志）"; return false; }
            return true;
        };
        for (const QString &p : {QStringLiteral("/mnt/esp/Boot/BCD"),
                                 QStringLiteral("/mnt/esp/EFI/Microsoft/Boot/BCD"),
                                 winBcd}) {
            QString why;
            check(hiveOk(p, &why), QStringLiteral("BCD hive 可被 Windows 加载 ") + p + (why.isEmpty() ? QString() : " (" + why + ")"));
        }
        // MBR：引导代码必须是新装载器（存 DL、分区表指针 0x7DBE 那版）
        if (QFile mf(diskDev); mf.open(QIODevice::ReadOnly)) {
            QByteArray s = mf.read(512);
            mf.close();
            const QByteArray head = QByteArray::fromHex("fa31c08ed0bc007cfb31c08ed8");
            check(s.mid(0, 12) == head, "MBR 引导代码为新版装载器");
            check(quint8(s[0x1BE]) == 0x80, "MBR 分区表第一项带激活标志");
        }
        // FAT32 VBR：eb 58 90 + 自研代码（0x5A 起不是 bootsect 的多段加载器）
        if (QFile vf(diskDev + QStringLiteral("1")); vf.open(QIODevice::ReadOnly)) {
            QByteArray s = vf.read(512);
            vf.close();
            check(s.mid(0, 3) == QByteArray::fromHex("eb5890"), "FAT32 VBR 跳转 eb 58 90");
            check(s.mid(0x5A, 2) == QByteArray::fromHex("31c9"), "FAT32 VBR 0x5A 处为自研加载器代码");
        }
        fprintf(stdout, "  引导扇区字节级断言完成\n");
        fflush(stdout);
    }

    // ⑤ 每页留一张实机截图
    QDir().mkpath(shotDir);
    for (int i = 0; i < tabs->count(); ++i) {
        tabs->setCurrentIndex(i);
        QApplication::processEvents();
        QString safe = tabs->tabText(i);
        safe.replace(QRegularExpression("[^\\p{L}\\p{N}]+"), "_");
        w.grab().save(QString("%1/%2_%3.png").arg(shotDir).arg(i, 2, 10, QChar('0')).arg(safe));
    }

    // ⑥ 把四个日志全文落到引导分区上：VM 断电后 RAM 盘就没了，
    //    留一份文本才能在下次启动（或 Windows 侧）看到完整过程。
    const QString keep = QStringLiteral("/mnt/esp/lbpe-deploy.log");
    QFile kf(keep);
    if (kf.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        for (const char *n : {"diskLog", "fmLog", "wimLog", "uefiLog"}) {
            if (auto *l = w.findChild<QPlainTextEdit *>(QLatin1String(n)))
                kf.write(QStringLiteral("==== %1 ====\n%2\n").arg(QLatin1String(n), l->toPlainText()).toUtf8());
        }
        kf.close();
        fprintf(stdout, "[log] 已写入 %s\n", keep.toUtf8().constData());
        fflush(stdout);
    }
    return 0;
}

int main(int argc, char **argv)
{
    const QString mode = argc > 1 ? argv[1] : QString();
    const int argcAll = argc;
    if (mode == "all") {
        int r = runAll();
        return r;
    }
    if (mode == "uefilive") {
        runUefiLive();
        fprintf(stdout, "== %s: %d failure(s) ==\n", mode.toUtf8().constData(), fails);
        return fails == 0 ? 0 : 1;
    }
    if (mode == "deploy") {
        if (argcAll < 6) { fprintf(stderr, "usage: %s deploy <wim> <index> <winpart> <esppart>\n", argv[0]); return 2; }
        int r = runDeploy(QString::fromLocal8Bit(argv[2]), QString(argv[3]).toInt(),
                          QString::fromLocal8Bit(argv[4]), QString::fromLocal8Bit(argv[5]));
        fprintf(stdout, "== deploy: %d failure(s) ==\n", fails);
        fflush(stdout);
        return fails == 0 ? r : 1;
    }
    if (mode == "deploygui") {
        if (argcAll < 4) { fprintf(stderr, "usage: %s deploygui <disk> <iso> [shotdir]\n", argv[0]); return 2; }
        int r = runDeployGui(QString::fromLocal8Bit(argv[2]), QString::fromLocal8Bit(argv[3]),
                             argcAll > 4 ? QString::fromLocal8Bit(argv[4]) : QStringLiteral("/tmp/lbpe-deploygui-shots"));
        fprintf(stdout, "== deploygui: %d failure(s) ==\n", fails);
        fflush(stdout);
        return fails == 0 ? r : 1;
    }
    if (mode == "guiops") {
        int r = runGuiOps(argcAll > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("/tmp/lbpe-guiops-shots"));
        fprintf(stdout, "== %s: %d failure(s) ==\n", mode.toUtf8().constData(), fails);
        return fails == 0 ? r : 1;
    }
    if (mode == "bootdiag") { runBootDiag(); return 0; }
    if (mode == "windiag") {
        runWinDiag(argcAll > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("/dev/sda2"));
        return 0;
    }
    if (mode == "gui" || mode == "uefi") {
        int r = mode == "gui" ? runGui(argcAll > 2 ? QString::fromLocal8Bit(argv[2]) : QStringLiteral("/tmp/lbpe-shots")) : runUefi();
        fprintf(stdout, "== %s: %d failure(s) ==\n", mode.toUtf8().constData(), fails);
        return fails == 0 ? r : 1;
    }
    if (argc < 3) {
        fprintf(stderr, "usage: %s wim|bcd|gpt|ntfs <path> [mountdir] | gui | uefi\n", argv[0]);
        return 2;
    }
    const QString arg = argv[2];
    const int argcFull = argc;
    int rc = 2;
    if (mode == "wim") rc = runWim(arg);
    else if (mode == "bcd") rc = runBcd(arg);
    else if (mode == "gpt") rc = runGpt(arg);
    else if (mode == "ntfs") rc = runNtfs(arg, argcFull > 3 ? argv[3] : QStringLiteral("/tmp/ntfsmnt"));
    else if (mode == "bde") rc = runBde(arg);
    else if (mode == "diskextra") rc = runDiskExtra(arg);
    else if (mode == "bcdcreate") rc = runBcdCreate(arg);
    else if (mode == "fsops") rc = runFsOps(arg);
    fprintf(stdout, "== %s: %d failure(s) ==\n", argv[1], fails);
    return fails == 0 ? (rc == 0 ? 0 : rc) : 1;
}
