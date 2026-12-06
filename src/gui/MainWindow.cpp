#include "MainWindow.h"
#include "Backend.h"
#include <QApplication>
#include <hivex.h>

#include <QTabWidget>
#include <QWidget>
#include <QInputDialog>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFormLayout>
#include <QGridLayout>
#include <QLabel>
#include <QPushButton>
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QSpinBox>
#include <QComboBox>
#include <QCheckBox>
#include <QTreeView>
#include <QFileSystemModel>
#include <QDialog>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QMessageBox>
#include <QInputDialog>
#include <QFont>
#include <QRegularExpression>
#include <QFile>
#include <QFileInfo>
#include <QTextStream>
#include <QDir>
#include <QtConcurrent>
#include <QMetaObject>
#include <QScrollArea>
#include <QGroupBox>
#include <QTableWidget>
#include <QHeaderView>
#include <QProgressBar>
#include <QStatusBar>
#include <QShortcut>
#include <QKeySequence>
#include <QStyleFactory>
#include <QTimer>

// ---------------------------------------------------------------------------
// 可用性约定：
//  - 每页 = 标题 + 一句说明 + 若干 QGroupBox 分区；输入一律带标签/占位/tooltip。
//  - 列表用表格（磁盘 / UEFI 启动项），不再把结构数据糊进日志。
//  - 危险操作红色按钮 + 明确后果的确认框（默认 No）。
//  - 异步操作带忙进度条并禁用触发按钮；结果进等宽日志 + 状态栏。
//  - 小屏整页可滚动；Ctrl+1..8 切页。
// ---------------------------------------------------------------------------

// QFileSystemModel 的表头固定是英文（Name/Size/Type/Date Modified），与界面其余中文不一致，
// 用一层薄子类把表头换成中文；其余行为全部沿用父类。
class FmModel : public QFileSystemModel
{
public:
    using QFileSystemModel::QFileSystemModel;
    QVariant headerData(int section, Qt::Orientation o, int role) const override
    {
        if (o == Qt::Horizontal && role == Qt::DisplayRole) {
            switch (section) {
            case 0: return QStringLiteral("名称");
            case 1: return QStringLiteral("大小");
            case 2: return QStringLiteral("类型");
            case 3: return QStringLiteral("修改时间");
            }
        }
        return QFileSystemModel::headerData(section, o, role);
    }
};

static QFont titleFont()
{
    QFont f; f.setPointSize(f.pointSize() + 2); f.setBold(true); return f;
}

static QFont monoFont()
{
    QFont f(QStringLiteral("DejaVu Sans Mono"));
    f.setStyleHint(QFont::Monospace);
    f.setPointSize(qMax(10, QFont().pointSize() - 1));
    return f;
}

static QPlainTextEdit *makeLog()
{
    auto *l = new QPlainTextEdit;
    l->setReadOnly(true);
    l->setMaximumBlockCount(5000);
    l->setFont(monoFont());
    l->setPlaceholderText(QStringLiteral("操作日志"));
    l->setMinimumHeight(110);
    return l;
}

static void post(QPlainTextEdit *log, const QString &s)
{
    QMetaObject::invokeMethod(log, [log, s]() { log->appendPlainText(s); }, Qt::QueuedConnection);
}

// 异步执行后端操作：忙进度 + 禁用按钮 + 状态栏提示。
static void async(QPlainTextEdit *log, std::function<QString()> fn,
                  QProgressBar *bar = nullptr, QPushButton *btn = nullptr)
{
    post(log, QStringLiteral("… 执行中"));
    if (bar) { bar->setRange(0, 0); bar->show(); }
    if (btn) btn->setEnabled(false);
    QtConcurrent::run([log, fn, bar, btn]() {
        QString r = fn();
        QMetaObject::invokeMethod(log, [log, r, bar, btn]() {
            log->appendPlainText(r);
            if (bar) { bar->setRange(0, 1); bar->setValue(0); bar->hide(); }
            if (btn) btn->setEnabled(true);
            if (auto *sb = qApp->activeWindow() ? qApp->activeWindow()->findChild<QStatusBar *>() : nullptr)
                sb->showMessage(r.left(120), 8000);
        }, Qt::QueuedConnection);
    });
}

static QPushButton *dangerBtn(const QString &text, const QString &tip)
{
    auto *b = new QPushButton(text);
    b->setObjectName(QStringLiteral("danger"));
    b->setToolTip(tip);
    b->setMinimumHeight(34);
    return b;
}

static QPushButton *actBtn(const QString &text, const QString &tip)
{
    auto *b = new QPushButton(text);
    b->setToolTip(tip);
    b->setMinimumHeight(34);
    return b;
}

static bool confirm(QWidget *parent, const QString &title, const QString &text)
{
    QMessageBox mb(QMessageBox::Warning, title, text,
                   QMessageBox::Yes | QMessageBox::No, parent);
    mb.setDefaultButton(QMessageBox::No);
    mb.button(QMessageBox::Yes)->setText(QStringLiteral("确认执行"));
    mb.button(QMessageBox::No)->setText(QStringLiteral("取消"));
    return mb.exec() == QMessageBox::Yes;
}

static QWidget *pageHeader(const QString &title, const QString &desc)
{
    auto *w = new QWidget;
    auto *l = new QVBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    auto *h = new QLabel(title); h->setFont(titleFont());
    auto *d = new QLabel(desc); d->setWordWrap(true);
    d->setStyleSheet(QStringLiteral("color:#555;"));
    l->addWidget(h); l->addWidget(d);
    return w;
}

static QScrollArea *wrapPage(QWidget *inner)
{
    auto *sa = new QScrollArea;
    sa->setWidgetResizable(true);
    sa->setFrameShape(QFrame::NoFrame);
    sa->setWidget(inner);
    return sa;
}

// 薄子类：把 layout() 的静态返回类型收窄为 QVBoxLayout*，便于 ->layout()->addLayout/addWidget。
class GroupBox : public QGroupBox
{
public:
    explicit GroupBox(const QString &title) : QGroupBox(title), m_box(new QVBoxLayout(this))
    {
        m_box->setSpacing(8);
    }
    QVBoxLayout *layout() const { return m_box; }
private:
    QVBoxLayout *m_box;
};

static GroupBox *group(const QString &title)
{
    return new GroupBox(title);
}

