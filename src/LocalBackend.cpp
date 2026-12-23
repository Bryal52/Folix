#include "LocalBackend.h"

#include "Platform.h"
#include "Trash.h"

#include <QDir>
#include <QElapsedTimer>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QDataStream>
#include <QSaveFile>
#include <QStandardPaths>
#include <QStorageInfo>
#include <QUrl>

#include <QMutex>
#include <QWaitCondition>

#ifdef Q_OS_MACOS
#include <fcntl.h>
#include <sys/attr.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/vnode.h>
#include <unistd.h>
#elif defined(Q_OS_WIN)
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

namespace {

void copyRange(const QString& from, const QString& to, qint64 offset, qint64 length, bool append,
               const Progress& cb)
{
    QFile in(from);
    if (!in.open(QIODevice::ReadOnly))
        throw FsError(QStringLiteral("Не удалось открыть %1: %2").arg(from, in.errorString()));
    QFile out(to);
    if (!out.open(append ? QIODevice::Append : (QIODevice::WriteOnly | QIODevice::Truncate)))
        throw FsError(QStringLiteral("Не удалось создать %1: %2").arg(to, out.errorString()));
    if (offset > 0)
        in.seek(offset);

    const qint64 total = length < 0 ? in.size() - offset : length;
    qint64 remaining = total;
    qint64 done = 0;
    QByteArray buf(4 << 20, Qt::Uninitialized);
    while (remaining > 0) {
        const qint64 n = in.read(buf.data(), qMin<qint64>(buf.size(), remaining));
        if (n <= 0)
            throw FsError(QStringLiteral("Ошибка чтения %1").arg(from));
        if (out.write(buf.constData(), n) != n)
            throw FsError(QStringLiteral("Ошибка записи %1: %2").arg(to, out.errorString()));
        done += n;
        remaining -= n;
        if (cb && !cb(done, total)) {
            out.close();
            if (!append)
                QFile::remove(to);
            throw Cancelled();
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Whole-file copies (F5 between two places on this computer), as fast as the disks allow.

#ifdef Q_OS_MACOS
// Same APFS disk: a clone shares the data blocks, so even a huge file is copied at once.
bool cloneFile(const QString& from, const QString& to)
{
    const QByteArray f = QFile::encodeName(from);
    const QByteArray t = QFile::encodeName(to);
    if (::clonefile(f.constData(), t.constData(), 0) == 0)
        return true;
    struct stat st {};
    if (errno == EEXIST && ::lstat(t.constData(), &st) == 0 && S_ISREG(st.st_mode)) {
        ::unlink(t.constData());   // replacing a file the user agreed to overwrite
        return ::clonefile(f.constData(), t.constData(), 0) == 0;
    }
    return false;
}

// The copy keeps the original's dates and permissions, like Finder does.
void copyDatesAndMode(const QString& from, const QString& to)
{
    struct stat st {};
    const QByteArray t = QFile::encodeName(to);
    if (::stat(QFile::encodeName(from).constData(), &st) != 0)
        return;
    const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
    ::utimensat(AT_FDCWD, t.constData(), times, 0);
    ::chmod(t.constData(), st.st_mode & 07777);
}
#endif

#ifdef Q_OS_WIN
struct WinCopy {
    const Progress* cb = nullptr;
    bool cancelled = false;
};

DWORD CALLBACK winCopyProgress(LARGE_INTEGER total, LARGE_INTEGER done, LARGE_INTEGER, LARGE_INTEGER, DWORD, DWORD,
                               HANDLE, HANDLE, LPVOID data)
{
    auto* c = static_cast<WinCopy*>(data);
    if (*c->cb && !(*c->cb)(done.QuadPart, total.QuadPart)) {
        c->cancelled = true;
        return PROGRESS_CANCEL;
    }
    return PROGRESS_CONTINUE;
}
#endif

// Reads on its own thread while the caller writes, so both disks are busy all the time.
void pipedCopy(QFile& in, QFile& out, qint64 total, const QString& from, const QString& to, const Progress& cb)
{
    constexpr int kBufs = 3;
    constexpr qint64 kBuf = 8 << 20;
    std::vector<QByteArray> bufs(kBufs, QByteArray(kBuf, Qt::Uninitialized));
    std::vector<qint64> sizes(kBufs, 0);
    std::mutex m;
    std::condition_variable cv;
    int filled = 0, readAt = 0, writeAt = 0;
    bool stop = false, readFailed = false;

    std::thread reader([&] {
        qint64 remaining = total;
        while (remaining > 0) {
            {
                std::unique_lock lock(m);
                cv.wait(lock, [&] { return stop || filled < kBufs; });
                if (stop)
                    return;
            }
            const qint64 n = in.read(bufs[readAt].data(), qMin(kBuf, remaining));
            std::lock_guard lock(m);
            if (n <= 0) {
                readFailed = true;
                cv.notify_all();
                return;
            }
            sizes[readAt] = n;
            readAt = (readAt + 1) % kBufs;
            ++filled;
            remaining -= n;
            cv.notify_all();
        }
    });
    auto finish = [&] {
        {
            std::lock_guard lock(m);
            stop = true;
        }
        cv.notify_all();
        reader.join();
    };

    try {
        qint64 done = 0;
        while (done < total) {
            {
                std::unique_lock lock(m);
                cv.wait(lock, [&] { return filled > 0 || readFailed; });
                if (filled == 0)
                    throw FsError(QStringLiteral("Ошибка чтения %1").arg(from));
            }
            const qint64 n = sizes[writeAt];
            if (out.write(bufs[writeAt].constData(), n) != n)
                throw FsError(QStringLiteral("Ошибка записи %1: %2").arg(to, out.errorString()));
            {
                std::lock_guard lock(m);
                writeAt = (writeAt + 1) % kBufs;
                --filled;
            }
            cv.notify_all();
            done += n;
            if (cb && !cb(done, total))
                throw Cancelled();
        }
    } catch (...) {
        finish();
        throw;
    }
    finish();
}

void copyWhole(const QString& from, const QString& to, const Progress& cb)
{
#ifdef Q_OS_MACOS
    if (cloneFile(from, to)) {
        const qint64 size = QFileInfo(from).size();
        if (cb)
            cb(size, size);
        return;
    }
#elif defined(Q_OS_WIN)
    // The system copier: unbuffered for big files, block cloning on ReFS, keeps dates.
    WinCopy ctx{&cb, false};
    BOOL cancel = FALSE;
    const std::wstring f = QDir::toNativeSeparators(from).toStdWString();
    const std::wstring t = QDir::toNativeSeparators(to).toStdWString();
    const DWORD flags = QFileInfo(from).size() >= (256LL << 20) ? COPY_FILE_NO_BUFFERING : 0;
    if (!CopyFileExW(f.c_str(), t.c_str(), winCopyProgress, &ctx, &cancel, flags)) {
        const DWORD err = GetLastError();
        if (ctx.cancelled)
            throw Cancelled();
        throw FsError(QStringLiteral("Не удалось скопировать %1: %2")
                          .arg(from, QString::fromStdString(std::system_category().message(int(err))).trimmed()));
    }
    return;
#endif
    QFile in(from);
    if (!in.open(QIODevice::ReadOnly | QIODevice::Unbuffered))
        throw FsError(QStringLiteral("Не удалось открыть %1: %2").arg(from, in.errorString()));
    QFile out(to);
    if (!out.open(QIODevice::WriteOnly | QIODevice::Truncate | QIODevice::Unbuffered))
        throw FsError(QStringLiteral("Не удалось создать %1: %2").arg(to, out.errorString()));
    const qint64 total = in.size();
    try {
        if (total >= (16LL << 20)) {
            pipedCopy(in, out, total, from, to, cb);
        } else {
            QByteArray buf(int(qMax<qint64>(total, 1)), Qt::Uninitialized);
            qint64 done = 0;
            while (done < total) {
                const qint64 n = in.read(buf.data(), total - done);
                if (n <= 0)
                    throw FsError(QStringLiteral("Ошибка чтения %1").arg(from));
                if (out.write(buf.constData(), n) != n)
                    throw FsError(QStringLiteral("Ошибка записи %1: %2").arg(to, out.errorString()));
                done += n;
            }
            if (cb && !cb(total, total))
                throw Cancelled();
        }
    } catch (const Cancelled&) {
        out.close();
        QFile::remove(to);
        throw;
    }
#ifdef Q_OS_MACOS
    out.close();
    copyDatesAndMode(from, to);
#else
    out.setFileTime(QFileInfo(from).lastModified(), QFileDevice::FileModificationTime);
    out.close();
#endif
}

} // namespace

#ifdef Q_OS_MACOS
namespace {

// What getattrlistbulk() tells about one item of a folder, without a separate stat() for each.
struct BulkEntry {
    const char* name = nullptr;
    fsobj_type_t type = VNON;
    uint32_t flags = 0;
    timespec modified{};
    off_t size = 0;
    bool mountPoint = false;
};

enum class BulkSize { OnDisk, Logical };

// Calls fn(const BulkEntry&) for everything directly in an open folder. False if reading failed.
template <typename Fn>
bool readBulk(int fd, std::vector<char>& buf, BulkSize sizes, bool details, Fn&& fn)
{
    attrlist al{};
    al.bitmapcount = ATTR_BIT_MAP_COUNT;
    al.commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_ERROR | ATTR_CMN_OBJTYPE;
    if (details)
        al.commonattr |= ATTR_CMN_MODTIME | ATTR_CMN_FLAGS;
    al.dirattr = ATTR_DIR_MOUNTSTATUS;
    // space on disk: sparse files (VM disks) count as they really are
    al.fileattr = sizes == BulkSize::OnDisk ? ATTR_FILE_ALLOCSIZE : ATTR_FILE_DATALENGTH;

    int count;
    while ((count = getattrlistbulk(fd, &al, buf.data(), buf.size(), 0)) > 0) {
        const char* entry = buf.data();
        for (int i = 0; i < count; ++i) {
            const char* field = entry;
            auto take = [&field](auto& value) {
                std::memcpy(&value, field, sizeof(value));
                field += sizeof(value);
            };
            uint32_t length;
            take(length);
            attribute_set_t returned;
            take(returned);
            uint32_t error = 0;
            if (returned.commonattr & ATTR_CMN_ERROR)
                take(error);
            BulkEntry e;
            if (returned.commonattr & ATTR_CMN_NAME) {
                const char* at = field;
                attrreference_t ref;
                take(ref);
                e.name = at + ref.attr_dataoffset;
            }
            if (returned.commonattr & ATTR_CMN_OBJTYPE)
                take(e.type);
            if (returned.commonattr & ATTR_CMN_MODTIME)
                take(e.modified);
            if (returned.commonattr & ATTR_CMN_FLAGS)
                take(e.flags);
            if (returned.dirattr & ATTR_DIR_MOUNTSTATUS) {
                uint32_t status;
                take(status);
                e.mountPoint = status & DIR_MNTSTATUS_MNTPOINT;
            }
            if (returned.fileattr & al.fileattr)
                take(e.size);
            if (!error && e.name)
                fn(e);
            entry += length;
        }
    }
    return count == 0;
}

// Bytes of the files directly in an open folder, and the names of its subfolders.
// Mount points are left out: other disks (Xcode's simulator runtimes under /private/var/run, disk
// images, devices) are not space on this one. The Data volume is reached through firmlinks, which
// are not mount points, so it is still counted.
qint64 readEntries(int fd, std::vector<char>& buf, qint64* files, std::vector<QByteArray>* subdirs,
                   BulkSize sizes = BulkSize::OnDisk)
{
    qint64 sum = 0;
    readBulk(fd, buf, sizes, false, [&](const BulkEntry& e) {
        if (e.type == VREG) {
            sum += e.size;
            ++*files;
        } else if (e.type == VDIR && !e.mountPoint) {
            subdirs->emplace_back(e.name);
        }
    });
    return sum;
}

// Paths come back NFC like the rest of Qt; plain ASCII (most of them) skips the normalisation.
QString decodePath(const char* bytes, qsizetype size)
{
    for (qsizetype i = 0; i < size; ++i) {
        if (static_cast<unsigned char>(bytes[i]) >= 0x80)
            return QFile::decodeName(QByteArray(bytes, size));
    }
    return QString::fromLatin1(bytes, size);
}

QString decodePath(const QByteArray& bytes) { return decodePath(bytes.constData(), bytes.size()); }

// Deletes a folder with everything inside. Links are removed, never followed; other disks mounted
// inside are left alone. Folders are emptied by a few threads at once.
class TreeRemover {
public:
    // Empty on success, otherwise what could not be deleted and why.
    QString remove(const QByteArray& root)
    {
        m_dirs.push_back(root);
        std::vector<std::thread> pool;
        for (int i = 0; i < 4; ++i)   // more threads only wait for each other (measured)
            pool.emplace_back([this] { work(); });
        for (std::thread& t : pool)
            t.join();
        // Every folder was listed after its parent: from the end, children always go first.
        for (auto it = m_dirs.rbegin(); it != m_dirs.rend() && m_error.isEmpty(); ++it) {
            if (::rmdir(it->constData()) != 0)
                fail(*it, errno);
        }
        return m_error;
    }

private:
    void fail(const QByteArray& path, int err)
    {
        std::lock_guard lock(m_mutex);
        if (m_error.isEmpty())
            m_error = decodePath(path) + QStringLiteral(": ") + qt_error_string(err);
    }

    void work()
    {
        std::vector<char> buf(128 * 1024);
        for (;;) {
            QByteArray dir;
            {
                std::unique_lock lock(m_mutex);
                m_wake.wait(lock, [this] { return m_next < m_dirs.size() || m_busy == 0; });
                if (m_next >= m_dirs.size())
                    return;
                dir = m_dirs[m_next++];
                ++m_busy;
            }
            std::vector<QByteArray> subdirs;
            const int fd = ::open(dir.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) {
                fail(dir, errno);
            } else {
                // Names first, deleting after: a folder must not change while it is being read.
                std::vector<QByteArray> files;
                const bool read = readBulk(fd, buf, BulkSize::Logical, false, [&](const BulkEntry& e) {
                    if (e.type != VDIR)
                        files.emplace_back(e.name);
                    else if (!e.mountPoint)
                        subdirs.push_back(dir + '/' + e.name);
                });
                if (!read)
                    fail(dir, errno);
                for (const QByteArray& name : files) {
                    if (::unlinkat(fd, name.constData(), 0) != 0 && errno != ENOENT)
                        fail(dir + '/' + name, errno);
                }
                ::close(fd);
            }
            std::lock_guard lock(m_mutex);
            m_dirs.insert(m_dirs.end(), subdirs.begin(), subdirs.end());
            --m_busy;
            m_wake.notify_all();
        }
    }

    std::mutex m_mutex;
    std::condition_variable m_wake;
    std::vector<QByteArray> m_dirs;   // found so far, parents before children
    size_t m_next = 0;
    int m_busy = 0;
    QString m_error;
};

} // namespace
#endif

QString LocalBackend::title() const
{
    return Platform::localName();
}

QString LocalBackend::homePath() const
{
    return QDir::homePath();
}

QList<Entry> LocalBackend::list(const QString& dir)
{
#ifdef Q_OS_WIN
    if (dir == QLatin1String("/")) {
        // "This PC": every drive
        QList<Entry> drives;
        for (const QFileInfo& fi : QDir::drives()) {
            Entry e;
            e.name = fi.absolutePath().left(2);
            e.isDir = true;
            drives.append(e);
        }
        return drives;
    }
#endif
#ifdef Q_OS_MACOS
    const int fd = ::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        throw FsError(errno == ENOENT || errno == ENOTDIR ? QStringLiteral("Папка не найдена: %1").arg(dir)
                                                          : QStringLiteral("Нет доступа к папке %1").arg(dir));
    }
    QList<Entry> bulk;
    std::vector<char> buf(256 * 1024);
    const bool complete = readBulk(fd, buf, BulkSize::Logical, true, [&](const BulkEntry& b) {
        Entry e;
        e.name = decodePath(b.name, qsizetype(std::strlen(b.name)));
        e.hidden = b.flags & UF_HIDDEN;   // names with a dot are told apart by the list itself
        e.isDir = b.type == VDIR;
        timespec modified = b.modified;
        off_t size = b.size;
        bool known = true;
        // what the link leads to, what is mounted there; /Users and the like lead to the Data volume
        if (b.type == VLNK || b.mountPoint || (b.flags & SF_FIRMLINK)) {
            struct stat st {};
            known = ::fstatat(fd, b.name, &st, 0) == 0;
            e.isDir = known && S_ISDIR(st.st_mode);
            e.leadsAway = true;
            modified = st.st_mtimespec;
            size = known ? st.st_size : 0;
        }
        e.size = e.isDir ? -1 : size;
        if (known)
            e.mtimeMs = qint64(modified.tv_sec) * 1000 + modified.tv_nsec / 1000000;
        if (known)
            e.mtime = QDateTime::fromMSecsSinceEpoch(e.mtimeMs);
        bulk.append(std::move(e));
    });
    ::close(fd);
    if (complete)
        return bulk;
    // A file system that cannot list this way: one item at a time below.
#endif
    const QFileInfo dirInfo(dir);
    if (!dirInfo.exists() || !dirInfo.isDir())
        throw FsError(QStringLiteral("Папка не найдена: %1").arg(dir));
    if (!dirInfo.isReadable())
        throw FsError(QStringLiteral("Нет доступа к папке %1").arg(dir));

    QList<Entry> result;
    const auto infos = QDir(dir).entryInfoList(
        QDir::AllEntries | QDir::NoDotAndDotDot | QDir::Hidden | QDir::System, QDir::NoSort);
    result.reserve(infos.size());
    for (const QFileInfo& fi : infos) {
        Entry e;
        e.name = fi.fileName();
        e.isDir = fi.isDir();
        e.hidden = fi.isHidden();
        e.size = e.isDir ? -1 : fi.size();
        e.mtime = fi.lastModified();
        result.append(e);
    }
    return result;
}

void LocalBackend::mkdir(const QString& path)
{
    if (!QDir().mkpath(path))
        throw FsError(QStringLiteral("Не удалось создать папку %1").arg(path));
}

void LocalBackend::removeFile(const QString& path)
{
    if (!QFile::remove(path))
        throw FsError(QStringLiteral("Не удалось удалить %1").arg(path));
}

void LocalBackend::removeDir(const QString& path)
{
    if (!QDir().rmdir(path))
        throw FsError(QStringLiteral("Не удалось удалить папку %1").arg(path));
}

void LocalBackend::removeRecursive(const QString& path)
{
    const QFileInfo fi(path);
#ifdef Q_OS_MACOS
    if (fi.isDir() && !fi.isSymLink()) {
        const QString error = TreeRemover().remove(QFile::encodeName(path));
        if (!error.isEmpty())
            throw FsError(QStringLiteral("Не удалось удалить %1").arg(error));
        return;
    }
#endif
    const bool ok = (fi.isDir() && !fi.isSymLink()) ? QDir(path).removeRecursively() : QFile::remove(path);
    if (!ok)
        throw FsError(QStringLiteral("Не удалось удалить %1").arg(path));
}

void LocalBackend::moveToTrash(const QString& path)
{
    QString inTrash;
    if (!QFile::moveToTrash(path, &inTrash))
        throw FsError(QStringLiteral("Не удалось переместить в Корзину: %1").arg(path));
    Trash::remember(path, inTrash);   // for "Восстановить" in the Trash window
}

bool LocalBackend::sameDisk(const QString& a, const QString& b)
{
#ifdef Q_OS_MACOS
    struct stat x {}, y {};
    return ::stat(QFile::encodeName(a).constData(), &x) == 0 && ::stat(QFile::encodeName(b).constData(), &y) == 0
        && x.st_dev == y.st_dev;
#else
    Q_UNUSED(a)
    Q_UNUSED(b)
    return false;
#endif
}

bool LocalBackend::cloneFolder(const QString& from, const QString& to)
{
#ifdef Q_OS_MACOS
    const QByteArray t = QFile::encodeName(to);
    struct stat a {}, b {};
    // Another disk is told apart first: there a failed attempt would only cost time.
    if (::lstat(t.constData(), &b) == 0 || ::stat(QFile::encodeName(from).constData(), &a) != 0
        || ::stat(QFile::encodeName(parentPath(to)).constData(), &b) != 0 || a.st_dev != b.st_dev)
        return false;
    if (::clonefile(QFile::encodeName(from).constData(), t.constData(), CLONE_NOFOLLOW) == 0)
        return true;
    if (::lstat(t.constData(), &b) == 0)   // stopped half way: the usual copy starts clean
        TreeRemover().remove(t);
#else
    Q_UNUSED(from)
    Q_UNUSED(to)
#endif
    return false;
}

QString LocalBackend::unavailableReason(const QString& dir)
{
#ifdef Q_OS_WIN
    if (dir.size() >= 2 && dir[1] == QLatin1Char(':') && !QFileInfo::exists(dir.left(2) + QLatin1Char('/')))
        return QStringLiteral("Диск %1 извлечён или отключён.").arg(dir.left(2));
#else
    if (dir.startsWith(QLatin1String("/Volumes/"))) {
        const int slash = dir.indexOf(QLatin1Char('/'), 9);
        const QString root = slash < 0 ? dir : dir.left(slash);
        // An unmounted drive leaves no folder, or an empty one that is not a mount point.
        if (!QFileInfo(root).isDir() || QStorageInfo(root).rootPath() != root)
            return QStringLiteral("Диск «%1» извлечён или отключён.").arg(root.mid(9));
    }
#endif
    return {};
}

void LocalBackend::rename(const QString& from, const QString& to)
{
    // Only a real rename. Qt would quietly copy a file to another disk instead (slowly, with no
    // progress and no way to cancel); moves between disks go through the fast copy, then delete.
#ifdef Q_OS_WIN
    const std::wstring f = QDir::toNativeSeparators(from).toStdWString();
    const std::wstring t = QDir::toNativeSeparators(to).toStdWString();
    const bool ok = MoveFileExW(f.c_str(), t.c_str(), 0);
#else
    const bool ok = !QFileInfo::exists(to)
        && ::rename(QFile::encodeName(from).constData(), QFile::encodeName(to).constData()) == 0;
#endif
    if (!ok)
        throw FsError(QStringLiteral("Не удалось переименовать %1").arg(from));
}

void LocalBackend::download(const QString& path, const QString& localFile, const Progress& cb, bool append)
{
    if (append)
        copyRange(path, localFile, 0, -1, true, cb);
    else
        copyWhole(path, localFile, cb);
}

void LocalBackend::upload(const QString& localFile, const QString& path, const Progress& cb,
                          qint64 offset, qint64 length)
{
    if (offset == 0 && length < 0)
        copyWhole(localFile, path, cb);
    else
        copyRange(localFile, path, offset, length, false, cb);
}

QByteArray LocalBackend::read(const QString& path, qint64 maxBytes)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly))
        throw FsError(QStringLiteral("Не удалось открыть %1").arg(path));
    return f.read(maxBytes);
}

