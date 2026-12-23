#include "FileModel.h"

#include "Tools.h"

#include <QApplication>
#include <QCollator>
#include <QElapsedTimer>
#include <QFileIconProvider>
#include <QTimer>
#include <QFileInfo>
#include <QPalette>

#include <algorithm>
#include <limits>
#include <numeric>
#include <optional>
#include <thread>

FileModel::FileModel(QObject* parent) : QAbstractTableModel(parent)
{
    m_up.entry.name = QStringLiteral("..");
    m_up.entry.isDir = true;
    m_up.type = classify(m_up.entry);
}

namespace {

// Numbers the items by a key: equal keys get the same number.
template <typename Less>
void rank(FileItems& items, int FileItem::* field, const Less& less)
{
    std::vector<int> order(items.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), less);
    int n = 0;
    for (size_t i = 0; i < order.size(); ++i) {
        if (i > 0 && less(order[i - 1], order[i]))
            ++n;
        items[size_t(order[i])].*field = n;
    }
}

} // namespace

FileItems FileModel::prepare(const QList<Entry>& entries)
{
    const size_t count = size_t(entries.size());
    FileItems items(count);
    std::vector<std::optional<QCollatorSortKey>> names(count);
    std::vector<QString> exts(count);

    auto fill = [&](size_t from, size_t to) {
        QCollator coll{QLocale(QLocale::Russian)};
        coll.setNumericMode(true);
        coll.setCaseSensitivity(Qt::CaseInsensitive);
        for (size_t i = from; i < to; ++i) {
            FileItem& it = items[i];
            it.entry = entries[qsizetype(i)];
            it.type = classify(it.entry);
            it.modified = it.entry.mtimeMs >= 0 ? it.entry.mtimeMs
                : it.entry.mtime.isValid() ? it.entry.mtime.toMSecsSinceEpoch() : std::numeric_limits<qint64>::min();
            names[i] = coll.sortKey(it.entry.name);
            exts[i] = extensionOf(it.entry.name);
        }
    };
    const size_t threads = count < 2000 ? 1 : 4;
    std::vector<std::thread> pool;
    for (size_t t = 1; t < threads; ++t)
        pool.emplace_back(fill, count * t / threads, count * (t + 1) / threads);
    fill(0, count / threads);
    for (std::thread& t : pool)
        t.join();

    std::thread extensions([&] {
        rank(items, &FileItem::extRank, [&](int a, int b) { return exts[size_t(a)] < exts[size_t(b)]; });
    });
    rank(items, &FileItem::nameRank, [&](int a, int b) { return names[size_t(a)]->compare(*names[size_t(b)]) < 0; });
    extensions.join();
    return items;
}

void FileModel::setItems(FileItems items, bool withParentRow)
{
    beginResetModel();
    m_items = std::move(items);
    m_hasParent = withParentRow;
    fillRows();
    endResetModel();
}

void FileModel::setShowHidden(bool show)
{
    if (m_showHidden == show)
        return;
    m_showHidden = show;
    rebuild();
}

void FileModel::rebuild()
{
    beginResetModel();
    fillRows();
    endResetModel();
}