static QString humanSize(quint64 bytes)
{
    const char *u[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double v = double(bytes); int i = 0;
    while (v >= 1024 && i < 4) { v /= 1024; i++; }
    return QString("%1 %2").arg(v, 0, 'f', i ? 1 : 0).arg(QLatin1String(u[i]));
}

MainWindow::MainWindow(QWidget *parent) : QMainWindow(parent)
{
    QApplication::setStyle(QStyleFactory::create(QStringLiteral("Fusion")));
    setStyleSheet(QStringLiteral(
        "QGroupBox{font-weight:bold;border:1px solid #bbb;border-radius:6px;margin-top:12px;padding:8px;}"
        "QGroupBox::title{subcontrol-origin:margin;left:10px;padding:0 4px;}"
        "QPushButton{padding:6px 14px;}"
        "QPushButton#danger{background:#c0392b;color:white;font-weight:bold;}"
        "QPushButton#danger:hover{background:#e74c3c;}"
        "QPushButton:disabled{color:#999;}"
        "QLineEdit,QComboBox,QSpinBox,QPlainTextEdit{padding:4px;}"
        "QTableWidget{gridline-color:#ddd;}"
        "QHeaderView::section{background:#eee;padding:4px;border:none;font-weight:bold;}"
        "QTabBar::tab{padding:8px 16px;}"
        "QStatusBar{color:#333;}"));
    setWindowTitle(QStringLiteral("linuxbasepeforwin — Windows 磁盘维护 (Live RAM)"));
    resize(1180, 780);

    m_tabs = new QTabWidget(this);
    m_tabs->setDocumentMode(true);
    m_tabs->addTab(wrapPage(buildWimPage()), QStringLiteral("WIM 备份/还原"));
    m_tabs->addTab(wrapPage(buildFileManagerPage()), QStringLiteral("文件管理器"));
    m_tabs->addTab(wrapPage(buildDiskPage()), QStringLiteral("磁盘管理"));
    m_tabs->addTab(wrapPage(buildBcdPage()), QStringLiteral("BCD 引导"));
    m_tabs->addTab(wrapPage(buildUefiPage()), QStringLiteral("UEFI 启动项"));
    m_tabs->addTab(wrapPage(buildBitLockerPage()), QStringLiteral("BitLocker 解密"));
    m_tabs->addTab(wrapPage(buildPowerPage()), QStringLiteral("电源"));
    m_tabs->addTab(wrapPage(buildAboutPage()), QStringLiteral("关于"));
    setCentralWidget(m_tabs);

    for (int i = 0; i < 8; ++i) {
        auto *sc = new QShortcut(QKeySequence(QString("Ctrl+%1").arg(i + 1)), this);
        connect(sc, &QShortcut::activated, this, [this, i]() { m_tabs->setCurrentIndex(i); });
    }
    statusBar()->showMessage(QStringLiteral("就绪  ·  Ctrl+1..8 切换页  ·  红色按钮为危险操作，需二次确认"));
}

QWidget *MainWindow::buildWimPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("WIM 备份 / 还原"),
        QStringLiteral("libwim 原生捕获/应用。备份把目录打包成 .wim；还原把 .wim 的某个索引展开到目标目录（会覆盖同名文件）。")));

    auto *src = new QLineEdit(QStringLiteral("/mnt/win"));
    src->setObjectName(QStringLiteral("wimSrc"));
    src->setPlaceholderText(QStringLiteral("要备份的目录 / 已挂载的 Windows 分区"));
    auto *wim = new QLineEdit(QStringLiteral("/tmp/backup.wim"));
    wim->setObjectName(QStringLiteral("wimPath"));
    wim->setPlaceholderText(QStringLiteral("输出的 .wim 文件路径"));
    auto *ex = new QPlainTextEdit;
    ex->setPlaceholderText(QStringLiteral("排除列表，每行一个路径模式（可选）"));
    ex->setMaximumHeight(70); ex->setTabChangesFocus(true);
    auto *cap = actBtn(QStringLiteral("开始备份 (Capture)"), QStringLiteral("把源目录捕获为 WIM"));
    cap->setObjectName(QStringLiteral("wimCapture"));
    auto *srcBrowse = actBtn(QStringLiteral("浏览…"), QStringLiteral("选择源目录"));
    auto *wimBrowse = actBtn(QStringLiteral("保存到…"), QStringLiteral("选择 WIM 保存位置"));

    auto *gCap = group(QStringLiteral("① 备份（捕获）"));
    auto *fc = new QFormLayout;
    auto *r1 = new QHBoxLayout; r1->addWidget(src, 1); r1->addWidget(srcBrowse);
    auto *r2 = new QHBoxLayout; r2->addWidget(wim, 1); r2->addWidget(wimBrowse);
    fc->addRow(QStringLiteral("源目录"), r1);
    fc->addRow(QStringLiteral("WIM 文件"), r2);
    fc->addRow(QStringLiteral("排除列表"), ex);
    auto *capRow = new QHBoxLayout; capRow->addStretch(); capRow->addWidget(cap);
    fc->addRow(capRow);
    gCap->layout()->addLayout(fc);

    auto *idx = new QSpinBox; idx->setObjectName(QStringLiteral("wimIdx")); idx->setMinimum(1); idx->setToolTip(QStringLiteral("WIM 内镜像索引，从 1 开始"));
    auto *dest = new QLineEdit(QStringLiteral("/mnt/win"));
    dest->setObjectName(QStringLiteral("wimDest"));
    dest->setPlaceholderText(QStringLiteral("还原目标目录"));
    auto *destBrowse = actBtn(QStringLiteral("浏览…"), QStringLiteral("选择还原目标"));
    auto *app = actBtn(QStringLiteral("开始还原 (Apply)"), QStringLiteral("把 WIM 索引展开到目标目录"));
    app->setObjectName(QStringLiteral("wimApply"));
    auto *gApp = group(QStringLiteral("② 还原（应用）"));
    auto *fa = new QFormLayout;
    auto *r3 = new QHBoxLayout; r3->addWidget(dest, 1); r3->addWidget(destBrowse);
    fa->addRow(QStringLiteral("目标目录"), r3);
    fa->addRow(QStringLiteral("镜像索引"), idx);
    auto *isoDev = new QLineEdit(QStringLiteral("/dev/sr1")); isoDev->setObjectName(QStringLiteral("wimIsoDev"));
    auto *isoDir = new QLineEdit(QStringLiteral("/mnt/ltsb")); isoDir->setObjectName(QStringLiteral("wimIsoDir"));
    auto *isoMnt = actBtn(QStringLiteral("挂载 ISO"), QStringLiteral("把源 ISO（UDF/ISO9660）挂到目录，直接用里面的 WIM/ESD"));
    isoMnt->setObjectName(QStringLiteral("wimIsoMount"));
    auto *isoRow = new QHBoxLayout; isoRow->addWidget(isoDev, 1); isoRow->addWidget(isoDir, 1); isoRow->addWidget(isoMnt);
    fa->addRow(QStringLiteral("源 ISO"), isoRow);
    auto *skipBtn = actBtn(QStringLiteral("标记安装完成"),
                           QStringLiteral("把已展开镜像的 SYSTEM\\Setup 改成安装完成，跳过 specialize\n"
                                          "（封装版 ESD/WIM 在新硬件上常死在 Sysprep_Specialize_Bcd 0xC000000F）"));
    skipBtn->setObjectName(QStringLiteral("wimSkipSetup"));
    auto *provBtn = actBtn(QStringLiteral("预置账户"),
                           QStringLiteral("给已展开的封装镜像预置首次启动账户：\n"
                                          "Windows 第一次启动时由 winlogon 以 SYSTEM 建本地管理员并重启，\n"
                                          "第二次启动直接停在登录界面用该账户进桌面（跳过会失败的 specialize）"));
    provBtn->setObjectName(QStringLiteral("wimProvision"));
    auto *admBtn = actBtn(QStringLiteral("启用管理员"),
                          QStringLiteral("离线启用内置 Administrator（可设空密码），\n"
                                         "配合“标记安装完成”用于封装/精简镜像，首次启动就能登录桌面"));
    admBtn->setObjectName(QStringLiteral("wimSamAdmin"));
    auto *appRow = new QHBoxLayout; appRow->addStretch(); appRow->addWidget(admBtn); appRow->addWidget(provBtn); appRow->addWidget(skipBtn); appRow->addWidget(app);
    fa->addRow(appRow);
    gApp->layout()->addLayout(fa);

    auto *cols = new QHBoxLayout; cols->addWidget(gCap, 1); cols->addWidget(gApp, 1);
    lay->addLayout(cols);

    auto *bar = new QProgressBar; bar->hide(); bar->setTextVisible(false); bar->setMaximumHeight(6);
    auto *log = makeLog(); log->setObjectName(QStringLiteral("wimLog"));
    lay->addWidget(bar); lay->addWidget(log, 1);

    connect(srcBrowse, &QPushButton::clicked, page, [=]() {
        QString d = QFileDialog::getExistingDirectory(page, QStringLiteral("选择源目录"), src->text());
        if (!d.isEmpty()) src->setText(d);
    });
    connect(wimBrowse, &QPushButton::clicked, page, [=]() {
        QString f = QFileDialog::getSaveFileName(page, QStringLiteral("保存 WIM"), wim->text(), QStringLiteral("WIM (*.wim)"));
        if (!f.isEmpty()) wim->setText(f);
    });
    connect(isoMnt, &QPushButton::clicked, page, [=]() {
        QString r = bk::isoMount(isoDev->text().trimmed(), isoDir->text().trimmed());
        post(log, r);
        const QString esd = isoDir->text().trimmed() + "/sources/install.esd";
        const QString wimF = isoDir->text().trimmed() + "/sources/install.wim";
        if (r.startsWith(QStringLiteral("mounted"))) {
            if (QFile::exists(esd)) { wim->setText(esd); post(log, QStringLiteral("WIM 源已指向 ") + esd); }
            else if (QFile::exists(wimF)) { wim->setText(wimF); post(log, QStringLiteral("WIM 源已指向 ") + wimF); }
        }
    });
    connect(destBrowse, &QPushButton::clicked, page, [=]() {
        QString d = QFileDialog::getExistingDirectory(page, QStringLiteral("选择还原目标"), dest->text());
        if (!d.isEmpty()) dest->setText(d);
    });
    connect(cap, &QPushButton::clicked, page, [=]() {
        QString s = src->text().trimmed(), w = wim->text().trimmed();
        if (s.isEmpty() || w.isEmpty()) { post(log, QStringLiteral("源目录和 WIM 路径不能为空")); return; }
        if (!QDir(s).exists()) { post(log, QStringLiteral("源目录不存在: ") + s); return; }
        QString cfg;
        if (!ex->toPlainText().trimmed().isEmpty()) {
            cfg = "/tmp/wim-exclude.cfg";
            QFile f(cfg); f.open(QIODevice::WriteOnly | QIODevice::Text);
            QTextStream ts(&f); ts << "[ExclusionList]\n" << ex->toPlainText() << "\n[ExclusionException]\n"; f.close();
        }
        async(log, [=]() { return bk::wimCapture(s, w, cfg, [log](const QString &m) { post(log, m); }); }, bar, cap);
    });
    connect(admBtn, &QPushButton::clicked, page, [=]() {
        const QString d = dest->text().trimmed();
        if (!QFile::exists(d + QStringLiteral("/Windows/System32/config/SAM")))
            { post(log, QStringLiteral("找不到离线 SAM（先把镜像还原到目标目录）")); return; }
        bool ok = false;
        const QString pass = QInputDialog::getText(page, QStringLiteral("启用内置管理员"),
                                                   QStringLiteral("新密码（留空＝空密码）："),
                                                   QLineEdit::Normal, QString(), &ok);
        if (!ok) return;
        post(log, bk::samEnableBuiltinAdmin(d, pass));
    });
    connect(provBtn, &QPushButton::clicked, page, [=]() {
        const QString d = dest->text().trimmed();
        if (!QFile::exists(d + QStringLiteral("/Windows/System32/config/SYSTEM")))
            { post(log, QStringLiteral("找不到离线 SYSTEM（先把镜像还原到目标目录）")); return; }
        bool ok = false;
        const QString user = QInputDialog::getText(page, QStringLiteral("预置账户"), QStringLiteral("用户名："),
                                                   QLineEdit::Normal, QStringLiteral("lbpe"), &ok);
        if (!ok || user.trimmed().isEmpty()) return;
        const QString pass = QInputDialog::getText(page, QStringLiteral("预置账户"), QStringLiteral("密码："),
                                                   QLineEdit::Normal, QStringLiteral("lbpe123"), &ok);
        if (!ok) return;
        if (!confirm(page, QStringLiteral("预置首次启动账户"),
                     QStringLiteral("将写入 %1：首次启动由 SYSTEM 建账户 %2，然后自动重启进登录界面。\n"
                                    "（这条路径跳过 specialize，适合封装/精简镜像）继续？").arg(d, user))) return;
        post(log, bk::provisionFirstBootAccount(d, user, pass));
    });
    connect(skipBtn, &QPushButton::clicked, page, [=]() {
        const QString d = dest->text().trimmed();
        const QString hive = d + QStringLiteral("/Windows/System32/config/SYSTEM");
        if (!QFile::exists(hive)) { post(log, QStringLiteral("找不到离线 SYSTEM: ") + hive + QStringLiteral("（先把镜像还原到目标目录）")); return; }
        if (!confirm(page, QStringLiteral("标记安装完成"),
                     QStringLiteral("将把 %1 的 Setup 键改成 SetupType=0/SystemSetupInProgress=0，\n"
                                    "Windows 首次启动不再跑 specialize，直接进 OOBE。继续？").arg(hive))) return;
        const QString r = bk::registrySkipSetup(hive, true);
        post(log, r);
    });
    connect(app, &QPushButton::clicked, page, [=]() {
        QString w = wim->text().trimmed(), d = dest->text().trimmed(); int i = idx->value();
        if (w.isEmpty() || d.isEmpty()) { post(log, QStringLiteral("WIM 路径和目标目录不能为空")); return; }
        if (!QFile::exists(w)) { post(log, QStringLiteral("WIM 文件不存在: ") + w); return; }
        if (!confirm(page, QStringLiteral("还原 WIM"),
                     QStringLiteral("将把 %1 的索引 %2 展开到 %3，同名文件会被覆盖。继续？").arg(w).arg(i).arg(d))) return;
        async(log, [=]() { return bk::wimApply(w, i, d, [log](const QString &m) { post(log, m); }); }, bar, app);
    });
    return page;
}

