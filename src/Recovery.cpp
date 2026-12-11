#include "Recovery.h"

#include "Dialogs.h"

#include <QString>

#ifdef Q_OS_MACOS

#include "Backend.h"
#include "FileTypes.h"
#include "Platform.h"
#include "Tools.h"

#include <QAbstractItemView>
#include <QByteArray>
#include <QCloseEvent>
#include <QColor>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLabel>
#include <QLineEdit>
#include <QList>
#include <QPointer>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QStringList>
#include <QTemporaryDir>
#include <QTimer>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QWidget>
#include <QtConcurrent>

#include <algorithm>
#include <utility>

#include <unistd.h>

namespace {

// ---------- the disks to choose from ----------

struct Disk {
    QString id;      // "disk4s1"
    QString name;
    qint64 size = 0;
    QString fs;      // "FAT32", "exFAT", "APFS", …
    bool usable = false;
    QString note;
};

QByteArray runTool(const QString& program, const QStringList& args, const QByteArray& input = {})
{
    QProcess p;
    p.start(program, args);
    if (!p.waitForStarted(5000))
        return {};
    if (!input.isEmpty())
        p.write(input);
    p.closeWriteChannel();
    p.waitForFinished(20000);
    return p.readAllStandardOutput();
}

// diskutil speaks plist; plutil turns it into JSON that Qt reads.
QJsonObject diskutil(const QStringList& args)
{
    const QByteArray plist = runTool(QStringLiteral("/usr/sbin/diskutil"), args);
    if (plist.isEmpty())
        return {};
    const QByteArray json = runTool(QStringLiteral("/usr/bin/plutil"),
                                    {QStringLiteral("-convert"), QStringLiteral("json"), QStringLiteral("-o"),
                                     QStringLiteral("-"), QStringLiteral("-")},
                                    plist);
    return QJsonDocument::fromJson(json).object();
}

QString fsLabel(const QJsonObject& info)
{
    const QString name = info.value(QLatin1String("FilesystemName")).toString();   // "MS-DOS FAT32", "ExFAT", "APFS"
    if (name.startsWith(QLatin1String("MS-DOS FAT")))
        return name.mid(7);
    if (name == QLatin1String("MS-DOS"))
        return QStringLiteral("FAT");
    if (name.compare(QLatin1String("ExFAT"), Qt::CaseInsensitive) == 0)
        return QStringLiteral("exFAT");
    if (!name.isEmpty())
        return name;
    const QString content = info.value(QLatin1String("Content")).toString();   // not mounted: the partition type
    if (content.startsWith(QLatin1String("DOS_FAT_")))
        return QStringLiteral("FAT") + content.mid(8);
    return {};
}

QList<Disk> listDisks()
{
    QStringList ids;
    const QJsonObject list = diskutil({QStringLiteral("list"), QStringLiteral("-plist")});
    for (const QJsonValue& wv : list.value(QLatin1String("AllDisksAndPartitions")).toArray()) {
        const QJsonObject w = wv.toObject();
        const QJsonArray parts = w.value(QLatin1String("Partitions")).toArray();
        const QJsonArray vols = w.value(QLatin1String("APFSVolumes")).toArray();
        const QString content = w.value(QLatin1String("Content")).toString();
        if (!parts.isEmpty()) {
            for (const QJsonValue& pv : parts) {
                const QString c = pv.toObject().value(QLatin1String("Content")).toString();
                // APFS containers show up through their volumes; boot and service partitions hold no files.
                if (c == QLatin1String("EFI")
                    || (c.startsWith(QLatin1String("Apple_")) && c != QLatin1String("Apple_HFS") && c != QLatin1String("Apple_HFSX")))
                    continue;
                ids << pv.toObject().value(QLatin1String("DeviceIdentifier")).toString();
            }
        } else if (!vols.isEmpty()) {
            for (const QJsonValue& vv : vols) {
                const QString mount = vv.toObject().value(QLatin1String("MountPoint")).toString();
                if (mount == QLatin1String("/System/Volumes/Data") || mount.startsWith(QLatin1String("/Volumes/")))
                    ids << vv.toObject().value(QLatin1String("DeviceIdentifier")).toString();
            }
        } else if (!content.isEmpty() && !content.contains(QLatin1String("partition_scheme"))) {
            ids << w.value(QLatin1String("DeviceIdentifier")).toString();   // a whole disk with no partitions
        }
    }

    QList<Disk> out;
    for (const QString& id : std::as_const(ids)) {
        const QJsonObject info = diskutil({QStringLiteral("info"), QStringLiteral("-plist"), id});
        if (info.isEmpty())
            continue;
        const QString type = info.value(QLatin1String("FilesystemType")).toString();
        const QString content = info.value(QLatin1String("Content")).toString();
        const QString mount = info.value(QLatin1String("MountPoint")).toString();
        const bool internal = info.value(QLatin1String("Internal")).toBool();
        const bool ssd = info.value(QLatin1String("SolidState")).toBool();
        const bool image = info.value(QLatin1String("BusProtocol")).toString() == QLatin1String("Disk Image");
        Disk d;
        d.id = id;
        d.size = info.value(QLatin1String("TotalSize")).toVariant().toLongLong();
        if (d.size <= 0)
            d.size = info.value(QLatin1String("Size")).toVariant().toLongLong();
        d.fs = fsLabel(info);
        if (mount == QLatin1String("/System/Volumes/Data"))
            d.name = QStorageInfo::root().displayName();
        else
            d.name = info.value(QLatin1String("VolumeName")).toString();
        if (d.name.isEmpty())
            d.name = info.value(QLatin1String("MediaName")).toString().trimmed();
        if (d.name.isEmpty())
            d.name = QStringLiteral("Без имени");
        d.name += QStringLiteral(" (%1)").arg(id);

        if (type == QLatin1String("msdos") || type == QLatin1String("exfat")) {
            d.usable = true;
            if (internal && ssd)
                d.note = QStringLiteral("Встроенный SSD — шансы малы");
            else if (image)
                d.note = QStringLiteral("Образ диска");
        } else if (type.isEmpty()
                   && (content.startsWith(QLatin1String("DOS_FAT")) || content.startsWith(QLatin1String("Windows_FAT"))
                       || content == QLatin1String("Microsoft Basic Data") || content == QLatin1String("Windows_NTFS"))) {
            d.usable = true;   // not mounted: FolixRecover finds out what is there
            if (d.fs.isEmpty())
                d.fs = QStringLiteral("не определена");
            d.note = QStringLiteral("Не подключён — проверю при сканировании");
        } else if (internal && ssd) {
            d.note = QStringLiteral("Встроенный SSD: удалённое стирается сразу (TRIM), вернуть нельзя");
        } else if (!type.isEmpty()) {
            d.note = QStringLiteral("Пока не поддерживается — нужен FAT32, FAT16 или exFAT");
        } else {
            continue;
        }
        out << d;
    }
    std::stable_sort(out.begin(), out.end(), [](const Disk& a, const Disk& b) { return a.usable > b.usable; });
    return out;
}

// ---------- helpers ----------

QString helperPath()
{
    return QCoreApplication::applicationDirPath() + QStringLiteral("/FolixRecover");
}

// "/dev/rdisk4s1", "/dev/disk4s1", "disk4" -> "disk4"
QString wholeDisk(const QString& dev)
{
    static const QRegularExpression re(QStringLiteral("^(?:/dev/)?r?(disk\\d+)"));
    const QRegularExpressionMatch m = re.match(dev);
    return m.hasMatch() ? m.captured(1) : QString();
}

QString shellQuote(QString s)
{
    s.replace(QLatin1Char('\''), QLatin1String("'\\''"));
    return QLatin1Char('\'') + s + QLatin1Char('\'');
}

QString appleScriptString(QString s)
{
    s.replace(QLatin1Char('\\'), QLatin1String("\\\\"));
    s.replace(QLatin1Char('"'), QLatin1String("\\\""));
    return QLatin1Char('"') + s + QLatin1Char('"');
}

// Files macOS itself keeps on FAT drives: not what anyone is looking for.
bool isServiceFile(const QString& dir, const QString& name)
{
    return name.startsWith(QLatin1String("._")) || name == QLatin1String(".DS_Store")
        || dir.startsWith(QLatin1String("/.fseventsd")) || dir.startsWith(QLatin1String("/.Spotlight-V100"))
        || dir.startsWith(QLatin1String("/.TemporaryItems"));
}

QString errorText(const QString& code, const QString& detail)
{
    if (code == QLatin1String("perm"))
        return QStringLiteral("Нет доступа к диску.");
    if (code == QLatin1String("open"))
        return QStringLiteral("Не удалось открыть диск: %1").arg(detail);
    if (code == QLatin1String("fs"))
        return QStringLiteral("На этом разделе нет FAT32, FAT16 или exFAT.");
    if (code == QLatin1String("samedisk"))
        return QStringLiteral("Нельзя сохранять на тот же диск, с которого восстанавливаем.");
    if (code == QLatin1String("outdir"))
        return QStringLiteral("Не удалось записать в выбранную папку: %1").arg(detail);
    return detail.isEmpty() ? code : detail;
}

enum Column { NameCol, DirCol, SizeCol, DateCol, StateCol };
constexpr int kSortRole = Qt::UserRole;
constexpr int kClusterRole = Qt::UserRole + 1;
constexpr int kChainRole = Qt::UserRole + 2;
constexpr int kMtimeRole = Qt::UserRole + 3;
constexpr int kQualityRole = Qt::UserRole + 4;
constexpr int kDirRole = Qt::UserRole + 5;
constexpr int kNameRole = Qt::UserRole + 6;
constexpr int kSizeRole = Qt::UserRole + 7;

// Sorts size, date and state by their values, not by the text.
class ResultItem : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;
    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : 0;
        const QVariant a = data(col, kSortRole), b = other.data(col, kSortRole);
        if (a.isValid() && b.isValid())
            return a.toLongLong() < b.toLongLong();
        return text(col).localeAwareCompare(other.text(col)) < 0;
    }
};