void FileModel::fillRows()
{
    m_rows.clear();
    m_rows.reserve(m_items.size() + 1);
    if (m_hasParent)
        m_rows.push_back(0);
    m_totals = {};
    for (size_t i = 0; i < m_items.size(); ++i) {
        const Entry& e = m_items[i].entry;
        if (!m_showHidden && (e.hidden || e.name.startsWith(QLatin1Char('.'))))
            continue;
        m_rows.push_back(int(i));
        if (e.isDir) {
            ++m_totals.dirs;
        } else {
            ++m_totals.files;
            m_totals.bytes += qMax<qint64>(0, e.size);
        }
    }

    auto sortBy = [this](auto compare) {
        const bool asc = m_sortOrder == Qt::AscendingOrder;
        std::stable_sort(m_rows.begin() + (m_hasParent ? 1 : 0), m_rows.end(), [&](int x, int y) {
            const FileItem& a = m_items[size_t(x)];
            const FileItem& b = m_items[size_t(y)];
            if (a.entry.isDir != b.entry.isDir)
                return a.entry.isDir;   // folders always first
            const auto first = compare(a), second = compare(b);
            if (first != second)
                return asc ? first < second : second < first;
            return asc ? a.nameRank < b.nameRank : b.nameRank < a.nameRank;
        });
    };
    switch (m_sortColumn) {
    case Type:
        sortBy([](const FileItem& i) { return i.extRank; });
        break;
    case Size:
        sortBy([](const FileItem& i) { return i.entry.size; });
        break;
    case Date:
        sortBy([](const FileItem& i) { return i.modified; });
        break;
    default:
        sortBy([](const FileItem& i) { return i.nameRank; });
        break;
    }
}

void FileModel::sort(int column, Qt::SortOrder order)
{
    m_sortColumn = column;
    m_sortOrder = order;
    rebuild();
}

int FileModel::rowOfName(const QString& name) const
{
    for (int i = 0; i < int(m_rows.size()); ++i) {
        if (entryAt(i).name == name)
            return i;
    }
    return -1;
}

bool FileModel::contains(const QString& name) const
{
    return std::any_of(m_items.begin(), m_items.end(), [&](const FileItem& i) {
        return i.entry.name.compare(name, Qt::CaseInsensitive) == 0;
    });
}

void FileModel::setDirSize(const QString& name, qint64 size)
{
    applyDirSizes({{name, size}});
}

void FileModel::applyDirSizes(const QHash<QString, qint64>& sizes)
{
    if (sizes.isEmpty())
        return;
    std::vector<char> changed(m_items.size(), 0);
    bool any = false;
    for (size_t i = 0; i < m_items.size(); ++i) {
        Entry& e = m_items[i].entry;
        if (!e.isDir)
            continue;
        const auto it = sizes.constFind(e.name);
        if (it != sizes.constEnd() && *it != e.size) {
            e.size = *it;
            changed[i] = 1;
            any = true;
        }
    }
    if (!any)
        return;   // nothing to repaint: the disk changes all the time, the numbers shown seldom
    int first = -1, last = -1;
    for (int row = m_hasParent ? 1 : 0; row < int(m_rows.size()); ++row) {
        if (changed[size_t(m_rows[size_t(row)])]) {
            if (first < 0)
                first = row;
            last = row;
        }
    }
    if (first >= 0)
        emit dataChanged(index(first, Size), index(last, Size));
}

QList<Entry> FileModel::entries() const
{
    QList<Entry> out;
    out.reserve(qsizetype(m_rows.size()));
    for (int row = m_hasParent ? 1 : 0; row < int(m_rows.size()); ++row)
        out.append(entryAt(row));
    return out;
}

int FileModel::rowCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : int(m_rows.size());
}

int FileModel::columnCount(const QModelIndex& parent) const
{
    return parent.isValid() ? 0 : ColumnCount;
}

void FileModel::loadNextAppIcon()
{
    static QFileIconProvider provider;
    QElapsedTimer slice;
    slice.start();
    while (!m_appIconsWanted.isEmpty() && slice.elapsed() < 8) {   // less than a frame at a time
        const QString path = m_appIconsWanted.takeFirst();
        const QIcon icon = provider.icon(QFileInfo(path));
        if (icon.isNull())
            continue;   // keeps the plain one
        m_appIcons.insert(path, icon);
        if (path == joinPath(m_localDir, baseName(path))) {
            if (const int row = rowOfName(baseName(path)); row >= 0)
                emit dataChanged(index(row, Name), index(row, Name), {Qt::DecorationRole});
        }
    }
    if (!m_appIconsWanted.isEmpty())
        QTimer::singleShot(0, this, &FileModel::loadNextAppIcon);
}

