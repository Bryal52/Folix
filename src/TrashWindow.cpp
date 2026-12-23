#include "TrashWindow.h"

#include "Dialogs.h"
#include "FileTypes.h"
#include "FullDiskAccess.h"
#include "Log.h"
#include "Tools.h"

#include <QAction>
#include <QApplication>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QFileInfo>
#include <QFont>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QKeySequence>
#include <QLabel>
#include <QMenu>
#include <QPointer>
#include <QPushButton>
#include <QSet>
#include <QThreadPool>
#include <QTreeWidget>
#include <QVBoxLayout>
#include <QtConcurrent>

#include <algorithm>

namespace {

enum Column { NameCol, FromCol, SizeCol, DateCol };
constexpr int kIndexRole = Qt::UserRole;       // index in m_items
constexpr int kSortRole = Qt::UserRole + 1;    // number to sort by (size, time)

// Sorts size and date by value, the rest by text.
class Row : public QTreeWidgetItem {
public:
    using QTreeWidgetItem::QTreeWidgetItem;

    bool operator<(const QTreeWidgetItem& other) const override
    {
        const int col = treeWidget() ? treeWidget()->sortColumn() : NameCol;
        const QVariant a = data(col, kSortRole);
        const QVariant b = other.data(col, kSortRole);
        if (a.isValid() && b.isValid())
            return a.toLongLong() < b.toLongLong();
        return QString::localeAwareCompare(text(col), other.text(col)) < 0;
    }
};

QString plural(qint64 n, const char* one, const char* few, const char* many)
{
    const qint64 m10 = n % 10, m100 = n % 100;
    const char* w = (m10 == 1 && m100 != 11) ? one : (m10 >= 2 && m10 <= 4 && (m100 < 12 || m100 > 14)) ? few : many;
    return QStringLiteral("%1 %2").arg(n).arg(QString::fromUtf8(w));
}

QString trashName()
{
#ifdef Q_OS_WIN
    return QStringLiteral("Корзина Windows");
#else
    return QStringLiteral("Корзина");
#endif
}

QPointer<TrashWindow> g_window;

} // namespace

void TrashWindow::open(OpenInPanel openInPanel)
{
    if (!g_window)
        g_window = new TrashWindow(std::move(openInPanel));
    else
        g_window->reload();
    g_window->show();
    g_window->raise();
    g_window->activateWindow();
}

