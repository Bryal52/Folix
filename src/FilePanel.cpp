#include "FilePanel.h"

#include "ArchiveBackend.h"
#include "Archives.h"
#include "Devices.h"
#include "Dialogs.h"
#include "FileModel.h"
#include "FileTypes.h"
#include "Log.h"
#include "RowDelegate.h"
#include "Platform.h"
#include "Preview.h"

#include "../third_party/Packix/dialogs/Theme.h"
#include "SizeIndex.h"
#include "Tools.h"

#include <QUrl>
#include <QTimer>
#include <QDateTime>
#include <QAbstractItemView>
#include <QApplication>
#include <QCache>
#include <QCursor>
#include <QDrag>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMimeData>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QSignalBlocker>
#include <QScrollBar>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QStyle>
#include <QThreadPool>
#include <QToolButton>
#include <QVBoxLayout>
#include <QtConcurrent>

namespace {

const char* kPanelMime = "application/x-folix-panel";

struct ListResult {
    bool ok = false;
    QString error;
    QString unavailable;   // the device itself is gone
    std::shared_ptr<const FileItems> items;   // ready to show
    bool same = false;                        // nothing new since the folder was last open
};

// Folders seen lately, both panels together: opened again they are there at once, while the disk or
// the device is asked what has changed.
QCache<QString, std::shared_ptr<const FileItems>>& seenFolders()
{
    static QCache<QString, std::shared_ptr<const FileItems>> cache(100000);   // files in total, about 30 MB
    return cache;
}

bool sameItems(const FileItems& a, const FileItems& b)
{
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), [](const FileItem& x, const FileItem& y) {
        const Entry &e = x.entry, &f = y.entry;
        return x.modified == y.modified && e.size == f.size && e.isDir == f.isDir && e.hidden == f.hidden
            && e.name == f.name && e.parts == f.parts;
    });
}

} // namespace

// ---------------------------------------------------------------------------

void DeviceCombo::showPopup()
{
    emit aboutToShowPopup();
    QComboBox::showPopup();
}

// ---------------------------------------------------------------------------

bool PanelView::event(QEvent* event)
{
    // Tab switches panels instead of moving keyboard focus around.
    if (event->type() == QEvent::KeyPress) {
        auto* k = static_cast<QKeyEvent*>(event);
        if (k->key() == Qt::Key_Tab || k->key() == Qt::Key_Backtab) {
            emit switchRequested();
            return true;
        }
    }
    return QTreeView::event(event);
}

void PanelView::keyPressEvent(QKeyEvent* event)
{
    const bool cmd = event->modifiers() & Qt::ControlModifier;
    switch (event->key()) {
    case Qt::Key_Return:
    case Qt::Key_Enter:
        emit openRequested();
        return;
    case Qt::Key_Backspace:
        if (event->modifiers() == Qt::NoModifier) {
            emit upRequested();
            return;
        }
        break;
    case Qt::Key_Space:
        if (event->modifiers() == Qt::NoModifier) {
            emit sizeRequested();
            return;
        }
        break;
    case Qt::Key_Down:
        if (cmd) {
            emit openRequested();
            return;
        }
        break;
    case Qt::Key_Up:
        if (cmd) {
            emit upRequested();
            return;
        }
        break;
    default:
        break;
    }
    QTreeView::keyPressEvent(event);
}

void PanelView::focusInEvent(QFocusEvent* event)
{
    QTreeView::focusInEvent(event);
    emit focused();
}

void PanelView::startDrag(Qt::DropActions)
{
    auto* panel = qobject_cast<FilePanel*>(parentWidget());
    if (!panel)
        return;
    const QList<Entry> items = panel->selectedEntries();
    if (items.isEmpty())
        return;

    auto* mime = new QMimeData;
    mime->setData(QString::fromLatin1(kPanelMime), QByteArray::number(quintptr(this)));
    if (panel->backend() && panel->backend()->isLocal()) {
        QList<QUrl> urls;
        for (const Entry& e : items) {
            for (const QString& n : realNames(e))
                urls << QUrl::fromLocalFile(joinPath(panel->dir(), n));
        }
        mime->setUrls(urls);   // lets you drag files out to Finder
    }
    auto* drag = new QDrag(this);
    drag->setMimeData(mime);
    drag->setPixmap(fileIcon(classify(items.first()).cat).pixmap(40, 40));
    drag->exec(Qt::CopyAction | Qt::MoveAction, Qt::CopyAction);
}

bool PanelView::acceptable(const QMimeData* mime) const
{
    if (mime->hasFormat(QString::fromLatin1(kPanelMime)))
        return mime->data(QString::fromLatin1(kPanelMime)).toULongLong() != quintptr(this);
    if (!mime->hasUrls())
        return false;
    for (const QUrl& u : mime->urls()) {
        if (!u.isLocalFile())
            return false;
    }
    return true;
}