// ---------- the window ----------

class RecoveryWindow : public QWidget {
public:
    RecoveryWindow();

protected:
    void closeEvent(QCloseEvent* e) override;

private:
    enum class Run { None, Scan, Restore };

    void loadDisks();
    void scan();
    void restore();
    void stop();
    void start(const QStringList& args, const QString& prompt);
    void poll();
    void handle(const QJsonObject& o);
    void finished(int exitCode);
    void addFile(const QJsonObject& o);
    void applyFilter();
    void updateButtons();
    void updateCount();

    QTreeWidget* m_disks;
    QPushButton* m_scan;
    QPushButton* m_reload;
    QLabel* m_status;
    QProgressBar* m_bar;
    QLineEdit* m_filter;
    QTreeWidget* m_list;
    QLabel* m_count;
    QPushButton* m_showOut;
    QPushButton* m_restore;

    QTemporaryDir m_tmp;
    QProcess* m_proc = nullptr;
    QTimer m_poll;
    QFile m_out;
    QByteArray m_pending;
    QString m_stopPath;
    int m_seq = 0;
    Run m_run = Run::None;
    bool m_asRoot = false;

    QString m_device;      // what was scanned: "/dev/rdisk4s1"
    QString m_diskName;
    QString m_fs;
    int m_found = 0;
    int m_hidden = 0;
    bool m_stopped = false;
    QString m_error;
    QString m_outDir;
    int m_restored = 0;
    QStringList m_failures;
    QList<QTreeWidgetItem*> m_batch;
};

