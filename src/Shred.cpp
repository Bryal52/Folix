#include "Shred.h"

#include "Backend.h"
#include "JobDialog.h"
#include "LocalBackend.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QRandomGenerator>
#include <QString>
#include <QStringList>
#include <QtGlobal>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#if defined(Q_OS_WIN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace {

constexpr qint64 kBlock = 4096;
constexpr qint64 kChunk = 1 << 20;
constexpr int kRenames = 3;

qint64 roundUp(qint64 n)
{
    return (n + kBlock - 1) / kBlock * kBlock;
}

enum class Type { Missing, File, Dir, Link, Other };

struct Node {
    Type type = Type::Missing;
    qint64 size = 0;
    qint64 wipe = 0;        // bytes one overwrite pass writes
    quint64 volume = 0;
    qint64 links = 1;
    bool dirLink = false;   // Windows: a junction or a folder symlink
};

QString parentOf(const QString& path)
{
    const int slash = int(path.lastIndexOf(QLatin1Char('/')));
    return slash <= 0 ? QStringLiteral("/") : path.left(slash);
}

QString nameOf(const QString& path)
{
    return path.mid(path.lastIndexOf(QLatin1Char('/')) + 1);
}

QString child(const QString& dir, const QString& name)
{
    return dir.endsWith(QLatin1Char('/')) ? dir + name : dir + QLatin1Char('/') + name;
}

// Everything inside a folder, hidden and system entries too. Only names: nothing is followed.
QStringList children(const QString& dir)
{
    return QDir(dir).entryList(QDir::AllEntries | QDir::Hidden | QDir::System | QDir::NoDotAndDotDot);
}

bool within(const QString& path, const QString& root)
{
    return path.compare(root, Qt::CaseInsensitive) == 0
        || path.startsWith(root.endsWith(QLatin1Char('/')) ? root : root + QLatin1Char('/'), Qt::CaseInsensitive);
}

bool same(const QString& a, const QString& b)
{
    return a.compare(b, Qt::CaseInsensitive) == 0;
}

QString randomName(int len)
{
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    QString s;
    s.reserve(len);
    for (int i = 0; i < len; ++i)
        s += QLatin1Char(kChars[QRandomGenerator::global()->bounded(36)]);
    return s;
}

// Fresh random bytes for every chunk, so nothing repeats (some drives compress or dedupe repeats).
class Noise {
public:
    Noise() : m_rng(QRandomGenerator::securelySeeded()), m_pages(new Page[kChunk / kBlock]) {}
    const char* next(qint64 bytes)
    {
        auto* words = reinterpret_cast<quint32*>(m_pages.get());
        m_rng.fillRange(words, qsizetype((bytes + 3) / 4));
        return reinterpret_cast<const char*>(words);
    }

private:
    struct alignas(4096) Page {
        quint32 words[kBlock / 4];
    };
    QRandomGenerator m_rng;
    std::unique_ptr<Page[]> m_pages;
};

struct Range {
    qint64 from;
    qint64 to;
};

#if defined(Q_OS_WIN)

std::wstring native(const QString& path)
{
    QString p = QDir::toNativeSeparators(path);
    if (p.size() >= 240 && p.size() > 2 && p.at(1) == QLatin1Char(':'))
        p.prepend(QStringLiteral("\\\\?\\"));
    return p.toStdWString();
}

QString sysError(DWORD err)
{
    switch (err) {
    case ERROR_ACCESS_DENIED:
        return QStringLiteral("нет прав");
    case ERROR_DISK_FULL:
    case ERROR_HANDLE_DISK_FULL:
        return QStringLiteral("на диске нет места");
    case ERROR_WRITE_PROTECT:
        return QStringLiteral("диск защищён от записи");
    case ERROR_SHARING_VIOLATION:
    case ERROR_LOCK_VIOLATION:
        return QStringLiteral("файл занят другой программой");
    case ERROR_DIR_NOT_EMPTY:
        return QStringLiteral("папка не пуста");
    default:
        return QStringLiteral("код ошибки %1").arg(err);
    }
}