QWidget *MainWindow::buildFileManagerPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("文件管理器"),
        QStringLiteral("原生 mount(2)/xattr 读写 NTFS。先挂载分区，再浏览/新建/改名/删除/改属性与 ACL。")));

    auto *dev = new QComboBox; dev->setEditable(true); dev->setObjectName(QStringLiteral("fmDevice"));
    for (const QString &d : bk::blockDevices()) dev->addItem(d);
    dev->setToolTip(QStringLiteral("分区设备，如 /dev/sda3"));
    auto *dir = new QLineEdit(QStringLiteral("/mnt/win")); dir->setObjectName(QStringLiteral("fmMountPoint"));
    dir->setToolTip(QStringLiteral("挂载点目录"));
    auto *mnt = actBtn(QStringLiteral("挂载"), QStringLiteral("mount(2) 挂载 NTFS 到挂载点"));
    mnt->setObjectName(QStringLiteral("fmMount"));
    auto *umnt = actBtn(QStringLiteral("卸载"), QStringLiteral("卸载挂载点"));
    auto *rwb = actBtn(QStringLiteral("改回可写"), QStringLiteral("MS_REMOUNT：内核把卷降级为只读后恢复写权限"));
    rwb->setObjectName(QStringLiteral("fmRw"));
    auto *mrow = new QHBoxLayout;
    mrow->addWidget(new QLabel(QStringLiteral("分区"))); mrow->addWidget(dev, 1);
    mrow->addWidget(new QLabel(QStringLiteral("挂载点"))); mrow->addWidget(dir, 1);
    mrow->addWidget(mnt); mrow->addWidget(umnt); mrow->addWidget(rwb);
    auto *gMnt = group(QStringLiteral("挂载"));
    gMnt->layout()->addLayout(mrow);
    lay->addWidget(gMnt);

    auto *model = new FmModel; model->setRootPath(QStringLiteral("/mnt"));
    model->setNameFilters({QStringLiteral("*")});
    model->setNameFilterDisables(false);
    auto *tree = new QTreeView; tree->setObjectName(QStringLiteral("fmTree"));
    tree->setModel(model); tree->setRootIndex(model->index(QStringLiteral("/mnt")));
    tree->setSortingEnabled(true);
    tree->sortByColumn(0, Qt::AscendingOrder);
    tree->setAlternatingRowColors(true);
    tree->setSelectionMode(QAbstractItemView::SingleSelection);
    tree->header()->setSectionResizeMode(0, QHeaderView::Stretch);
    auto *pathBar = new QLineEdit; pathBar->setObjectName(QStringLiteral("fmPathBar"));
    pathBar->setReadOnly(true); pathBar->setText(QStringLiteral("/mnt"));
    auto *up = actBtn(QStringLiteral("上级"), QStringLiteral("回到上一级目录"));
    auto *refresh = actBtn(QStringLiteral("刷新"), QStringLiteral("重新读取目录"));
    auto *prow = new QHBoxLayout; prow->addWidget(new QLabel(QStringLiteral("当前"))); prow->addWidget(pathBar, 1); prow->addWidget(up); prow->addWidget(refresh);
    auto *selInfo = new QLabel(QStringLiteral("未选择 · 目录为空说明尚未挂载 NTFS 分区，先在上方“挂载”区选分区挂载")); selInfo->setStyleSheet(QStringLiteral("color:#555;"));
    auto *gBrowse = group(QStringLiteral("浏览"));
    gBrowse->layout()->addLayout(prow);
    gBrowse->layout()->addWidget(tree, 1);
    gBrowse->layout()->addWidget(selInfo);
    lay->addWidget(gBrowse, 1);

    auto *newDir = actBtn(QStringLiteral("新建文件夹"), QStringLiteral("在当前目录新建文件夹"));
    newDir->setObjectName(QStringLiteral("fmNewDir"));
    auto *newFile = actBtn(QStringLiteral("新建文件"), QStringLiteral("在当前目录新建空文件"));
    newFile->setObjectName(QStringLiteral("fmNewFile"));
    auto *ren = actBtn(QStringLiteral("重命名"), QStringLiteral("重命名选中项"));
    auto *attr = actBtn(QStringLiteral("DOS 属性"), QStringLiteral("只读/隐藏/系统/存档"));
    auto *acl = actBtn(QStringLiteral("ACL"), QStringLiteral("Windows 安全描述符"));
    auto *del = dangerBtn(QStringLiteral("删除"), QStringLiteral("删除选中项（目录递归），不可恢复"));
    del->setObjectName(QStringLiteral("fmDelete"));
    auto *brow = new QHBoxLayout;
    brow->addWidget(newDir); brow->addWidget(newFile); brow->addWidget(ren);
    brow->addWidget(attr); brow->addWidget(acl); brow->addStretch(); brow->addWidget(del);
    auto *gAct = group(QStringLiteral("操作"));
    gAct->layout()->addLayout(brow);
    lay->addWidget(gAct);

    auto *fmlog = makeLog(); fmlog->setObjectName(QStringLiteral("fmLog")); fmlog->setMaximumHeight(120);
    lay->addWidget(fmlog);

    auto gotoPath = [=](const QString &p) {
        model->setRootPath(p); tree->setRootIndex(model->index(p)); pathBar->setText(p);
    };
    connect(mnt, &QPushButton::clicked, page, [=]() {
        QString d = dev->currentText(), t = dir->text();
        QDir().mkpath(t);
        gotoPath(t);
        async(fmlog, [=]() { return bk::fsMount(d, t); });
    });
    connect(umnt, &QPushButton::clicked, page, [=]() {
        QString t = dir->text();
        QString r = bk::fsUnmount(t);
        fmlog->appendPlainText(r);
        if (r.startsWith("unmounted")) gotoPath(QStringLiteral("/mnt"));
    });
    connect(rwb, &QPushButton::clicked, page, [=]() {
        QString t = dir->text();
        fmlog->appendPlainText(bk::fsRemountRw(t));
    });
    connect(tree, &QTreeView::doubleClicked, page, [=](const QModelIndex &ix) {
        if (model->isDir(ix)) gotoPath(model->filePath(ix));
    });
    connect(up, &QPushButton::clicked, page, [=]() {
        gotoPath(QFileInfo(pathBar->text()).dir().absolutePath());
    });
    connect(refresh, &QPushButton::clicked, page, [=]() { gotoPath(pathBar->text()); });
    connect(tree, &QTreeView::clicked, page, [=](const QModelIndex &ix) {
        QFileInfo fi(model->filePath(ix));
        selInfo->setText(QStringLiteral("%1  ·  %2  ·  %3")
            .arg(fi.fileName(), fi.isDir() ? QStringLiteral("目录") : humanSize(fi.size()),
                 fi.lastModified().toString(QStringLiteral("yyyy-MM-dd hh:mm"))));
    });
    auto selected = [=]() { return model->filePath(tree->currentIndex()); };
    auto curDir = [=]() {
        QString s = selected();
        if (!s.isEmpty() && QFileInfo(s).isDir()) return s;
        return pathBar->text();
    };
    connect(newDir, &QPushButton::clicked, page, [=]() {
        bool ok = false;
        QString n = QInputDialog::getText(page, QStringLiteral("新建文件夹"), QStringLiteral("名称"), QLineEdit::Normal, QString(), &ok);
        if (!ok || n.trimmed().isEmpty()) return;
        QString p = QDir(curDir()).filePath(n.trimmed());
        fmlog->appendPlainText(QDir().mkpath(p) ? "mkdir: " + p : "mkdir failed");
        gotoPath(pathBar->text());
    });
    connect(newFile, &QPushButton::clicked, page, [=]() {
        bool ok = false;
        QString n = QInputDialog::getText(page, QStringLiteral("新建文件"), QStringLiteral("名称"), QLineEdit::Normal, QString(), &ok);
        if (!ok || n.trimmed().isEmpty()) return;
        QString p = QDir(curDir()).filePath(n.trimmed());
        QFile f(p);
        fmlog->appendPlainText(f.open(QIODevice::WriteOnly) ? "created: " + p : "create failed");
        f.close();
        gotoPath(pathBar->text());
    });
    connect(attr, &QPushButton::clicked, page, [=]() {
        QString path = selected();
        if (path.isEmpty()) { QMessageBox::warning(page, QStringLiteral("提示"), QStringLiteral("先选择文件")); return; }
        quint32 v = bk::fsAttrGet(path).toUInt();
        QDialog d(page); d.setWindowTitle(QStringLiteral("DOS 属性"));
        auto *dl = new QVBoxLayout(&d);
        auto *ro = new QCheckBox(QStringLiteral("只读 (0x1)")); ro->setChecked(v & 1);
        auto *hi = new QCheckBox(QStringLiteral("隐藏 (0x2)")); hi->setChecked(v & 2);
        auto *sy = new QCheckBox(QStringLiteral("系统 (0x4)")); sy->setChecked(v & 4);
        auto *ar = new QCheckBox(QStringLiteral("存档 (0x20)")); ar->setChecked(v & 0x20);
        dl->addWidget(ro); dl->addWidget(hi); dl->addWidget(sy); dl->addWidget(ar);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel); dl->addWidget(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() == QDialog::Accepted) {
            quint32 nv = (ro->isChecked()?1:0)|(hi->isChecked()?2:0)|(sy->isChecked()?4:0)|(ar->isChecked()?0x20:0);
            fmlog->appendPlainText(bk::fsAttrSet(path, nv));
        }
    });
    connect(del, &QPushButton::clicked, page, [=]() {
        QString path = selected();
        if (path.isEmpty()) { QMessageBox::warning(page, QStringLiteral("提示"), QStringLiteral("先选择文件")); return; }
        if (!confirm(page, QStringLiteral("确认删除"), QStringLiteral("删除 %1（目录将递归删除），不可恢复。继续？").arg(path))) return;
        QFileInfo fi(path);
        bool ok = fi.isDir() ? QDir(path).removeRecursively() : QFile::remove(path);
        fmlog->appendPlainText(ok ? "deleted: " + path : "delete failed (只读/权限/NTFS 占用)");
        gotoPath(pathBar->text());
    });
    connect(ren, &QPushButton::clicked, page, [=]() {
        QString path = selected();
        if (path.isEmpty()) { QMessageBox::warning(page, QStringLiteral("提示"), QStringLiteral("先选择文件")); return; }
        bool ok = false;
        QString nn = QInputDialog::getText(page, QStringLiteral("重命名"), QStringLiteral("新名称"), QLineEdit::Normal, QFileInfo(path).fileName(), &ok);
        if (!ok || nn.trimmed().isEmpty()) return;
        QString target = QFileInfo(path).dir().filePath(nn.trimmed());
        fmlog->appendPlainText(QDir().rename(path, target) ? "renamed: " + target : "rename failed");
        gotoPath(pathBar->text());
    });
    connect(acl, &QPushButton::clicked, page, [=]() {
        QString path = selected();
        if (path.isEmpty()) { QMessageBox::warning(page, QStringLiteral("提示"), QStringLiteral("先选择文件")); return; }
        QString hex = bk::fsAclGet(path);
        QDialog d(page); d.setWindowTitle(QStringLiteral("Windows ACL (安全描述符 hex)"));
        auto *dl = new QVBoxLayout(&d);
        auto *te = new QPlainTextEdit(hex); te->setFont(monoFont()); dl->addWidget(te);
        auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel); dl->addWidget(bb);
        connect(bb, &QDialogButtonBox::accepted, &d, &QDialog::accept);
        connect(bb, &QDialogButtonBox::rejected, &d, &QDialog::reject);
        if (d.exec() == QDialog::Accepted)
            fmlog->appendPlainText(bk::fsAclSet(path, te->toPlainText().trimmed()));
    });
    return page;
}