TrashWindow::TrashWindow(OpenInPanel openInPanel) : m_openInPanel(std::move(openInPanel))
{
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle(QStringLiteral("Корзина"));
    resize(820, 520);

    m_title = new QLabel(trashName(), this);
    QFont tf = m_title->font();
    tf.setBold(true);
    tf.setPointSizeF(tf.pointSizeF() + 3);
    m_title->setFont(tf);

    // Shown when macOS does not let Folix read the Trash.
    m_notice = new QWidget(this);
    m_noticeText = new QLabel(m_notice);
    m_noticeText->setWordWrap(true);
    auto* grant = new QPushButton(QStringLiteral("Дать доступ…"), m_notice);
    grant->setAutoDefault(false);
    grant->setFocusPolicy(Qt::NoFocus);
    auto* noticeRow = new QHBoxLayout(m_notice);
    noticeRow->setContentsMargins(0, 0, 0, 0);
    noticeRow->addWidget(m_noticeText, 1);
    noticeRow->addWidget(grant, 0, Qt::AlignTop);
    m_notice->setVisible(false);

    m_list = new QTreeWidget(this);
    m_list->setColumnCount(4);
    m_list->setHeaderLabels({QStringLiteral("Имя"), QStringLiteral("Откуда"), QStringLiteral("Размер"),
                             QStringLiteral("Удалён")});
    m_list->setRootIsDecorated(false);
    m_list->setUniformRowHeights(true);
    m_list->setAlternatingRowColors(true);
    m_list->setIconSize(QSize(20, 20));
    m_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_list->setAttribute(Qt::WA_MacShowFocusRect, false);
    m_list->setSortingEnabled(true);
    m_list->header()->setStretchLastSection(false);
    m_list->header()->setSectionResizeMode(NameCol, QHeaderView::Interactive);
    m_list->header()->setSectionResizeMode(FromCol, QHeaderView::Stretch);
    m_list->header()->resizeSection(NameCol, 260);
    m_list->header()->resizeSection(SizeCol, 90);
    m_list->header()->resizeSection(DateCol, 130);
    m_list->headerItem()->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
    m_list->sortByColumn(DateCol, Qt::DescendingOrder);   // newest first

    m_status = new QLabel(this);
    m_status->setForegroundRole(QPalette::PlaceholderText);

    m_refresh = new QPushButton(QStringLiteral("Обновить"), this);
    m_show = new QPushButton(QStringLiteral("Показать в панели"), this);
    m_delete = new QPushButton(QStringLiteral("Удалить навсегда"), this);
    m_empty = new QPushButton(QStringLiteral("Очистить корзину"), this);
    m_restore = new QPushButton(QStringLiteral("Восстановить"), this);
    for (QPushButton* btn : {m_refresh, m_show, m_delete, m_empty, m_restore}) {
        btn->setAutoDefault(false);
        btn->setFocusPolicy(Qt::NoFocus);
        btn->setMinimumWidth(btn->sizeHint().width() + 8);
    }
    auto* buttons = new QHBoxLayout;
    buttons->addWidget(m_refresh);
    buttons->addWidget(m_empty);
    buttons->addStretch();
    buttons->addWidget(m_show);
    buttons->addWidget(m_delete);
    buttons->addWidget(m_restore);

    auto* layout = new QVBoxLayout(this);
    layout->setContentsMargins(18, 16, 18, 14);
    layout->setSpacing(8);
    layout->addWidget(m_title);
    layout->addWidget(m_notice);
    layout->addWidget(m_list, 1);
    layout->addWidget(m_status);
    layout->addLayout(buttons);

    connect(grant, &QPushButton::clicked, this, [this] {
        FullDiskAccess::ask(this, true);
        reload();
    });
    connect(m_refresh, &QPushButton::clicked, this, [this] {
        m_lastAction.clear();
        reload();
    });
    connect(m_show, &QPushButton::clicked, this, &TrashWindow::showInPanel);
    connect(m_delete, &QPushButton::clicked, this, &TrashWindow::deleteSelected);
    connect(m_empty, &QPushButton::clicked, this, &TrashWindow::emptyTrash);
    connect(m_restore, &QPushButton::clicked, this, &TrashWindow::restoreSelected);
    connect(m_list, &QTreeWidget::itemSelectionChanged, this, [this] {
        updateButtons();
        updateStatus();
    });

    // ⌫ / Delete removes for good (with a question), Return puts back.
    auto* deleteAction = new QAction(m_delete->text(), m_list);
    deleteAction->setShortcuts({QKeySequence(Qt::CTRL | Qt::Key_Backspace), QKeySequence(Qt::Key_Delete)});
    deleteAction->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(deleteAction, &QAction::triggered, this, &TrashWindow::deleteSelected);
    m_list->addAction(deleteAction);
    connect(m_list, &QTreeWidget::itemActivated, this, [this] { restoreSelected(); });

    m_list->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_list, &QWidget::customContextMenuRequested, this, [this](const QPoint& pos) {
        QTreeWidgetItem* item = m_list->itemAt(pos);
        if (!item || m_busy)
            return;
        if (!item->isSelected())
            m_list->setCurrentItem(item);
        QMenu menu(this);
        menu.addAction(m_restore->text(), this, &TrashWindow::restoreSelected);
        if (m_openInPanel)
            menu.addAction(m_show->text(), this, &TrashWindow::showInPanel);
        menu.addSeparator();
        menu.addAction(m_delete->text(), this, &TrashWindow::deleteSelected);
        menu.exec(m_list->viewport()->mapToGlobal(pos));
    });

    reload();
}

void TrashWindow::setBusy(bool busy, const QString& text)
{
    m_busy = busy;
    if (busy)
        m_status->setText(text);
    updateButtons();
}

void TrashWindow::updateButtons()
{
    const bool any = !m_list->selectedItems().isEmpty();
    m_refresh->setEnabled(!m_busy);
    m_restore->setEnabled(!m_busy && any);
    m_delete->setEnabled(!m_busy && any);
    m_show->setEnabled(!m_busy && m_list->selectedItems().size() == 1);
    m_show->setVisible(bool(m_openInPanel));
    m_empty->setEnabled(!m_busy && !m_items.isEmpty());
}

void TrashWindow::updateStatus()
{
    if (m_busy)
        return;
    qint64 total = 0;
    for (const Trash::Item& item : std::as_const(m_items))
        total += item.size;
    QString text = m_items.isEmpty() ? QStringLiteral("Корзина пуста")
                                     : QStringLiteral("%1 · %2")
                                           .arg(plural(m_items.size(), "объект", "объекта", "объектов"),
                                                Tools::humanSize(total));
    const QList<Trash::Item> selected = selectedItems();
    if (selected.size() > 1) {
        qint64 sel = 0;
        for (const Trash::Item& item : selected)
            sel += item.size;
        text += QStringLiteral(" · выбрано %1, %2").arg(selected.size()).arg(Tools::humanSize(sel));
    }
    if (!m_lastAction.isEmpty())
        text = m_lastAction + QStringLiteral(" · ") + text;
    m_status->setText(text);
}