#ifndef Q_OS_MACOS
qint64 LocalBackend::dirSize(const QString& path, const std::atomic_bool* cancel)
{
    qint64 total = 0;
    int n = 0;
    QDirIterator it(path, QDir::Files | QDir::Hidden | QDir::System | QDir::NoSymLinks,
                    QDirIterator::Subdirectories);
    while (it.hasNext()) {
        it.next();
        total += it.fileInfo().size();
        if ((++n & 255) == 0 && cancel && *cancel)
            throw Cancelled();
    }
    return total;
}
#endif

QString LocalBackend::mediaUrl(const QString& path) const
{
    return QUrl::fromLocalFile(path).toString();
}

qint64 LocalBackend::freeSpace(const QString& path)
{
    return QStorageInfo(path).bytesAvailable();
}

QStringList LocalBackend::skippedPrefixes()
{
#ifdef Q_OS_WIN
    return {};
#else
    // Other apps' sandboxes (macOS asks for permission), cloud placeholders (reading them
    // downloads listings) and the Trash (needs Full Disk Access).
    const QString h = QDir::homePath();
    return {
        h + QStringLiteral("/Library/Containers"), h + QStringLiteral("/Library/Group Containers"),
        h + QStringLiteral("/Library/Daemon Containers"), h + QStringLiteral("/Library/Mobile Documents"),
        h + QStringLiteral("/Library/CloudStorage"), h + QStringLiteral("/.Trash"),
        // only met when the whole Mac is scanned from "/"
        QStringLiteral("/Volumes"), QStringLiteral("/System/Volumes"), QStringLiteral("/dev"),
        QStringLiteral("/net"), QStringLiteral("/home"),
    };
#endif
}