QWidget *MainWindow::buildDiskPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("磁盘管理"),
        QStringLiteral("ioctl 原生：枚举 / 建 GPT 分区 / 擦除。擦除与重建分区表会销毁数据，务必确认目标设备。")));
    auto *bar = new QProgressBar; bar->hide(); bar->setTextVisible(false); bar->setMaximumHeight(6);
    auto *log = makeLog(); log->setObjectName(QStringLiteral("diskLog"));

    auto *table = new QTableWidget(0, 4); table->setObjectName(QStringLiteral("diskTable"));
    table->setHorizontalHeaderLabels({QStringLiteral("设备"), QStringLiteral("容量"), QStringLiteral("型号"), QStringLiteral("分区数")});
    table->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->setMinimumHeight(140);
    auto *refresh = actBtn(QStringLiteral("刷新磁盘列表"), QStringLiteral("重新枚举 /sys/block"));
    refresh->setObjectName(QStringLiteral("diskRefresh"));
    auto *gList = group(QStringLiteral("磁盘列表"));
    auto *lrow = new QHBoxLayout; lrow->addStretch(); lrow->addWidget(refresh);
    gList->layout()->addLayout(lrow);
    gList->layout()->addWidget(table);
    lay->addWidget(gList);

    auto fillTable = [=]() {
        table->setRowCount(0);
        for (const QString &dev : bk::blockDevices()) {
            QString name = QFileInfo(dev).fileName();
            quint64 sectors = 0;
            QFile sf(QStringLiteral("/sys/block/%1/size").arg(name));
            if (sf.open(QIODevice::ReadOnly)) sectors = QString::fromLatin1(sf.readAll()).trimmed().toULongLong();
            QString model;
            QFile mf(QStringLiteral("/sys/block/%1/device/model").arg(name));
            if (mf.open(QIODevice::ReadOnly)) model = QString::fromLatin1(mf.readAll()).trimmed();
            QDir pd(QStringLiteral("/sys/block/%1").arg(name));
            int np = 0;
            for (const QString &e : pd.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
                if (e.startsWith(name)) np++;
            int r = table->rowCount(); table->insertRow(r);
            table->setItem(r, 0, new QTableWidgetItem(dev));
            table->setItem(r, 1, new QTableWidgetItem(humanSize(sectors * 512)));
            table->setItem(r, 2, new QTableWidgetItem(model));
            table->setItem(r, 3, new QTableWidgetItem(QString::number(np)));
        }
    };
    connect(refresh, &QPushButton::clicked, page, [=]() { fillTable(); });
    fillTable();

    auto *pdisk = new QComboBox; pdisk->setEditable(true); pdisk->setObjectName(QStringLiteral("diskPartDev"));
    pdisk->addItem(QStringLiteral("— 选择磁盘 —"));
    for (const QString &d : bk::blockDevices()) pdisk->addItem(d);
    auto *pnum = new QSpinBox; pnum->setMinimum(1); pnum->setMaximum(128);
    auto *pstart = new QSpinBox; pstart->setMaximum(2000000000); pstart->setValue(2048);
    auto *pend = new QSpinBox; pend->setMaximum(2000000000); pend->setValue(2097151);
    auto *pbtn = dangerBtn(QStringLiteral("创建 GPT 分区"), QStringLiteral("覆盖分区表！仅在空盘或确认可销毁时使用"));
    pbtn->setObjectName(QStringLiteral("diskPartBtn"));
    auto *gPart = group(QStringLiteral("新建 GPT 分区（扇区精确）"));
    auto *fp = new QFormLayout;
    fp->addRow(QStringLiteral("目标磁盘"), pdisk);
    fp->addRow(QStringLiteral("分区号"), pnum);
    fp->addRow(QStringLiteral("起始扇区"), pstart);
    fp->addRow(QStringLiteral("结束扇区"), pend);
    auto *prow = new QHBoxLayout; prow->addStretch(); prow->addWidget(pbtn);
    fp->addRow(prow);
    gPart->layout()->addLayout(fp);
    lay->addWidget(gPart);
    connect(pbtn, &QPushButton::clicked, page, [=]() {
        QString d = pdisk->currentText(); int n = pnum->value(); quint64 s = pstart->value(), e = pend->value();
        if (d.startsWith(QStringLiteral("—")) || d.isEmpty()) { statusBar()->showMessage(QStringLiteral("先选择目标磁盘"), 5000); return; }
        if (e <= s) { statusBar()->showMessage(QStringLiteral("结束扇区必须大于起始扇区"), 5000); return; }
        if (!confirm(page, QStringLiteral("重建 GPT"),
              QStringLiteral("将在 %1 新建 GPT 并创建分区 %2（扇区 %3-%4）。现有分区表会被覆盖，数据丢失。继续？").arg(d).arg(n).arg(s).arg(e))) return;
        async(log, [=]() { return bk::diskPartition(d, n, s, e); }, bar, pbtn);
    });

    auto *mdev = new QComboBox; mdev->setEditable(true); mdev->setObjectName(QStringLiteral("diskMbrDev"));
    mdev->addItem(QStringLiteral("— 选择磁盘 —"));
    for (const QString &d : bk::blockDevices()) mdev->addItem(d);
    auto *mboot = new QSpinBox; mboot->setMinimum(16); mboot->setMaximum(2048); mboot->setValue(100);
    mboot->setSuffix(QStringLiteral(" MiB"));
    auto *mbtn = dangerBtn(QStringLiteral("建立 MBR 布局"), QStringLiteral("整盘改成 MBR：开头 FAT32 激活分区 + 其余 NTFS"));
    mbtn->setObjectName(QStringLiteral("diskMbrBtn"));
    auto *gMbr = group(QStringLiteral("MBR 布局（激活 FAT32 + NTFS，覆盖分区表）"));
    auto *fm = new QFormLayout;
    fm->addRow(QStringLiteral("目标磁盘"), mdev);
    fm->addRow(QStringLiteral("引导分区大小"), mboot);
    auto *mrow = new QHBoxLayout; mrow->addStretch(); mrow->addWidget(mbtn);
    fm->addRow(mrow);
    gMbr->layout()->addLayout(fm);
    lay->addWidget(gMbr);

    auto *fdev = new QComboBox; fdev->setEditable(true); fdev->setObjectName(QStringLiteral("diskFmtDev"));
    fdev->addItem(QStringLiteral("— 选择分区 —"));
    for (const QString &d : bk::blockDevices()) {
        QDir pd(QStringLiteral("/sys/block/%1").arg(QFileInfo(d).fileName()));
        for (const QString &e : pd.entryList(QDir::Dirs | QDir::NoDotAndDotDot))
            if (e.startsWith(QFileInfo(d).fileName())) fdev->addItem(QStringLiteral("/dev/") + e);
    }
    auto *fkind = new QComboBox; fkind->setObjectName(QStringLiteral("diskFmtKind"));
    fkind->addItem(QStringLiteral("fat32"), QStringLiteral("fat32"));
    fkind->addItem(QStringLiteral("ntfs"), QStringLiteral("ntfs"));
    auto *flabel = new QLineEdit(QStringLiteral("BOOT")); flabel->setObjectName(QStringLiteral("diskFmtLabel"));
    auto *fbtn = dangerBtn(QStringLiteral("格式化分区"), QStringLiteral("卷标可自定义；分区内数据全部销毁"));
    fbtn->setObjectName(QStringLiteral("diskFormatBtn"));
    auto *gFmt = group(QStringLiteral("格式化分区"));
    auto *ff = new QFormLayout;
    ff->addRow(QStringLiteral("分区"), fdev);
    ff->addRow(QStringLiteral("文件系统"), fkind);
    ff->addRow(QStringLiteral("卷标"), flabel);
    auto *frow2 = new QHBoxLayout; frow2->addStretch(); frow2->addWidget(fbtn);
    ff->addRow(frow2);
    gFmt->layout()->addLayout(ff);
    lay->addWidget(gFmt);

    connect(mbtn, &QPushButton::clicked, page, [=]() {
        QString d = mdev->currentText();
        if (d.startsWith(QStringLiteral("—")) || d.isEmpty()) { statusBar()->showMessage(QStringLiteral("先选择目标磁盘"), 5000); return; }
        if (!confirm(page, QStringLiteral("建立 MBR 布局"),
              QStringLiteral("将在 %1 写入 MBR：开头 %2MiB FAT32 激活分区 + 其余 NTFS。现有分区表与数据会被覆盖。继续？")
                  .arg(d).arg(mboot->value()))) return;
        async(log, [=]() { return bk::diskLayoutMbr(d, mboot->value()); }, bar, mbtn);
    });
    connect(fbtn, &QPushButton::clicked, page, [=]() {
        QString d = fdev->currentText(), k = fkind->currentText(), l = flabel->text().trimmed();
        if (d.startsWith(QStringLiteral("—")) || d.isEmpty()) { statusBar()->showMessage(QStringLiteral("先选择分区"), 5000); return; }
        if (!confirm(page, QStringLiteral("格式化分区"),
              QStringLiteral("将把 %1 格式化为 %2（卷标 %3），分区内数据全部丢失。继续？").arg(d, k, l))) return;
        async(log, [=]() { return bk::fsFormat(d, k, l); }, bar, fbtn);
    });

    auto *edev = new QComboBox; edev->setEditable(true); edev->setObjectName(QStringLiteral("diskEraseDev"));
    edev->addItem(QStringLiteral("— 选择擦除目标 —"));
    for (const QString &d : bk::blockDevices()) edev->addItem(d);
    auto *emethod = new QComboBox; edev->setToolTip(QStringLiteral("整盘擦除目标"));
    emethod->addItems({QStringLiteral("HDD 填零 (BLKZEROOUT)"), QStringLiteral("SSD TRIM (BLKDISCARD)"),
                       QStringLiteral("NVMe block-erase"), QStringLiteral("NVMe crypto-erase")});
    auto *ebtn = dangerBtn(QStringLiteral("执行擦除"), QStringLiteral("整盘数据不可恢复"));
    ebtn->setObjectName(QStringLiteral("diskEraseBtn"));
    auto *gErase = group(QStringLiteral("整盘擦除"));
    auto *fe = new QFormLayout;
    fe->addRow(QStringLiteral("目标设备"), edev);
    fe->addRow(QStringLiteral("方式"), emethod);
    auto *erow = new QHBoxLayout; erow->addStretch(); erow->addWidget(ebtn);
    fe->addRow(erow);
    gErase->layout()->addLayout(fe);
    lay->addWidget(gErase);
    lay->addWidget(bar); lay->addWidget(log, 1);
    connect(ebtn, &QPushButton::clicked, page, [=]() {
        QString d = edev->currentText();
        if (d.startsWith(QStringLiteral("—")) || d.isEmpty()) { statusBar()->showMessage(QStringLiteral("先选择擦除目标设备"), 5000); return; }
        if (!confirm(page, QStringLiteral("危险：整盘擦除"),
              QStringLiteral("将擦除 %1（%2），全部数据不可恢复。继续？").arg(d, emethod->currentText()))) return;
        int m = emethod->currentIndex();
        async(log, [=]() {
            switch (m) {
            case 0: return bk::diskZero(d);
            case 1: return bk::diskTrim(d);
            case 2: return bk::nvmeSanitize(d, 2);
            default: return bk::nvmeSanitize(d, 4);
            }
        }, bar, ebtn);
    });
    return page;
}