void TrashWindow::reload()
{
    const quint64 gen = ++m_gen;
    setBusy(true, QStringLiteral("Читаю корзину…"));
    auto* watcher = new QFutureWatcher<Trash::Listing>(this);
    connect(watcher, &QFutureWatcher<Trash::Listing>::finished, this, [this, watcher, gen] {
        const Trash::Listing listing = watcher->result();
        watcher->deleteLater();
        if (gen != m_gen)
            return;
        fill(listing);
    });
    watcher->setFuture(QtConcurrent::run(&Trash::list));
}

void TrashWindow::fill(const Trash::Listing& listing)
{
    // Keep the selection across a reload, by where the items lie.
    QSet<QString> wasSelected;
    for (const Trash::Item& item : selectedItems())
        wasSelected.insert(item.path);

    m_items = listing.items;
    if (!listing.denied.isEmpty()) {
        m_noticeText->setText(
            QStringLiteral("⚠︎ macOS не даёт Folix заглянуть в Корзину: для этого нужен полный доступ к диску. "
                           "Пока из Корзины Mac видно только то, что удалил сам Folix."));
        m_notice->setVisible(true);
    } else {
        m_notice->setVisible(false);
    }

    m_list->setSortingEnabled(false);
    m_list->clear();
    const QString unknown = QStringLiteral("неизвестно");
    for (int i = 0; i < m_items.size(); ++i) {
        const Trash::Item& it = m_items.at(i);
        auto* row = new Row(m_list);
        Entry e;
        e.name = it.name;
        e.isDir = it.isDir;
        row->setText(NameCol, it.name);
        row->setIcon(NameCol, fileIcon(classify(e).cat));
        row->setData(NameCol, kIndexRole, i);
        row->setToolTip(NameCol, QDir::toNativeSeparators(it.path));
        if (it.originalDir.isEmpty()) {
            row->setText(FromCol, unknown);
            row->setForeground(FromCol, palette().brush(QPalette::PlaceholderText));
        } else {
            row->setText(FromCol, QDir::toNativeSeparators(it.originalDir));
            row->setToolTip(FromCol, QDir::toNativeSeparators(it.originalDir));
        }
        row->setText(SizeCol, Tools::humanSize(it.size));
        row->setData(SizeCol, kSortRole, it.size);
        row->setTextAlignment(SizeCol, Qt::AlignRight | Qt::AlignVCenter);
        if (it.deleted.isValid()) {
            row->setText(DateCol, it.deleted.toString(QStringLiteral("dd.MM.yyyy HH:mm")));
            row->setData(DateCol, kSortRole, it.deleted.toMSecsSinceEpoch());
            if (!it.deletedExact)
                row->setToolTip(DateCol, QStringLiteral("Примерно: время последнего изменения"));
        } else {
            row->setText(DateCol, QStringLiteral("—"));
            row->setData(DateCol, kSortRole, qint64(0));
        }
        if (wasSelected.contains(it.path))
            row->setSelected(true);
    }
    m_list->setSortingEnabled(true);
    setBusy(false);
    updateStatus();
}

QList<Trash::Item> TrashWindow::selectedItems() const
{
    QList<Trash::Item> out;
    for (const QTreeWidgetItem* row : m_list->selectedItems()) {
        const int i = row->data(NameCol, kIndexRole).toInt();
        if (i >= 0 && i < m_items.size())
            out.append(m_items.at(i));
    }
    return out;
}

void TrashWindow::restoreSelected()
{
    if (m_busy)
        return;
    const QList<Trash::Item> items = selectedItems();
    if (items.isEmpty())
        return;

    // Where unknown, one folder for all of them.
    QString chosen;
    const auto unknownCount = std::count_if(items.begin(), items.end(), [](const Trash::Item& i) { return i.originalDir.isEmpty(); });
    if (unknownCount > 0) {
        QString caption;
        if (unknownCount == 1) {
            const auto it = std::find_if(items.begin(), items.end(), [](const Trash::Item& i) { return i.originalDir.isEmpty(); });
            caption = QStringLiteral("Откуда удалён «%1», неизвестно. Куда его восстановить?").arg(it->name);
        } else {
            caption = QStringLiteral("Откуда удалены объекты (%1), неизвестно. Куда их восстановить?").arg(unknownCount);
        }
        chosen = QFileDialog::getExistingDirectory(this, caption, QDir::homePath());
        if (chosen.isEmpty() && unknownCount == items.size())
            return;
    }

    int done = 0;
    QStringList errors;
    for (const Trash::Item& item : items) {
        const QString dir = item.originalDir.isEmpty() ? chosen : item.originalDir;
        if (dir.isEmpty())
            continue;
        QString target = QDir(dir).filePath(item.name);
        const QFileInfo existing(target);
        if (existing.exists() || existing.isSymLink()) {
            const int choice = Dialogs::choose(
                this, QStringLiteral("«%1» уже есть").arg(item.name),
                QStringLiteral("В папке «%1» уже есть объект с именем «%2». Сохранить оба или заменить его? "
                               "Заменённый объект уйдёт в Корзину.")
                    .arg(QDir::toNativeSeparators(dir), item.name),
                {QStringLiteral("Сохранить оба"), QStringLiteral("Заменить")});
            if (choice == 0) {
                target = Trash::freeName(target, item.isDir);
            } else if (choice == 1) {
                QString inTrash;
                if (!QFile::moveToTrash(target, &inTrash)) {
                    errors << QStringLiteral("Не удалось убрать в Корзину «%1»").arg(QDir::toNativeSeparators(target));
                    continue;
                }
                Trash::remember(target, inTrash);
            } else {
                continue;
            }
        }
        QString error;
        if (Trash::restore(item, target, &error))
            ++done;
        else
            errors << error;
    }
    if (!errors.isEmpty())
        Dialogs::error(this, QStringLiteral("Не всё удалось восстановить"), errors.first(),
                       errors.size() > 1 ? errors : QStringList());
    if (done > 0)
        m_lastAction = QStringLiteral("Восстановлено: %1").arg(done);
    reload();
}