QPointer<RecoveryWindow> g_window;

RecoveryWindow::RecoveryWindow()
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QStringLiteral("Недавно удалённые"));
    resize(860, 700);

    auto* title = new QLabel(QStringLiteral("Недавно удалённые"), this);
    QFont tf = title->font();
    tf.setBold(true);
    tf.setPointSizeF(tf.pointSizeF() + 3);
    title->setFont(tf);

    auto* about = new QLabel(this);
    about->setWordWrap(true);
    about->setForegroundRole(QPalette::PlaceholderText);
    about->setText(QStringLiteral(
        "Ищет удалённые файлы прямо на флешке, карте памяти или внешнем диске с FAT32, FAT16 или exFAT. "
        "Чем меньше на диск записывали после удаления, тем больше получится вернуть — пока ничего на него не копируйте. "
        "На встроенном SSD Mac удалённое стирается почти сразу (TRIM), там вернуть нельзя."));

    m_disks = new QTreeWidget(this);
    m_disks->setColumnCount(4);
    m_disks->setHeaderLabels({QStringLiteral("Диск"), QStringLiteral("Размер"), QStringLiteral("Файловая система"),
                              QStringLiteral("Примечание")});
    m_disks->setRootIsDecorated(false);
    m_disks->setUniformRowHeights(true);
    m_disks->setIconSize(QSize(18, 18));
    m_disks->setFixedHeight(130);
    m_disks->header()->setStretchLastSection(true);
    m_disks->header()->resizeSection(0, 260);
    m_disks->header()->resizeSection(1, 90);
    m_disks->header()->resizeSection(2, 130);

    m_scan = new QPushButton(QStringLiteral("Сканировать"), this);
    m_reload = new QPushButton(QStringLiteral("Обновить список"), this);
    m_status = new QLabel(this);
    m_status->setWordWrap(true);
    m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* scanRow = new QHBoxLayout;
    scanRow->addWidget(m_scan);
    scanRow->addWidget(m_reload);
    scanRow->addSpacing(8);
    scanRow->addWidget(m_status, 1);

    m_bar = new QProgressBar(this);
    m_bar->setTextVisible(false);
    m_bar->setMaximumHeight(8);
    m_bar->setVisible(false);

    m_filter = new QLineEdit(this);
    m_filter->setPlaceholderText(QStringLiteral("Фильтр по имени или папке"));
    m_filter->setClearButtonEnabled(true);

    m_list = new QTreeWidget(this);
    m_list->setColumnCount(5);
    m_list->setHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Папка"), QStringLiteral("Размер"), QStringLiteral("Изменён"),
                             QStringLiteral("Состояние")});
    m_list->headerItem()->setToolTip(DateCol, QStringLiteral("FAT и exFAT не хранят дату удаления — показана дата последнего изменения"));
    m_list->headerItem()->setToolTip(StateCol, QStringLiteral("«Хорошо» — место файла на диске пока никто не занял"));
    m_list->headerItem()->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
    m_list->setRootIsDecorated(false);
    m_list->setUniformRowHeights(true);
    m_list->setAlternatingRowColors(true);
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setIconSize(QSize(18, 18));
    m_list->setSortingEnabled(true);
    m_list->sortByColumn(DirCol, Qt::AscendingOrder);
    m_list->header()->setStretchLastSection(false);
    m_list->header()->setSectionResizeMode(NameCol, QHeaderView::Stretch);
    m_list->header()->resizeSection(DirCol, 200);
    m_list->header()->resizeSection(SizeCol, 80);
    m_list->header()->resizeSection(DateCol, 120);
    m_list->header()->resizeSection(StateCol, 180);

    m_count = new QLabel(this);
    m_count->setForegroundRole(QPalette::PlaceholderText);
    m_showOut = new QPushButton(QStringLiteral("Показать в ") + Platform::fileManagerName(), this);
    m_showOut->setVisible(false);
    m_restore = new QPushButton(QStringLiteral("Восстановить…"), this);
    auto* bottom = new QHBoxLayout;
    bottom->addWidget(m_count, 1);
    bottom->addWidget(m_showOut);
    bottom->addWidget(m_restore);

    for (QPushButton* b : {m_scan, m_reload, m_showOut, m_restore}) {
        b->setAutoDefault(false);
        b->setMinimumWidth(b->sizeHint().width() + 8);
    }

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 14);
    layout->setSpacing(8);
    layout->addWidget(title);
    layout->addWidget(about);
    layout->addSpacing(4);
    layout->addWidget(m_disks);
    layout->addLayout(scanRow);
    layout->addWidget(m_bar);
    layout->addSpacing(4);
    layout->addWidget(m_filter);
    layout->addWidget(m_list, 1);
    layout->addLayout(bottom);

    // No blue focus frame anywhere in Folix.
    for (QWidget* w : findChildren<QWidget*>())
        w->setAttribute(Qt::WA_MacShowFocusRect, false);

    connect(m_reload, &QPushButton::clicked, this, [this] { loadDisks(); });
    connect(m_scan, &QPushButton::clicked, this, [this] { m_run == Run::Scan ? stop() : scan(); });
    connect(m_restore, &QPushButton::clicked, this, [this] { m_run == Run::Restore ? stop() : restore(); });
    connect(m_showOut, &QPushButton::clicked, this, [this] { Platform::reveal(m_outDir); });
    connect(m_disks, &QTreeWidget::itemSelectionChanged, this, [this] { updateButtons(); });
    connect(m_disks, &QTreeWidget::itemDoubleClicked, this, [this] {
        if (m_run == Run::None)
            scan();
    });
    connect(m_list, &QTreeWidget::itemSelectionChanged, this, [this] {
        updateCount();
        updateButtons();
    });
    connect(m_filter, &QLineEdit::textChanged, this, [this] { applyFilter(); });
    m_poll.setInterval(150);
    connect(&m_poll, &QTimer::timeout, this, [this] { poll(); });

    updateCount();
    loadDisks();
}

