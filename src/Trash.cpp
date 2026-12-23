#include "Trash.h"
#include "LocalBackend.h"

#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMutex>
#include <QMutexLocker>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUuid>
#include <QtEndian>

#include <algorithm>
#include <vector>

#ifdef Q_OS_MACOS
#include <cerrno>
#include <dirent.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <sddl.h>
#endif

namespace Trash {

namespace {

// ---- Folix's own records: what it moved to the Trash, from where and when ----------------------
// One JSON object per line, appended on every move (cheap even for thousands of files);
// compacted when the Trash is listed.

// Items on their way out carry this name and wait for eraseSetAside().
const QLatin1String kSetAside(".folix-deleting-");

struct Record {
    QString trash;
    QString original;
    QDateTime at;
};

QMutex& storeMutex()
{
    static QMutex m;
    return m;
}

QString key(const QString& path)
{
    const QString k = QDir::cleanPath(QDir::fromNativeSeparators(path));
#ifdef Q_OS_WIN
    return k.toLower();
#else
    return k;
#endif
}

bool present(const QString& path)
{
    const QFileInfo fi(path);
    return fi.exists() || fi.isSymLink();
}

QHash<QString, Record> loadLocked(int* lines = nullptr)
{
    QHash<QString, Record> out;
    QFile f(storeFile());
    if (!f.open(QIODevice::ReadOnly))
        return out;
    int n = 0;
    while (!f.atEnd()) {
        const QByteArray line = f.readLine().trimmed();
        if (line.isEmpty())
            continue;
        ++n;
        const QJsonObject o = QJsonDocument::fromJson(line).object();
        const QString t = o.value(QStringLiteral("t")).toString();
        if (t.isEmpty())
            continue;
        if (o.value(QStringLiteral("forget")).toBool()) {
            out.remove(key(t));
            continue;
        }
        Record r;
        r.trash = t;
        r.original = o.value(QStringLiteral("o")).toString();
        r.at = QDateTime::fromMSecsSinceEpoch(qint64(o.value(QStringLiteral("d")).toDouble()));
        if (!r.original.isEmpty())
            out.insert(key(t), r);
    }
    if (lines)
        *lines = n;
    return out;
}

QByteArray line(const Record& r)
{
    QJsonObject o;
    o.insert(QStringLiteral("t"), r.trash);
    o.insert(QStringLiteral("o"), r.original);
    o.insert(QStringLiteral("d"), double(r.at.toMSecsSinceEpoch()));
    return QJsonDocument(o).toJson(QJsonDocument::Compact) + '\n';
}

void saveLocked(const QHash<QString, Record>& records)
{
    QDir().mkpath(QFileInfo(storeFile()).absolutePath());
    QSaveFile f(storeFile());
    if (!f.open(QIODevice::WriteOnly))
        return;
    for (const Record& r : records)
        f.write(line(r));
    f.commit();
}

// The records of items still in the Trash; the rest is dropped.
QHash<QString, Record> loadAndPrune()
{
    QMutexLocker lock(&storeMutex());
    int lines = 0;
    QHash<QString, Record> records = loadLocked(&lines);
    bool changed = lines != records.size();
    for (auto it = records.begin(); it != records.end();) {
        if (!present(it->trash)) {
            it = records.erase(it);
            changed = true;
        } else {
            ++it;
        }
    }
    if (changed)
        saveLocked(records);
    return records;
}

#ifdef Q_OS_MACOS

// ---- Items --------------------------------------------------------------------------------------

qint64 treeSize(const QString& dir)
{
    return LocalBackend().dirSize(dir, nullptr);
}

QString withoutTrailingSlash(QString p)
{
    while (p.size() > 1 && p.endsWith(QLatin1Char('/')))
        p.chop(1);
    return p;
}

void fillCommon(Item& item, const QFileInfo& fi)
{
    item.path = fi.absoluteFilePath();
    item.isDir = fi.isDir() && !fi.isSymLink();
    item.size = item.isDir ? treeSize(item.path) : (fi.isSymLink() ? 0 : fi.size());
}

// A record is trusted only for the item it was written for: a later item with the same name
// (put there by Finder after the Trash was emptied) has a newer status-change time.
bool recordFits(const Record& r, const QFileInfo& fi)
{
    const QDateTime changed = fi.metadataChangeTime();
    return !changed.isValid() || !r.at.isValid() || changed <= r.at.addSecs(120);
}

void applyRecord(Item& item, const Record& r)
{
    const QString original = QDir::cleanPath(QDir::fromNativeSeparators(r.original));
    item.name = QFileInfo(original).fileName();
    item.originalDir = QFileInfo(original).path();
    item.deleted = r.at;
    item.deletedExact = true;
}

struct TrashDir {
    QString path;
    QString volumeRoot;
};

QList<TrashDir> trashDirs()
{
    QList<TrashDir> out;
    out.append({QDir::homePath() + QStringLiteral("/.Trash"), QStringLiteral("/")});
    const QString uid = QString::number(getuid());
    const auto volumes = QDir(QStringLiteral("/Volumes")).entryInfoList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::Hidden);
    for (const QFileInfo& v : volumes) {
        if (v.isSymLink())   // "Macintosh HD" -> /
            continue;
        const QString t = v.absoluteFilePath() + QStringLiteral("/.Trashes/") + uid;
        if (QFileInfo(t).isDir())
            out.append({t, v.absoluteFilePath()});
    }
    return out;
}

// False with `denied` set when macOS refuses to list the folder (Full Disk Access).
bool canList(const QString& dir, bool* denied)
{
    *denied = false;
    DIR* d = opendir(QFile::encodeName(dir).constData());
    if (!d) {
        *denied = errno == EPERM || errno == EACCES;
        return false;
    }
    closedir(d);
    return true;
}

void listMac(Listing& out)
{
    const QHash<QString, Record> records = loadAndPrune();
    for (const TrashDir& t : trashDirs()) {
        bool denied = false;
        if (!canList(t.path, &denied)) {
            if (!denied)
                continue;
            out.denied.append(t.path);
            // The folder cannot be listed, but what Folix put there can still be found by name.
            const QString prefix = key(t.path) + QLatin1Char('/');
            for (const Record& r : records) {
                if (!key(r.trash).startsWith(prefix))
                    continue;
                const QFileInfo fi(r.trash);
                if (!recordFits(r, fi))
                    continue;
                Item item;
                fillCommon(item, fi);
                applyRecord(item, r);
                out.items.append(item);
            }
            continue;
        }

        const QHash<QString, PutBack> putBack = readDsStoreFile(t.path + QStringLiteral("/.DS_Store"));
        const auto infos = QDir(t.path).entryInfoList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
        for (const QFileInfo& fi : infos) {
            const QString name = fi.fileName();
            if (name == QLatin1String(".DS_Store") || name == QLatin1String(".localized")
                || name.startsWith(kSetAside))
                continue;
            Item item;
            fillCommon(item, fi);
            item.name = name;
            const auto rec = records.constFind(key(item.path));
            if (rec != records.constEnd() && recordFits(*rec, fi)) {
                applyRecord(item, *rec);
            } else if (const auto pb = putBack.constFind(name); pb != putBack.constEnd()) {
                if (!pb->name.isEmpty())
                    item.name = pb->name;
                if (!pb->folder.isEmpty()) {
                    QString folder = pb->folder;
                    while (folder.startsWith(QLatin1Char('/')))
                        folder.remove(0, 1);
                    item.originalDir = withoutTrailingSlash(QDir::cleanPath(t.volumeRoot + QLatin1Char('/') + folder));
                }
            }
            if (!item.deleted.isValid())
                item.deleted = fi.metadataChangeTime();
            out.items.append(item);
        }
    }
}

#elif defined(Q_OS_WIN)

QString currentUserSid()
{
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token))
        return {};
    QString out;
    DWORD len = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &len);
    if (len > 0) {
        std::vector<BYTE> buf(len);
        if (GetTokenInformation(token, TokenUser, buf.data(), len, &len)) {
            LPWSTR str = nullptr;
            if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(buf.data())->User.Sid, &str)) {
                out = QString::fromWCharArray(str);
                LocalFree(str);
            }
        }
    }
    CloseHandle(token);
    return out;
}