void PanelView::dragEnterEvent(QDragEnterEvent* event)
{
    if (!acceptable(event->mimeData())) {
        event->ignore();
        return;
    }
    event->setDropAction((event->modifiers() & Qt::ControlModifier) ? Qt::MoveAction : Qt::CopyAction);
    event->accept();
}

void PanelView::dragMoveEvent(QDragMoveEvent* event)
{
    if (!acceptable(event->mimeData())) {
        event->ignore();
        return;
    }
    event->setDropAction((event->modifiers() & Qt::ControlModifier) ? Qt::MoveAction : Qt::CopyAction);
    event->accept();
}

void PanelView::dropEvent(QDropEvent* event)
{
    const QMimeData* mime = event->mimeData();
    if (!acceptable(mime)) {
        event->ignore();
        return;
    }
    QObject* source = nullptr;
    QList<QUrl> urls;
    if (mime->hasFormat(QString::fromLatin1(kPanelMime)))
        source = reinterpret_cast<QObject*>(quintptr(mime->data(QString::fromLatin1(kPanelMime)).toULongLong()));
    else
        urls = mime->urls();
    const bool move = event->modifiers() & Qt::ControlModifier;
    event->setDropAction(Qt::CopyAction);
    event->accept();
    // Run the copy after the drag session has finished.
    QTimer::singleShot(0, this, [this, source, urls, move] { emit dropped(source, urls, move); });
}

// ---------------------------------------------------------------------------

