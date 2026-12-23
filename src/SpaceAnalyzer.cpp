#include "SpaceAnalyzer.h"

#include "FileTypes.h"
#include "Platform.h"
#include "SizeIndex.h"
#include "Tools.h"

#include <QApplication>
#include <QFileInfo>
#include <QDateTime>
#include <QAction>
#include <QClipboard>
#include <QDir>
#include <QGuiApplication>
#include <QMenu>
#include <QFileIconProvider>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLocale>
#include <QPainter>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QStorageInfo>
#include <QStyledItemDelegate>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent>

namespace {

enum Column { NameCol, SizeCol, ShareCol };
constexpr int kPathRole = Qt::UserRole;
constexpr int kDirRole = Qt::UserRole + 1;
constexpr int kShareRole = Qt::UserRole + 2;   // 0..1 of the folder shown
constexpr int kAppRole = Qt::UserRole + 3;     // a program in the "Приложения" view

// "Приложения": not a real folder but every program on the Mac in one list.
const QString& appsView()
{
    static const QString v = QStringLiteral("folix:apps");
    return v;
}

bool hasAppsView(const BackendPtr& b, const QString& root)
{
#ifdef Q_OS_MACOS
    return b->isLocal() && root == QLatin1String("/");
#else
    Q_UNUSED(b)
    Q_UNUSED(root)
    return false;
#endif
}

// Every .app in the usual places, including folders like Utilities; not inside other apps.
QStringList findApps()
{
    QStringList out;
    std::function<void(const QString&, int)> walk = [&](const QString& dir, int depth) {
        const auto infos = QDir(dir).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks);
        for (const QFileInfo& fi : infos) {
            if (fi.fileName().endsWith(QLatin1String(".app")))
                out << fi.absoluteFilePath();
            else if (depth < 3)
                walk(fi.absoluteFilePath(), depth + 1);
        }
    };
    for (const QString& root : {QStringLiteral("/Applications"), QDir::homePath() + QStringLiteral("/Applications"),
                                QStringLiteral("/System/Applications")}) {
        if (QFileInfo(root).isDir())
            walk(root, 0);
    }
    return out;
}

QIcon appIcon(const QString& path)
{
    static QHash<QString, QIcon> cache;
    static QFileIconProvider provider;
    auto it = cache.find(path);
    if (it == cache.end())
        it = cache.insert(path, provider.icon(QFileInfo(path)));
    return *it;
}

struct Listing {
    QList<Entry> entries;
    QStringList apps;
};

const QColor kBar(10, 132, 255);

// The "Доля" column: a rounded bar and the percentage.
class ShareDelegate : public QStyledItemDelegate {
public:
    using QStyledItemDelegate::QStyledItemDelegate;

    void paint(QPainter* p, const QStyleOptionViewItem& option, const QModelIndex& index) const override
    {
        QStyleOptionViewItem opt = option;
        initStyleOption(&opt, index);
        opt.text.clear();
        opt.widget->style()->drawControl(QStyle::CE_ItemViewItem, &opt, p, opt.widget);

        const double share = index.data(kShareRole).toDouble();
        if (share < 0)
            return;
        const QRect r = option.rect.adjusted(6, 0, -6, 0);
        const int textWidth = option.fontMetrics.horizontalAdvance(QStringLiteral("100 %")) + 8;
        const QRectF track(r.left(), r.center().y() - 4, r.width() - textWidth, 8);
        p->save();
        p->setRenderHint(QPainter::Antialiasing);
        p->setPen(Qt::NoPen);
        QColor trackColor = option.palette.color(QPalette::PlaceholderText);
        trackColor.setAlpha(45);
        p->setBrush(trackColor);
        p->drawRoundedRect(track, 4, 4);
        if (share > 0) {
            QRectF fill = track;
            fill.setWidth(qMax(8.0, track.width() * share));
            p->setBrush(kBar);
            p->drawRoundedRect(fill, 4, 4);
        }
        p->setPen(option.state & QStyle::State_Selected ? option.palette.color(QPalette::HighlightedText)
                                                         : option.palette.color(QPalette::Text));
        const QString percent = share >= 0.005 || share == 0 ? QStringLiteral("%1 %").arg(qRound(share * 100))
                                                             : QStringLiteral("<1 %");
        p->drawText(QRectF(track.right() + 4, r.top(), textWidth, r.height()), Qt::AlignRight | Qt::AlignVCenter, percent);
        p->restore();
    }
};