void listWindows(Listing& out)
{
    loadAndPrune();   // only to keep Folix's own file small: $I files say everything
    const QString sid = currentUserSid();
    if (sid.isEmpty())
        return;
    const auto volumes = QStorageInfo::mountedVolumes();
    for (const QStorageInfo& v : volumes) {
        if (!v.isValid() || !v.isReady())
            continue;
        const QString bin = v.rootPath() + QStringLiteral("$Recycle.Bin/") + sid;
        const QDir dir(bin);
        if (!dir.exists())
            continue;
        const auto infos = dir.entryInfoList({QStringLiteral("$I*")}, QDir::Files | QDir::Hidden | QDir::System);
        for (const QFileInfo& fi : infos) {
            QFile f(fi.absoluteFilePath());
            if (!f.open(QIODevice::ReadOnly))
                continue;
            QString original;
            Item item;
            if (!parseRecycleInfo(f.read(1 << 16), &original, &item.size, &item.deleted))
                continue;
            const QFileInfo data(bin + QStringLiteral("/$R") + fi.fileName().mid(2));
            if (!data.exists() && !data.isSymLink())
                continue;
            item.path = data.absoluteFilePath();
            item.infoPath = fi.absoluteFilePath();
            item.isDir = data.isDir();
            item.name = QFileInfo(original).fileName();
            item.originalDir = QFileInfo(original).path();
            item.deletedExact = item.deleted.isValid();
            if (!item.deleted.isValid())
                item.deleted = data.metadataChangeTime();
            out.items.append(item);
        }
    }
}

