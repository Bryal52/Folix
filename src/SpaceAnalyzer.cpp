#include "SpaceAnalyzer.h"

#include "FileTypes.h"
#include "Platform.h"
#include "SizeIndex.h"
#include "Tools.h"

#include <QDir>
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
    for (QPushButton* btn : {m_up, m_open, m_reveal, m_rescan}) {
        btn->setAutoDefault(false);
        btn->setMinimumWidth(btn->sizeHint().width() + 8);
    }
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(m_rescan);
    buttons->addStretch();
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
        if (m_dir != m_root)
            showFolder(parentPath(m_dir));
    });
    connect(m_list, &QTreeWidget::itemActivated, this, [this](QTreeWidgetItem* item) {
        if (item->data(NameCol, kDirRole).toBool())
            showFolder(item->data(NameCol, kPathRole).toString());
    });
    connect(m_open, &QPushButton::clicked, this, [this] {
        const QString path = selectedPath();
        if (m_openInPanel)
            m_openInPanel(path);
    });
    connect(m_reveal, &QPushButton::clicked, this, [this] { Platform::reveal(selectedPath()); });
    connect(m_rescan, &QPushButton::clicked, this, [this] { start(true); });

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
    // Normally only what changed since the last scan is read again; "Пересканировать" does it all.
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
    m_up->setEnabled(dir != m_root);
    m_path->setText(QDir::toNativeSeparators(dir));
    const quint64 gen = ++m_listGen;
    const BackendPtr b = m_backend;
    auto* watcher = new QFutureWatcher<QList<Entry>>(this);
    connect(watcher, &QFutureWatcher<QList<Entry>>::finished, this, [this, watcher, gen, dir] {
        const QList<Entry> entries = watcher->result();
        watcher->deleteLater();
        if (gen == m_listGen)
            fillList(dir, entries);
    });
    watcher->setFuture(QtConcurrent::run([b, dir]() -> QList<Entry> {
        try {
            QList<Entry> entries = b->list(dir);
            groupSplitParts(entries);
            return entries;
        } catch (const FsError&) {
            return {};
        }
    }));
}

void SpaceAnalyzer::fillList(const QString& dir, const QList<Entry>& entries)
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
    for (const Row& r : std::as_const(rows)) {
        auto* item = new QTreeWidgetItem(m_list);
        item->setText(NameCol, r.e.name);
        item->setIcon(NameCol, fileIcon(classify(r.e).cat));
        item->setData(NameCol, kPathRole, joinPath(dir, r.e.name));
        item->setData(NameCol, kDirRole, r.e.isDir);
        item->setText(SizeCol, r.size >= 0 ? Tools::humanSize(r.size)
                                           : (scanning ? QStringLiteral("считаю…") : QStringLiteral("—")));
        item->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
        item->setData(ShareCol, kShareRole, r.size >= 0 && total > 0 ? double(r.size) / double(total) : -1.0);
    }
    if (!rows.isEmpty())
        m_list->setCurrentItem(m_list->topLevelItem(0));
}

QString SpaceAnalyzer::selectedPath() const
{
    const QTreeWidgetItem* item = m_list->currentItem();
    if (!item)
        return m_dir;
    return item->data(NameCol, kDirRole).toBool() ? item->data(NameCol, kPathRole).toString() : m_dir;
}