QWidget *MainWindow::buildBcdPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("Windows BCD 引导"),
        QStringLiteral("libhivex 原生读写 hive。先定位 BCD 文件，列出对象/元素后可编辑；创建仅在已有 hive 上补骨架。")));

    auto *file = new QLineEdit(QStringLiteral("/mnt/win/Windows/System32/config/BCD"));
    file->setObjectName(QStringLiteral("bcdFile"));
    file->setPlaceholderText(QStringLiteral("BCD 文件路径"));
    auto *browseBtn = actBtn(QStringLiteral("浏览…"), QStringLiteral("选择 BCD 文件"));
    auto *findBtn = actBtn(QStringLiteral("自动查找"), QStringLiteral("在常见位置搜索 BCD"));
    auto *gFile = group(QStringLiteral("BCD 文件"));
    auto *frow = new QHBoxLayout; frow->addWidget(file, 1); frow->addWidget(browseBtn); frow->addWidget(findBtn);
    gFile->layout()->addLayout(frow);
    lay->addWidget(gFile);

    auto *obj = new QComboBox; obj->setEditable(true); obj->setInsertPolicy(QComboBox::NoInsert);
    obj->setObjectName(QStringLiteral("bcdObj"));
    obj->lineEdit()->setPlaceholderText(QStringLiteral("对象 GUID"));
    auto *elem = new QComboBox; elem->setEditable(true); elem->setInsertPolicy(QComboBox::NoInsert);
    elem->setObjectName(QStringLiteral("bcdElem"));
    elem->lineEdit()->setPlaceholderText(QStringLiteral("元素 ID，如 12000002"));
    auto *type = new QComboBox; type->setObjectName(QStringLiteral("bcdType"));
    type->addItem("REG_SZ", int(hive_t_REG_SZ));
    type->addItem("REG_BINARY", int(hive_t_REG_BINARY));
    type->addItem("REG_DWORD", int(hive_t_REG_DWORD));
    type->addItem("REG_MULTI_SZ", int(hive_t_REG_MULTI_SZ));
    auto *val = new QPlainTextEdit; val->setObjectName(QStringLiteral("bcdVal"));
    val->setMaximumHeight(80); val->setFont(monoFont());
    val->setPlaceholderText(QStringLiteral("元素值：字符串直接填；二进制填 hex；DWORD 填十进制或 0x…"));
    auto *listBtn = actBtn(QStringLiteral("列出对象/元素"), QStringLiteral("读取 hive 结构"));
    listBtn->setObjectName(QStringLiteral("bcdList"));
    auto *getBtn = actBtn(QStringLiteral("读取元素"), QStringLiteral("读选中元素到值框"));
    getBtn->setObjectName(QStringLiteral("bcdGet"));
    auto *setBtn = actBtn(QStringLiteral("写入元素"), QStringLiteral("把值框写回 hive"));
    setBtn->setObjectName(QStringLiteral("bcdSet"));
    auto *delBtn = dangerBtn(QStringLiteral("删除元素"), QStringLiteral("从 hive 删除元素"));
    delBtn->setObjectName(QStringLiteral("bcdDel"));
    auto *gEdit = group(QStringLiteral("对象 / 元素编辑"));
    auto *fe = new QFormLayout;
    fe->addRow(QStringLiteral("对象 GUID"), obj);
    fe->addRow(QStringLiteral("元素 ID"), elem);
    fe->addRow(QStringLiteral("类型"), type);
    fe->addRow(QStringLiteral("值"), val);
    auto *erow = new QHBoxLayout; erow->addWidget(listBtn); erow->addWidget(getBtn); erow->addWidget(setBtn); erow->addStretch(); erow->addWidget(delBtn);
    fe->addRow(erow);
    gEdit->layout()->addLayout(fe);
    lay->addWidget(gEdit);

    auto *root = new QLineEdit(QStringLiteral("\\Windows")); root->setObjectName(QStringLiteral("bcdRoot"));
    auto *label = new QLineEdit(QStringLiteral("Windows")); label->setObjectName(QStringLiteral("bcdLabel"));
    auto *cre = actBtn(QStringLiteral("创建/补全 BCD 骨架"), QStringLiteral("在已有 hive 上补 Boot Manager / OS Loader"));
    cre->setObjectName(QStringLiteral("bcdCreate"));
    auto *gCre = group(QStringLiteral("创建（best-effort 骨架）"));
    auto *fc = new QFormLayout;
    fc->addRow(QStringLiteral("Windows 根"), root);
    fc->addRow(QStringLiteral("启动标签"), label);
    auto *crow = new QHBoxLayout; crow->addStretch(); crow->addWidget(cre);
    fc->addRow(crow);
    gCre->layout()->addLayout(fc);
    lay->addWidget(gCre);

    auto *log = makeLog(); log->setObjectName(QStringLiteral("bcdLog"));
    lay->addWidget(log, 1);

    auto refreshElements = [=]() {
        QString f = file->text().trimmed(), g = obj->currentText().trimmed();
        elem->clear();
        if (f.isEmpty() || g.isEmpty()) return;
        for (const QString &id : bk::bcdElementIds(f, g)) elem->addItem(id);
        if (elem->count()) elem->setCurrentIndex(0);
    };
    connect(browseBtn, &QPushButton::clicked, page, [=]() {
        QString f = QFileDialog::getOpenFileName(page, QStringLiteral("选择 BCD"), QStringLiteral("/mnt/win"), QStringLiteral("BCD (*.BCD);;所有文件 (*)"));
        if (!f.isEmpty()) file->setText(f);
    });
    connect(findBtn, &QPushButton::clicked, page, [=]() {
        const QStringList cands = {"/mnt/win/BCD", "/mnt/win/Windows/System32/config/BCD", "/mnt/win/Boot/BCD"};
        for (const QString &c : cands)
            if (QFile::exists(c)) { file->setText(c); post(log, QString("found: ") + c); return; }
        post(log, QStringLiteral("未找到 BCD（先挂载 Windows 分区）"));
    });
    connect(listBtn, &QPushButton::clicked, page, [=]() {
        QString f = file->text().trimmed();
        QString r = bk::bcdList(f);
        post(log, r);
        QStringList gs;
        for (const QString &line : r.split('\n')) {
            QRegularExpressionMatch m = QRegularExpression(QStringLiteral("^\\{[0-9a-fA-F-]+\\}")).match(line);
            if (m.hasMatch()) gs << m.captured(0);
        }
        QString cur = obj->currentText();
        obj->clear(); obj->addItems(gs);
        if (!cur.isEmpty()) obj->setEditText(cur);
        else if (!gs.isEmpty()) obj->setCurrentIndex(0);
        refreshElements();
    });
    connect(obj, &QComboBox::currentTextChanged, page, [=]() { refreshElements(); });
    connect(cre, &QPushButton::clicked, page, [=]() {
        QString f = file->text().trimmed(), r = root->text(), l = label->text();
        if (!QFile::exists(f)) { post(log, QStringLiteral("BCD 文件不存在（创建需已有 hive 作底）: ") + f); return; }
        async(log, [=]() { return bk::bcdCreate(f, l, r); });
    });
    connect(getBtn, &QPushButton::clicked, page, [=]() {
        QString f = file->text().trimmed(), g = obj->currentText().trimmed(), e = elem->currentText().trimmed();
        if (f.isEmpty() || g.isEmpty() || e.isEmpty()) { log->appendPlainText("文件 / GUID / 元素 ID 不能为空"); return; }
        QString r = bk::bcdGetElement(f, g, e);
        int t = -1;
        if (r.startsWith("t=")) {
            int nl = r.indexOf('\n');
            QString head = nl > 0 ? r.left(nl) : r;
            t = head.mid(2).toInt();
            if (nl > 0) r = r.mid(nl + 1);
            for (int i = 0; i < type->count(); i++)
                if (type->itemData(i).toInt() == t) { type->setCurrentIndex(i); break; }
        }
        val->setPlainText(r);
        log->appendPlainText(QString("type=%1\n%2").arg(t).arg(r));
    });
    connect(setBtn, &QPushButton::clicked, page, [=]() {
        QString f = file->text().trimmed(), g = obj->currentText().trimmed(), e = elem->currentText().trimmed();
        if (f.isEmpty() || g.isEmpty() || e.isEmpty()) { log->appendPlainText("文件 / GUID / 元素 ID 不能为空"); return; }
        int t = type->currentData().toInt();
        QString v = val->toPlainText();
        async(log, [=]() { return bk::bcdSetElement(f, g, e, t, v); });
    });
    connect(delBtn, &QPushButton::clicked, page, [=]() {
        QString f = file->text().trimmed(), g = obj->currentText().trimmed(), e = elem->currentText().trimmed();
        if (f.isEmpty() || g.isEmpty() || e.isEmpty()) { log->appendPlainText("文件 / GUID / 元素 ID 不能为空"); return; }
        if (!confirm(page, QStringLiteral("删除元素"), QStringLiteral("确认删除 %1 的 %2 元素？").arg(g, e))) return;
        async(log, [=]() { return bk::bcdDeleteElement(f, g, e); });
    });
    return page;
}