void RecoveryWindow::loadDisks()
{
    m_disks->clear();
    m_reload->setEnabled(false);
    auto* wait = new QTreeWidgetItem(m_disks);
    wait->setText(0, QStringLiteral("Ищу диски…"));
    wait->setFlags(Qt::NoItemFlags);
    updateButtons();
    auto* watcher = new QFutureWatcher<QList<Disk>>(this);
    connect(watcher, &QFutureWatcher<QList<Disk>>::finished, this, [this, watcher] {
        const QList<Disk> disks = watcher->result();
        watcher->deleteLater();
        m_disks->clear();
        m_reload->setEnabled(true);
        QTreeWidgetItem* first = nullptr;
        for (const Disk& d : disks) {
            auto* item = new QTreeWidgetItem(m_disks);
            item->setIcon(0, placeIcon(QStringLiteral("volume")));
            item->setText(0, d.name);
            item->setText(1, d.size > 0 ? Tools::humanSize(d.size) : QString());
            item->setText(2, d.fs);
            item->setText(3, d.note);
            item->setToolTip(3, d.note);
            item->setData(0, Qt::UserRole, d.id);
            if (!d.usable)
                item->setFlags(Qt::NoItemFlags);   // greyed out, cannot be chosen
            else if (!first)
                first = item;
        }
        if (disks.isEmpty()) {
            auto* none = new QTreeWidgetItem(m_disks);
            none->setText(0, QStringLiteral("Диски не найдены"));
            none->setFlags(Qt::NoItemFlags);
        }
        if (first)
            m_disks->setCurrentItem(first);
        updateButtons();
    });
    watcher->setFuture(QtConcurrent::run(listDisks));
}