FilePanel::FilePanel(QWidget* parent) : QWidget(parent)
{
    m_pool = new QThreadPool;   // intentionally never deleted: quitting must not wait for slow size counts
    m_pool->setMaxThreadCount(2);

    m_accent = new QFrame(this);
    m_accent->setFixedHeight(3);

    m_combo = new DeviceCombo(this);
    m_combo->setIconSize(QSize(18, 18));
    m_combo->setMinimumWidth(190);
    m_combo->setMaxVisibleItems(30);
    m_combo->setFocusPolicy(Qt::NoFocus);

    m_edit = new QToolButton(this);
    m_edit->setText(QStringLiteral("✎"));
    m_edit->setToolTip(QStringLiteral("Изменить или удалить подключение"));
    m_edit->setAutoRaise(true);
    m_edit->setFocusPolicy(Qt::NoFocus);

    m_path = new QLineEdit(this);
    m_path->setPlaceholderText(QStringLiteral("Путь"));

    m_refresh = new QToolButton(this);
    m_refresh->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    m_refresh->setToolTip(Platform::keys(QStringLiteral("Обновить (⌘R)")));
    m_refresh->setAutoRaise(true);
    m_refresh->setFocusPolicy(Qt::NoFocus);

    auto* top = new QHBoxLayout;
    top->setContentsMargins(8, 6, 8, 6);
    top->setSpacing(6);
    top->addWidget(m_combo);
    top->addWidget(m_edit);
    top->addWidget(m_path, 1);
    top->addWidget(m_refresh);
    m_top = top;

    m_model = new FileModel(this);
    m_view = new PanelView(this);
    m_view->setModel(m_model);
    m_view->setItemDelegate(new RowDelegate(m_view));
    m_view->setRootIsDecorated(false);
    m_view->setItemsExpandable(false);
    m_view->setUniformRowHeights(true);
    m_view->setAllColumnsShowFocus(true);
    m_view->setAlternatingRowColors(true);
    m_view->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_view->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_view->setIconSize(QSize(20, 20));
    m_view->setFrameShape(QFrame::NoFrame);
    m_view->setDragEnabled(true);
    m_view->setAcceptDrops(true);
    m_view->setDropIndicatorShown(false);
    m_view->setDragDropMode(QAbstractItemView::DragDrop);
    m_view->setSortingEnabled(true);
    m_view->sortByColumn(FileModel::Name, Qt::AscendingOrder);

    QHeaderView* header = m_view->header();
    header->setStretchLastSection(false);
    header->setSectionResizeMode(FileModel::Name, QHeaderView::Stretch);
    header->setSectionResizeMode(FileModel::Type, QHeaderView::Interactive);
    header->setSectionResizeMode(FileModel::Size, QHeaderView::Interactive);
    header->setSectionResizeMode(FileModel::Date, QHeaderView::Interactive);
    header->resizeSection(FileModel::Type, 170);
    header->resizeSection(FileModel::Size, 90);
    header->resizeSection(FileModel::Date, 128);
    header->setSectionsMovable(false);

    m_status = new QLabel(this);
    m_status->setTextFormat(Qt::PlainText);
    m_status->setForegroundRole(QPalette::PlaceholderText);
    m_status->setContentsMargins(10, 4, 10, 6);
    QFont sf = m_status->font();
    sf.setPointSizeF(sf.pointSizeF() - 1);
    m_status->setFont(sf);

    // Shown instead of the list when the device is ejected, unplugged or out of reach.
    m_offline = new QWidget(this);
    m_offlineIcon = new QLabel(m_offline);
    m_offlineIcon->setAlignment(Qt::AlignCenter);
    auto* offlineTitle = new QLabel(QStringLiteral("Устройство недоступно"), m_offline);
    offlineTitle->setAlignment(Qt::AlignCenter);
    QFont tf = offlineTitle->font();
    tf.setPointSizeF(tf.pointSizeF() + 5);
    tf.setBold(true);
    offlineTitle->setFont(tf);
    m_offlineText = new QLabel(m_offline);
    m_offlineText->setAlignment(Qt::AlignCenter);
    m_offlineText->setWordWrap(true);
    m_offlineText->setTextFormat(Qt::PlainText);
    m_offlineText->setForegroundRole(QPalette::PlaceholderText);
    auto* retry = new QPushButton(QStringLiteral("Повторить"), m_offline);
    auto* home = new QPushButton(QStringLiteral("Домашняя папка"), m_offline);
    for (QPushButton* b : {retry, home}) {
        b->setFocusPolicy(Qt::NoFocus);
        b->setAutoDefault(false);
    }
    connect(retry, &QPushButton::clicked, this, [this] { reload(); });
    connect(home, &QPushButton::clicked, this, [this] {
        setLocation(QStringLiteral("mac:") + QStandardPaths::writableLocation(QStandardPaths::HomeLocation),
                    QStandardPaths::writableLocation(QStandardPaths::HomeLocation));
    });
    auto* offlineButtons = new QHBoxLayout;
    offlineButtons->addStretch();
    offlineButtons->addWidget(retry);
    offlineButtons->addWidget(home);
    offlineButtons->addStretch();
    auto* offlineLayout = new QVBoxLayout(m_offline);
    offlineLayout->setContentsMargins(30, 20, 30, 20);
    offlineLayout->setSpacing(10);
    offlineLayout->addStretch();
    offlineLayout->addWidget(m_offlineIcon);
    offlineLayout->addWidget(offlineTitle);
    offlineLayout->addWidget(m_offlineText);
    offlineLayout->addSpacing(6);
    offlineLayout->addLayout(offlineButtons);
    offlineLayout->addStretch(2);

    m_stack = new QStackedWidget(this);
    m_stack->addWidget(m_view);
    m_stack->addWidget(m_offline);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    layout->addWidget(m_accent);
    layout->addLayout(top);
    layout->addWidget(m_stack, 1);
    layout->addWidget(m_status);

    // Notices a drive pulled out or a phone unplugged while it is open, and its return.
    m_presence.setInterval(3000);
    connect(&m_presence, &QTimer::timeout, this, &FilePanel::checkPresence);
    m_presence.start();

    connect(m_view, &PanelView::openRequested, this, &FilePanel::openCurrent);
    connect(m_view, &QTreeView::doubleClicked, this, &FilePanel::openCurrent);
    connect(m_view, &PanelView::upRequested, this, &FilePanel::goUp);
    connect(m_view, &PanelView::switchRequested, this, &FilePanel::switchRequested);
    connect(m_view, &PanelView::sizeRequested, this, &FilePanel::calcSelectedSizes);
    connect(m_view, &PanelView::focused, this, [this] { emit activated(this); });
    connect(m_view, &PanelView::dropped, this, [this](QObject* src, const QList<QUrl>& urls, bool move) {
        emit dropRequested(this, src, urls, move);
    });
    connect(m_view->selectionModel(), &QItemSelectionModel::selectionChanged, this, &FilePanel::updateStatus);
    m_view->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_view, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        hideHover();
        const QModelIndex idx = m_view->indexAt(pos);
        const bool onItem = idx.isValid() && !m_model->isParentRow(idx.row());
        if (onItem && !m_view->selectionModel()->isRowSelected(idx.row(), {}))
            m_view->setCurrentIndex(idx);   // right-click selects, like Finder
        else if (!onItem)
            m_view->clearSelection();
        emit activated(this);
        emit contextMenuRequested(this, m_view->viewport()->mapToGlobal(pos), onItem);
    });

    // Phones are looked up in the background: usually done before the eye notices, and a phone
    // that has just appeared (or gone) redraws the open list.
    connect(m_combo, &DeviceCombo::aboutToShowPopup, this, [this] {
        refreshDevices();
        Devices::instance().lookForPhones();
    });
    connect(&Devices::instance(), &Devices::phonesChanged, this, [this] {
        const bool open = m_combo->view()->isVisible();
        if (open)
            m_combo->hidePopup();
        refreshDevices();
        if (open)
            m_combo->showPopup();
    });
    connect(m_combo, &QComboBox::activated, this, &FilePanel::deviceChosen);
    connect(m_edit, &QToolButton::clicked, this, [this] { emit editConnectionRequested(this); });
    connect(m_refresh, &QToolButton::clicked, this, [this] { reload(); });
    connect(m_path, &QLineEdit::returnPressed, this, [this] {
        QString p = m_path->text().trimmed();
        if (p.startsWith(QLatin1Char('~')) && m_backend && m_backend->isLocal())
            p = m_backend->homePath() + p.mid(1);
        if (!p.isEmpty())
            navigate(p);
        m_view->setFocus();
    });
    connect(&Devices::instance(), &Devices::profilesChanged, this, &FilePanel::refreshDevices);
    connect(&SizeIndex::instance(), &SizeIndex::changed, this, [this](const QString& id) {
        if (!m_backend || m_backend->id() != id)
            return;
        m_model->applyDirSizes(indexSizes());
        updateStatus();
    });
    // A scan or catch-up has ended: show the folder again with everything it found.
    connect(&SizeIndex::instance(), &SizeIndex::finished, this, [this](const QString& id) {
        if (m_backend && m_backend->id() == id && !m_dir.isEmpty())
            reload();
    });
    connect(&SizeIndex::instance(), &SizeIndex::progress, this, [this](const QString& id) {
        if (m_backend && m_backend->id() == id)
            updateStatus();
    });

    m_hoverTimer.setSingleShot(true);
    m_hoverTimer.setInterval(500);
    connect(&m_hoverTimer, &QTimer::timeout, this, &FilePanel::showHover);
    m_view->viewport()->setMouseTracking(true);
    m_view->viewport()->installEventFilter(this);
    m_view->installEventFilter(this);

    setActive(false);
}