#endif

// ---- .DS_Store ("Bud1" buddy allocator + B-tree of records) -------------------------------------

class DsStore {
public:
    explicit DsStore(const QByteArray& d) : m_d(d) {}

    QHash<QString, PutBack> read()
    {
        // 4 bytes alignment (1), "Bud1", then the offset and size of the bookkeeping block.
        if (m_d.size() < 36 || u32(0) != 1 || m_d.mid(4, 4) != "Bud1")
            return {};
        const quint32 rootOff = u32(8);
        qint64 p = qint64(rootOff) + 4;
        const quint32 blockCount = u32(p);
        if (!m_ok || blockCount > 1000000)
            return {};
        p += 8;
        for (quint32 i = 0; i < blockCount && m_ok; ++i)
            m_blocks.append(u32(p + 4 * i));
        p += 4 * qint64((blockCount + 255) / 256 * 256);
        // Table of contents: name -> block number; the records live under "DSDB".
        const quint32 tocCount = u32(p);
        p += 4;
        qint64 dsdb = -1;
        for (quint32 i = 0; i < tocCount && m_ok && i < 1000; ++i) {
            const int len = u8(p);
            const QByteArray name = m_d.mid(p + 1, len);
            const quint32 block = u32(p + 1 + len);
            p += 1 + len + 4;
            if (name == "DSDB")
                dsdb = block;
        }
        if (!m_ok || dsdb < 0)
            return {};
        const qint64 header = blockOffset(quint32(dsdb));
        if (header < 0)
            return {};
        walk(u32(header), 0);
        return m_out;
    }

private:
    quint32 u32(qint64 off)
    {
        if (off < 0 || off + 4 > m_d.size()) {
            m_ok = false;
            return 0;
        }
        return qFromBigEndian<quint32>(m_d.constData() + off);
    }

    int u8(qint64 off)
    {
        if (off < 0 || off >= m_d.size()) {
            m_ok = false;
            return 0;
        }
        return uchar(m_d.at(off));
    }

    qint64 blockOffset(quint32 block)
    {
        if (block >= quint32(m_blocks.size()))
            return -1;
        return qint64(m_blocks.at(block) & ~0x1fu) + 4;
    }

    QString utf16(qint64 off, quint32 chars)
    {
        if (off < 0 || off + 2 * qint64(chars) > m_d.size()) {
            m_ok = false;
            return {};
        }
        QString s(qsizetype(chars), Qt::Uninitialized);
        for (quint32 i = 0; i < chars; ++i)
            s[qsizetype(i)] = QChar(qFromBigEndian<quint16>(m_d.constData() + off + 2 * i));
        return s;
    }