void RecoveryWindow::updateButtons()
{
    const QTreeWidgetItem* disk = m_disks->currentItem();
    const bool diskOk = disk && (disk->flags() & Qt::ItemIsEnabled) && disk->isSelected();
    m_scan->setText(m_run == Run::Scan ? QStringLiteral("Остановить") : QStringLiteral("Сканировать"));
    m_scan->setEnabled(m_run == Run::Scan || (m_run == Run::None && diskOk));
    m_restore->setText(m_run == Run::Restore ? QStringLiteral("Остановить") : QStringLiteral("Восстановить…"));
    m_restore->setEnabled(m_run == Run::Restore || (m_run == Run::None && !m_list->selectedItems().isEmpty()));
    m_disks->setEnabled(m_run == Run::None);
    m_reload->setEnabled(m_run == Run::None);
}

void RecoveryWindow::updateCount()
{
    const QList<QTreeWidgetItem*> sel = m_list->selectedItems();
    if (sel.isEmpty()) {
        m_count->setText(m_found ? QStringLiteral("Выберите файлы и нажмите «Восстановить…»") : QString());
        return;
    }
    qint64 total = 0;
    for (const QTreeWidgetItem* it : sel)
        total += it->data(NameCol, kSizeRole).toLongLong();
    m_count->setText(QStringLiteral("Выбрано: %1 · %2").arg(sel.size()).arg(Tools::humanSize(total)));
}

void RecoveryWindow::scan()
{
    const QTreeWidgetItem* disk = m_disks->currentItem();
    if (!disk || !(disk->flags() & Qt::ItemIsEnabled))
        return;
    if (!QFileInfo(helperPath()).isExecutable()) {
        m_status->setText(QStringLiteral("⚠︎ Нет FolixRecover рядом с программой — переустановите Folix."));
        return;
    }
    m_device = QStringLiteral("/dev/r") + disk->data(0, Qt::UserRole).toString();
    m_diskName = disk->text(0);
    m_list->clear();
    m_found = 0;
    m_hidden = 0;
    m_fs.clear();
    m_stopped = false;
    m_showOut->setVisible(false);
    m_asRoot = ::access(QFile::encodeName(m_device).constData(), R_OK) != 0;
    m_run = Run::Scan;
    m_bar->setRange(0, 0);
    m_bar->setVisible(true);
    m_status->setText(m_asRoot ? QStringLiteral("macOS спросит пароль администратора — без него диск напрямую не прочитать.")
                               : QStringLiteral("Сканирую…"));
    updateButtons();
    updateCount();
    QStringList args{QStringLiteral("scan"), m_device};
    if (m_asRoot)   // FolixRecover drops root once the disk is open
        args << QStringLiteral("--owner") << QStringLiteral("%1:%2").arg(::getuid()).arg(::getgid());
    start(args,
          QStringLiteral("Folix прочитает диск напрямую, чтобы найти удалённые файлы. Ничего на диск записано не будет."));
}