void FilePanel::setLocation(const QString& key, const QString& dir, bool interactive)
{
    BackendPtr b = Devices::instance().backend(key);
    if (!b)
        return;
    m_key = key;
    m_backend = b;
    m_dir.clear();
    m_free = -1;
    m_model->clear();
    refreshDevices();
    applyTint();
    if (!b->isLocal() && b->kind() != DeviceKind::Archive)   // archive sizes come from its listing
        SizeIndex::instance().ensure(b);
    navigate(dir.isEmpty() ? b->homePath() : dir, {}, interactive);
}

void FilePanel::navigate(const QString& dir, const QString& selectName, bool interactive)
{
    if (!m_backend)
        return;
    hideHover();
    if (m_sizeCancel)
        *m_sizeCancel = true;

    const quint64 gen = ++m_gen;
    const BackendPtr b = m_backend;
    // Most folders open at once; only a slow one says that it is loading.
    m_loadingGen = gen;
    QTimer::singleShot(150, this, [this, gen] {
        if (m_loadingGen == gen)
            m_status->setText(QStringLiteral("Загрузка…"));
    });

    // An archive is in memory anyway; the open folder keeps what it shows until the new list is here.
    const QString key = b->id() + QLatin1Char('\n') + dir;
    const QString previous = m_dir;
    std::shared_ptr<const FileItems> seen;
    if (b->kind() != DeviceKind::Archive && dir != m_dir && !m_unavailable) {
        if (const auto* known = seenFolders().object(key))
            seen = *known;
    }
    if (seen) {
        // Not right here: this may be the view's own mouse or key event.
        QTimer::singleShot(0, this, [=, this] {
            if (m_loadingGen == gen)
                showItems(*seen, dir, selectName, false);
        });
    }

    auto* watcher = new QFutureWatcher<ListResult>(this);
    connect(watcher, &QFutureWatcher<ListResult>::finished, this, [=, this] {
        const ListResult r = watcher->result();
        watcher->deleteLater();
        if (r.ok && b->kind() != DeviceKind::Archive)
            seenFolders().insert(key, new std::shared_ptr<const FileItems>(r.items), qsizetype(r.items->size()) + 1);
        else
            seenFolders().remove(key);
        if (gen != m_gen)
            return;
        m_loadingGen = 0;
        const bool shown = seen && m_dir == dir;
        if (!r.ok && !r.unavailable.isEmpty()) {
            showUnavailable(dir, r.unavailable);
            return;
        }
        if (!r.ok) {
            if (m_unavailable) {   // the device answers again, only this folder failed
                m_unavailable = false;
                m_stack->setCurrentWidget(m_view);
            }
            if (m_dir.isEmpty())
                m_path->setText(dir);
            m_status->setText(QStringLiteral("⚠︎ ") + r.error);
            if (!interactive)
                Log::warning(QStringLiteral("Папка"), dir + QStringLiteral(": ") + r.error);
            if (shown && !previous.isEmpty()) {   // gone since: back to where the user was
                navigate(previous, {}, false);
            } else if (shown) {
                m_model->clear();
                m_dir.clear();
            }
            if (interactive)
                Dialogs::error(window(), QStringLiteral("Не удалось открыть папку"), r.error);
            return;
        }
        if (shown && r.same) {
            updateStatus();
            return;
        }
        showItems(*r.items, dir, selectName, shown);
    });
    watcher->setFuture(QtConcurrent::run([b, dir, seen] {
        ListResult r;
        try {
            QList<Entry> entries = b->list(dir);
            groupSplitParts(entries);
            const auto items = std::make_shared<const FileItems>(FileModel::prepare(entries));
            r.same = seen && sameItems(*seen, *items);
            r.items = items;
            r.ok = true;
        } catch (const FsError& e) {
            r.error = e.message();
            r.unavailable = b->unavailableReason(dir);
        }
        return r;
    }));
}