    void walk(quint32 node, int depth)
    {
        if (depth > 32 || m_seen.contains(node))
            return;
        m_seen.insert(node);
        qint64 p = blockOffset(node);
        if (p < 0)
            return;
        const quint32 next = u32(p);    // 0: a leaf; otherwise the rightmost child
        const quint32 count = u32(p + 4);
        p += 8;
        for (quint32 i = 0; i < count && m_ok; ++i) {
            if (next != 0) {
                walk(u32(p), depth + 1);
                p += 4;
            }
            p = record(p);
            if (p < 0)
                return;
        }
        if (next != 0 && m_ok)
            walk(next, depth + 1);
    }

    // Reads one record, keeps ptbL/ptbN, returns where the next one starts (-1 if broken).
    qint64 record(qint64 p)
    {
        const quint32 nameLen = u32(p);
        const QString name = utf16(p + 4, nameLen);
        p += 4 + 2 * qint64(nameLen);
        const QByteArray code = m_d.mid(p, 4);
        const QByteArray type = m_d.mid(p + 4, 4);
        p += 8;
        if (!m_ok || p > m_d.size())
            return -1;
        if (type == "bool")
            return p + 1;
        if (type == "long" || type == "shor" || type == "type")
            return p + 4;
        if (type == "comp" || type == "dutc")
            return p + 8;
        if (type == "blob")
            return p + 4 + qint64(u32(p));
        if (type == "ustr") {
            const quint32 len = u32(p);
            const QString value = utf16(p + 4, len);
            if (!m_ok)
                return -1;
            if (code == "ptbL")
                m_out[name].folder = value;
            else if (code == "ptbN")
                m_out[name].name = value;
            return p + 4 + 2 * qint64(len);
        }
        m_ok = false;   // an unknown type: its length is unknown too
        return -1;
    }

    const QByteArray& m_d;
    QList<quint32> m_blocks;
    QSet<quint32> m_seen;
    QHash<QString, PutBack> m_out;
    bool m_ok = true;
};

} // namespace

QString Item::originalPath() const
{
    if (originalDir.isEmpty())
        return {};
    return originalDir.endsWith(QLatin1Char('/')) ? originalDir + name : originalDir + QLatin1Char('/') + name;
}

QString storeFile()
{
    return QStandardPaths::writableLocation(QStandardPaths::AppDataLocation) + QStringLiteral("/trash.jsonl");
}

void remember(const QString& original, const QString& inTrash)
{
    if (original.isEmpty() || inTrash.isEmpty())
        return;
    Record r;
    r.trash = QDir::cleanPath(QDir::fromNativeSeparators(inTrash));
    r.original = QDir::cleanPath(QFileInfo(QDir::fromNativeSeparators(original)).absoluteFilePath());
    r.at = QDateTime::currentDateTime();
    QMutexLocker lock(&storeMutex());
    QDir().mkpath(QFileInfo(storeFile()).absolutePath());
    QFile f(storeFile());
    if (f.open(QIODevice::WriteOnly | QIODevice::Append))
        f.write(line(r));
}

void forget(const QString& inTrash)
{
    QMutexLocker lock(&storeMutex());
    QHash<QString, Record> records = loadLocked();
    if (records.remove(key(inTrash)) > 0)
        saveLocked(records);
}

Listing list()
{
    Listing out;
#ifdef Q_OS_MACOS
    listMac(out);
#elif defined(Q_OS_WIN)
    listWindows(out);
#endif
    std::stable_sort(out.items.begin(), out.items.end(), [](const Item& a, const Item& b) { return a.deleted > b.deleted; });
    return out;
}