void RecoveryWindow::restore()
{
    QList<QTreeWidgetItem*> items;
    for (QTreeWidgetItem* it : m_list->selectedItems()) {
        if (!it->isHidden())
            items << it;
    }
    if (items.isEmpty())
        return;
    qint64 total = 0;
    bool overwritten = false;
    for (const QTreeWidgetItem* it : std::as_const(items)) {
        total += it->data(NameCol, kSizeRole).toLongLong();
        overwritten = overwritten || it->data(NameCol, kQualityRole).toInt() == 2;
    }
    if (overwritten
        && !Dialogs::confirm(this, QStringLiteral("Часть файлов уже перезаписана"),
                             QStringLiteral("На месте некоторых выбранных файлов уже лежат другие данные — "
                                            "скорее всего, они не откроются. Всё равно восстановить?"),
                             QStringLiteral("Восстановить")))
        return;

    const QString dir = QFileDialog::getExistingDirectory(this, QStringLiteral("Куда сохранить восстановленные файлы"),
                                                          QStandardPaths::writableLocation(QStandardPaths::DesktopLocation));
    if (dir.isEmpty())
        return;
    const QStorageInfo storage(dir);
    if (wholeDisk(QString::fromLocal8Bit(storage.device())) == wholeDisk(m_device)) {
        Dialogs::error(this, QStringLiteral("Нужна папка на другом диске"),
                       QStringLiteral("Восстановленные файлы нельзя сохранять на тот же диск: запись может затереть то, "
                                      "что ещё не восстановлено. Выберите папку на другом диске — например, на Mac."));
        return;
    }
    if (storage.bytesAvailable() >= 0 && storage.bytesAvailable() < total + (16 << 20)) {
        Dialogs::error(this, QStringLiteral("Не хватает места"),
                       QStringLiteral("Нужно %1, а в выбранном месте свободно %2.")
                           .arg(Tools::humanSize(total), Tools::humanSize(storage.bytesAvailable())));
        return;
    }
    QString label = m_diskName.section(QStringLiteral(" ("), 0, 0);
    label.replace(QLatin1Char('/'), QLatin1Char('_')).replace(QLatin1Char(':'), QLatin1Char('_'));
    const QString sub = QStringLiteral("Восстановлено — %1 — %2")
                            .arg(label, QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH.mm.ss")));
    m_outDir = QDir(dir).filePath(sub);
    if (!QDir().mkpath(m_outDir)) {
        Dialogs::error(this, QStringLiteral("Не удалось создать папку"), m_outDir);
        return;
    }

    // What to copy, one line per file: cluster, size, chain, time, original path.
    const QString spec = m_tmp.filePath(QStringLiteral("spec-%1.txt").arg(m_seq + 1));
    QFile f(spec);
    if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
        Dialogs::error(this, QStringLiteral("Не удалось подготовить восстановление"), f.errorString());
        return;
    }
    for (const QTreeWidgetItem* it : std::as_const(items)) {
        QString rel = it->data(NameCol, kDirRole).toString() + QLatin1Char('/') + it->data(NameCol, kNameRole).toString();
        while (rel.startsWith(QLatin1Char('/')))
            rel.remove(0, 1);
        f.write(QStringLiteral("%1\t%2\t%3\t%4\t%5\n")
                    .arg(it->data(NameCol, kClusterRole).toLongLong())
                    .arg(it->data(NameCol, kSizeRole).toLongLong())
                    .arg(it->data(NameCol, kChainRole).toBool() ? 1 : 0)
                    .arg(it->data(NameCol, kMtimeRole).toLongLong())
                    .arg(rel)
                    .toUtf8());
    }
    f.close();

    m_restored = 0;
    m_failures.clear();
    m_stopped = false;
    m_showOut->setVisible(false);
    m_asRoot = ::access(QFile::encodeName(m_device).constData(), R_OK) != 0;
    m_run = Run::Restore;
    m_bar->setRange(0, 1000);
    m_bar->setValue(0);
    m_bar->setVisible(true);
    m_status->setText(m_asRoot ? QStringLiteral("macOS спросит пароль администратора — без него диск напрямую не прочитать.")
                               : QStringLiteral("Восстанавливаю…"));
    updateButtons();
    QStringList args{QStringLiteral("restore"), m_device, spec, m_outDir};
    if (m_asRoot)   // FolixRecover drops root once the disk is open, files are written as the user
        args << QStringLiteral("--owner") << QStringLiteral("%1:%2").arg(::getuid()).arg(::getgid());
    start(args, QStringLiteral("Folix прочитает диск напрямую и скопирует найденные файлы в выбранную папку."));
}

void RecoveryWindow::start(const QStringList& args, const QString& prompt)
{
    m_pending.clear();
    m_error.clear();
    m_batch.clear();
    ++m_seq;
    // The app creates the output file, so a helper running as root only writes into it.
    const QString outPath = m_tmp.filePath(QStringLiteral("out-%1.jsonl").arg(m_seq));
    {
        QFile f(outPath);
        if (!f.open(QIODevice::WriteOnly | QIODevice::Truncate)) {
            m_error = QStringLiteral("Не удалось создать временный файл: ") + f.errorString();
            m_run = Run::None;
            m_bar->setVisible(false);
            m_status->setText(QStringLiteral("⚠︎ ") + m_error);
            updateButtons();
            return;
        }
    }
    m_stopPath = m_tmp.filePath(QStringLiteral("stop-%1").arg(m_seq));
    QStringList full = args;
    full << QStringLiteral("--out") << outPath << QStringLiteral("--stop") << m_stopPath;
    m_out.close();
    m_out.setFileName(outPath);
    (void)m_out.open(QIODevice::ReadOnly | QIODevice::Unbuffered);

    m_proc = new QProcess(this);
    connect(m_proc, &QProcess::finished, this, [this](int code) { finished(code); });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            m_error = QStringLiteral("Не удалось запустить FolixRecover.");
            finished(-1);
        }
    });
    if (m_asRoot) {
        // macOS shows its own password dialog; every argument is quoted for the shell, then for AppleScript.
        QStringList cmd{shellQuote(helperPath())};
        for (const QString& a : std::as_const(full))
            cmd << shellQuote(a);
        const QString script = QStringLiteral("do shell script %1 with prompt %2 with administrator privileges")
                                   .arg(appleScriptString(cmd.join(QLatin1Char(' '))), appleScriptString(prompt));
        m_proc->start(QStringLiteral("/usr/bin/osascript"), {QStringLiteral("-e"), script});
    } else {
        m_proc->start(helperPath(), full);
    }
    m_poll.start();
}