// keepView: the folder is on screen already and only something in it has changed.
void FilePanel::showItems(const FileItems& list, const QString& dir, const QString& selectName, bool keepView)
{
    const BackendPtr b = m_backend;
    QString current = selectName;
    QSet<QString> selected;
    const int scroll = m_view->verticalScrollBar()->value();
    if (keepView) {
        if (hasCurrent())
            current = currentEntry().name;
        for (const QModelIndex& idx : m_view->selectionModel()->selectedRows())
            selected.insert(m_model->entryAt(idx.row()).name);
        if (!selectName.isEmpty() && m_model->rowOfName(selectName) < 0) {
            current = selectName;   // asked for, but too new to have been remembered
            selected = {selectName};
        }
    }
    FileItems items = list;
    m_dir = dir;
    m_path->setText(dir);
    if (m_unavailable) {
        m_unavailable = false;
        m_stack->setCurrentWidget(m_view);
    }
    if (b->isLocal()) {
        const QString root = SizeIndex::localRootFor(dir);
        if (!root.isEmpty())
            SizeIndex::instance().ensure(b, root);   // home folder or an external drive
    } else if (b->kind() != DeviceKind::Archive) {
        SizeIndex::instance().ensure(b);   // rescans if the data is older than a day
    }
    for (FileItem& i : items) {
        if (i.entry.isDir) {
            if (const qint64 size = indexSize(i.entry.name); size != -1)
                i.entry.size = size;
        }
    }
    m_model->setLocalDir(b->isLocal() ? dir : QString());
    // ".." also at an archive's top level: it leads back to the folder with the archive.
    m_model->setItems(std::move(items), dir != QLatin1String("/") || b->kind() == DeviceKind::Archive);
    if (m_model->rowCount() > 0) {
        int row = current.isEmpty() ? -1 : m_model->rowOfName(current);
        if (row < 0)
            row = 0;
        const QModelIndex idx = m_model->index(row, 0);
        m_view->setCurrentIndex(idx);
        if (keepView) {
            m_view->verticalScrollBar()->setValue(scroll);
            QItemSelection again;
            for (int i = 0; i < m_model->rowCount(); ++i) {
                if (selected.contains(m_model->entryAt(i).name))
                    again.select(m_model->index(i, 0), m_model->index(i, 0));
            }
            m_view->selectionModel()->select(again, QItemSelectionModel::ClearAndSelect | QItemSelectionModel::Rows);
        } else {
            m_view->scrollTo(idx);
        }
    }
    updateFreeSpace();
    updateStatus();
    emit locationChanged();
}

void FilePanel::showUnavailable(const QString& dir, const QString& reason)
{
    if (!m_unavailable)
        Log::warning(QStringLiteral("Устройство"), m_backend->title() + QStringLiteral(": ") + reason);
    m_unavailable = true;
    m_dir = dir;   // «Повторить» and the return of the device open it again
    m_path->setText(dir);
    m_loadingGen = 0;
    m_model->clear();
    m_offlineIcon->setPixmap(deviceIcon(m_backend->kind()).pixmap(64, 64, QIcon::Disabled));
    m_offlineText->setText(reason);
    m_stack->setCurrentWidget(m_offline);
    m_status->setText(QStringLiteral("⚠︎ Устройство недоступно"));
    emit locationChanged();
}