QPointer<SpaceAnalyzer> g_window;

} // namespace

QString SpaceAnalyzer::scanRoot(const BackendPtr& b, const QString& dir)
{
    if (!b->isLocal())
        return b->homePath();
#ifdef Q_OS_WIN
    return dir.size() >= 2 && dir[1] == QLatin1Char(':') ? dir.left(2).toUpper() : QStringLiteral("C:");
#else
    if (dir.startsWith(QLatin1String("/Volumes/"))) {
        const QString volume = QStringLiteral("/Volumes/") + dir.section(QLatin1Char('/'), 2, 2);
        if (!SizeIndex::localRootFor(volume).isEmpty())
            return volume;   // an external drive (not the "Macintosh HD" link to the system disk)
    }
    return QStringLiteral("/");   // the whole Mac
#endif
}

void SpaceAnalyzer::open(const BackendPtr& b, const QString& startDir, OpenInPanel openInPanel)
{
    if (!b)
        return;
    const QString root = scanRoot(b, startDir);
    if (g_window && (g_window->m_backend->id() != b->id() || g_window->m_root != root))
        g_window->close();
    if (!g_window)
        g_window = new SpaceAnalyzer(b, root, std::move(openInPanel));
    g_window->show();
    g_window->raise();
    g_window->activateWindow();
}

SpaceAnalyzer::SpaceAnalyzer(const BackendPtr& b, const QString& root, OpenInPanel openInPanel)
    : m_backend(b), m_root(root), m_dir(root), m_openInPanel(std::move(openInPanel))
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QStringLiteral("Анализ места"));
    resize(760, 620);

    m_title = new QLabel(this);
    QFont tf = m_title->font();
    tf.setBold(true);
    tf.setPointSizeF(tf.pointSizeF() + 3);
    m_title->setFont(tf);

    m_disk = new QLabel(this);
    m_disk->setForegroundRole(QPalette::PlaceholderText);
    m_diskBar = new QProgressBar(this);
    m_diskBar->setTextVisible(false);
    m_diskBar->setMaximumHeight(10);
    m_diskBar->setRange(0, 1000);

    m_status = new QLabel(this);
    m_scanBar = new QProgressBar(this);
    m_scanBar->setRange(0, 0);
    m_scanBar->setTextVisible(false);
    m_scanBar->setMaximumHeight(8);

    m_up = new QPushButton(QStringLiteral("↑ Наверх"), this);
    m_up->setAutoDefault(false);
    m_path = new QLabel(this);
    m_path->setTextFormat(Qt::PlainText);
    m_path->setTextInteractionFlags(Qt::TextSelectableByMouse);
    auto* pathRow = new QHBoxLayout;
    pathRow->addWidget(m_up);
    pathRow->addWidget(m_path, 1);

    m_list = new QTreeWidget(this);
    m_list->setColumnCount(3);
    m_list->setHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Размер"), QStringLiteral("Доля")});
    m_list->setRootIsDecorated(false);
    m_list->setUniformRowHeights(true);
    m_list->setAlternatingRowColors(true);
    m_list->setIconSize(QSize(20, 20));
    m_list->setItemDelegateForColumn(ShareCol, new ShareDelegate(m_list));
    m_list->header()->setStretchLastSection(false);
    m_list->header()->setSectionResizeMode(NameCol, QHeaderView::Stretch);
    m_list->header()->resizeSection(SizeCol, 100);
    m_list->header()->resizeSection(ShareCol, 220);
    m_list->headerItem()->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);

    m_open = new QPushButton(QStringLiteral("Открыть в панели"), this);
    m_reveal = new QPushButton(QStringLiteral("Показать в ") + Platform::fileManagerName(), this);
    m_reveal->setVisible(b->isLocal());
    m_rescan = new QPushButton(QStringLiteral("Пересканировать"), this);
#ifdef Q_OS_MACOS
    m_rescan->setToolTip(QStringLiteral("Перечитать то, что изменилось. С клавишей ⌥ — просканировать всё заново"));