void RecoveryWindow::stop()
{
    if (m_run == Run::None || m_stopPath.isEmpty())
        return;
    QFile f(m_stopPath);
    (void)f.open(QIODevice::WriteOnly);   // FolixRecover checks for this file and stops
    m_status->setText(QStringLiteral("Останавливаю…"));
    m_scan->setEnabled(false);
    m_restore->setEnabled(false);
    // Still waiting for the password: close the dialog.
    QTimer::singleShot(1500, this, [this, proc = QPointer<QProcess>(m_proc)] {
        if (proc && proc == m_proc && proc->state() != QProcess::NotRunning)
            proc->kill();
    });
}

void RecoveryWindow::poll()
{
    m_pending += m_out.readAll();
    qsizetype nl;
    while ((nl = m_pending.indexOf('\n')) >= 0) {
        const QByteArray line = m_pending.left(nl);
        m_pending.remove(0, nl + 1);
        const QJsonDocument doc = QJsonDocument::fromJson(line);
        if (doc.isObject())
            handle(doc.object());
    }
    if (!m_batch.isEmpty()) {
        m_list->setSortingEnabled(false);
        m_list->addTopLevelItems(m_batch);
        m_batch.clear();
        m_list->setSortingEnabled(true);
        applyFilter();
        updateCount();
    }
}

void RecoveryWindow::handle(const QJsonObject& o)
{
    const QString type = o.value(QLatin1String("type")).toString();
    if (type == QLatin1String("info")) {
        m_fs = o.value(QLatin1String("fs")).toString();
    } else if (type == QLatin1String("file")) {
        addFile(o);
    } else if (type == QLatin1String("progress")) {
        if (m_run == Run::Scan) {
            m_status->setText(QStringLiteral("Сканирую %1… папок: %2, найдено файлов: %3")
                                  .arg(m_fs, QString::number(o.value(QLatin1String("dirs")).toInteger()),
                                       QString::number(m_found)));
        } else {
            const double total = o.value(QLatin1String("total")).toDouble();
            if (total > 0)
                m_bar->setValue(int(o.value(QLatin1String("bytes")).toDouble() * 1000 / total));
            m_status->setText(QStringLiteral("Восстанавливаю… %1 из %2")
                                  .arg(Tools::humanSize(qint64(o.value(QLatin1String("bytes")).toDouble())),
                                       Tools::humanSize(qint64(total))));
        }
    } else if (type == QLatin1String("restored")) {
        ++m_restored;
    } else if (type == QLatin1String("failed")) {
        m_failures << o.value(QLatin1String("name")).toString() + QStringLiteral(": ") + o.value(QLatin1String("detail")).toString();
    } else if (type == QLatin1String("done")) {
        m_stopped = o.value(QLatin1String("stopped")).toBool();
    } else if (type == QLatin1String("error")) {
        m_error = errorText(o.value(QLatin1String("code")).toString(), o.value(QLatin1String("detail")).toString());
    }
}

void RecoveryWindow::addFile(const QJsonObject& o)
{
    const QString dir = o.value(QLatin1String("dir")).toString();
    const QString name = o.value(QLatin1String("name")).toString();
    if (isServiceFile(dir, name)) {
        ++m_hidden;
        return;
    }
    ++m_found;
    const qint64 size = qint64(o.value(QLatin1String("size")).toDouble());
    const qint64 mtime = qint64(o.value(QLatin1String("mtime")).toDouble());
    const int quality = o.value(QLatin1String("quality")).toInt();

    auto* item = new ResultItem;
    Entry e;
    e.name = name;
    item->setIcon(NameCol, fileIcon(classify(e).cat));
    item->setText(NameCol, name);
    item->setToolTip(NameCol, name);
    if (name.startsWith(QLatin1Char('_')))
        item->setToolTip(NameCol, QStringLiteral("Первая буква имени не сохранилась при удалении"));
    item->setText(DirCol, dir);
    item->setToolTip(DirCol, o.value(QLatin1String("inDeletedDir")).toBool() ? dir + QStringLiteral(" — папка тоже удалена") : dir);
    item->setText(SizeCol, Tools::humanSize(size));
    item->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
    item->setData(SizeCol, kSortRole, size);
    if (mtime > 0) {
        item->setText(DateCol, QDateTime::fromSecsSinceEpoch(mtime).toString(QStringLiteral("dd.MM.yyyy HH:mm")));
        item->setData(DateCol, kSortRole, mtime);
    }
    static const QColor good(52, 199, 89), partly(255, 159, 10), gone(255, 69, 58);
    item->setText(StateCol, quality == 0   ? QStringLiteral("хорошо")
                            : quality == 1 ? QStringLiteral("частично перезаписан")
                                           : QStringLiteral("перезаписан"));
    item->setForeground(StateCol, quality == 0 ? good : quality == 1 ? partly : gone);
    item->setToolTip(StateCol, quality == 0   ? QStringLiteral("Место файла на диске свободно — скорее всего, он вернётся целым")
                               : quality == 1 ? QStringLiteral("Часть места файла уже занята другими данными")
                                              : QStringLiteral("На месте файла уже другие данные"));
    item->setData(StateCol, kSortRole, quality);

    item->setData(NameCol, kClusterRole, qint64(o.value(QLatin1String("cluster")).toDouble()));
    item->setData(NameCol, kChainRole, o.value(QLatin1String("chain")).toBool());
    item->setData(NameCol, kMtimeRole, mtime);
    item->setData(NameCol, kQualityRole, quality);
    item->setData(NameCol, kDirRole, dir);
    item->setData(NameCol, kNameRole, name);
    item->setData(NameCol, kSizeRole, size);
    m_batch << item;
}