void FilePanel::checkPresence()
{
    if (!m_backend || m_dir.isEmpty() || m_presenceBusy)
        return;
    // Asking an FTP server costs a connection: only while waiting for it to come back.
    const bool ftp = m_key.startsWith(QLatin1String("ftp:"));
    const bool phone = m_key.startsWith(QLatin1String("adb:"));
#ifdef Q_OS_WIN
    const bool drive = m_backend->isLocal();
#else
    const bool drive = m_backend->isLocal() && m_dir.startsWith(QLatin1String("/Volumes/"));
#endif
    if (!(drive || phone || (ftp && m_unavailable)))
        return;
    m_presenceBusy = true;
    const BackendPtr b = m_backend;
    const QString dir = m_dir;
    const quint64 gen = m_gen;
    auto* watcher = new QFutureWatcher<QString>(this);
    connect(watcher, &QFutureWatcher<QString>::finished, this, [=, this] {
        const QString reason = watcher->result();
        watcher->deleteLater();
        m_presenceBusy = false;
        if (gen != m_gen || b != m_backend)
            return;   // the panel went somewhere else meanwhile
        if (!reason.isEmpty() && !m_unavailable) {
            ++m_gen;   // a listing still on its way is out of date
            showUnavailable(dir, reason);
        } else if (reason.isEmpty() && m_unavailable) {
            reload();
        }
    });
    watcher->setFuture(QtConcurrent::run([b, dir] { return b->unavailableReason(dir); }));
}

void FilePanel::reload(const QString& selectName)
{
    if (!m_backend)
        return;
    if (m_dir.isEmpty()) {
        navigate(Devices::instance().startPath(m_key), selectName);
        return;
    }
    QString keep = selectName;
    if (keep.isEmpty() && hasCurrent())
        keep = currentEntry().name;
    navigate(m_dir, keep, false);
}

void FilePanel::goUp()
{
    // Out of an archive's top level: back to the folder it lies in, with the archive selected.
    if (m_dir == QLatin1String("/")) {
        if (auto* archive = dynamic_cast<ArchiveBackend*>(m_backend.get())) {
            const QString folder = QFileInfo(archive->archivePath()).absolutePath();
            const QString name = QFileInfo(archive->archivePath()).fileName();
            setLocation(QStringLiteral("mac:") + folder, folder);
            navigate(folder, name);
            return;
        }
    }
    if (m_dir.isEmpty() || m_dir == QLatin1String("/"))
        return;
    navigate(parentPath(m_dir), baseName(m_dir));
}

void FilePanel::openCurrent()
{
    const QModelIndex idx = m_view->currentIndex();
    if (!idx.isValid())
        return;
    if (m_model->isParentRow(idx.row())) {
        goUp();
        return;
    }
    const Entry e = m_model->entryAt(idx.row());
    if (e.isDir && m_backend->isLocal() && e.name.endsWith(QLatin1String(".app"))) {
        QProcess::startDetached(QStringLiteral("/usr/bin/open"), {joinPath(m_dir, e.name)});
        return;
    }
    if (e.isDir)
        navigate(joinPath(m_dir, e.name));
    else if (m_backend->isLocal() && Archives::isArchive(e.name))
        emit openArchive(this, e);
    else
        emit openFile(this, e);
}

void FilePanel::applyTint()
{
    // Inside an archive the panel takes Packix's soft red; everywhere else Folix's own colours.
    if (m_backend && m_backend->kind() == DeviceKind::Archive) {
        const packix::ui::Theme& theme = packix::ui::Theme::get();
        QPalette pal = QApplication::palette();
        for (auto group : {QPalette::Active, QPalette::Inactive}) {
            pal.setColor(group, QPalette::Highlight, theme.color("selection"));
            pal.setColor(group, QPalette::HighlightedText, theme.color("selectionText"));
            pal.setColor(group, QPalette::Base, theme.color("tint"));
            pal.setColor(group, QPalette::AlternateBase, theme.color("hover"));
        }
        setPalette(pal);
    } else {
        setPalette(QApplication::palette());
    }
}

QList<Entry> FilePanel::selectedEntries() const
{
    QList<Entry> out;
    for (const QModelIndex& idx : m_view->selectionModel()->selectedRows()) {
        if (!m_model->isParentRow(idx.row()))
            out.append(m_model->entryAt(idx.row()));
    }
    if (out.isEmpty() && hasCurrent())
        out.append(currentEntry());
    return out;
}

QList<Entry> FilePanel::entries() const
{
    return m_model->entries();
}

bool FilePanel::hasCurrent() const
{
    const QModelIndex idx = m_view->currentIndex();
    return idx.isValid() && !m_model->isParentRow(idx.row());
}

Entry FilePanel::currentEntry() const
{
    return m_model->entryAt(m_view->currentIndex().row());
}