QVariant FileModel::data(const QModelIndex& index, int role) const
{
    if (!index.isValid() || index.row() >= int(m_rows.size()))
        return {};
    const Entry& e = itemAt(index.row()).entry;
    const TypeInfo& t = itemAt(index.row()).type;
    const bool parentRow = isParentRow(index.row());

    switch (role) {
    case Qt::DisplayRole:
        switch (index.column()) {
        case Name:
            return e.name;
        case Type:
            return parentRow ? QString() : t.description;
        case Size:
            if (parentRow)
                return QString();
            if (e.isDir) {
                if (e.size == -2)
                    return QStringLiteral("считаю…");
                return e.size >= 0 ? Tools::humanSize(e.size) : QStringLiteral("—");
            }
            return Tools::humanSize(e.size);
        case Date:
            return (parentRow || !e.mtime.isValid()) ? QString()
                                                     : e.mtime.toString(QStringLiteral("dd.MM.yyyy HH:mm"));
        }
        break;
    case Qt::DecorationRole: {
#ifdef Q_OS_WIN
        const bool ownIcon = !e.isDir && e.name.endsWith(QLatin1String(".exe"), Qt::CaseInsensitive);
#else
        const bool ownIcon = e.isDir && e.name.endsWith(QLatin1String(".app"));
#endif
        if (index.column() == Name && ownIcon && !m_localDir.isEmpty()) {
            const QString path = joinPath(m_localDir, e.name);
            const auto it = m_appIcons.constFind(path);
            if (it != m_appIcons.constEnd() && !it->isNull())
                return *it;
            if (it == m_appIcons.constEnd()) {   // the list appears at once, the icons right after it
                m_appIcons.insert(path, {});
                m_appIconsWanted << path;
                if (m_appIconsWanted.size() == 1)
                    QTimer::singleShot(0, this, [self = const_cast<FileModel*>(this)] { self->loadNextAppIcon(); });
            }
            return fileIcon(t.cat);
        }
        if (index.column() == Name)
            return fileIcon(t.cat);
        break;
    }
    case Qt::TextAlignmentRole:
        if (index.column() == Size || index.column() == Date)
            return int(Qt::AlignRight | Qt::AlignVCenter);
        return int(Qt::AlignLeft | Qt::AlignVCenter);
    case Qt::ForegroundRole: {
        const QPalette pal = QApplication::palette();
        const bool dim = e.hidden || (index.column() == Name && e.name.startsWith(QLatin1Char('.')) && !parentRow);
        if (dim || index.column() == Type || index.column() == Date || (index.column() == Size && e.isDir && e.size < 0))
            return pal.color(QPalette::PlaceholderText);
        break;
    }
    case Qt::ToolTipRole:
        if (index.column() == Name && !parentRow && !e.parts.isEmpty())
            return e.parts.join(QLatin1Char('\n'));
        break;
    }
    return {};
}

QVariant FileModel::headerData(int section, Qt::Orientation orientation, int role) const
{
    if (orientation != Qt::Horizontal)
        return {};
    if (role == Qt::DisplayRole) {
        switch (section) {
        case Name: return QStringLiteral("Имя");
        case Type: return QStringLiteral("Формат");
        case Size: return QStringLiteral("Размер");
        case Date: return QStringLiteral("Изменён");
        }
    }
    if (role == Qt::TextAlignmentRole && (section == Size || section == Date))
        return int(Qt::AlignRight | Qt::AlignVCenter);
    return {};
}

Qt::ItemFlags FileModel::flags(const QModelIndex& index) const
{
    if (!index.isValid())
        return Qt::ItemIsDropEnabled;
    Qt::ItemFlags f = Qt::ItemIsEnabled | Qt::ItemIsSelectable;
    if (!isParentRow(index.row()))
        f |= Qt::ItemIsDragEnabled;
    return f;
}