QWidget *MainWindow::buildUefiPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("UEFI 启动项 / 驱动项"),
        QStringLiteral("efivarfs 原生读写 Boot####/Driver####/*Order。仅在 UEFI 启动时可用；BIOS 启动无 efivarfs。")));
    auto *log = makeLog(); log->setObjectName(QStringLiteral("uefiLog"));

    auto *table = new QTableWidget(0, 3); table->setObjectName(QStringLiteral("uefiTable"));
    table->setHorizontalHeaderLabels({QStringLiteral("编号"), QStringLiteral("描述"), QStringLiteral("设备路径(hex)")});
    table->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    table->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setAlternatingRowColors(true);
    table->setMinimumHeight(140);
    auto *list = actBtn(QStringLiteral("刷新 Boot 列表"), QStringLiteral("读 efivarfs Boot####"));
    list->setObjectName(QStringLiteral("uefiRefresh"));
    auto *drv = actBtn(QStringLiteral("Driver 列表"), QStringLiteral("读 Driver####"));
    auto *gList = group(QStringLiteral("当前启动项"));
    auto *lrow = new QHBoxLayout; lrow->addWidget(list); lrow->addWidget(drv); lrow->addStretch();
    gList->layout()->addLayout(lrow);
    gList->layout()->addWidget(table);
    lay->addWidget(gList);

    auto fillTable = [=]() {
        table->setRowCount(0);
        const QString txt = bk::uefiList();
        QString curNum, curDesc, curDp;
        auto flush = [&]() {
            if (curNum.isEmpty()) return;
            int r = table->rowCount(); table->insertRow(r);
            table->setItem(r, 0, new QTableWidgetItem(curNum));
            table->setItem(r, 1, new QTableWidgetItem(curDesc));
            table->setItem(r, 2, new QTableWidgetItem(curDp));
            curNum.clear(); curDesc.clear(); curDp.clear();
        };
        for (const QString &line : txt.split('\n')) {
            if (line.startsWith(QStringLiteral("Boot"))) {
                flush();
                curNum = line.left(8);
                curDesc = line.mid(8).trimmed();
            } else if (line.trimmed().startsWith(QStringLiteral("dp:"))) {
                curDp = line.trimmed().mid(3).trimmed();
            }
        }
        flush();
    };
    connect(list, &QPushButton::clicked, page, [=]() { fillTable(); });
    connect(drv, &QPushButton::clicked, page, [=]() { post(log, bk::uefiDrvList()); });
    fillTable();

    auto *order = new QLineEdit; order->setObjectName(QStringLiteral("uefiOrder"));
    order->setPlaceholderText(QStringLiteral("如 0001,0000"));
    auto *setorder = actBtn(QStringLiteral("设置 BootOrder"), QStringLiteral("覆盖启动顺序"));
    setorder->setObjectName(QStringLiteral("uefiSetOrder"));
    auto *setDrvOrder = actBtn(QStringLiteral("设置 DriverOrder"), QStringLiteral("覆盖驱动顺序"));
    auto *dorder = actBtn(QStringLiteral("读 DriverOrder"), QStringLiteral("读当前驱动顺序"));
    auto *gOrder = group(QStringLiteral("启动顺序"));
    auto *fo = new QFormLayout;
    auto *orow = new QHBoxLayout; orow->addWidget(order, 1); orow->addWidget(setorder); orow->addWidget(setDrvOrder); orow->addWidget(dorder);
    fo->addRow(QStringLiteral("Order CSV"), orow);
    gOrder->layout()->addLayout(fo);
    lay->addWidget(gOrder);

    auto *esp = new QComboBox; esp->setEditable(true);
    for (const QString &d : bk::blockDevices()) esp->addItem(d);
    auto *efi = new QLineEdit; efi->setPlaceholderText(QStringLiteral("\\EFI\\Microsoft\\Boot\\bootmgfw.efi"));
    auto *gen = actBtn(QStringLiteral("生成设备路径"), QStringLiteral("由 ESP 分区+EFI 文件生成 hex"));
    auto *adesc = new QLineEdit; adesc->setObjectName(QStringLiteral("uefiDesc"));
    adesc->setPlaceholderText(QStringLiteral("新启动项描述"));
    auto *adev = new QLineEdit; adev->setObjectName(QStringLiteral("uefiDevPath"));
    adev->setPlaceholderText(QStringLiteral("EFI 设备路径 hex"));
    auto *add = actBtn(QStringLiteral("添加启动项"), QStringLiteral("写 Boot####"));
    add->setObjectName(QStringLiteral("uefiAdd"));
    auto *addDrv = actBtn(QStringLiteral("添加驱动项"), QStringLiteral("写 Driver####"));
    auto *gAdd = group(QStringLiteral("添加"));
    auto *fa = new QFormLayout;
    auto *grow = new QHBoxLayout; grow->addWidget(esp, 1); grow->addWidget(efi, 2); grow->addWidget(gen);
    fa->addRow(QStringLiteral("ESP + 文件"), grow);
    fa->addRow(QStringLiteral("描述"), adesc);
    fa->addRow(QStringLiteral("设备路径"), adev);
    auto *arow = new QHBoxLayout; arow->addStretch(); arow->addWidget(add); arow->addWidget(addDrv);
    fa->addRow(arow);
    gAdd->layout()->addLayout(fa);
    lay->addWidget(gAdd);

    auto *dnum = new QLineEdit; dnum->setObjectName(QStringLiteral("uefiNum"));
    dnum->setPlaceholderText(QStringLiteral("Boot0001 / 0001"));
    auto *del = dangerBtn(QStringLiteral("删除启动项"), QStringLiteral("删除 Boot#### 并从 BootOrder 移除"));
    del->setObjectName(QStringLiteral("uefiDel"));
    auto *delDrv = dangerBtn(QStringLiteral("删除驱动项"), QStringLiteral("删除 Driver####"));
    auto *gDel = group(QStringLiteral("删除"));
    auto *fd = new QFormLayout;
    auto *drow = new QHBoxLayout; drow->addWidget(dnum, 1); drow->addWidget(del); drow->addWidget(delDrv);
    fd->addRow(QStringLiteral("编号"), drow);
    gDel->layout()->addLayout(fd);
    lay->addWidget(gDel);

    auto *espDir = new QLineEdit(QStringLiteral("/mnt/esp")); espDir->setObjectName(QStringLiteral("uefiEsp"));
    auto *winDir = new QLineEdit(QStringLiteral("/mnt/win")); winDir->setObjectName(QStringLiteral("uefiWin"));
    auto *repair = actBtn(QStringLiteral("修复 Windows UEFI 引导文件"), QStringLiteral("向 ESP 补 bootmgfw.efi 等"));
    repair->setObjectName(QStringLiteral("uefiRepair"));
    auto *isoDir = new QLineEdit(QStringLiteral("/mnt/ltsb")); isoDir->setObjectName(QStringLiteral("biosIso"));
    auto *biosBtn = actBtn(QStringLiteral("写入 BIOS(MBR) 引导"), QStringLiteral("MBR 代码 + NTFS 分区引导扇区 + \\Boot\\BCD（winload.exe）"));
    biosBtn->setObjectName(QStringLiteral("biosInstall"));
    auto *gRep = group(QStringLiteral("引导修复"));
    auto *fr = new QFormLayout;
    fr->addRow(QStringLiteral("ESP 挂载点"), espDir);
    fr->addRow(QStringLiteral("Windows 挂载点"), winDir);
    fr->addRow(QStringLiteral("源 ISO 挂载点"), isoDir);
    auto *rrow = new QHBoxLayout; rrow->addStretch(); rrow->addWidget(repair); rrow->addWidget(biosBtn);
    fr->addRow(rrow);
    gRep->layout()->addLayout(fr);
    lay->addWidget(gRep);

    lay->addWidget(log, 1);

    connect(gen, &QPushButton::clicked, page, [=]() {
        QString hex = bk::uefiDevicePath(esp->currentText(), efi->text());
        if (hex.startsWith(QStringLiteral("error:"))) { log->appendPlainText(hex); return; }
        adev->setText(hex);
        log->appendPlainText(QString("device path: %1 bytes").arg(hex.size() / 2));
    });
    connect(repair, &QPushButton::clicked, page, [=]() {
        if (!confirm(page, QStringLiteral("修复引导"), QStringLiteral("向 %1 写入 Windows 引导文件（源 %2）。继续？").arg(espDir->text(), winDir->text()))) return;
        async(log, [=]() { return bk::windowsBootRepair(espDir->text(), winDir->text()); });
    });
    connect(biosBtn, &QPushButton::clicked, page, [=]() {
        if (!confirm(page, QStringLiteral("写入 BIOS 引导"), QStringLiteral("向引导分区 %1 写 MBR 引导代码、分区引导扇区与 %1/Boot/BCD（Windows 分区 %2，源 ISO %3）。继续？").arg(espDir->text(), winDir->text(), isoDir->text()))) return;
        async(log, [=]() { return bk::biosBootInstall(espDir->text(), winDir->text(), isoDir->text()); });
    });
    connect(add, &QPushButton::clicked, page, [=]() {
        if (adesc->text().trimmed().isEmpty() || adev->text().trimmed().isEmpty()) { log->appendPlainText("描述与设备路径不能为空"); return; }
        log->appendPlainText(bk::uefiAdd(adesc->text(), adev->text()));
        fillTable();
    });
    connect(addDrv, &QPushButton::clicked, page, [=]() {
        log->appendPlainText(bk::uefiAddDriver(adesc->text(), adev->text()));
        log->appendPlainText(bk::uefiDrvList());
    });
    connect(del, &QPushButton::clicked, page, [=]() {
        if (!confirm(page, QStringLiteral("删除启动项"), QStringLiteral("确认删除 %1？可能影响系统启动。").arg(dnum->text()))) return;
        log->appendPlainText(bk::uefiDel(dnum->text()));
        fillTable();
    });
    connect(delDrv, &QPushButton::clicked, page, [=]() {
        if (!confirm(page, QStringLiteral("删除驱动项"), QStringLiteral("确认删除驱动项 %1？").arg(dnum->text()))) return;
        log->appendPlainText(bk::uefiDelDriver(dnum->text()));
    });
    connect(setorder, &QPushButton::clicked, page, [=]() {
        if (!confirm(page, QStringLiteral("设置 BootOrder"), QStringLiteral("覆盖启动顺序为 %1？错误的顺序可能导致无法启动。").arg(order->text()))) return;
        log->appendPlainText(bk::uefiSetOrder(order->text()));
        fillTable();
    });
    connect(setDrvOrder, &QPushButton::clicked, page, [=]() {
        log->appendPlainText(bk::uefiSetDriverOrder(order->text()));
    });
    connect(dorder, &QPushButton::clicked, page, [=]() { log->appendPlainText(bk::uefiDrvOrder()); });
    return page;
}