bool FilePanel::contains(const QString& name) const
{
    return m_model->contains(name);
}

void FilePanel::setActive(bool active)
{
    m_accent->setStyleSheet(active ? QStringLiteral("background: palette(highlight);")
                                   : QStringLiteral("background: transparent;"));
}

void FilePanel::setShowHidden(bool show)
{
    m_model->setShowHidden(show);
    updateStatus();
}

void FilePanel::refreshDevices()
{
    const QSignalBlocker block(m_combo);
    m_combo->clear();
    int current = -1;
    for (const DeviceChoice& c : Devices::instance().choices()) {
        if (c.separatorBefore && m_combo->count() > 0)
            m_combo->insertSeparator(m_combo->count());
        m_combo->addItem(c.icon, c.label, c.key);
        const int idx = m_combo->count() - 1;
        m_combo->setItemData(idx, c.hint, Qt::UserRole + 1);
        m_combo->setItemData(idx, c.usable, Qt::UserRole + 2);
        if (c.key == m_key)
            current = idx;
    }
    if (current < 0 && m_backend) {
        m_combo->insertItem(0, deviceIcon(m_backend->kind()), m_backend->title(), m_key);
        m_combo->setItemData(0, true, Qt::UserRole + 2);
        current = 0;
    }
    m_combo->setCurrentIndex(current);
    m_edit->setVisible(m_key.startsWith(QLatin1String("ftp:")));
}

void FilePanel::deviceChosen(int index)
{
    const QString key = m_combo->itemData(index).toString();
    emit activated(this);
    if (key == QLatin1String("action:new")) {
        refreshDevices();
        emit newConnectionRequested(this);
        return;
    }
    if (!m_combo->itemData(index, Qt::UserRole + 2).toBool()) {
        const QString hint = m_combo->itemData(index, Qt::UserRole + 1).toString();
        refreshDevices();
        Dialogs::info(window(), QStringLiteral("Устройство пока не готово"), hint);
        return;
    }
    setLocation(key, Devices::instance().startPath(key));
    m_view->setFocus();
}

void FilePanel::updateStatus()
{
    const FileModel::Totals& all = m_model->totals();
    QString s = QStringLiteral("Папок: %1, файлов: %2 (%3)").arg(all.dirs).arg(all.files).arg(Tools::humanSize(all.bytes));

    int selCount = 0;
    qint64 selSize = 0;
    for (const QModelIndex& idx : m_view->selectionModel()->selectedRows()) {
        if (m_model->isParentRow(idx.row()))
            continue;
        ++selCount;
        selSize += qMax<qint64>(0, m_model->entryAt(idx.row()).size);
    }
    if (selCount > 1)
        s += QStringLiteral(" · выделено: %1 (%2)").arg(selCount).arg(Tools::humanSize(selSize));
    if (m_free >= 0)
        s += QStringLiteral(" · свободно ") + Tools::humanSize(m_free);
    if (m_backend && !m_dir.isEmpty()) {
        const SizeIndex& index = SizeIndex::instance();
        const QString id = m_backend->id();
        if (index.scanning(id, m_dir)) {
            s += QStringLiteral(" · сканирую: %1 файлов…")
                     .arg(QLocale(QLocale::Russian).toString(index.scannedFiles(id, m_dir)));
        } else if (index.scannedAt(id, m_dir).isValid()) {
            const QDateTime at = index.scannedAt(id, m_dir);
            s += m_backend->isLocal() ? QStringLiteral(" · размеры папок обновляются сами")
                                      : QStringLiteral(" · размеры папок от ")
                    + at.toString(at.date() == QDate::currentDate() ? QStringLiteral("HH:mm") : QStringLiteral("dd.MM HH:mm"));
        } else if (!index.lastError(id, m_dir).isEmpty()) {
            s += QStringLiteral(" · скан не удался");
        }
    }
    m_status->setText(s);
}

void FilePanel::updateFreeSpace()
{
    const BackendPtr b = m_backend;
    const QString dir = m_dir;
    const quint64 gen = m_gen;
    auto* watcher = new QFutureWatcher<qint64>(this);
    connect(watcher, &QFutureWatcher<qint64>::finished, this, [this, watcher, gen] {
        const qint64 free = watcher->result();
        watcher->deleteLater();
        if (gen != m_gen)
            return;
        m_free = free;
        updateStatus();
    });
    watcher->setFuture(QtConcurrent::run(m_pool, [b, dir]() -> qint64 {
        try {
            return b->freeSpace(dir);
        } catch (const FsError&) {
            return -1;
        }
    }));
}