#endif
    m_copy = new QPushButton(QStringLiteral("Копировать путь"), this);
    for (QPushButton* btn : {m_up, m_open, m_reveal, m_rescan, m_copy}) {
        btn->setAutoDefault(false);
        btn->setMinimumWidth(btn->sizeHint().width() + 8);
    }
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(m_rescan);
    buttons->addStretch();
    buttons->addWidget(m_copy);
    buttons->addWidget(m_reveal);
    buttons->addWidget(m_open);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 14);
    layout->setSpacing(8);
    layout->addWidget(m_title);
    layout->addWidget(m_disk);
    layout->addWidget(m_diskBar);
    layout->addSpacing(4);
    layout->addWidget(m_status);
    layout->addWidget(m_scanBar);
    layout->addLayout(pathRow);
    layout->addWidget(m_list, 1);
    layout->addLayout(buttons);

    connect(m_up, &QPushButton::clicked, this, [this] {
        if (m_dir == appsView())
            showFolder(m_root);
        else if (m_dir != m_root)
            showFolder(parentPath(m_dir));
    });
    connect(m_list, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (item->data(NameCol, kDirRole).toBool())
            showFolder(item->data(NameCol, kPathRole).toString());
    });
    connect(m_open, &QPushButton::clicked, this, [this] {
        const QTreeWidgetItem* item = m_list->currentItem();
        // A program opens the folder it lies in; a folder opens itself.
        const QString path = item && item->data(NameCol, kAppRole).toBool() ? parentPath(selectedPath()) : selectedPath();
        if (m_openInPanel && path != appsView())
            m_openInPanel(path);
    });
    connect(m_reveal, &QPushButton::clicked, this, [this] {
        const QString path = selectedPath();
        Platform::reveal(path == appsView() ? QStringLiteral("/Applications") : path);
    });
    connect(m_rescan, &QPushButton::clicked, this, [this] {
        start(QApplication::keyboardModifiers() & Qt::AltModifier);
    });
    connect(m_copy, &QPushButton::clicked, this, &SpaceAnalyzer::copyPath);

    // ⌘C and the right-click menu on the list
    auto* copyAction = new QAction(QStringLiteral("Копировать путь"), m_list);
    copyAction->setShortcut(QKeySequence::Copy);
    copyAction->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(copyAction, &QAction::triggered, this, &SpaceAnalyzer::copyPath);
    m_list->addAction(copyAction);
    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QWidget::customContextMenuRequested, this, [this, copyAction](const QPoint& pos) {
        QTreeWidgetItem* item = m_list->itemAt(pos);
        if (!item)
            return;
        m_list->setCurrentItem(item);
        QMenu menu(this);
        menu.addAction(copyAction);
        if (m_reveal->isVisible())
            menu.addAction(m_reveal->text(), m_reveal, &QPushButton::click);
        menu.addAction(m_open->text(), m_open, &QPushButton::click);
        menu.exec(m_list->viewport()->mapToGlobal(pos));
    });

    SizeIndex& index = SizeIndex::instance();
    connect(&index, &SizeIndex::progress, this, [this](const QString& id) {
        if (id == m_backend->id())
            updateState();
    });
    connect(&index, &SizeIndex::changed, this, [this](const QString& id) {
        if (id == m_backend->id())
            updateState();
    });
    connect(&index, &SizeIndex::finished, this, [this](const QString& id) {
        if (id != m_backend->id())
            return;
        updateState();
        showFolder(m_dir);   // the whole list again, with the new sizes
    });

    // Title and disk usage
    QString name;
    qint64 total = -1, free = -1;
    if (b->isLocal()) {
        const QStorageInfo storage(m_root == QLatin1String("/") ? QStringLiteral("/System/Volumes/Data") : m_root + QLatin1Char('/'));
        name = m_root == QLatin1String("/") ? Platform::localName() : storage.displayName();
        total = storage.bytesTotal();
        free = storage.bytesAvailable();
    } else {
        name = b->title();
        try {
            free = b->freeSpace(m_root);
        } catch (const FsError&) {
        }
    }
    m_title->setText(QStringLiteral("Анализ места — ") + name);
    if (total > 0 && free >= 0) {
        m_disk->setText(QStringLiteral("Занято %1 из %2 · свободно %3")
                            .arg(Tools::humanSize(total - free), Tools::humanSize(total), Tools::humanSize(free)));
        m_diskBar->setValue(int((total - free) * 1000 / total));
    } else {
        m_disk->setText(free >= 0 ? QStringLiteral("Свободно %1").arg(Tools::humanSize(free)) : QString());
        m_diskBar->setVisible(false);
    }

    start(false);
}