QWidget *MainWindow::buildBitLockerPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("BitLocker 解密"),
        QStringLiteral("libbde 原生库，用 48 位恢复密码解锁并导出明文镜像，再 loop 挂载浏览。")));

    auto *dev = new QLineEdit(QStringLiteral("/dev/sdb2")); dev->setObjectName(QStringLiteral("bdeDev"));
    dev->setPlaceholderText(QStringLiteral("加密卷设备，如 /dev/sdb3"));
    auto *pass = new QLineEdit; pass->setObjectName(QStringLiteral("bdePass"));
    pass->setEchoMode(QLineEdit::Password);
    pass->setPlaceholderText(QStringLiteral("48 位数字恢复密码，可带连字符"));
    auto *show = new QCheckBox(QStringLiteral("显示密码"));
    connect(show, &QCheckBox::toggled, page, [=](bool on) { pass->setEchoMode(on ? QLineEdit::Normal : QLineEdit::Password); });
    auto *out = new QLineEdit(QStringLiteral("/tmp/bde.img")); out->setObjectName(QStringLiteral("bdeOut"));
    out->setPlaceholderText(QStringLiteral("解密输出镜像路径"));
    auto *loop = new QLineEdit; loop->setObjectName(QStringLiteral("bdeLoop"));
    loop->setPlaceholderText(QStringLiteral("挂载时自动填入 /dev/loopN"));
    auto *gForm = group(QStringLiteral("解锁参数"));
    auto *ff = new QFormLayout;
    ff->addRow(QStringLiteral("设备"), dev);
    auto *prow = new QHBoxLayout; prow->addWidget(pass, 1); prow->addWidget(show);
    ff->addRow(QStringLiteral("恢复密码"), prow);
    ff->addRow(QStringLiteral("输出镜像"), out);
    ff->addRow(QStringLiteral("loop 设备"), loop);
    gForm->layout()->addLayout(ff);
    lay->addWidget(gForm);

    auto *infoBtn = actBtn(QStringLiteral("卷信息"), QStringLiteral("读卷头判断是否 BitLocker"));
    infoBtn->setObjectName(QStringLiteral("bdeInfo"));
    auto *decBtn = actBtn(QStringLiteral("解密导出"), QStringLiteral("用恢复密码导出明文镜像"));
    decBtn->setObjectName(QStringLiteral("bdeDecrypt"));
    auto *mountBtn = actBtn(QStringLiteral("挂载镜像"), QStringLiteral("loop 附着 + 挂载到 /mnt/bde"));
    auto *umountBtn = actBtn(QStringLiteral("卸载并分离"), QStringLiteral("卸载 /mnt/bde 并分离 loop"));
    auto *gAct = group(QStringLiteral("操作"));
    auto *row = new QHBoxLayout; row->addWidget(infoBtn); row->addWidget(decBtn); row->addWidget(mountBtn); row->addWidget(umountBtn); row->addStretch();
    gAct->layout()->addLayout(row);
    lay->addWidget(gAct);

    auto *bar = new QProgressBar; bar->hide(); bar->setTextVisible(false); bar->setMaximumHeight(6);
    auto *log = makeLog(); log->setObjectName(QStringLiteral("bdeLog"));
    lay->addWidget(bar); lay->addWidget(log, 1);

    connect(infoBtn, &QPushButton::clicked, this, [=] { log->appendPlainText(bk::bdeInfo(dev->text())); });
    connect(decBtn, &QPushButton::clicked, this, [=] {
        const QString d = dev->text(), p = pass->text(), o = out->text();
        if (p.trimmed().isEmpty()) { log->appendPlainText("恢复密码不能为空"); return; }
        bar->setRange(0, 0); bar->show(); decBtn->setEnabled(false);
        QtConcurrent::run([=] {
            auto emitLog = [log](const QString &m) {
                QMetaObject::invokeMethod(log, [log, m] { log->appendPlainText(m); }, Qt::QueuedConnection);
            };
            QString r = bk::bdeExtract(d, p, o, emitLog);
            QMetaObject::invokeMethod(log, [log, r, bar, decBtn]() {
                log->appendPlainText(r);
                bar->setRange(0, 1); bar->hide(); decBtn->setEnabled(true);
            }, Qt::QueuedConnection);
        });
    });
    connect(mountBtn, &QPushButton::clicked, this, [=] {
        QString img = out->text(); QString ldev = loop->text();
        if (ldev.isEmpty()) {
            QString lr = bk::fsAttachLoop(img, &ldev);
            log->appendPlainText(lr);
            if (!ldev.isEmpty()) loop->setText(ldev);
        }
        if (!ldev.isEmpty()) log->appendPlainText(bk::fsMount(ldev, QStringLiteral("/mnt/bde")));
    });
    connect(umountBtn, &QPushButton::clicked, this, [=] {
        log->appendPlainText(bk::fsUnmount(QStringLiteral("/mnt/bde")));
        const QString ldev = loop->text();
        if (!ldev.isEmpty()) { log->appendPlainText(bk::fsDetachLoop(ldev)); loop->clear(); }
    });
    return page;
}