void FilePanel::calcSelectedSizes()
{
    QList<Entry> dirs;
    for (const Entry& e : selectedEntries()) {
        if (e.isDir)
            dirs.append(e);
    }
    calcSizes(dirs);
}

// Known size of a folder in the list, -2 while it is being counted, -1 if nobody knows.
qint64 FilePanel::indexSize(const QString& name) const
{
    const SizeIndex& index = SizeIndex::instance();
    const QString id = m_backend->id();
    const qint64 s = index.size(id, joinPath(m_dir, name));
    return s >= 0 ? s : index.scanning(id, m_dir) ? -2 : -1;
}

QHash<QString, qint64> FilePanel::indexSizes() const
{
    QHash<QString, qint64> out;
    if (!m_backend)
        return out;
    for (const Entry& e : m_model->entries()) {
        if (e.isDir) {
            if (const qint64 s = indexSize(e.name); s != -1)
                out.insert(e.name, s);
        }
    }
    return out;
}

void FilePanel::calcAllSizes()
{
    QList<Entry> dirs;
    for (const Entry& e : m_model->entries()) {
        if (e.isDir && e.size < 0)
            dirs.append(e);
    }
    calcSizes(dirs);
}

void FilePanel::calcSizes(const QList<Entry>& dirs)
{
    if (dirs.isEmpty() || !m_backend)
        return;
    {
        SizeIndex& index = SizeIndex::instance();
        if (index.scanning(m_backend->id(), m_dir) && index.has(m_backend->id(), m_dir))
            return;   // the running scan will fill these in
        if (index.has(m_backend->id(), m_dir)) {
            QStringList names;
            for (const Entry& e : dirs) {
                names << e.name;
                m_model->setDirSize(e.name, -2);
            }
            index.refresh(m_backend, m_dir, names);
            return;
        }
    }
    if (!m_sizeCancel || *m_sizeCancel)
        m_sizeCancel = std::make_shared<std::atomic_bool>(false);
    const auto cancel = m_sizeCancel;
    const BackendPtr b = m_backend;
    const QString base = m_dir;
    const quint64 gen = m_gen;
    QPointer<FilePanel> self(this);

    for (const Entry& e : dirs) {
        m_model->setDirSize(e.name, -2);
        const QString name = e.name;
        m_pool->start([=] {
            qint64 size = -1;
            try {
                if (!*cancel)
                    size = b->dirSize(joinPath(base, name), cancel.get());
            } catch (const FsError&) {
                size = -1;
            }
            QMetaObject::invokeMethod(qApp, [self, gen, name, size] {
                if (!self || gen != self->m_gen)
                    return;
                self->m_model->setDirSize(name, size);
                self->updateStatus();
            }, Qt::QueuedConnection);
        });
    }
}

void FilePanel::addToolWidget(QWidget* w)
{
    m_top->addWidget(w);
}

QByteArray FilePanel::saveHeader() const
{
    return m_view->header()->saveState();
}

void FilePanel::restoreHeader(const QByteArray& state)
{
    if (!state.isEmpty())
        m_view->header()->restoreState(state);
    m_view->header()->setSectionResizeMode(FileModel::Name, QHeaderView::Stretch);
}

bool FilePanel::eventFilter(QObject* obj, QEvent* event)
{
    if (obj == m_view->viewport()) {
        switch (event->type()) {
        case QEvent::MouseMove: {
            auto* me = static_cast<QMouseEvent*>(event);
            const QModelIndex idx = m_view->indexAt(me->position().toPoint());
            const int row = idx.isValid() ? idx.row() : -1;
            if (row != m_hoverRow) {
                m_hoverRow = row;
                PreviewPopup::instance()->hidePopup();
                if (row >= 0)
                    m_hoverTimer.start();
                else
                    m_hoverTimer.stop();
            }
            break;
        }
        case QEvent::Leave:
        case QEvent::Wheel:
        case QEvent::MouseButtonPress:
        case QEvent::Hide:
            hideHover();
            break;
        default:
            break;
        }
    } else if (obj == m_view && event->type() == QEvent::KeyPress) {
        hideHover();
    }
    return QWidget::eventFilter(obj, event);
}

void FilePanel::showHover()
{
    if (m_hoverRow < 0 || m_hoverRow >= m_model->rowCount() || m_model->isParentRow(m_hoverRow))
        return;
    if (!window()->isActiveWindow() || !m_backend)
        return;
    const Entry e = m_model->entryAt(m_hoverRow);
    if (Preview::wants(e))
        PreviewPopup::instance()->showFor(m_backend, m_dir, e, QCursor::pos());
}

void FilePanel::hideHover()
{
    m_hoverTimer.stop();
    m_hoverRow = -1;
    PreviewPopup::instance()->hidePopup();
}