[[noreturn]] void fail(const QString& what, DWORD err = GetLastError())
{
    throw FsError(what + QStringLiteral(" (") + sysError(err) + QLatin1Char(')'));
}

Node info(const QString& path)
{
    WIN32_FILE_ATTRIBUTE_DATA d;
    if (!GetFileAttributesExW(native(path).c_str(), GetFileExInfoStandard, &d)) {
        const DWORD err = GetLastError();
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND)
            return {};
        fail(QStringLiteral("не удалось прочитать сведения"), err);
    }
    Node n;
    if (d.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        n.type = Type::Link;
        n.dirLink = (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    } else if (d.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        n.type = Type::Dir;
    } else {
        n.type = Type::File;
        n.size = qint64((quint64(d.nFileSizeHigh) << 32) | d.nFileSizeLow);
        n.wipe = roundUp(n.size);
    }
    return n;
}

bool isVolumeRoot(const QString& path)
{
    QString p = QDir::toNativeSeparators(QDir::cleanPath(path));
    if (!p.endsWith(QLatin1Char('\\')))
        p += QLatin1Char('\\');
    const std::wstring w = p.toStdWString();
    wchar_t buf[MAX_PATH + 1] = {};
    if (!GetVolumePathNameW(w.c_str(), buf, MAX_PATH))
        return p.size() <= 3;   // "C:\"
    return same(QString::fromWCharArray(buf), p);
}

void makeWritable(const QString& path, const Node&)
{
    const std::wstring p = native(path);
    const DWORD attrs = GetFileAttributesW(p.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_READONLY))
        return;
    DWORD next = attrs & ~DWORD(FILE_ATTRIBUTE_READONLY);
    if (next == 0)
        next = FILE_ATTRIBUTE_NORMAL;
    if (!SetFileAttributesW(p.c_str(), next))
        fail(QStringLiteral("не удалось снять «только чтение»"));
}

struct Handle {
    HANDLE h;
    ~Handle() { CloseHandle(h); }
};

void flush(HANDLE h)
{
    if (!FlushFileBuffers(h))
        fail(QStringLiteral("не удалось записать на диск"));
}

void seekStart(HANDLE h)
{
    LARGE_INTEGER zero;
    zero.QuadPart = 0;
    if (!SetFilePointerEx(h, zero, nullptr, FILE_BEGIN))
        fail(QStringLiteral("ошибка записи"));
}