QWidget *MainWindow::buildPowerPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("电源"),
        QStringLiteral("reboot(2)/sysrq 原生。所有操作立即生效，未保存更改会丢失。")));
    auto *g = group(QStringLiteral("操作"));
    auto *gl = new QVBoxLayout;
    auto *reboot = actBtn(QStringLiteral("重启 (warm reboot)"), QStringLiteral("正常重启"));
    auto *cold = actBtn(QStringLiteral("冷重启 (cold reboot)"), QStringLiteral("跳过固件自检的重启"));
    auto *off = dangerBtn(QStringLiteral("关机 (poweroff)"), QStringLiteral("立即关机"));
    off->setObjectName(QStringLiteral("powerOff"));
    for (auto *b : {reboot, cold, off}) { b->setMinimumHeight(44); gl->addWidget(b); }
    g->layout()->addLayout(gl);
    lay->addWidget(g);
    lay->addStretch();
    connect(reboot, &QPushButton::clicked, page, [=]() {
        if (confirm(page, QStringLiteral("重启"), QStringLiteral("确认重启？未保存的更改会丢失。"))) bk::powerReboot();
    });
    connect(cold, &QPushButton::clicked, page, [=]() {
        if (confirm(page, QStringLiteral("冷重启"), QStringLiteral("确认冷重启？"))) bk::powerCold();
    });
    connect(off, &QPushButton::clicked, page, [=]() {
        if (confirm(page, QStringLiteral("关机"), QStringLiteral("确认关机？"))) bk::powerOff();
    });
    return page;
}

QWidget *MainWindow::buildAboutPage()
{
    auto *page = new QWidget; auto *lay = new QVBoxLayout(page);
    lay->addWidget(pageHeader(QStringLiteral("关于"), QStringLiteral("版本 / 实现方式 / 输入设备信息")));
    auto *info = new QPlainTextEdit; info->setReadOnly(true); info->setFont(monoFont());
    info->setPlainText(QStringLiteral(
        "linuxbasepeforwin v1.1.0\n"
        "基于 Linux 内核的 USB 启动内存维护系统 (x86_64, BIOS+UEFI)\n"
        "Buildroot 2025.02 + Linux 6.12 + Qt6 Widgets/C++，全局 HighDPI 适配\n\n"
        "全部功能采用原生内核 syscall/ioctl 与底层库 API：\n"
        "libwim / libhivex / libbde / BLKPG / BLKDISCARD / BLKZEROOUT /\n"
        "NVMe passthrough / efivarfs / mount(2) / xattr / reboot(2)\n\n"
        "NTFS 完整支持；ReFS 留空后续。构建/发布/真机自检：GitHub Actions。\n"
        "测试覆盖见 docs/TESTING.md。"));
    const QVariant pi = qApp->property("pointerInfo");
    if (pi.isValid())
        info->appendPlainText(QStringLiteral("\n指针设备（原生 evdev）: ") + pi.toString());
    lay->addWidget(info, 1);
    return page;
}