bool LocalBackend::skipInScan(const QString& path) const
{
#ifdef Q_OS_WIN
    // Recycle bin and system restore data are not readable anyway.
    const QString name = path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
    return name.compare(QLatin1String("$Recycle.Bin"), Qt::CaseInsensitive) == 0
        || name.compare(QLatin1String("System Volume Information"), Qt::CaseInsensitive) == 0;
#else
    static const QStringList skipped = skippedPrefixes();
    for (const QString& s : skipped) {
        if (path == s || path.startsWith(s + QLatin1Char('/')))
            return true;
    }
    return false;
#endif
}

#ifdef Q_OS_MACOS
namespace {

// Folders a scan never enters (see LocalBackend::skipInScan), as file-system bytes.
struct ScanContext {
    const std::atomic_bool* cancel = nullptr;
    const ScanProgress* progress = nullptr;
    QList<QByteArray> skipped;
    BulkSize sizes = BulkSize::OnDisk;
    std::mutex mutex;
    std::condition_variable wake;
    std::vector<QByteArray> queue;     // folders waiting for a free worker
    std::atomic<int> idle{0};          // workers waiting for work
    int busy = 0;
    std::atomic<qint64> files{0};

    bool cancelled() const { return cancel && cancel->load(); }
    bool isSkipped(const QByteArray& path) const
    {
        for (const QByteArray& s : skipped) {
            if (path.startsWith(s) && (path.size() == s.size() || path[s.size()] == '/'))
                return true;
        }
        return false;
    }
};

struct OwnSize {
    QByteArray path;
    qint64 bytes;   // files directly inside, on disk
};

// Reads one open folder, then walks its subfolders depth-first through openat() (no path lookups).
// While another worker is idle, subfolders go to the shared queue instead.
void walk(int fd, const QByteArray& path, ScanContext& c, std::vector<OwnSize>& out, std::vector<char>& buf)
{
    qint64 files = 0;
    std::vector<QByteArray> subdirs;
    const qint64 sum = readEntries(fd, buf, &files, &subdirs, c.sizes);
    out.push_back({path, sum});
    const qint64 before = c.files.fetch_add(files);
    if (c.progress && *c.progress && ((before + files) >> 14) != (before >> 14))
        (*c.progress)(before + files);

    for (const QByteArray& name : subdirs) {
        if (c.cancelled())
            return;
        const QByteArray child = path.endsWith('/') ? path + name : path + '/' + name;
        if (c.isSkipped(child))
            continue;
        if (c.idle.load() > 0) {   // share the work
            std::lock_guard<std::mutex> lock(c.mutex);
            c.queue.push_back(child);
            c.wake.notify_one();
            continue;
        }
        const int sub = openat(fd, name.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (sub < 0) {
            out.push_back({child, 0});   // unreadable: still listed, as empty
            continue;
        }
        walk(sub, child, c, out, buf);
        ::close(sub);
    }
}

// Walks the given folders with a few parallel readers. Returns each folder's own size (files
// directly inside, on disk); adding them up is left to the caller. With `total` only the sum of
// everything is wanted: file lengths like in the list, no folder left out.
SizeMap walkOwn(const QStringList& roots, const std::atomic_bool* cancel, const ScanProgress& progress,
                qint64* total = nullptr)
{
    ScanContext c;
    c.cancel = cancel;
    c.progress = &progress;
    if (total)
        c.sizes = BulkSize::Logical;
    else
        for (const QString& s : LocalBackend::skippedPrefixes())
            c.skipped << QFile::encodeName(s);
    QHash<QByteArray, QString> rootNames;   // the start folders keep exactly the names they were given
    for (const QString& r : roots) {
        const QByteArray bytes = QFile::encodeName(r);
        rootNames.insert(bytes, r);
        c.queue.push_back(bytes);
    }

    // The disk and the kernel saturate at a handful of parallel readers; more threads only queue up
    // (whole Mac, M5 with 10 cores: 4 threads 7.5 s, 6 threads 5.2 s, 8 threads 4.6 s, 14 threads 5.0 s).
    int workers = qBound(4, int(std::thread::hardware_concurrency()) - 2, 8);
    if (const int forced = qEnvironmentVariableIntValue("FOLIX_SCAN_THREADS"); forced > 0)
        workers = forced;   // for speed experiments
    QElapsedTimer phase;
    phase.start();
    std::vector<std::vector<OwnSize>> results(workers);
    std::vector<std::vector<std::pair<QString, qint64>>> decoded(workers);
    auto work = [&](int index) {
        std::vector<char> buf(256 * 1024);
        // Names become Qt strings here, in parallel, once this worker has nothing left to read.
        auto finish = [&] {
            if (total)
                return;
            auto& out = decoded[size_t(index)];
            out.reserve(results[size_t(index)].size());
            for (const OwnSize& o : results[size_t(index)])
                out.emplace_back(rootNames.value(o.path, decodePath(o.path)), o.bytes);
            results[size_t(index)].clear();
        };
        for (;;) {
            QByteArray path;
            {
                std::unique_lock<std::mutex> lock(c.mutex);
                ++c.idle;
                while (c.queue.empty() && c.busy > 0 && !c.cancelled())
                    c.wake.wait_for(lock, std::chrono::milliseconds(100));
                --c.idle;
                if (c.cancelled() || c.queue.empty()) {
                    c.wake.notify_all();
                    lock.unlock();
                    if (!c.cancelled())
                        finish();
                    return;
                }
                path = std::move(c.queue.back());
                c.queue.pop_back();
                ++c.busy;
            }
            const int fd = ::open(path.constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                walk(fd, path, c, results[index], buf);
                ::close(fd);
            } else {
                results[index].push_back({path, 0});
            }
            std::lock_guard<std::mutex> lock(c.mutex);
            --c.busy;
            c.wake.notify_all();
        }
    };
    std::vector<std::thread> threads;
    for (int i = 0; i < workers; ++i)
        threads.emplace_back(work, i);
    for (std::thread& t : threads)
        t.join();
    if (c.cancelled())
        throw Cancelled();
    const qint64 walkMs = phase.restart();

    SizeMap own;
    if (total) {
        *total = 0;
        for (const auto& r : results) {
            for (const OwnSize& o : r)
                *total += o.bytes;
        }
        return own;
    }
    size_t folders = 0;
    for (const auto& d : decoded)
        folders += d.size();
    own.reserve(qsizetype(folders));
    for (const auto& d : decoded) {
        for (const auto& [key, bytes] : d)
            own[key] += bytes;
    }
    if (progress)
        progress(c.files.load());
    if (qEnvironmentVariableIsSet("FOLIX_SCAN_TIMING"))
        std::fprintf(stderr, "walk %lld ms, decode %lld ms (%d threads)\n", walkMs, phase.elapsed(), workers);
    return own;
}

// ---------------------------------------------------------------------------------------------
// The whole Mac. The system disk is sealed (signed, read-only) and changes only with a macOS
// update; everything that changes lives on the Data disk, reached through the firmlinks listed in
// /usr/share/firmlinks. So the sealed part is read once per macOS build and kept; later full scans
// read only the Data disk.

QStringList firmlinks()
{
    QStringList out;
    QFile f(QStringLiteral("/usr/share/firmlinks"));
    if (!f.open(QIODevice::ReadOnly))
        return out;
    for (const QByteArray& line : f.readAll().split('\n')) {
        const QString path = QString::fromUtf8(line.split('\t').value(0)).trimmed();
        if (path.startsWith(QLatin1Char('/')) && QFileInfo(path).isDir())
            out << path;
    }
    return out;
}

bool withinAny(const QString& path, const QStringList& roots)
{
    for (const QString& r : roots) {
        if (path == r || (path.startsWith(r) && path.size() > r.size() && path[r.size()] == QLatin1Char('/')))
            return true;
    }
    return false;
}

QString macBuild()
{
    char buf[64] = {0};
    size_t len = sizeof(buf);
    if (sysctlbyname("kern.osversion", buf, &len, nullptr, 0) != 0)
        return {};
    return QString::fromLatin1(buf);
}

QString sealedCacheFile(const QString& build)
{
    const QString dir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/sealed");
    QDir().mkpath(dir);
    return dir + QLatin1Char('/') + build + QStringLiteral(".bin");
}

constexpr quint32 kSealedVersion = 1;

SizeMap loadSealed(const QString& build)
{
    QFile f(sealedCacheFile(build));
    if (build.isEmpty() || !f.open(QIODevice::ReadOnly))
        return {};
    const QByteArray data = qUncompress(f.readAll());
    QDataStream in(data);
    quint32 version = 0;
    QString storedBuild;
    SizeMap own;
    in >> version >> storedBuild >> own;
    if (in.status() != QDataStream::Ok || version != kSealedVersion || storedBuild != build || !own.contains(QStringLiteral("/")))
        return {};
    return own;
}

void saveSealed(const QString& build, const SizeMap& own)
{
    if (build.isEmpty() || own.isEmpty())
        return;
    const QString file = sealedCacheFile(build);
    for (const QFileInfo& old : QDir(QFileInfo(file).absolutePath()).entryInfoList({QStringLiteral("*.bin")}, QDir::Files))
        QFile::remove(old.absoluteFilePath());   // sizes of an older macOS
    QByteArray data;
    QDataStream out(&data, QIODevice::WriteOnly);
    out << kSealedVersion << build << own;
    QSaveFile f(file);
    if (f.open(QIODevice::WriteOnly)) {
        f.write(qCompress(data, 6));
        f.commit();
    }
}

SizeMap scanWholeMac(const std::atomic_bool* cancel, const ScanProgress& progress)
{
    const QString root = QStringLiteral("/");
    QStringList data;   // Data-disk folders, as firmlinks show them
    for (const QString& f : firmlinks()) {
        if (!withinAny(f, LocalBackend::skippedPrefixes()))
            data << f;
    }
    const QString build = macBuild();
    if (!data.isEmpty() && !qEnvironmentVariableIsSet("FOLIX_NO_SEALED")) {
        const SizeMap sealed = loadSealed(build);
        if (!sealed.isEmpty()) {
            SizeMap own = walkOwn(data, cancel, progress);
            for (auto it = sealed.cbegin(); it != sealed.cend(); ++it)
                own.insert(it.key(), it.value());
            return aggregateSizes(root, own);
        }
    }
    // First scan for this macOS build: everything, and keep the sealed part for next time.
    const SizeMap own = walkOwn({root}, cancel, progress);
    if (!data.isEmpty()) {
        SizeMap sealed;
        for (auto it = own.cbegin(); it != own.cend(); ++it) {
            if (!withinAny(it.key(), data))
                sealed.insert(it.key(), it.value());
        }
        saveSealed(build, sealed);
    }
    return aggregateSizes(root, own);
}

} // namespace

SizeMap LocalBackend::scanTree(const QString& root, const std::atomic_bool* cancel, const ScanProgress& progress)
{
    if (root == QLatin1String("/"))
        return scanWholeMac(cancel, progress);
    return aggregateSizes(root, walkOwn({root}, cancel, progress));
}

qint64 LocalBackend::dirSize(const QString& path, const std::atomic_bool* cancel)
{
    qint64 total = 0;
    walkOwn({path}, cancel, nullptr, &total);
    return total;
}

void LocalBackend::readFolder(const QString& dir, qint64* ownBytes, QStringList* subfolders)
{
    const int fd = ::open(QFile::encodeName(dir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        throw FsError(QStringLiteral("Нет доступа к папке %1").arg(dir));
    std::vector<char> buf(64 * 1024);
    std::vector<QByteArray> subdirs;
    qint64 files = 0;
    *ownBytes = readEntries(fd, buf, &files, &subdirs);
    ::close(fd);
    for (const QByteArray& n : subdirs)
        subfolders->append(decodePath(n));
}
#elif defined(Q_OS_WIN)
SizeMap LocalBackend::scanTree(const QString& root, const std::atomic_bool* cancel, const ScanProgress& progress)
{
    // Same idea as on the Mac: several threads share a queue of folders; FindFirstFileEx with
    // FIND_FIRST_EX_LARGE_FETCH returns names, types and sizes of a folder in large batches.
    struct Shared {
        QMutex mutex;
        QWaitCondition wake;
        QStringList queue;
        int active = 0;
        SizeMap own;
        qint64 files = 0;
    } s;
    s.own.insert(root, 0);
    s.queue << root;
    auto cancelled = [cancel] { return cancel && cancel->load(); };

    auto work = [&] {
        for (;;) {
            QString dir;
            {
                QMutexLocker lock(&s.mutex);
                while (s.queue.isEmpty() && s.active > 0 && !cancelled())
                    s.wake.wait(&s.mutex, QDeadlineTimer(100));
                if (cancelled() || s.queue.isEmpty()) {
                    s.wake.wakeAll();
                    return;
                }
                dir = s.queue.takeLast();
                ++s.active;
            }

            qint64 sum = 0;
            qint64 files = 0;
            QStringList subdirs;
            const std::wstring pattern = QDir::toNativeSeparators(dir + QStringLiteral("/*")).toStdWString();
            WIN32_FIND_DATAW fd;
            HANDLE h = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr,
                                        FIND_FIRST_EX_LARGE_FETCH);
            if (h != INVALID_HANDLE_VALUE) {
                do {
                    const QString name = QString::fromWCharArray(fd.cFileName);
                    if (name == QLatin1String(".") || name == QLatin1String(".."))
                        continue;
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
                        continue;   // junctions and links would count things twice
                    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                        const QString child = joinPath(dir, name);
                        if (!skipInScan(child))
                            subdirs << child;
                    } else {
                        sum += (qint64(fd.nFileSizeHigh) << 32) | qint64(fd.nFileSizeLow);
                        ++files;
                    }
                } while (FindNextFileW(h, &fd));
                FindClose(h);
            }

            qint64 filesNow = 0;
            {
                QMutexLocker lock(&s.mutex);
                s.own[dir] += sum;
                for (const QString& c : std::as_const(subdirs))
                    s.own.insert(c, 0);
                s.queue += subdirs;
                s.files += files;
                filesNow = s.files;
                --s.active;
                s.wake.wakeAll();
            }
            if (progress && (filesNow & ~0xFFF) != ((filesNow - files) & ~0xFFF))
                progress(filesNow);
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < 8; ++i)
        threads.emplace_back(work);
    for (std::thread& t : threads)
        t.join();
    if (cancelled())
        throw Cancelled();
    if (progress)
        progress(s.files);
    return aggregateSizes(root, s.own);
}
#else
SizeMap LocalBackend::scanTree(const QString& root, const std::atomic_bool* cancel, const ScanProgress& progress)
{
    return Backend::scanTree(root, cancel, progress);
}
#endif