Shred::Wipe wipeFile(const QString& path, int passes, const std::function<bool(qint64)>& onBytes, bool truncate)
{
    // Never through a link; write-through so the data does not linger in the cache.
    HANDLE h = CreateFileW(native(path).c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES, 0, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        fail(QStringLiteral("не удалось открыть для перезаписи"));
    Handle closer{h};
    BY_HANDLE_FILE_INFORMATION bi;
    if (!GetFileInformationByHandle(h, &bi))
        fail(QStringLiteral("не удалось прочитать сведения"));
    if (bi.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return Shred::Wipe::Skipped;
    if (bi.nNumberOfLinks > 1)
        return Shred::Wipe::HardLink;
    const qint64 size = qint64((quint64(bi.nFileSizeHigh) << 32) | bi.nFileSizeLow);
    const qint64 end = roundUp(size);

    Noise noise;
    qint64 written = 0;
    for (int pass = 0; pass < passes; ++pass) {
        seekStart(h);
        for (qint64 off = 0; off < end;) {
            const DWORD n = DWORD(std::min(kChunk, end - off));
            const char* data = noise.next(n);
            DWORD put = 0;
            while (put < n) {
                DWORD w = 0;
                if (!WriteFile(h, data + put, n - put, &w, nullptr) || w == 0)
                    fail(QStringLiteral("не удалось перезаписать"));
                put += w;
            }
            off += n;
            written += n;
            if (onBytes && !onBytes(written))
                throw Cancelled();
        }
        flush(h);
    }
    if (truncate) {
        seekStart(h);
        if (!SetEndOfFile(h))
            fail(QStringLiteral("не удалось обрезать файл"));
        flush(h);
    }
    return Shred::Wipe::Done;
}

// false: the name is taken
bool renameExclusive(const QString& from, const QString& to)
{
    if (MoveFileExW(native(from).c_str(), native(to).c_str(), MOVEFILE_WRITE_THROUGH))
        return true;
    const DWORD err = GetLastError();
    if (err == ERROR_ALREADY_EXISTS || err == ERROR_FILE_EXISTS)
        return false;
    fail(QStringLiteral("не удалось переименовать"), err);
}

void removeNode(const QString& path, const Node& n)
{
    const std::wstring p = native(path);
    const bool dir = n.type == Type::Dir || (n.type == Type::Link && n.dirLink);
    if (!(dir ? RemoveDirectoryW(p.c_str()) : DeleteFileW(p.c_str())))
        fail(QStringLiteral("не удалось удалить"));
}

int nameLength(const QString& name)
{
    return std::max<int>(1, int(name.size()));
}

#else // macOS

QString sysError(int err)
{
    switch (err) {
    case EACCES:
    case EPERM:
        return QStringLiteral("нет прав");
    case ENOSPC:
        return QStringLiteral("на диске нет места");
    case EROFS:
        return QStringLiteral("диск только для чтения");
    case EBUSY:
        return QStringLiteral("файл занят");
    case ENOTEMPTY:
        return QStringLiteral("папка не пуста");
    default:
        return QString::fromLocal8Bit(std::strerror(err));
    }
}

[[noreturn]] void fail(const QString& what, int err = errno)
{
    throw FsError(what + QStringLiteral(" (") + sysError(err) + QLatin1Char(')'));
}

Node info(const QString& path)
{
    struct stat sb;
    if (::lstat(QFile::encodeName(path).constData(), &sb) != 0) {
        if (errno == ENOENT)
            return {};
        fail(QStringLiteral("не удалось прочитать сведения"));
    }
    Node n;
    n.volume = quint64(sb.st_dev);
    n.links = qint64(sb.st_nlink);
    if (S_ISDIR(sb.st_mode)) {
        n.type = Type::Dir;
    } else if (S_ISLNK(sb.st_mode)) {
        n.type = Type::Link;
    } else if (S_ISREG(sb.st_mode)) {
        n.type = Type::File;
        n.size = qint64(sb.st_size);
        const qint64 allocated = qint64(sb.st_blocks) * 512;
        // Sparse files (disk images): only the parts that really are on the disk get overwritten.
        n.wipe = allocated < n.size ? allocated : roundUp(n.size);
#ifdef SF_DATALESS
        // iCloud placeholder: nothing of it is on this disk, and writing would download it first.
        if (sb.st_flags & SF_DATALESS) {
            n.type = Type::Other;
            n.wipe = 0;
        }
#endif
    } else {
        n.type = Type::Other;
    }
    return n;
}

bool isVolumeRoot(const QString& path)
{
    const QString p = QDir::cleanPath(path);
    if (p == QLatin1String("/"))
        return true;
    struct stat self;
    struct stat parent;
    if (::lstat(QFile::encodeName(p).constData(), &self) != 0 || !S_ISDIR(self.st_mode))
        return false;
    // The parent is followed: /tmp is a link to /private/tmp on the data volume.
    if (::stat(QFile::encodeName(parentOf(p)).constData(), &parent) != 0)
        return false;
    return self.st_dev != parent.st_dev;
}

void makeWritable(const QString& path, const Node& n)
{
    const QByteArray p = QFile::encodeName(path);
    struct stat sb;
    if (::lstat(p.constData(), &sb) != 0)
        return;
#ifdef Q_OS_MACOS
    if (sb.st_flags & (SF_IMMUTABLE | SF_APPEND))
        throw FsError(QStringLiteral("защищено системным флагом, снять его может только администратор"));
    const unsigned userLocks = UF_IMMUTABLE | UF_APPEND;   // "Защита" in Finder
    if ((sb.st_flags & userLocks) && ::lchflags(p.constData(), sb.st_flags & ~userLocks) != 0)
        fail(QStringLiteral("не удалось снять защиту"));
#endif
    // Hard links share the mode with the other names: leave it alone, unlinking does not need it.
    mode_t need = 0;
    if (n.type == Type::Dir)
        need = S_IRWXU;
    else if (n.type == Type::File && n.links <= 1)
        need = S_IWUSR;
    if ((sb.st_mode & need) != need
        && ::fchmodat(AT_FDCWD, p.constData(), (sb.st_mode | need) & 07777, AT_SYMLINK_NOFOLLOW) != 0)
        fail(QStringLiteral("не удалось снять «только чтение»"));
}

void flush(int fd)
{
#ifdef Q_OS_MACOS
    // fsync leaves the data in the drive's own cache; F_FULLFSYNC asks the drive to write it out.
    if (::fcntl(fd, F_FULLFSYNC) == 0)
        return;
#endif
    if (::fsync(fd) != 0)
        fail(QStringLiteral("не удалось записать на диск"));
}

// Where the file really has data (holes of sparse files are skipped), rounded up to whole blocks.
std::vector<Range> dataRanges(int fd, qint64 size)
{
    const qint64 end = roundUp(size);
    if (size <= 0)
        return {};
#if defined(SEEK_DATA) && defined(SEEK_HOLE)
    std::vector<Range> out;
    qint64 pos = 0;
    while (pos < size) {
        const off_t d = ::lseek(fd, off_t(pos), SEEK_DATA);
        if (d < 0) {
            if (errno == ENXIO)
                break;              // only a hole is left
            return {{0, end}};      // the file system cannot tell: everything
        }
        off_t h = ::lseek(fd, d, SEEK_HOLE);
        if (h < 0 || h > size)
            h = off_t(size);
        out.push_back({qint64(d), qint64(h) >= size ? end : qint64(h)});
        pos = qint64(h);
        if (qint64(h) <= qint64(d))
            break;
    }
    return out;
#else
    return {{0, end}};
#endif
}

struct Fd {
    int fd;
    ~Fd() { ::close(fd); }
};

Shred::Wipe wipeFile(const QString& path, int passes, const std::function<bool(qint64)>& onBytes, bool truncate)
{
    // O_NOFOLLOW: a symlink is never opened, so its target is never touched.
    const int fd = ::open(QFile::encodeName(path).constData(), O_WRONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ELOOP)
            return Shred::Wipe::Skipped;
        fail(QStringLiteral("не удалось открыть для перезаписи"));
    }
    Fd closer{fd};
    struct stat sb;
    if (::fstat(fd, &sb) != 0)
        fail(QStringLiteral("не удалось прочитать сведения"));
    if (!S_ISREG(sb.st_mode))
        return Shred::Wipe::Skipped;
    if (sb.st_nlink > 1)
        return Shred::Wipe::HardLink;
#ifdef SF_DATALESS
    if (sb.st_flags & SF_DATALESS)
        return Shred::Wipe::Skipped;
#endif
#ifdef Q_OS_MACOS
    ::fcntl(fd, F_NOCACHE, 1);   // straight to the disk, no copy left in memory
#endif
    const std::vector<Range> ranges = dataRanges(fd, qint64(sb.st_size));

    Noise noise;
    qint64 written = 0;
    for (int pass = 0; pass < passes; ++pass) {
        for (const Range& r : ranges) {
            for (qint64 off = r.from; off < r.to;) {
                const qint64 n = std::min(kChunk, r.to - off);
                const char* data = noise.next(n);
                qint64 put = 0;
                while (put < n) {
                    const ssize_t w = ::pwrite(fd, data + put, size_t(n - put), off_t(off + put));
                    if (w < 0 && errno == EINTR)
                        continue;
                    if (w <= 0)
                        fail(QStringLiteral("не удалось перезаписать"), w < 0 ? errno : EIO);
                    put += w;
                }
                off += n;
                written += n;
                if (onBytes && !onBytes(written))
                    throw Cancelled();
            }
        }
        flush(fd);
    }
    if (truncate) {
        if (::ftruncate(fd, 0) != 0)
            fail(QStringLiteral("не удалось обрезать файл"));
        flush(fd);
    }
    return Shred::Wipe::Done;
}

// false: the name is taken
bool renameExclusive(const QString& from, const QString& to)
{
    if (::renamex_np(QFile::encodeName(from).constData(), QFile::encodeName(to).constData(), RENAME_EXCL) == 0)
        return true;
    if (errno == EEXIST)
        return false;
    fail(QStringLiteral("не удалось переименовать"));
}

void removeNode(const QString& path, const Node& n)
{
    const QByteArray p = QFile::encodeName(path);
    if ((n.type == Type::Dir ? ::rmdir(p.constData()) : ::unlink(p.constData())) != 0)
        fail(QStringLiteral("не удалось удалить"));
}

int nameLength(const QString& name)
{
    return std::clamp<int>(int(QFile::encodeName(name).size()), 1, 255);
}

#endif

// Renames a few times to random names of the same length, so the old name does not stay
// readable in the folder's records. Returns the final path.
QString hideName(const QString& path)
{
    const QString dir = parentOf(path);
    const int len = nameLength(nameOf(path));
    QString cur = path;
    for (int i = 0; i < kRenames; ++i) {
        bool moved = false;
        for (int attempt = 0; attempt < 30 && !moved; ++attempt) {
            const QString to = child(dir, randomName(len));
            moved = renameExclusive(cur, to);
            if (moved)
                cur = to;
        }
        if (!moved)
            break;   // a one-letter name with every letter taken: keep what we have
    }
    return cur;
}

void countNode(const QString& path, quint64 volume, bool top, Shred::Stats& s, const std::atomic_bool* cancel)
{
    if (cancel && *cancel)
        throw Cancelled();
    Node n;
    try {
        n = info(path);
    } catch (const FsError&) {
        return;
    }
    switch (n.type) {
    case Type::Missing:
        return;
    case Type::Dir:
        if (!top && n.volume != volume)
            return;   // another disk is mounted here; it is not entered
        ++s.folders;
        for (const QString& name : children(path))
            countNode(child(path, name), n.volume, false, s, cancel);
        return;
    case Type::File:
        ++s.files;
        s.bytes += n.size;
        if (n.links <= 1)
            s.wipeBytes += n.wipe;
        return;
    default:
        ++s.files;
        return;
    }
}

struct Ctx {
    JobState& st;
    int passes;
    Shred::Report& report;
    qint64 total = 0;
    qint64 done = 0;
};

void shredNode(Ctx& c, const QString& path, quint64 volume, bool top)
{
    if (c.st.cancel)
        throw Cancelled();
    try {
        const Node n = info(path);
        c.st.setCurrent(path);
        switch (n.type) {
        case Type::Missing:
            return;
        case Type::Dir: {
            if (!top && n.volume != volume)
                throw FsError(QStringLiteral("здесь подключён другой диск — пропущено"));
            makeWritable(path, n);
            for (const QString& name : children(path))
                shredNode(c, child(path, name), n.volume, false);
            if (!children(path).isEmpty())
                return;   // something inside was not removed; already reported
            removeNode(hideName(path), n);
            return;
        }
        case Type::File: {
            const qint64 before = c.done;
            const qint64 share = n.links <= 1 ? n.wipe * c.passes : 0;
            makeWritable(path, n);
            Shred::Wipe w = Shred::Wipe::Skipped;
            try {
                w = wipeFile(path, c.passes, [&](qint64 written) {
                    c.done = before + std::min(written, share);
                    c.st.setProgress(c.done, c.total);
                    return !c.st.cancel;
                }, true);
            } catch (const Cancelled&) {
                c.report.interrupted << path;
                throw;
            }
            c.done = before + share;
            c.st.setProgress(c.done, c.total);
            if (w == Shred::Wipe::HardLink)
                c.report.hardLinks << path;
            removeNode(hideName(path), n);
            return;
        }
        default:   // symlinks and the like: only the entry itself goes
            makeWritable(path, n);
            removeNode(hideName(path), n);
            return;
        }
    } catch (const Cancelled&) {
        throw;
    } catch (const FsError& e) {
        c.st.addError(path + QStringLiteral(": ") + e.message());
    }
}

} // namespace

