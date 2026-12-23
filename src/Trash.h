#pragma once

#include <QByteArray>
#include <QDateTime>
#include <QHash>
#include <QList>
#include <QString>
#include <QStringList>

// The Trash (macOS) / Recycle Bin (Windows): what lies there, where it came from, putting it back.
// Everything here is blocking and may run on any thread; no GUI.
namespace Trash {

struct Item {
    QString path;          // where it lies now: in the Trash, or the $R file in the Recycle Bin
    QString infoPath;      // Windows: the $I file with the original path
    QString name;          // the original name
    QString originalDir;   // the folder it came from; empty if unknown
    qint64 size = 0;       // folders: everything inside
    QDateTime deleted;     // invalid if unknown
    bool deletedExact = false;   // false: only the time of the last change, close to the deletion
    bool isDir = false;

    QString originalPath() const;
};

struct Listing {
    QList<Item> items;
    QStringList denied;    // Trash folders that could not be read (macOS: no Full Disk Access)
};

Listing list();

// Folix moved `original` to the Trash, where it is now `inTrash`. Remembered for "Восстановить".
void remember(const QString& original, const QString& inTrash);
void forget(const QString& inTrash);
QString storeFile();

// Moves the item to `target` (which must not exist; its folder is created if needed).
bool restore(const Item& item, const QString& target, QString* error);
bool removeForever(const Item& item, QString* error);

// Deleting for good without waiting (macOS): the items leave the Trash at once under a hidden name and
// eraseSetAside() deletes them afterwards. What a quit or a crash interrupts is finished by the next
// eraseSetAside(). An item that cannot be deleted goes back to the Trash under its own name.
// Both return what went wrong. Elsewhere setAside() simply deletes.
QStringList setAside(const QList<Item>& items);
QStringList eraseSetAside();

// "name (2).ext" — the first name that is free in the same folder.
QString freeName(const QString& path, bool isDir = false);

// Finder's "Put Back" records in a Trash folder's .DS_Store: trashed name -> original folder and name.
struct PutBack {
    QString folder;   // ptbL, relative to the volume root (may start with '/')
    QString name;     // ptbN
};
QHash<QString, PutBack> readDsStore(const QByteArray& data);
QHash<QString, PutBack> readDsStoreFile(const QString& file);

// A Recycle Bin $I file: version 1 (Vista–8) or 2 (Windows 10+). False if it is not one.
bool parseRecycleInfo(const QByteArray& data, QString* originalPath, qint64* size, QDateTime* deleted);

} // namespace Trash