void SpaceAnalyzer::start(bool force)
{
    SizeIndex& index = SizeIndex::instance();
    // Only what changed since the last scan is read again; "Пересканировать" with ⌥ reads it all.
    if (force)
        index.ensure(m_backend, m_root, true);
    else
        index.update(m_backend, m_root);
    updateState();
    showFolder(m_dir);
}

void SpaceAnalyzer::updateState()
{
    const SizeIndex& index = SizeIndex::instance();
    const QString id = m_backend->id();
    const bool scanning = index.scanning(id, m_root);
    m_scanBar->setVisible(scanning);
    m_rescan->setEnabled(!scanning);
    static const QLocale ru(QLocale::Russian);
    if (scanning && index.catchingUp(id, m_root)) {
        m_status->setText(QStringLiteral("Обновляю то, что изменилось с прошлого скана…"));
    } else if (scanning) {
        m_status->setText(QStringLiteral("Сканирую… просмотрено %1 файлов").arg(ru.toString(index.scannedFiles(id, m_root))));
    } else if (!index.lastError(id, m_root).isEmpty()) {
        m_status->setText(QStringLiteral("⚠︎ ") + index.lastError(id, m_root));
    } else {
        const qint64 total = index.size(id, m_root);
        const QDateTime at = index.scannedAt(id, m_root);
        m_status->setText(total >= 0 ? QStringLiteral("Файлы занимают %1 · скан от %2")
                                           .arg(Tools::humanSize(total), at.toString(QStringLiteral("dd.MM HH:mm")))
                                     : QString());
    }
}

void SpaceAnalyzer::showFolder(const QString& dir)
{
    m_dir = dir;
    const bool apps = dir == appsView();
    m_up->setEnabled(dir != m_root);
    m_path->setText(apps ? QStringLiteral("Приложения — все программы на Mac") : QDir::toNativeSeparators(dir));
    const bool withApps = hasAppsView(m_backend, m_root) && (apps || dir == m_root);
    const quint64 gen = ++m_listGen;
    const BackendPtr b = m_backend;
    auto* watcher = new QFutureWatcher<Listing>(this);
    connect(watcher, &QFutureWatcher<Listing>::finished, this, [this, watcher, gen, dir, apps] {
        const Listing l = watcher->result();
        watcher->deleteLater();
        if (gen != m_listGen)
            return;
        if (apps)
            fillApps(l.apps);
        else
            fillList(dir, l.entries, l.apps);
    });
    watcher->setFuture(QtConcurrent::run([b, dir, apps, withApps]() -> Listing {
        Listing l;
        if (withApps)
            l.apps = findApps();
        if (apps)
            return l;
        try {
            l.entries = b->list(dir);
            groupSplitParts(l.entries);
        } catch (const FsError&) {
        }
        return l;
    }));
}