namespace Shred {

bool supported(const Backend* b)
{
    return dynamic_cast<const LocalBackend*>(b) != nullptr;
}

QString refusal(const QString& raw)
{
    const QString path = QDir::cleanPath(raw);
    const QString home = QDir::cleanPath(QDir::homePath());
    const QString system = QStringLiteral("Это системная папка, её глубокая очистка запрещена.");
    if (within(home, path))
        return QStringLiteral("Это ваша домашняя папка или папка, в которой она лежит.");
    if (isVolumeRoot(path))
        return QStringLiteral("Это целый диск. Глубокая очистка работает только с файлами и папками.");
#if defined(Q_OS_MACOS)
    const char* const roots[] = {"/System", "/Library", "/Applications", "/Users", "/bin", "/sbin", "/usr",
                                 "/private", "/etc", "/var", "/tmp", "/dev", "/opt", "/cores", "/Volumes"};
    for (const char* r : roots) {
        if (same(path, QString::fromLatin1(r)))
            return system;
    }
    if (same(path, home + QStringLiteral("/Library")))
        return system;
    for (const char* r : {"/System", "/bin", "/sbin", "/usr", "/dev"}) {
        if (within(path, QString::fromLatin1(r)) && !within(path, QStringLiteral("/usr/local")))
            return system;
    }
#elif defined(Q_OS_WIN)
    const QString windows = QDir::cleanPath(QDir::fromNativeSeparators(
        qEnvironmentVariable("SystemRoot", QStringLiteral("C:/Windows"))));
    if (within(path, windows))
        return system;
    const QString drive = windows.left(2);
    for (const char* r : {"/Program Files", "/Program Files (x86)", "/ProgramData", "/Users"}) {
        if (same(path, drive + QString::fromLatin1(r)))
            return system;
    }
#endif
    return {};
}

Stats count(const QStringList& paths, const std::atomic_bool* cancel)
{
    Stats s;
    for (const QString& p : paths)
        countNode(p, 0, true, s, cancel);
    return s;
}

Wipe overwrite(const QString& path, int passes, const std::function<bool(qint64)>& onBytes)
{
    return wipeFile(path, std::max(1, passes), onBytes, false);
}

void run(JobState& st, const QStringList& paths, int passes, Report& report)
{
    st.setCurrent(QStringLiteral("Подсчёт…"));
    Ctx c{st, std::max(1, passes), report};
    c.total = count(paths, &st.cancel).wipeBytes * c.passes;
    st.setProgress(0, c.total);
    for (const QString& p : paths) {
        const QString why = refusal(p);
        if (!why.isEmpty()) {
            st.addError(p + QStringLiteral(": ") + why);
            continue;
        }
        shredNode(c, p, 0, true);
    }
}

} // namespace Shred