void RecoveryWindow::applyFilter()
{
    const QString f = m_filter->text().trimmed();
    for (int i = 0; i < m_list->topLevelItemCount(); ++i) {
        QTreeWidgetItem* it = m_list->topLevelItem(i);
        it->setHidden(!f.isEmpty() && !it->text(NameCol).contains(f, Qt::CaseInsensitive)
                      && !it->text(DirCol).contains(f, Qt::CaseInsensitive));
    }
}

void RecoveryWindow::finished(int exitCode)
{
    if (!m_proc)
        return;
    poll();
    m_poll.stop();
    const QString err = QString::fromLocal8Bit(m_proc->readAllStandardError()).trimmed();
    m_proc->deleteLater();
    m_proc = nullptr;
    m_out.close();
    if (m_error.isEmpty() && exitCode != 0) {
        if (m_asRoot && err.contains(QLatin1String("-128")))
            m_error = QStringLiteral("Отменено — пароль администратора не введён.");
        else if (!m_stopped && !QFile::exists(m_stopPath))
            m_error = err.isEmpty() ? QStringLiteral("FolixRecover завершился с ошибкой.") : err;
    }
    const Run run = m_run;
    m_run = Run::None;
    m_bar->setVisible(false);
    const bool stopped = m_stopped || QFile::exists(m_stopPath);

    if (run == Run::Scan) {
        QString text;
        if (!m_error.isEmpty() && m_found == 0) {
            text = QStringLiteral("⚠︎ ") + m_error;
        } else {
            text = m_found ? QStringLiteral("Найдено удалённых файлов: %1").arg(m_found)
                           : QStringLiteral("Удалённых файлов не найдено");
            if (!m_fs.isEmpty())
                text += QStringLiteral(" · %1").arg(m_fs);
            if (m_hidden)
                text += QStringLiteral(" · служебных файлов macOS скрыто: %1").arg(m_hidden);
            if (stopped)
                text += QStringLiteral(" · сканирование остановлено");
        }
        m_status->setText(text);
    } else if (run == Run::Restore) {
        if (!m_error.isEmpty() && m_restored == 0) {
            m_status->setText(QStringLiteral("⚠︎ ") + m_error);
        } else {
            m_status->setText(QStringLiteral("Восстановлено файлов: %1 — в папку «%2»%3")
                                  .arg(m_restored)
                                  .arg(QFileInfo(m_outDir).fileName(), stopped ? QStringLiteral(" · остановлено") : QString()));
            m_showOut->setVisible(m_restored > 0);
        }
        if (!m_failures.isEmpty())
            Dialogs::error(this, QStringLiteral("Не все файлы восстановлены"),
                           QStringLiteral("Не удалось восстановить: %1").arg(m_failures.size()), m_failures);
    }
    updateButtons();
    updateCount();
}

void RecoveryWindow::closeEvent(QCloseEvent* e)
{
    if (m_proc) {
        if (!m_stopPath.isEmpty()) {
            QFile f(m_stopPath);
            (void)f.open(QIODevice::WriteOnly);
        }
        if (!m_proc->waitForFinished(2000))
            m_proc->kill();
        m_proc->waitForFinished(1000);
    }
    QWidget::closeEvent(e);
}

} // namespace

void Recovery::open(QWidget* parent)
{
    Q_UNUSED(parent)
    if (!g_window)
        g_window = new RecoveryWindow;
    g_window->show();
    g_window->raise();
    g_window->activateWindow();
}

#else

void Recovery::open(QWidget* parent)
{
    Dialogs::info(parent, QStringLiteral("Недавно удалённые"), QStringLiteral("Пока доступно только на Mac."));
}

#endif