void TrashWindow::deleteSelected()
{
    if (m_busy)
        return;
    const QList<Trash::Item> items = selectedItems();
    if (items.isEmpty())
        return;
    const QString what = items.size() == 1 ? QStringLiteral("«%1»").arg(items.first().name)
                                           : QStringLiteral("Выбранные объекты (%1)").arg(items.size());
    if (!Dialogs::confirm(this, QStringLiteral("Удалить навсегда?"),
                          what + QStringLiteral(" будут удалены без возможности восстановления."),
                          QStringLiteral("Удалить"), true))
        return;
    removeItems(items, QStringLiteral("Удалено навсегда: %1"));
}

void TrashWindow::emptyTrash()
{
    if (m_busy || m_items.isEmpty())
        return;
    qint64 total = 0;
    for (const Trash::Item& item : std::as_const(m_items))
        total += item.size;
    QString text = QStringLiteral("Все объекты в Корзине (%1, %2) будут удалены навсегда. Это нельзя отменить.")
                       .arg(m_items.size())
                       .arg(Tools::humanSize(total));
    if (m_notice->isVisible())
        text = QStringLiteral("Будут удалены навсегда объекты, которые видны в этом окне (%1, %2). Это нельзя отменить.")
                   .arg(m_items.size())
                   .arg(Tools::humanSize(total));
    if (!Dialogs::confirm(this, QStringLiteral("Очистить корзину?"), text, QStringLiteral("Очистить"), true))
        return;
    removeItems(m_items, QStringLiteral("Удалено навсегда: %1"));
}

void TrashWindow::removeItems(const QList<Trash::Item>& items, const QString& doneText)
{
    setBusy(true, QStringLiteral("Удаляю…"));
    auto* watcher = new QFutureWatcher<QStringList>(this);
    const qsizetype count = items.size();
    connect(watcher, &QFutureWatcher<QStringList>::finished, this, [this, watcher, count, doneText] {
        const QStringList errors = watcher->result();
        watcher->deleteLater();
        setBusy(false);
        if (!errors.isEmpty())
            Dialogs::error(this, QStringLiteral("Не всё удалось удалить"), errors.first(),
                           errors.size() > 1 ? errors : QStringList());
        m_lastAction = doneText.arg(count - errors.size());
        reload();
        eraseInBackground();
    });
    watcher->setFuture(QtConcurrent::run([items]() {
        return Trash::setAside(items);
    }));
}

// The window is free again already; the disk space follows as the files are really deleted.
void TrashWindow::eraseInBackground()
{
    static QThreadPool* pool = new QThreadPool;   // never deleted: quitting does not wait, the next start goes on
    pool->setMaxThreadCount(1);
    pool->start([] {
        const QStringList errors = Trash::eraseSetAside();
        if (errors.isEmpty())
            return;
        for (const QString& e : errors)
            Log::warning(QStringLiteral("Корзина"), e);
        QMetaObject::invokeMethod(qApp, [errors] {
            if (!g_window)
                return;
            g_window->reload();
            Dialogs::error(g_window, QStringLiteral("Не всё удалось удалить"), errors.first(),
                           errors.size() > 1 ? errors : QStringList());
        }, Qt::QueuedConnection);
    });
}

void TrashWindow::showInPanel()
{
    const QList<Trash::Item> items = selectedItems();
    if (items.size() != 1 || !m_openInPanel)
        return;
    const QFileInfo fi(items.first().path);
    m_openInPanel(fi.absolutePath(), fi.fileName());
}