bool restore(const Item& item, const QString& target, QString* error)
{
    if (present(target)) {
        if (error)
            *error = QStringLiteral("«%1» уже существует").arg(QDir::toNativeSeparators(target));
        return false;
    }
    const QString dir = QFileInfo(target).absolutePath();
    if (!QDir().mkpath(dir)) {
        if (error)
            *error = QStringLiteral("Не удалось создать папку «%1»").arg(QDir::toNativeSeparators(dir));
        return false;
    }
    bool ok = QDir().rename(item.path, target);
    if (!ok && !item.isDir)
        ok = QFile::rename(item.path, target);   // another disk: copied, then removed
    if (!ok) {
        if (error)
            *error = QStringLiteral("Не удалось восстановить «%1» в «%2»").arg(item.name, QDir::toNativeSeparators(dir));
        return false;
    }
    if (!item.infoPath.isEmpty())
        QFile::remove(item.infoPath);
    forget(item.path);
    return true;
}

bool removeForever(const Item& item, QString* error)
{
    const QFileInfo fi(item.path);
    bool ok = true;
    if (fi.exists() || fi.isSymLink())
        ok = (fi.isDir() && !fi.isSymLink()) ? QDir(item.path).removeRecursively() : QFile::remove(item.path);
    if (!ok) {
        if (error)
            *error = QStringLiteral("Не удалось удалить «%1»").arg(item.name);
        return false;
    }
    if (!item.infoPath.isEmpty())
        QFile::remove(item.infoPath);
    forget(item.path);
    return true;
}

#ifdef Q_OS_MACOS

namespace {

struct Leaving {
    QString path;       // the hidden name
    QString original;   // where it lay in the Trash
};

QString leavingFile() { return storeFile() + QStringLiteral(".erase"); }

QMutex& leavingMutex()
{
    static QMutex m;
    return m;
}

QList<Leaving> readLeaving()
{
    QList<Leaving> out;
    QFile f(leavingFile());
    if (!f.open(QIODevice::ReadOnly))
        return out;
    while (!f.atEnd()) {
        const QJsonObject o = QJsonDocument::fromJson(f.readLine()).object();
        const Leaving l{o.value(QLatin1String("path")).toString(), o.value(QLatin1String("original")).toString()};
        // Only what setAside() itself could have written: never delete anything else.
        const QFileInfo fi(l.path);
        if (fi.fileName().startsWith(kSetAside) && l.path.contains(QLatin1String("/.Trash"))
            && QDir::cleanPath(l.path) == l.path && fi.path() == QFileInfo(l.original).path())
            out.append(l);
    }
    return out;
}

bool writeLeaving(const QList<Leaving>& list)
{
    if (list.isEmpty())
        return !QFile::exists(leavingFile()) || QFile::remove(leavingFile());
    QDir().mkpath(QFileInfo(leavingFile()).absolutePath());
    QSaveFile f(leavingFile());
    if (!f.open(QIODevice::WriteOnly))
        return false;
    for (const Leaving& l : list)
        f.write(QJsonDocument(QJsonObject{{QStringLiteral("path"), l.path}, {QStringLiteral("original"), l.original}})
                    .toJson(QJsonDocument::Compact) + '\n');
    return f.commit();
}

} // namespace

QStringList setAside(const QList<Item>& items)
{
    QStringList errors;
    QList<Item> direct;
    {
        QMutexLocker lock(&leavingMutex());
        QList<Leaving> list = readLeaving();
        const qsizetype before = list.size();
        for (const Item& item : items)
            list.append({QFileInfo(item.path).path() + QLatin1Char('/') + kSetAside
                             + QUuid::createUuid().toString(QUuid::WithoutBraces), item.path});
        // Written down first: a crash in between leaves nothing behind that nobody knows about.
        const bool noted = writeLeaving(list);
        for (qsizetype i = 0; i < items.size(); ++i) {
            const Leaving& l = list[before + i];
            if (!noted || ::rename(QFile::encodeName(l.original).constData(), QFile::encodeName(l.path).constData()) != 0)
                direct.append(items[i]);
        }
    }
    for (const Item& item : std::as_const(direct)) {
        QString error;
        if (!removeForever(item, &error))
            errors << error;
    }
    return errors;
}