void SpaceAnalyzer::fillList(const QString& dir, const QList<Entry>& entries, const QStringList& apps)
{
    const SizeIndex& index = SizeIndex::instance();
    const QString id = m_backend->id();
    const bool scanning = index.scanning(id, m_root);

    struct Row {
        Entry e;
        qint64 size;
    };
    QList<Row> rows;
    qint64 total = 0;
    for (const Entry& e : entries) {
        if (e.isLink)
            continue;
        const QString path = joinPath(dir, e.name);
        qint64 size = e.isDir ? index.size(id, path) : qMax<qint64>(0, e.size);
        // Empty and skipped entries (system links, devices) say nothing about space.
        if (!scanning && size <= 0)
            continue;
        rows.append({e, size});
        total += qMax<qint64>(0, size);
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.size > b.size; });

    m_list->clear();
    auto sizeText = [scanning](qint64 size) {
        return size >= 0 ? Tools::humanSize(size) : (scanning ? QStringLiteral("считаю…") : QStringLiteral("—"));
    };

    // "Приложения" on top: all programs together (they are counted in their own folders too).
    if (!apps.isEmpty()) {
        qint64 appsTotal = 0;
        for (const QString& a : apps)
            appsTotal += qMax<qint64>(0, index.size(id, a));
        auto* item = new QTreeWidgetItem(m_list);
        item->setText(NameCol, QStringLiteral("Приложения"));
        item->setToolTip(NameCol, QStringLiteral("Все программы на Mac в одном списке: %1 шт.").arg(apps.size()));
        item->setIcon(NameCol, placeIcon(QStringLiteral("apps")));
        QFont f = item->font(NameCol);
        f.setBold(true);
        item->setFont(NameCol, f);
        item->setData(NameCol, kPathRole, appsView());
        item->setData(NameCol, kDirRole, true);
        item->setText(SizeCol, sizeText(appsTotal > 0 ? appsTotal : -1));
        item->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(ShareCol, kShareRole, appsTotal > 0 && total > 0 ? double(appsTotal) / double(total) : -1.0);
    }

    for (const Row& r : std::as_const(rows)) {
        auto* item = new QTreeWidgetItem(m_list);
        item->setText(NameCol, r.e.name);
        item->setIcon(NameCol, fileIcon(classify(r.e).cat));
        item->setData(NameCol, kPathRole, joinPath(dir, r.e.name));
        item->setData(NameCol, kDirRole, r.e.isDir);
        item->setText(SizeCol, sizeText(r.size));
        item->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(ShareCol, kShareRole, r.size >= 0 && total > 0 ? double(r.size) / double(total) : -1.0);
    }
    if (m_list->topLevelItemCount() > 0)
        m_list->setCurrentItem(m_list->topLevelItem(apps.isEmpty() ? 0 : qMin(1, m_list->topLevelItemCount() - 1)));
}

void SpaceAnalyzer::fillApps(const QStringList& apps)
{
    const SizeIndex& index = SizeIndex::instance();
    const QString id = m_backend->id();
    const bool scanning = index.scanning(id, m_root);

    struct Row {
        QString path;
        qint64 size;
    };
    QList<Row> rows;
    qint64 total = 0;
    for (const QString& a : apps) {
        const qint64 size = index.size(id, a);
        rows.append({a, size});
        total += qMax<qint64>(0, size);
    }
    std::sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) { return a.size > b.size; });

    m_list->clear();
    for (const Row& r : std::as_const(rows)) {
        auto* item = new QTreeWidgetItem(m_list);
        QString name = QFileInfo(r.path).fileName();
        name.chop(4);   // ".app"
        item->setText(NameCol, name);
        item->setToolTip(NameCol, QDir::toNativeSeparators(r.path));
        item->setIcon(NameCol, appIcon(r.path));
        item->setData(NameCol, kPathRole, r.path);
        item->setData(NameCol, kDirRole, false);
        item->setData(NameCol, kAppRole, true);
        item->setText(SizeCol, r.size >= 0 ? Tools::humanSize(r.size)
                                           : (scanning ? QStringLiteral("считаю…") : QStringLiteral("—")));
        item->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(ShareCol, kShareRole, r.size >= 0 && total > 0 ? double(r.size) / double(total) : -1.0);
    }
    if (!rows.isEmpty())
        m_list->setCurrentItem(m_list->topLevelItem(0));
}

// The path of the chosen row (a file too), or of the folder shown when nothing is chosen.
void SpaceAnalyzer::copyPath()
{
    const QTreeWidgetItem* item = m_list->currentItem();
    QString path = item ? item->data(NameCol, kPathRole).toString() : m_dir;
    if (path == appsView())
        path = QStringLiteral("/Applications");
    if (path.isEmpty())
        return;
    QGuiApplication::clipboard()->setText(m_backend->isLocal() ? QDir::toNativeSeparators(path) : path);
    m_status->setText(QStringLiteral("Путь скопирован: ") + path);
}

QString SpaceAnalyzer::selectedPath() const
{
    const QTreeWidgetItem* item = m_list->currentItem();
    if (!item)
        return m_dir;
    if (item->data(NameCol, kDirRole).toBool() || item->data(NameCol, kAppRole).toBool())
        return item->data(NameCol, kPathRole).toString();
    return m_dir;
}
