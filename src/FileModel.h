#pragma once

#include "Backend.h"
#include "FileTypes.h"

#include <QAbstractTableModel>

#include <vector>

// One item of a folder with everything the list needs worked out beforehand.
struct FileItem {
    Entry entry;
    TypeInfo type;
    int nameRank = 0;    // place in the order of names; equal names share it
    int extRank = 0;     // the same for extensions
    qint64 modified = 0;
};
using FileItems = std::vector<FileItem>;

class FileModel : public QAbstractTableModel {
    Q_OBJECT
public:
    enum Column { Name, Type, Size, Date, ColumnCount };

    explicit FileModel(QObject* parent = nullptr);

    // The slow part (types, order of names) can run on any thread; the list itself then only
    // compares numbers, so opening, sorting and filtering stay instant with tens of thousands of files.
    static FileItems prepare(const QList<Entry>& entries);
    void setItems(FileItems items, bool withParentRow);
    void clear() { setItems({}, false); }
    void setShowHidden(bool show);
    // Folder on the Mac being shown (empty for devices); enables real icons for .app bundles.
    void setLocalDir(const QString& dir) { m_localDir = dir; }
    bool showHidden() const { return m_showHidden; }

    const Entry& entryAt(int row) const { return isParentRow(row) ? m_up.entry : m_items[size_t(m_rows[size_t(row)])].entry; }
    bool isParentRow(int row) const { return m_hasParent && row == 0; }
    int rowOfName(const QString& name) const;
    void setDirSize(const QString& name, qint64 size);
    // Sets sizes of several folders at once (name -> size).
    void applyDirSizes(const QHash<QString, qint64>& sizes);
    QList<Entry> entries() const;   // visible entries without ".."
    struct Totals {
        int dirs = 0;
        int files = 0;
        qint64 bytes = 0;   // of the files
    };
    const Totals& totals() const { return m_totals; }
    bool contains(const QString& name) const;

    int rowCount(const QModelIndex& parent = {}) const override;
    int columnCount(const QModelIndex& parent = {}) const override;
    QVariant data(const QModelIndex& index, int role) const override;
    QVariant headerData(int section, Qt::Orientation orientation, int role) const override;
    Qt::ItemFlags flags(const QModelIndex& index) const override;
    void sort(int column, Qt::SortOrder order) override;

private:
    void rebuild();
    void fillRows();

    const FileItem& itemAt(int row) const { return isParentRow(row) ? m_up : m_items[size_t(m_rows[size_t(row)])]; }

    FileItems m_items;         // everything in the folder
    std::vector<int> m_rows;   // what is shown, in order: numbers in m_items (0 for "..")
    FileItem m_up;             // ".."
    Totals m_totals;
    QString m_localDir;
    void loadNextAppIcon();
    mutable QHash<QString, QIcon> m_appIcons;
    mutable QStringList m_appIconsWanted;   // shown with the plain icon until their turn comes
    bool m_hasParent = false;
    bool m_showHidden = false;
    int m_sortColumn = Name;
    Qt::SortOrder m_sortOrder = Qt::AscendingOrder;
};