QStringList eraseSetAside()
{
    static QMutex running;   // one at a time; the next one takes what has come since
    QMutexLocker one(&running);
    QList<Leaving> list;
    {
        QMutexLocker lock(&leavingMutex());
        list = readLeaving();
    }
    QStringList errors;
    QSet<QString> finished;
    for (const Leaving& l : std::as_const(list)) {
        if (!QFileInfo(l.path).dir().exists())
            continue;   // its disk is not connected: next time
        finished.insert(l.path);
        if (!present(l.path)) {
            if (!present(l.original))
                forget(l.original);
            continue;
        }
        QString reason;
        try {
            LocalBackend().removeRecursive(l.path);
        } catch (const FsError& e) {
            reason = e.message();
        }
        if (!present(l.path)) {
            if (!present(l.original))
                forget(l.original);
            continue;
        }
        // What is left goes back where the user can see it.
        const QString back = present(l.original) ? freeName(l.original, QFileInfo(l.path).isDir()) : l.original;
        ::rename(QFile::encodeName(l.path).constData(), QFile::encodeName(back).constData());
        errors << QStringLiteral("Не удалось удалить «%1»").arg(QFileInfo(l.original).fileName())
                + (reason.isEmpty() ? QString() : QStringLiteral(" (") + reason.replace(l.path, l.original) + QLatin1Char(')'));
    }
    QMutexLocker lock(&leavingMutex());
    QList<Leaving> rest = readLeaving();
    rest.removeIf([&](const Leaving& l) { return finished.contains(l.path); });
    writeLeaving(rest);
    return errors;
}

#else

QStringList setAside(const QList<Item>& items)
{
    QStringList errors;
    for (const Item& item : items) {
        QString error;
        if (!removeForever(item, &error))
            errors << error;
    }
    return errors;
}

QStringList eraseSetAside() { return {}; }

#endif

QString freeName(const QString& path, bool isDir)
{
    const QFileInfo fi(path);
    const QString dir = fi.path();
    const QString name = fi.fileName();
    const qsizetype dot = isDir ? -1 : name.lastIndexOf(QLatin1Char('.'));
    const QString base = dot > 0 ? name.left(dot) : name;
    const QString ext = dot > 0 ? name.mid(dot) : QString();
    for (int n = 2;; ++n) {
        const QString candidate = dir + QLatin1Char('/') + QStringLiteral("%1 (%2)%3").arg(base).arg(n).arg(ext);
        if (!present(candidate))
            return candidate;
    }
}

QHash<QString, PutBack> readDsStore(const QByteArray& data)
{
    return DsStore(data).read();
}

QHash<QString, PutBack> readDsStoreFile(const QString& file)
{
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly) || f.size() > 64 * 1024 * 1024)
        return {};
    return readDsStore(f.readAll());
}

bool parseRecycleInfo(const QByteArray& data, QString* originalPath, qint64* size, QDateTime* deleted)
{
    if (data.size() < 24)
        return false;
    const char* p = data.constData();
    const qint64 version = qFromLittleEndian<qint64>(p);
    qsizetype start = 0;
    qsizetype chars = 0;
    if (version == 1) {
        start = 24;
        chars = qMin<qsizetype>(260, (data.size() - start) / 2);
    } else if (version == 2) {
        if (data.size() < 28)
            return false;
        start = 28;
        chars = qMin<qsizetype>(qFromLittleEndian<quint32>(p + 24), (data.size() - start) / 2);
    } else {
        return false;
    }
    QString path;
    for (qsizetype i = 0; i < chars; ++i) {
        const quint16 c = qFromLittleEndian<quint16>(p + start + 2 * i);
        if (c == 0)
            break;
        path.append(QChar(c));
    }
    if (path.isEmpty())
        return false;
    if (originalPath)
        *originalPath = path.replace(QLatin1Char('\\'), QLatin1Char('/'));   // also when tested off Windows
    if (size)
        *size = qFromLittleEndian<qint64>(p + 8);
    if (deleted) {
        constexpr qint64 kEpoch = 116444736000000000LL;   // 1601-01-01 to 1970-01-01 in 100 ns
        const qint64 ft = qFromLittleEndian<qint64>(p + 16);
        *deleted = ft > kEpoch ? QDateTime::fromMSecsSinceEpoch((ft - kEpoch) / 10000) : QDateTime();
    }
    return true;
}

} // namespace Trash
